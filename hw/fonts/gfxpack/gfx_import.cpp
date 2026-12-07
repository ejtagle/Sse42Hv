// This program takes a monochrome bitmap or font and compresses it 
// into the format expected by the monograph printing primitives

#include <stdio.h>
#include <string.h>
#include "CompressMonoBitmap.h"
#include "CompressFont.h"
#include <stdlib.h>
#include "ColorImage.h"
#include "CompressColorImage.h"
#include "AlphaImage.h"
#include "CompressAlphaImage.h"

// fonts/opensans/Regular/OpenSans-Regular.ttf _font.h openreg -f -s 20 -e 127 -x -p -m 20

int main(int argc, const char* argv[])
{
	if (argc < 4) {
		printf("gfx_import: Converts bitmaps and fonts to the internal compressed format\n"
			"            used by the monograph library. (C) 2017/2018 Eduardo Jose Tagle.\n"
			"\nUsage:\n"
			"\tgfx_import monochrome_bmp.bmp include.h c_symbol [-h][-v][-i][-n]\n"
			"\tgfx_import monochrome_bmp.h include.h c_symbol -b [-h][-v][-i][-n]\n"
			"\tgfx_import color_bmp.h include.h c_symbol -c [-h][-v][-i][-n]\n"
			"\tgfx_import alpha_bmp.h include.h c_symbol -a [-h][-v][-i][-n]\n"
			"\tgfx_import bitmap_font.fon include.h c_symbol [-s nnn -e nnn] [-p] [-h][-v][-i][-n]\n"
			"\tgfx_import u8glibv1_font.h include.h c_symbol -f [-s nnn -e nnn] [-x] [-p] [-h][-v][-i][-n]\n"
			"\n\n\tOther recognized flags:\n"
			"\t-t       : Truncate to RGB565 for color images\n"
			"\t-d       : Dither to RGB565 for color images\n"
			"\t-s [nbr] : Starting character code to encode\n"
			"\t-e [nbr] : Ending character code to encode\n"
			"\t-m [nbr] : Desired point size for scalable fonts\n"
			"\t-p       : Encode font as proportionally spaced font\n"
			"\t-x       : Create an antialiased font\n"
			"\t-h       : Horizontal Row Scanning for displays with a bit on the same byte for each row\n"
			"\t-v       : Vertical Row Scanning for displays with a bit on the same byte for each column\n"
			"\t-i       : 180 degrees rotation of image, for rotated displays\n"
			"\t-n       :   0 degrees rotation of image, for normal displays\n"
		);
		return 0;
	}

	int startCode = -1;
	int endCode = -1;
	bool asProportional = false;
	PixelScanOrder order;
	char rowScan = '?';
	char rotation = '?';
	int pointSize = 10;
	bool truncate = false;
	bool dither = false;
	bool antialias = false;
	enum {
		none = 0,
		font,
		monochrome_image,
		alpha_image,
		color_image
	} mode = none;
	const char* files[3] = {nullptr};
	int filesPos = 0;

	try {
		int pos = 1;
		while (pos < argc) {
			if (argv[pos][0] == '-') {
				switch (argv[pos][1]) {
				case 't':
					if (dither) {
						printf("ERROR: Contradicting truncate and dither flags\n");
						return 0;
					}
					truncate = true;
					break;

				case 'd':
					if (truncate) {
						printf("ERROR: Contradicting truncate and dither flags\n");
						return 0;
					}
					dither = true;
					break;

				case 'h':
					if (rowScan != '?' && rowScan != 'h') {
						printf("ERROR: Contradicting scan flags\n");
						return 0;
					}
					rowScan = 'h';
					break;
				case 'v':
					if (rowScan != '?' && rowScan != 'v') {
						printf("ERROR: Contradicting scan flags\n");
						return 0;
					}
					rowScan = 'v';
					break;
				case 'i':
					if (rotation != '?' && rotation != 'i') {
						printf("ERROR: Contradicting rotation flags\n");
						return 0;
					}
					rotation = 'i';
					break;
				case 'm':
					if (pos + 1 == argc) {
						printf("ERROR: Missing argument for 'm' switch\n");
						return 0;
					}
					pointSize = strtoul(argv[pos + 1], nullptr, 10);
					if (pointSize <= 0) {
						printf("ERROR: Point size must be > 0\n");
						return 0;
					}
					pos++;
					break;
				case 'n':
					if (rotation != '?' && rotation != 'n') {
						printf("ERROR: Contradicting rotation flags\n");
						return 0;
					}
					rotation = 'n';
					break;
				case 'f':
					mode = font;
					break;
				case 'a':
					mode = alpha_image;
					break;
				case 'b':
					mode = monochrome_image;
					break;
				case 'c':
					mode = color_image;
					break;
				case 'p':
					asProportional = true;
					break;
				case 'x':
					antialias = true;
					break;
				case 's':
					if (pos + 1 == argc) {
						printf("ERROR: Missing argument for 's' switch\n");
						return 0;
					}
					startCode = strtoul(argv[pos + 1], nullptr, 10);
					if (endCode != -1 && startCode > endCode) {
						printf("ERROR: start code is greater than end code\n");
						return 0;
					}
					pos++;
					break;
				case 'e':
					if (pos + 1 == argc) {
						printf("ERROR: Missing argument for 'e' switch\n");
						return 0;
					}
					endCode = strtoul(argv[pos + 1], nullptr, 10);
					if (startCode != -1 && startCode > endCode) {
						printf("ERROR: start code is greater than end code\n");
						return 0;
					}
					pos++;
					break;
				default:
					printf("ERROR: Unknown flag '%c'\n", argv[pos][1]);
				}
			} else {
				if (filesPos > 2) {
					printf("ERROR: Too much file arguments provided\n");
				}
				files[filesPos++] = argv[pos];
			}
			pos++;
		}

		if (rowScan == '?')
			rowScan = 'v';

		if (rotation == '?')
			rotation = 'n';

		if (filesPos != 3) {
			printf("ERROR: Insufficient number of parameters\n");
			return 0;
		}

		const int l = strlen(files[0]);
		if (mode == none) {
			if (l > 4 && (strcmp(argv[1] - 4 + l, ".bmp") == 0 || strcmp(argv[1] - 4 - l, ".BMP") == 0)) {
				mode = monochrome_image;
			} else {
				mode = font;
			}
		}

		if (rowScan == 'v') {
			if (rotation == 'n') {
				order = VRUDLR0;
			} else {
				order = VRUDLR180;
			}
		} else {
			if (rotation == 'n') {
				order = HRLRUD0;
			} else {
				order = HRLRUD180;
			}
		}

		switch (mode) {
		case alpha_image:
			{
				// Load image
				AlphaImage img(files[0]);

				printf("Compressing Alpha Bitmap '%s' to '%s' as '%s'...", files[0], files[1], files[2]);

				// Compress the image
				CompressAlphaBitmap(img, files[1], files[2]);

				printf("Done\n");
			}
			break;

		case color_image:
			{
				// Load image
				ColorImage img(files[0]);

				// Dither image to 16bpp
				if (dither) {
					printf("Converting to RGB565 using Dithering\n");
					img.ditherTo16Bpp();
				} else if (truncate) {
					printf("Converting to RGB565 using Truncation\n");
					img.truncateTo16Bpp();
				}

				printf("Compressing Color Bitmap '%s' to '%s' as '%s'...", files[0], files[1], files[2]);

				// Compress the image
				CompressColorBitmap(img, files[1], files[2]);

				printf("Done\n");
			}
			break;
		case monochrome_image:
			{
				printf("Compressing Bitmap '%s' to '%s' as '%s' with %s ...", files[0], files[1], files[2], OrderName(order));
				CompressBitmap(order, files[0], files[1], files[2]);
				printf("Done\n");
			}
			break;
		case font:
			{
				printf("Compressing %s Font '%s' to '%s' as '%s' with %s ...", asProportional ? " Proportional " : "", files[0],
				       files[1], files[2], OrderName(order));
				CompressFont(order, files[0], files[1], files[2], asProportional, startCode, endCode, pointSize, antialias);
				printf("Done\n");
			}
			break;
		default:
			printf("ERROR: Can't deduce if dealing with a font or a bitmap. Force by using -b or -f\n");
			return 0;

		}
	} catch (const char* error) {
		printf("\n\nERROR: %s\n", error);
		return 1;
	}
	return 0;
}
