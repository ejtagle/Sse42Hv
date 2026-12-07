#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"
#include "PixelArea.h"

#include "ImportU8GFNT.h"


/* U8G font format */
#pragma pack(push,1)
typedef struct {
	uint8_t fontFmt; // 0 font format
	uint8_t width; // 1 FONTBOUNDINGBOX width           unsigned
	uint8_t height; // 2 FONTBOUNDINGBOX height          unsigned
	int8_t xOffset; // 3 FONTBOUNDINGBOX x - offset        signed
	int8_t yOffset; // 4 FONTBOUNDINGBOX y - offset        signed
	uint8_t Aheight; // 5 capital A height                unsigned
	uint16_t startAOff; // 6 start 'A' (big endian)
	uint16_t startaOff; // 8 start 'a' (big endian)
	uint8_t encodingStart; //10 encoding start
	uint8_t encodingEnd; //11 encoding end
	int8_t descentG; //12 descent 'g'     negative: below baseline
	uint8_t maxAscent; //13 font max ascent
	int8_t minDescent; //14 font min decent negative: below baseline
	uint8_t xAscent; //15 font xascent
	int8_t xDescent; //16 font xdecent    negative: below baseline
} U8GFNTHDR;
#pragma pack(pop)

/* sizeof(U8GFNTHDR)
* fontFmt = 0: 6 bytes
* fontFmt = 1: 3 bytes
* fontFmt = 2: 6 bytes
*/

/* Each glyph has the following format (depends on hdr.fontFmt)
* fontFmt = 0, fontFmt = 2
*  glyph information
*  offset
*  0             BBX width            unsigned
*  1             BBX height           unsigned
*  2             data size            unsigned    (BBX width + 7)/8 * BBX height
*  3             DWIDTH                 signed
*  4             BBX xoffset            signed
*  5             BBX yoffset            signed
*byte 0 == 255 indicates empty glyph
*
* fontFmt = 1
*  0             BBX xoffset     signed   --> upper 4 Bit
*  0             BBX yoffset     signed --> lower 4 Bit
*  1             BBX width       unsigned --> upper 4 Bit
*  1             BBX height      unsigned --> lower 4 Bit
*  2             data size       unsigned -(BBX width + 7)/8 * BBX height  --> lower 4 Bit
*  2             DWIDTH          signed --> upper  4 Bit
byte 0 == 255 indicates empty glyph
*/

