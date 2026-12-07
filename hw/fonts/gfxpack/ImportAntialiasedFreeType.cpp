#include <stdio.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include <freetype/ftbitmap.h>

#include "ImportAntialiasedFreeType.h"
#include "PixelArea.h"

ByteStream importAntialiasedFreeType(const char* fntfile, bool asProportional, Point& fontSize,
                          int& usedSpace,
                          int forcedStartCode, int forcedEndCode,
                          int pointSize)
{
	int x = 0, y = 0;
	FT_Error err;
	FT_Library library;
	FT_Face face;

	if ((err = FT_Init_FreeType(&library))) {
		throw "Init_Freetype failed";
	}

	if ((err = FT_New_Face(library, fntfile, 0, &face))) {
		FT_Done_FreeType(library);
		throw "FT_New_Face failed";
	}

	// Set pixel size
	if ((err = FT_Set_Pixel_Sizes(face, 0, pointSize))) {
		FT_Done_Face(face);
		FT_Done_FreeType(library);
		throw "FT_Set_Pixel_Sizes failed";

	}

	// Get the bounding box for fonts
	int pixels_x = FT_MulFix((face->bbox.xMax - face->bbox.xMin), face->size->metrics.x_scale);
	int pixels_y = FT_MulFix((face->bbox.yMax - face->bbox.yMin), face->size->metrics.y_scale);
	int fontMaxWidth = pixels_x / 64;
	int fontMaxHeight = pixels_y / 64;

	// And the ascent and descent
	int ascender = FT_MulFix(face->ascender, face->size->metrics.y_scale);
	int fontAscender = ascender / 64;

	// Get first and last font character
	FT_UInt index;
	FT_ULong firstChar = FT_Get_First_Char(face, &index);
	FT_ULong lastChar = firstChar;
	while (true) {
		FT_ULong nextChar = FT_Get_Next_Char(face, lastChar, &index);
		if (!nextChar) break; // if FT_Get_Next_Char write 0 to index then
		// have no more characters in font face
		lastChar = nextChar;
	}

	// Adjust limits if not provided
	if (forcedStartCode == -1) {
		forcedStartCode = firstChar;
	} else {
		if (forcedStartCode < firstChar) {
			forcedStartCode = firstChar;
		}
	}

	if (forcedEndCode == -1) {
		forcedEndCode = lastChar;
	} else {
		if (forcedEndCode > lastChar) {
			forcedEndCode = lastChar;
		}
	}

	ByteStream fntStream;
	uint16_t fntOffsets[16] = {0}; // Font glyph offsets, for 16 groups
	int fntOffsetsCount = 0;
	int fontWidth = 0;
	int fontHeight = 0;
	usedSpace = 0;

	// The first pass is to determine maximum font size, and if we must shift
	// bitmaps to right to avoid negative bitmap offsets
	int leftMargin = 0;
	for (int idx = forcedStartCode; idx < forcedEndCode; idx++) {
		FT_Error err;

		/* load glyph image into the slot (erase previous one) */
		if ((err = FT_Load_Char(face, idx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL))) {
			throw "warning: failed FT_Load_Glyph";
		}

		/* Get font parameters and margins*/
		FT_GlyphSlot slot = face->glyph;

		// Get the maximum shift that should be applied to the font
		int bmpLeft = slot->bitmap_left;
		if (bmpLeft < leftMargin) {
			leftMargin = bmpLeft;
		}
	}

	// This is the amount of shifting to the right required so letters don't get cut at the left
	leftMargin = -leftMargin;

	// Now for the final pass.
	for (int idx = forcedStartCode; idx < forcedEndCode; idx++) {

		FT_Error err;

		/* load glyph image into the slot (erase previous one) */
		if ((err = FT_Load_Char(face, idx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL))) {
			throw "warning: failed FT_Load_Glyph";
		}

		/* Get font parameters and margins*/
		FT_GlyphSlot slot = face->glyph;

		// Convert the bitmap to an 8bpp one to easy pixel reading
		FT_Bitmap tempbitmap;
		FT_Bitmap_Init(&tempbitmap);
		FT_Bitmap_Convert(library, &slot->bitmap, &tempbitmap, 1);

		// Estimate the space as used by an antialiased bitmap
		usedSpace += tempbitmap.width * tempbitmap.rows;

		// Create a bitmap for the glyph - The width of the
		// bitmap should be the required advance + the leftMargin - 1
		AlphaImage bmp(tempbitmap.width, tempbitmap.rows);

		// Copy it to our bitmap
		for (int y = 0; y < tempbitmap.rows; y++) {
			for (int x = 0; x < tempbitmap.width; x++) {
				bmp.setPixel(x, y, tempbitmap.buffer[y * tempbitmap.width + x] >> 5);
			}
		}

#ifdef _DEBUG
		{
			char name[32];
			sprintf(name, "letter_0x%02x.bmp", idx);
			bmp.save(name,8);
		}
#endif

		// Store the glyph offset, if needed
		const int idxRel = idx - forcedStartCode;
		if ((idxRel & 15) == 0 && idxRel > 0) {
			fntOffsets[fntOffsetsCount++] = fntStream.len();
		}

		// Get the clipping area
		auto rc = getPixelArea(bmp);

		// Get the left margin of the bitmap.
		int bmpLeft = slot->bitmap_left + leftMargin;

		// If trying to create a proportional font, remove the horizontal cropping from the offset -
		//  We want fonts to connect
		//Point fntOff(0, fontAscender - slot->bitmap_top);
		Point fntOff(bmpLeft, fontAscender - slot->bitmap_top);

		// We should also take advance into account... 
		//slot->advance.x;

		if (fntOff.getX() < 0 || fntOff.getX() > 63 ||
			fntOff.getY() < 0 || fntOff.getY() > 63) {
			static volatile int a = 0;
			a++;
		}


		/*		if (asProportional) {
					fntOff.setX((fntOff.getX() - rc.getTopLeft().getX()));
				} */

		if (fontWidth < rc.getBottomRight().getX()) {
			fontWidth = rc.getBottomRight().getX();
		}

		if (fontHeight < rc.getBottomRight().getY()) {
			fontHeight = rc.getBottomRight().getY();
		}

#ifdef _DEBUG
		printf("Char '%c'(0x%02x): Width:%d, Off:0x%04x, Size:%d x %d, Ascent:%d, Crop:(%d x %d)-(%d x %d), Off:(%d x %d)\n",
		       idx, idx, 0, fntStream.len(), bmp.width(), bmp.height(), 0, rc.getTopLeft().getX(),
		       rc.getTopLeft().getY(), rc.getBottomRight().getX(), rc.getBottomRight().getY(), fntOff.getX(), fntOff.getY());
#endif
		// Encode advance
		{
			uint8_t b1 = (slot->advance.x / 64);
			fntStream << b1;
		}

		// Encode the glyph
		const ByteStream cfnt = Compress(bmp, rc, fntOff, 8);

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
		//cfnt.dump(stdout);

		// Release temporary bitmap
		FT_Bitmap_Done(library, &tempbitmap);
	}

	// Add the font Version && Height as first byte
	ByteStream hdr;

	// b7: antialiased, b6:proportional, others = if (!proportional) Font width, else leftMargin
	hdr << uint8_t(0x80 | (asProportional ? 0x40 : 0) | (asProportional ? leftMargin : fontWidth) );

	// b7b6: version, others = font height
	hdr << uint8_t(fontHeight | 0x00);

	// Font baseline, counting from the first row
	hdr << uint8_t(fontAscender);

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

	// Store font size
	fontSize.setX(fontWidth);
	fontSize.setY(fontHeight);

	// Release freetype
	FT_Done_Face(face);
	FT_Done_FreeType(library);

	return hdr;
}

