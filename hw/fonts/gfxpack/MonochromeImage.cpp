#include "MonoImage.h"

#include <malloc.h>
#include <string.h>
#include <stdio.h>

#include "BMP.h"

#pragma pack(push, r1, 1)


// A monochrome bitmap header
struct MONO_BMP {
	BMP_HDR hdr;
	BMP_IMGHDR img;
	BMP_PAL pal[2];
};

#pragma pack(pop, r1)


MonoImage::MonoImage(int x, int y) : _data(nullptr)
{
	create(x, y);
}

MonoImage::MonoImage(const char* bmpfile): _data(nullptr)
{
	int l = strlen(bmpfile);
	if (l > 1 && strcmp(&bmpfile[l - 2], ".h") == 0) {
		import(bmpfile);
	} else {
		load(bmpfile);
	}
}

MonoImage::~MonoImage()
{
	free(_data);
}

void MonoImage::create(int w, int h)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = w;
	_sizeY = h;
	_strideX = ((_sizeX + 31) & (-32)) >> 3;

	// Reserve memory for the bitmap data
	_data = static_cast<uint8_t*>(malloc(_sizeY * _strideX + 1)); //+1 so 0x0 bitmaps work
	if (!_data) {
		throw "Not enough memory for the bitmap";
	}

	memset(_data, 0, _sizeY * _strideX + 1); //+1 so 0x0 bitmaps work
}

// This function imports a C file (one line per row) and converts it to a bitmap
void MonoImage::import(const char* incfile)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;

	FILE* f = fopen(incfile, "r");
	if (!f) throw "INC file not found";

	int byteWidth = 0;
	int height = 0;
	while (!feof(f)) {
		uint8_t line[255] = {0};
		int linePos = 0;

		char buf[256];
		fgets(buf, 255, f);

		const char* p = buf;

		// Parse the line
		do {
			// Remove spaces and commas
			while (*p && (*p <= ' ' || *p == ',')) p++;

			// If reached end of line, break loop
			if (!*p) break;

			// Parse the number
			int base = 10;
			if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
				base = 16;
				p += 2;
			}

			int nbr = 0;
			while ((*p >= '0' && *p <= '9') ||
				(base == 16 && ((*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))) {

				nbr *= base;
				int dig = (*p <= '9')
					          ? (*p - '0')
					          : ((*p <= 'F') ? (*p - 'A' + 10) : (*p - 'a' + 10));
				nbr += dig;
				p++;
			}
			line[linePos++] = nbr;

			// Remove spaces
			while (*p && *p <= ' ') p++;
		} while (*p == ',');

		// Determine X/8 size
		if (byteWidth == 0) {
			byteWidth = linePos;
			_strideX = (byteWidth + 3) & (-4);
			_sizeX = byteWidth << 3;
		}

		// Skip empty lines
		if (!byteWidth)
			continue;

		// Assume 1 line
		height++;

		// Reallocate memory
		_data = static_cast<uint8_t*>(realloc(_data, _strideX * height));

		// Copy information
		memcpy(_data + (height - 1) * _strideX, line, _strideX);
	}

	// At this point, we have the bitmap. We must swap it vertically...
	_sizeY = height;

	for (int y = 0; y < height >> 1; y++) {
		for (int x = 0; x < byteWidth; x++) {
			uint8_t v1 = _data[y * _strideX + x];
			uint8_t v2 = _data[(_sizeY - 1 - y) * _strideX + x];
			_data[y * _strideX + x] = v2;
			_data[(_sizeY - 1 - y) * _strideX + x] = v1;
		}
	}

	fclose(f);

	//	save("dumped.bmp");
}

void MonoImage::load(const char* bmpfile)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;

	// Open the image file
	FILE* f = fopen(bmpfile, "rb");
	if (!f) throw "BMP file not found";

	// Read the BMP header
	BMP_HDR hdr;
	if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
		fclose(f);
		throw "Invalid BMP file - File too short";
	}

	if (hdr.bfType != ('B' | ('M' << 8))) {
		fclose(f);
		throw "Invalid BMP file - Not a BMP file";
	}

	// Read the BMP image header
	BMP_IMGHDR ihdr;
	if (fread(&ihdr, 1, sizeof(ihdr), f) != sizeof(ihdr)) {
		fclose(f);
		throw "Invalid BMP file - Invalid image header (too short)";
	}

	// Validate image length
	if (ihdr.biSize < 40) {
		fclose(f);
		throw "Invalid image header";
	}

	// Validate we are given a monochrome bitmap
	if (ihdr.biBitCount != 1 || ihdr.biPlanes != 1) {
		fclose(f);
		throw "Not a monochrome bitmap!";
	}

	// Also validate it is uncompressed
	if (ihdr.biCompression != 0) {
		fclose(f);
		throw "Not an uncompressed bitmap!";
	}

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = ihdr.biWidth;
	_sizeY = ihdr.biHeight;
	_strideX = ((_sizeX + 31) & (-32)) >> 3;

	// Reserve memory for the bitmap data
	_data = static_cast<uint8_t*>(malloc(_sizeY * _strideX));
	if (!_data) {
		fclose(f);
		throw "Not enough memory for the bitmap";
	}

	// Let's try to estimate offset if not given
	if (!hdr.bfOffBits) {
		hdr.bfOffBits = sizeof(hdr) + ihdr.biSize + ihdr.biClrUsed * 4;
	}

	// Load the image data
	if (fseek(f, hdr.bfOffBits, SEEK_SET) != static_cast<int>(hdr.bfOffBits)) {
		fclose(f);
		throw "Unable to seek to the pixel data";
	}

	// Load the data!
	if (fread(_data, 1, _strideX * _sizeY, f) != _strideX * _sizeY) {
		fclose(f);
		throw "Unable to load pixel data";
	}

	// Done!
	fclose(f);
}

bool MonoImage::save(const char* bmpfile) const
{
	if (!_data)
		return true;

	struct MONO_BMP bmp;
	memset(&bmp, 0, sizeof(bmp));

	bmp.hdr.bfType = 'B' | ('M' << 8);
	bmp.hdr.bfSize = sizeof(bmp) + ((_sizeX + 31) >> 3) * _sizeY;
	bmp.hdr.bfOffBits = sizeof(bmp);
	bmp.img.biSize = sizeof(bmp.img);
	bmp.img.biWidth = _sizeX;
	bmp.img.biHeight = _sizeY;
	bmp.img.biPlanes = 1;
	bmp.img.biBitCount = 1;
	bmp.img.biSizeImage = ((_sizeX + 31) >> 3) * _sizeY;
	bmp.img.biClrUsed = 2;
	bmp.img.biClrImportant = 2;
	bmp.pal[1].blue = 0xFF;
	bmp.pal[1].green = 0xFF;
	bmp.pal[1].red = 0xFF;
	bmp.pal[1].reserved = 0xFF;

	FILE* f = fopen(bmpfile, "wb");
	if (!f) return false;

	// Write bitmap header
	fwrite(&bmp, sizeof(bmp), 1, f);

	// Write bitmap data ..
	// order is down to top, b7 ... b0 pixels
	fwrite(_data, _strideX * _sizeY, 1, f);

	// Done!
	fclose(f);

	return true;
}