ByteStream importU8GFNT(PixelScanOrder order, const char* fntfile, bool asProportional, Point& fontSize,
                        int& usedSpace,
                        int forcedStartCode, int forcedEndCode)
{
	usedSpace = 0;

	// Load the U8G font
	ByteStream u8gfnt;
	if (!u8gfnt.import(fntfile)) throw "Unable to import U8G font data";

	int pos = 0;

	// Get font version
	const int ver = u8gfnt[0];

	// Get the font height
	const int fontHeight = u8gfnt[2]; // Get font height
	const int fontWidth = u8gfnt[1]; // Get font width

	// Get the start code
	const int startCode = u8gfnt[10];

	// Get the end code
	int endCode = u8gfnt[11];

	// Adjust limits if not provided
	if (forcedStartCode == -1) {
		forcedStartCode = startCode;
	} else {
		if (forcedStartCode < startCode) {
			forcedStartCode = startCode;
		}
	}

	if (forcedEndCode == -1) {
		forcedEndCode = endCode;
	} else {
		if (forcedEndCode > endCode) {
			forcedEndCode = endCode;
		}
	}

	// Get the font ascent
	const int fontAscent = u8gfnt[13];

	// Skip the header - From this point, font data follows
	pos += 17;

	// Iterate thru all glyphs
	ByteStream fntStream;
	uint16_t fntOffsets[16] = {0}; // Font glyph offsets, for 16 groups
	int fntOffsetsCount = 0;
	int idx;
	for (idx = startCode; idx <= endCode && pos < u8gfnt.len(); idx++) {
		int xOff, yOff, w, h, glyphSize;

		// If empty glyph, skip it
		const bool emptyGlyph = (u8gfnt[pos] == 255);
		if (emptyGlyph) {
			pos++;
			if (idx >= forcedStartCode && idx <= forcedEndCode) {
				usedSpace++;
			}
			w = h = 1;
			xOff = yOff = 0;
			glyphSize = 0;
		} else {
			// Get glyph info
			if (ver == 0 || ver == 2) {
				w = u8gfnt[pos];
				h = u8gfnt[pos + 1];

				// WE MUST use this field, because sometimes it does not match what we are calculating...
				glyphSize = u8gfnt[pos + 2];

				xOff = u8gfnt[pos + 4]; // signed ??
				yOff = u8gfnt[pos + 5]; // signed ??
				if (xOff & 0x80) { xOff |= (-256); }
				if (yOff & 0x80) { yOff |= (-256); }
				pos += 6; // Point to glyph data
				if (idx >= forcedStartCode && idx <= forcedEndCode) {
					usedSpace += 6;
				}
			} else {
				w = u8gfnt[pos + 1] >> 4;
				h = u8gfnt[pos + 1] & 0xF;

				// WE MUST use this field, because sometimes it does not match what we are calculating...
				glyphSize = u8gfnt[pos + 2] & 0xF;

				xOff = u8gfnt[pos + 0] >> 4; // signed ??
				yOff = u8gfnt[pos + 0] & 0xF; // signed ??
				if (xOff & 8) { xOff |= (-16); }
				if (yOff & 8) { yOff |= (-16); }

				// U8Glib does this
				yOff -= 2;

				pos += 2; // Point to glyph data
				if (idx >= forcedStartCode && idx <= forcedEndCode) {
					usedSpace += 2;
				}
			}
		}

		if (idx >= forcedStartCode && idx <= forcedEndCode) {

			// Offset in Y 8 pixels, to avoid negative values
			//yOff += 8;

			// Glyph data is stored left to right, then top to bottom
			MonoImage bmp(w, h);
			int gpos = pos;
			for (int y = 0; y < h; y++) {
				int x = 0;
				while (x < w) {
					//
					// Sse42Hv fix: an "empty" glyph is a 1x1 blank bitmap.  The
					// original code still read one byte of the *next* glyph's
					// data here, which set that pixel for the empty glyphs at
					// U+007F..U+0081 of the Marlin face.  The blob must be a
					// faithful image of the source, so an empty glyph reads as
					// blank (see docs/fonts/README.md, "encoder defect fixed").
					//
					bmp.setPixel(x, y, !emptyGlyph && ((u8gfnt[gpos] & (0x80U >> (x & 7))) != 0));
					x++;
					if (!(x & 7)) {
						gpos++;
					}
				}
				if ((w & 7) != 0) {
					gpos++;
				}
			}

#ifdef _DEBUG
			{
				char name[32];
				sprintf(name, "letter_0x%02x.bmp", idx);
				bmp.save(name);
			}
#endif

			// Store the glyph offset, if needed
			const int idxRel = idx - forcedStartCode;
			if ((idxRel & 15) == 0 && idxRel > 0) {
				fntOffsets[fntOffsetsCount++] = fntStream.len();
			}

			// Get the clipping area
			auto rc = getPixelArea(bmp);

			Point fntOff(xOff, fontAscent - (h + yOff));

			// If trying to create a proportional font, remove the horizontal cropping from the offset -
			//  We want fonts to connect
			if (asProportional) {
				fntOff.setX((fntOff.getX() - rc.getTopLeft().getX()));
			}

#ifdef _DEBUG
			printf("Char '%c' (0x%02x): xOff:%d, yOff:%d Size:%d x %d, Ascent:%d, Crop:(%d x %d)-(%d x %d), Off:(%d x %d)\n",
			       idx, idx, xOff, yOff,
			       bmp.width(), bmp.height(), fontAscent, rc.getTopLeft().getX(),
			       rc.getTopLeft().getY(), rc.getBottomRight().getX(), rc.getBottomRight().getY(), fntOff.getX(), fntOff.getY());
#endif

			// Encode the left margin of the bitmap + advance delta
			{
				uint8_t b1 = w;
				fntStream << b1;
			}

			// Encode the glyph
			const ByteStream cfnt = Compress(order, bmp, rc, fntOff);

			// Store character size to be able to quickly skip it
			int cfntlen = cfnt.len();
			fntStream << uint8_t(cfntlen > 254 ? 0xFF : cfntlen);
			if (cfntlen > 254) {
				cfntlen -= 255;
				fntStream << uint8_t(cfntlen);
				fntStream << uint8_t(cfntlen >> 8);
			}

			// Store bitmap data
			fntStream << cfnt;
		}

		// Go to the next glyph
		pos += glyphSize;
		usedSpace += glyphSize;
	}

	// Make sure to cut the font if running out of data
	if (pos >= u8gfnt.len() && pos < forcedEndCode) {
		forcedEndCode = idx - 1;
	}

	// Add the font Version && Height as first byte
	ByteStream hdr;

	// b7b6 = version, others = Font width, 0 means proportional font.
	hdr << uint8_t((asProportional ? 0 : fontWidth) & 0x3F);

	// b7: Antialiased, b6 = reserved, others = font height
	hdr << uint8_t(fontHeight);

	// Font baseline, counting from the first row
	hdr << uint8_t(fontAscent);

	// Then the character ranges covered
	hdr << uint8_t(forcedStartCode); // First char
	hdr << uint8_t(forcedEndCode); // Last char

	// Then the fnt offsets (the used ones)
	for (int ii = 0; ii < fntOffsetsCount; ii++) {
		hdr << uint8_t(fntOffsets[ii] & 0xFF);
		hdr << uint8_t((fntOffsets[ii] >> 8) & 0xFF);
	}

	// Finally, the compressed data
	hdr << fntStream;

	fontSize.setX(fontWidth);
	fontSize.setY(fontHeight);
	return hdr;
}
