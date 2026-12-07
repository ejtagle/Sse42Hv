/**
  BDF (Glyph Bitmap Distribution Format, Adobe 2.1) importer for gfxpack.

  BDF is a plain-text bitmap font format, so this file is a parser: no FreeType,
  no rasteriser, no external library.  It reads exactly the fields the GfxPack
  font container needs and refuses a file that does not carry them rather than
  guessing:

    STARTFONT 2.x            - format tag (anything else is rejected)
    FONTBOUNDINGBOX w h x y  - only used for the generated header's comment
    FONT_ASCENT n            - baseline, in pixels from the top of the cell
    FONT_DESCENT n           - pixels below the baseline
    CHARS n                  - declared glyph count (checked, not trusted)
    STARTCHAR / ENCODING / DWIDTH / BBX / BITMAP / ENDCHAR
                             - one glyph: its character code, its real advance
                               (DWIDTH x), its bitmap box and its bearings

  How the BDF geometry maps into the container (docs/FORMAT_gfxpack.md §2):

    * BBX w h xoff yoff is a bitmap box relative to the pen and the baseline,
      with y growing upward.  The container stores a cropped bitmap plus an
      origin relative to the pen (OffsetX) and to the TOP of the cell
      (OffsetY).  With FONT_ASCENT as the cell's baseline distance:
        OffsetX = cropX + xoff
        OffsetY = cropY + FONT_ASCENT - (yoff + h)
      which is the same formula a u8glib glyph uses (ImportU8GFNT.cpp).
    * A glyph whose left bearing is negative (helvB14's 'j' starts at -1) cannot
      be represented: the container's origin fields are unsigned.  The face is
      therefore shifted right by the most negative bearing, which preserves
      every glyph's position relative to every other glyph and costs one blank
      pixel at the left of the face - the alternative would crop real ink.
    * The cell height/ascent are the file's own FONT_ASCENT/FONT_DESCENT, raised
      if a packed glyph's ink would otherwise sit outside the cell (a font whose
      accents exceed its declared ascent).  For the supplied faces they are the
      declared values: 16/5 for helvB14 (cell 21) and 28/7 for helvB24 (35).
    * DWIDTH is the advance the pen must move.  It is stored per glyph and the
      face is tagged proportional; there is no nominal-cell fallback.
    * BITMAP rows are 1-bit, left-aligned, padded to a whole byte with zeros.
      The parser accepts any legal hex row length and treats missing trailing
      digits as zero.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

#include "ImportBDF.h"
#include "ByteStream.h"
#include "CompressMonoImage.h"
#include "PixelArea.h"
#include "Point.h"

namespace {

// The container indexes glyph records by character code, so the records must be
// emitted in code order; the file may list them in any order.  Every wanted
// glyph is therefore kept in memory until the whole file has been read.
struct BDF_GLYPH {
	int code;
	int advance;
	int width;
	int height;
	int xoff;
	int yoff;
	int rowBytes;
	uint8_t* bits; // height rows, rowBytes each, MSB = leftmost pixel
};

const int BDF_MAX_GLYPHS = 256;
const int BDF_BITMAP_MAX_WIDTH = 320; // CompressMonoImage's own limit

/**
  Throw a formatted importer error.  The buffer is static because the callers
  catch `const char*`; the tool prints it immediately and exits.
**/
void bdfError(const char* format, ...)
{
	static char message[192];
	va_list marker;

	va_start(marker, format);
	vsnprintf(message, sizeof(message), format, marker);
	va_end(marker);
	throw static_cast<const char*>(message);
}

bool lineStartsWith(const char* line, const char* keyword)
{
	const size_t length = strlen(keyword);
	if (strncmp(line, keyword, length) != 0) {
		return false;
	}
	return line[length] == '\0' || line[length] == ' ' || line[length] == '\t' ||
	       line[length] == '\r';
}

void trimEol(char* line)
{
	size_t length = strlen(line);
	while (length != 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
		line[--length] = '\0';
	}
}

bool readLine(FILE* file, char* line, int capacity)
{
	return fgets(line, capacity, file) != NULL;
}

int hexDigit(char value)
{
	if (value >= '0' && value <= '9') return value - '0';
	if (value >= 'a' && value <= 'f') return value - 'a' + 10;
	if (value >= 'A' && value <= 'F') return value - 'A' + 10;
	return -1;
}

