#include "AlphaImage.h"

#include <malloc.h>
#include <string.h>
#include <stdio.h>
#include "BMP.h"

#pragma pack(push, r1, 1)

// A truecolor bitmap header
struct COLOR_BMP {
	BMP_HDR hdr;
	BMP_IMGHDR img;
};

#pragma pack(pop, r1)

AlphaImage::AlphaImage(int x, int y) : _data(nullptr)
{
	create(x, y);
}

AlphaImage::AlphaImage(const char* bmpfile) : _data(nullptr)
{
	load(bmpfile);
}

AlphaImage::~AlphaImage()
{
	free(static_cast<void*>(_data));
}

void AlphaImage::create(int w, int h)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = w;
	_sizeY = h;
	_strideX = (_sizeX + 3) & (-4);

	// Reserve memory for the bitmap data
	_data = static_cast<uint8_t*>(malloc((_sizeY * _strideX + 1) * sizeof(uint8_t))); //+1 so 0x0 bitmaps work
	if (!_data) {
		throw "Not enough memory for the bitmap";
	}

	memset(_data, 0, (_sizeY * _strideX + 1) * sizeof(uint8_t)); //+1 so 0x0 bitmaps work
}

void AlphaImage::load(const char* bmpfile)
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

	// Validate we are given a 8bit color bitmap
	if (ihdr.biBitCount != 8 || ihdr.biPlanes != 1) {
		fclose(f);
		throw "Not an  color bitmap!";
	}

	// Also validate it is uncompressed
	if (ihdr.biCompression != 0 /* BI_NONE*/ ) {
		fclose(f);
		throw "Not an uncompressed bitmap!";
	}

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = ihdr.biWidth;
	_sizeY = ihdr.biHeight;
	_strideX = (_sizeX + 3) & (-4);

	// Reserve memory for the bitmap data assuming a 32bits per pixel bitmap
	_data = static_cast<uint8_t*>(malloc((_sizeY * _strideX) * sizeof(uint8_t)));
	if (!_data) {
		fclose(f);
		throw "Not enough memory for the alpha bitmap";
	}

	// Let's try to estimate offset if not given
	if (!hdr.bfOffBits) {
		hdr.bfOffBits = sizeof(hdr) + ihdr.biSize + ihdr.biClrUsed * 4;
	}

	// Load the image data
	if (fseek(f, hdr.bfOffBits + 4*(ihdr.biClrImportant == 0 ? 256 : ihdr.biClrImportant), SEEK_SET)) {
		fclose(f);
		throw "Unable to seek to the pixel data";
	}

	// Compute the stride of the rows of data.
	int imgStride = _strideX;

	// Load the data!
	if (fread(_data, 1, imgStride * _sizeY, f) != imgStride * _sizeY) {
		fclose(f);
		throw "Unable to load pixel data";
	}

	// Done!
	fclose(f);
}

bool AlphaImage::save(const char* bmpfile, int reducePaletteTo) const
{
	if (!_data)
		return true;

	struct COLOR_BMP bmp;
	memset(&bmp, 0, sizeof(bmp));

	bmp.hdr.bfType = 'B' | ('M' << 8);
	bmp.hdr.bfSize = sizeof(bmp) + 256*sizeof(BMP_PAL) + (_strideX * _sizeY);
	bmp.hdr.bfOffBits = sizeof(bmp) + 256 * sizeof(BMP_PAL);
	bmp.img.biSize = sizeof(bmp.img);
	bmp.img.biWidth = _sizeX;
	bmp.img.biHeight = _sizeY;
	bmp.img.biPlanes = 1;
	bmp.img.biBitCount = 8; // Always 8bit
	bmp.img.biSizeImage = (_strideX * _sizeY);
	bmp.img.biClrUsed = 256;
	bmp.img.biClrImportant = 0;

	FILE* f = fopen(bmpfile, "wb");
	if (!f) return false;

	// Write bitmap header
	fwrite(&bmp, sizeof(bmp), 1, f);

	// write palette
	BMP_PAL pal[256];
	int i = 0;
	for(; i<reducePaletteTo; i++) {
		int v = i * 256 / reducePaletteTo;
		pal[i].blue = v;
		pal[i].green = v;
		pal[i].red = v;
		pal[i].reserved = 0;
	}
	for (; i < 256; i++) {
		pal[i].blue = 0;
		pal[i].green = 0;
		pal[i].red = 0;
		pal[i].reserved = 0;
	}

	fwrite(pal,sizeof(pal), 1, f);

	// Write bitmap data ..
	// order is down to top
	fwrite(_data, _strideX * _sizeY, 1, f);

	// Done!
	fclose(f);

	return true;
}
