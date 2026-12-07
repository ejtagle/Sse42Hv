#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"
#include "PixelArea.h"
#include <string.h>

#include "ImportFNT.h"

#pragma pack(push,1)
// https://support.microsoft.com/en-us/help/65123/windows-developers-notes-font-file-format

typedef struct {
	uint16_t dfVersion;
	uint32_t dfSize;
	char dfCopyright[60];
	uint16_t dfType;
	uint16_t dfPoints;
	uint16_t dfVertRes;
	uint16_t dfHorizRes;
	uint16_t dfAscent;
	uint16_t dfInternalLeading;
	uint16_t dfExternalLeading;
	uint8_t dfItalic;
	uint8_t dfUnderline;
	uint8_t dfStrikeOut;
	uint16_t dfWeight;
	uint8_t dfCharSet;
	uint16_t dfPixWidth;
	uint16_t dfPixHeight;
	uint8_t dfPitchAndFamily;
	uint16_t dfAvgWidth;
	uint16_t dfMaxWidth;
	uint8_t dfFirstChar;
	uint8_t dfLastChar;
	uint8_t dfDefaultChar;
	uint8_t dfBreakChar;
	uint16_t dfWidthBytes;
	uint32_t dfDevice;
	uint32_t dfFace;
	uint32_t dfBitsPointer;
	uint32_t dfBitsOffset;
	uint8_t dfReserved;
	/* Fields, introduced for Windows 3.x fonts */
	uint32_t dfFlags;
	uint16_t dfAspace;
	uint16_t dfBspace;
	uint16_t dfCspace;
	uint32_t dfColorPointer;
	uint32_t dfReserved1[4];
} FONTDIRENTRY;

#define DFF_FIXED            0x0001 /* font is fixed pitch */
#define DFF_PROPORTIONAL     0x0002 /* font is proportional pitch */
#define DFF_ABCFIXED         0x0004 /* font is an ABC fixed font */
#define DFF_ABCPROPORTIONAL  0x0008 /* font is an ABC pro - portional font */
#define DFF_1COLOR           0x0010 /* font is one color */
#define DFF_16COLOR          0x0020 /* font is 16 color */
#define DFF_256COLOR         0x0040 /* font is 256 color */
#define DFF_RGBCOLOR         0x0080 /* font is RGB color */

#pragma pack(pop)