/**
  Read one STARTCHAR block, already positioned after its STARTCHAR line.
  Returns false for a glyph that is not stored (unencoded or outside the range);
  `glyph` is then left empty and its bitmap is not read into memory.
**/
void parseGlyph(FILE* file, int first, int last, BDF_GLYPH& glyph, bool& stored)
{
	char line[512];
	bool haveEncoding = false;
	bool haveDwidth = false;
	bool haveBbx = false;

	memset(&glyph, 0, sizeof(glyph));
	stored = false;

	bool haveBitmap = false;

	for (;;) {
		if (!readLine(file, line, sizeof(line))) {
			bdfError("BDF: file ends inside a STARTCHAR block");
		}
		trimEol(line);

		if (lineStartsWith(line, "ENDCHAR")) {
			break;
		}
		if (lineStartsWith(line, "ENCODING")) {
			int code = -1;
			if (sscanf(line, "ENCODING %d", &code) != 1) {
				bdfError("BDF: malformed ENCODING line");
			}
			glyph.code = code;
			haveEncoding = true;
			continue;
		}
		if (lineStartsWith(line, "DWIDTH")) {
			int x = 0;
			int y = 0;
			if (sscanf(line, "DWIDTH %d %d", &x, &y) < 1) {
				bdfError("BDF: malformed DWIDTH line");
			}
			glyph.advance = x;
			haveDwidth = true;
			continue;
		}
		if (lineStartsWith(line, "BBX")) {
			if (sscanf(line, "BBX %d %d %d %d", &glyph.width, &glyph.height,
			           &glyph.xoff, &glyph.yoff) != 4) {
				bdfError("BDF: malformed BBX line");
			}
			haveBbx = true;
			continue;
		}
		if (lineStartsWith(line, "BITMAP")) {
			if (!haveBbx) {
				bdfError("BDF: BITMAP before BBX");
			}

			// A zero-sized box is legal in BDF; the container's canonical blank
			// is a 1x1 zero box, so normalise it here (as the u8glib importer
			// does for an empty glyph).
			if (glyph.width < 1) glyph.width = 1;
			if (glyph.height < 1) glyph.height = 1;
			glyph.rowBytes = (glyph.width + 7) / 8;

			if (glyph.width > BDF_BITMAP_MAX_WIDTH) {
				bdfError("BDF: glyph U+%04X is %d px wide; the encoder's limit is %d",
				         glyph.code, glyph.width, BDF_BITMAP_MAX_WIDTH);
			}

			// A glyph outside the requested range is parsed but not kept: the
			// row count still has to be consumed to reach ENDCHAR.
			const bool keep = haveEncoding && glyph.code >= first && glyph.code <= last;
			uint8_t* bits = NULL;
			if (keep) {
				bits = static_cast<uint8_t*>(calloc(static_cast<size_t>(glyph.rowBytes) *
				                                    static_cast<size_t>(glyph.height), 1));
				if (bits == NULL) {
					bdfError("BDF: out of memory for glyph U+%04X", glyph.code);
				}
			}

			for (int y = 0; y < glyph.height; y++) {
				if (!readLine(file, line, sizeof(line))) {
					free(bits);
					bdfError("BDF: bitmap of glyph U+%04X is truncated", glyph.code);
				}
				trimEol(line);
				if (!keep) {
					continue;
				}

				int nibbleIndex = 0;
				for (const char* p = line; *p != '\0'; p++) {
					if (*p == ' ' || *p == '\t') {
						continue;
					}
					const int value = hexDigit(*p);
					if (value < 0) {
						free(bits);
						bdfError("BDF: glyph U+%04X has a non-hex bitmap digit", glyph.code);
					}
					for (int bit = 0; bit < 4; bit++) {
						const int x = nibbleIndex * 4 + bit;
						if (x >= glyph.width) {
							break;
						}
						if ((value & (8 >> bit)) != 0) {
							bits[y * glyph.rowBytes + (x >> 3)] |= static_cast<uint8_t>(0x80u >> (x & 7));
						}
					}
					nibbleIndex++;
				}
			}

			if (!keep) {
				continue;
			}

			if (!haveDwidth) {
				free(bits);
				bdfError("BDF: glyph U+%04X has no DWIDTH", glyph.code);
			}

			glyph.bits = bits;
			haveBitmap = true;
			stored = true;
			continue;
		}
		// Every other BDF line (SWIDTH, ATTRIBUTES, STARTCHAR, comments) is
		// irrelevant to the packed blob.
	}

	if (haveEncoding && !haveBitmap && glyph.code >= first && glyph.code <= last) {
		bdfError("BDF: glyph U+%04X has no BITMAP", glyph.code);
	}
}

/**
  Parse a whole BDF file, keeping the glyphs of [first, last].
**/
void parseBdf(FILE* file, int first, int last, BDF_GLYPH* glyphs, int& count,
              int& bboxWidth, int& bboxHeight, int& declaredAscent, int& declaredDescent)
{
	char line[512];
	bool sawStartFont = false;
	int declaredChars = -1;

	count = 0;
	bboxWidth = 0;
	bboxHeight = 0;
	declaredAscent = -1;
	declaredDescent = -1;

	for (;;) {
		if (!readLine(file, line, sizeof(line))) {
			if (!sawStartFont) {
				bdfError("BDF: not a BDF file (no STARTFONT)");
			}
			break;
		}
		trimEol(line);

		if (line[0] == '\0') {
			continue;
		}
		if (lineStartsWith(line, "STARTFONT")) {
			int major = 0;
			int minor = 0;
			if (sscanf(line, "STARTFONT %d.%d", &major, &minor) != 2 || major != 2) {
				bdfError("BDF: unsupported version (need STARTFONT 2.x)");
			}
			sawStartFont = true;
			continue;
		}
		if (!sawStartFont) {
			bdfError("BDF: content before STARTFONT");
		}
		if (lineStartsWith(line, "FONTBOUNDINGBOX")) {
			int xoff = 0;
			int yoff = 0;
			if (sscanf(line, "FONTBOUNDINGBOX %d %d %d %d",
			           &bboxWidth, &bboxHeight, &xoff, &yoff) != 4) {
				bdfError("BDF: malformed FONTBOUNDINGBOX line");
			}
			continue;
		}
		if (lineStartsWith(line, "FONT_ASCENT")) {
			if (sscanf(line, "FONT_ASCENT %d", &declaredAscent) != 1) {
				bdfError("BDF: malformed FONT_ASCENT line");
			}
			continue;
		}
		if (lineStartsWith(line, "FONT_DESCENT")) {
			if (sscanf(line, "FONT_DESCENT %d", &declaredDescent) != 1) {
				bdfError("BDF: malformed FONT_DESCENT line");
			}
			continue;
		}
		if (lineStartsWith(line, "CHARS")) {
			if (sscanf(line, "CHARS %d", &declaredChars) != 1 || declaredChars < 0) {
				bdfError("BDF: malformed CHARS line");
			}
			continue;
		}
		if (lineStartsWith(line, "ENDFONT")) {
			break;
		}
		if (lineStartsWith(line, "STARTCHAR")) {
			BDF_GLYPH glyph;
			bool stored = false;
			parseGlyph(file, first, last, glyph, stored);
			if (stored) {
				if (count >= BDF_MAX_GLYPHS) {
					bdfError("BDF: more than %d packed glyphs", BDF_MAX_GLYPHS);
				}
				glyphs[count++] = glyph;
			}
			continue;
		}
	}

	if (!sawStartFont) {
		bdfError("BDF: not a BDF file (no STARTFONT)");
	}
	if (declaredAscent < 0) {
		bdfError("BDF: missing FONT_ASCENT");
	}
	if (declaredDescent < 0) {
		bdfError("BDF: missing FONT_DESCENT");
	}
	if (bboxWidth <= 0 || bboxHeight <= 0) {
		bdfError("BDF: missing or invalid FONTBOUNDINGBOX");
	}
	if (declaredChars >= 0 && declaredChars < count) {
		bdfError("BDF: CHARS %d but %d glyphs in the requested range", declaredChars, count);
	}

	for (int index = 0; index < count; index++) {
		for (int other = index + 1; other < count; other++) {
			if (glyphs[index].code == glyphs[other].code) {
				bdfError("BDF: duplicate encoding %d", glyphs[index].code);
			}
		}
	}
}

} // namespace