ByteStream importFNT(PixelScanOrder order, const char* fntfile, bool asProportional, Point& fontSize,
                     int& usedSpace,
                     int forcedStartCode, int forcedEndCode)
{
	usedSpace = 0;

	FILE* f = fopen(fntfile, "rb");
	if (!f) throw "Unable to open FON file";

	// Try to find the FON data
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);

	FONTDIRENTRY fde;
	int fontInfoOffset;
	for (fontInfoOffset = 0; fontInfoOffset < sz; fontInfoOffset++) {
		// Read possible header
		fseek(f, fontInfoOffset, SEEK_SET);
		if (fread(&fde, 1, sizeof(fde), f) != sizeof(fde))
			break;

		// Validate some fields to try to find a match
		if (fde.dfVersion != 0x200 && fde.dfVersion != 0x300)
			continue;
		if (fde.dfSize <= sizeof(fde))
			continue;
		if (fde.dfItalic > 1 || fde.dfUnderline > 1 || fde.dfStrikeOut > 1 || fde.dfWeight > 1000 ||
			fde.dfReserved != 0 || fde.dfReserved1[0] != 0 || fde.dfReserved1[1] != 0 || fde.dfReserved1[2] != 0 ||
			fde.dfReserved1[3] != 0)
			continue;

		// Lets assume we found the font
		break;
	}

	if (fontInfoOffset >= sz) {
		fclose(f);
		throw "Invalid FON file";
	}

	// Make sure we are dealing with a bitmapped font type (all the others are not supported)
	if (fde.dfType & 1) {
		fclose(f);
		throw "Vector FON files are not supported";
	}

	// We only support monochrome bitmaps
	if (fde.dfFlags & (DFF_16COLOR | DFF_256COLOR | DFF_RGBCOLOR)) {
		fclose(f);
		throw "Multicolor FON files are not supported";
	}

	if (fde.dfFlags & (DFF_ABCFIXED | DFF_ABCPROPORTIONAL)) {
		fclose(f);
		throw "ABC fixed or proportional FON files are not supported";
	}

	// Adjust limits if not provided
	if (forcedStartCode == -1) {
		forcedStartCode = fde.dfFirstChar;
	} else {
		if (forcedStartCode < fde.dfFirstChar) {
			forcedStartCode = fde.dfFirstChar;
		}
	}

	if (forcedEndCode == -1) {
		forcedEndCode = fde.dfLastChar;
	} else {
		if (forcedEndCode > fde.dfLastChar) {
			forcedEndCode = fde.dfLastChar;
		}
	}

	// Now, lets parse the CharTable and compress as we go
	ByteStream fntStream;
	uint16_t fntOffsets[16] = {0}; // Font glyph offsets, for 16 groups
	int fntOffsetsCount = 0;
	for (int idx = fde.dfFirstChar; idx <= fde.dfLastChar; idx++) {
		uint16_t charWidth = 0;
		fread(&charWidth, 1, 2, f);
		uint32_t charOffset = 0;
		fread(&charOffset, 1, fde.dfVersion == 0x200 ? 2 : 4, f);
		charOffset += fontInfoOffset;

		if (idx >= forcedStartCode && idx <= forcedEndCode) {
			// Save current position
			const long pos = ftell(f);

			// Point to the bitmap information
			fseek(f, charOffset, SEEK_SET);

			// Read the font data
			const int dataLen = fde.dfPixHeight * ((charWidth + 7) >> 3);
			usedSpace += dataLen;
			uint8_t fontData[256]; // More than enough for normal fonts
			fread(fontData, 1, dataLen, f);

			// Data is scanned by 8bit columns, from top to bottom 

			// Create a bitmap for the glyph
			MonoImage bmp(charWidth, fde.dfPixHeight);
			int off = 0;
			for (int startX = 0; startX < charWidth; startX += 8) {
				for (int y = 0; y < fde.dfPixHeight; y++) {
					int maxX = startX + 8;
					if (maxX > charWidth) maxX = charWidth;
					for (int x = startX; x < maxX; x++) {
						bmp.setPixel(x, y, ((fontData[off] & (0x80U >> (x & 7))) != 0));
					}
					off++;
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

			// If trying to create a proportional font, remove the horizontal cropping from the offset -
			//  We want fonts to connect
			Point fntOff(0, 0);
			if (asProportional) {
				fntOff.setX((fntOff.getX() - rc.getTopLeft().getX()));
			}

#ifdef _DEBUG
			printf("Char '%c'(0x%02x): Width:%d, Off:0x%04x, Size:%d x %d, Ascent:%d, Crop:(%d x %d)-(%d x %d), Off:(%d x %d)\n",
			       idx, idx, charWidth, charOffset, bmp.width(), bmp.height(), fde.dfAscent, rc.getTopLeft().getX(),
			       rc.getTopLeft().getY(), rc.getBottomRight().getX(), rc.getBottomRight().getY(), fntOff.getX(), fntOff.getY());
#endif

			// Encode advance
			{
				uint8_t b1 = charWidth;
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
				fntStream << uint8_t(cfntlen>>8);
			}

			// Store bitmap data
			fntStream << cfnt;

			// Restore current position
			fseek(f, pos, SEEK_SET);
		}
	}

	// Add the font Version && Height as first byte
	ByteStream hdr;

	// b7: antialiased, b6:proportional, others = if (!proportional) Font width, else leftMargin
	hdr << uint8_t((asProportional ? 0x40 : 0) | (asProportional ? 0 : fde.dfPixWidth));

	// b7: Antialiased, b6 = reserved, others = font height
	hdr << uint8_t(fde.dfPixHeight);

	// Font baseline, counting from the first row
	hdr << uint8_t(fde.dfAscent);

	// Then the character ranges covered
	hdr << forcedStartCode; // First char
	hdr << forcedEndCode; // Last char

	// Then the fnt offsets (the used ones)
	for (int ii = 0; ii < fntOffsetsCount; ii++) {
		hdr << uint8_t(fntOffsets[ii] & 0xFF);
		hdr << uint8_t((fntOffsets[ii] >> 8) & 0xFF);
	}

	// Finally, the compressed data
	hdr << fntStream;

	// Done!
	fclose(f);

	// Store font size
	fontSize.setX(fde.dfPixWidth);
	fontSize.setY(fde.dfPixHeight);

	return hdr;
}