ByteStream importBDF(PixelScanOrder order, const char* bdffile, Point& fontSize,
                     int& usedSpace,
                     int forcedStartCode, int forcedEndCode)
{
	const int first = (forcedStartCode == -1) ? 0x20 : forcedStartCode;
	const int last = (forcedEndCode == -1) ? 0x7E : forcedEndCode;

	if (first < 0 || first > 255 || last < first || last > 255) {
		bdfError("BDF: character range %d..%d is not a byte range", first, last);
	}

	FILE* file = fopen(bdffile, "rb");
	if (!file) {
		bdfError("BDF: unable to open %s", bdffile);
	}

	static BDF_GLYPH glyphs[BDF_MAX_GLYPHS];
	int count = 0;
	int bboxWidth = 0;
	int bboxHeight = 0;
	int declaredAscent = 0;
	int declaredDescent = 0;
	try {
		parseBdf(file, first, last, glyphs, count, bboxWidth, bboxHeight,
		         declaredAscent, declaredDescent);
	} catch (...) {
		fclose(file);
		for (int index = 0; index < count; index++) {
			free(glyphs[index].bits);
			glyphs[index].bits = NULL;
		}
		throw;
	}
	fclose(file);

	// The cell must cover every packed glyph, even when the file's declared
	// ascent/descent is tighter than the ink of a printable character.
	int maxTop = 0;
	int maxDescent = 0;
	int minXoff = 0;
	for (int index = 0; index < count; index++) {
		const BDF_GLYPH& glyph = glyphs[index];
		if (glyph.yoff + glyph.height > maxTop) {
			maxTop = glyph.yoff + glyph.height;
		}
		if (-glyph.yoff > maxDescent) {
			maxDescent = -glyph.yoff;
		}
		if (glyph.xoff < minXoff) {
			minXoff = glyph.xoff;
		}
	}

	const int ascent = (declaredAscent > maxTop) ? declaredAscent : maxTop;
	const int descent = (declaredDescent > maxDescent) ? declaredDescent : maxDescent;
	const int height = ascent + descent;

	if (height < 1 || height > 255 || ascent > 255) {
		for (int index = 0; index < count; index++) free(glyphs[index].bits);
		bdfError("BDF: cell %d px (%d ascent + %d descent) does not fit a byte",
		         height, ascent, descent);
	}

	// Index the kept glyphs by code, then require every code of the range: the
	// container maps glyph n to character first+n, so a hole would shift every
	// following character.
	BDF_GLYPH* byCode[256];
	memset(byCode, 0, sizeof(byCode));
	for (int index = 0; index < count; index++) {
		if (glyphs[index].code < 0 || glyphs[index].code > 255) {
			for (int other = 0; other < count; other++) free(glyphs[other].bits);
			bdfError("BDF: encoding %d is outside the container's byte range",
			         glyphs[index].code);
		}
		byCode[glyphs[index].code] = &glyphs[index];
	}

	ByteStream fntStream;
	uint16_t groupOffsets[16] = { 0 };
	int groupOffsetCount = 0;
	usedSpace = 0;

	for (int code = first; code <= last; code++) {
		const BDF_GLYPH* glyph = byCode[code];
		if (glyph == NULL) {
			for (int index = 0; index < count; index++) free(glyphs[index].bits);
			bdfError("BDF: no glyph for character code %d (0x%02X) in %d..%d",
			         code, code, first, last);
		}

		if (glyph->advance < 0 || glyph->advance > 255) {
			for (int index = 0; index < count; index++) free(glyphs[index].bits);
			bdfError("BDF: glyph 0x%02X has DWIDTH %d; the format stores one byte",
			         code, glyph->advance);
		}

		MonoImage bitmap(glyph->width, glyph->height);
		for (int y = 0; y < glyph->height; y++) {
			for (int x = 0; x < glyph->width; x++) {
				const bool set = (glyph->bits[y * glyph->rowBytes + (x >> 3)] &
				                  static_cast<uint8_t>(0x80u >> (x & 7))) != 0;
				bitmap.setPixel(x, y, set);
			}
		}

		// The group table entry for character first+16*(g+1) is the offset of
		// its glyph record relative to the first record (format §2.1).
		const int relative = code - first;
		if ((relative & 15) == 0 && relative > 0) {
			groupOffsets[groupOffsetCount++] = static_cast<uint16_t>(fntStream.len());
		}

		const Rect crop = getPixelArea(bitmap);

		// Bearings: x from the pen, y from the top of the cell.  minXoff makes
		// a negative left bearing representable; every glyph moves by the same
		// amount, so their relative positions are unchanged.
		Point origin(glyph->xoff - minXoff, ascent - (glyph->height + glyph->yoff));

		// Encode the advance (the real per-glyph DWIDTH) and the glyph.
		fntStream << static_cast<uint8_t>(glyph->advance);

		const ByteStream packed = Compress(order, bitmap, crop, origin);
		const int packedLength = packed.len();
		fntStream << static_cast<uint8_t>(packedLength > 254 ? 0xFF : packedLength);
		if (packedLength > 254) {
			const int excess = packedLength - 255;
			fntStream << static_cast<uint8_t>(excess);
			fntStream << static_cast<uint8_t>(excess >> 8);
		}
		fntStream << packed;

		usedSpace += glyph->rowBytes * glyph->height;
	}

	// Build the container header.  Bit 6 always: a BDF face carries a real
	// per-glyph DWIDTH, which is exactly what the proportional flag selects.
	ByteStream header;
	header << static_cast<uint8_t>(0x40);
	header << static_cast<uint8_t>(height);
	header << static_cast<uint8_t>(ascent);
	header << static_cast<uint8_t>(first);
	header << static_cast<uint8_t>(last);
	for (int index = 0; index < groupOffsetCount; index++) {
		header << static_cast<uint8_t>(groupOffsets[index] & 0xFF);
		header << static_cast<uint8_t>((groupOffsets[index] >> 8) & 0xFF);
	}
	header << fntStream;

	for (int index = 0; index < count; index++) {
		free(glyphs[index].bits);
		glyphs[index].bits = NULL;
	}

	fontSize.setX(bboxWidth);
	fontSize.setY(height);
	return header;
}
