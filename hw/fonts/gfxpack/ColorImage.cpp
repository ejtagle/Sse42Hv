#include "ColorImage.h"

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

ColorImage::ColorImage(int x, int y) : _data(nullptr)
{
	create(x, y);
}

ColorImage::ColorImage(const char* bmpfile) : _data(nullptr)
{
	load(bmpfile);
}

ColorImage::~ColorImage()
{
	free(static_cast<void*>(_data));
}

void ColorImage::create(int w, int h)
{
	// Release previous image, if any
	if (_data) free(_data);
	_data = nullptr;

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = w;
	_sizeY = h;
	_strideX = _sizeX;

	// Reserve memory for the bitmap data
	_data = static_cast<uint32_t*>(malloc((_sizeY * _strideX + 1) * sizeof(uint32_t))); //+1 so 0x0 bitmaps work
	if (!_data) {
		throw "Not enough memory for the bitmap";
	}

	memset(_data, 0, (_sizeY * _strideX + 1) * sizeof(uint32_t)); //+1 so 0x0 bitmaps work
}

void ColorImage::load(const char* bmpfile)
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

	// Validate we are given a multicolor bitmap
	if ((ihdr.biBitCount != 24 && ihdr.biBitCount != 32) || ihdr.biPlanes != 1) {
		fclose(f);
		throw "Not a color bitmap!";
	}

	// Also validate it is uncompressed
	if (ihdr.biCompression != 0 /* BI_NONE*/ && ihdr.biCompression != 3 /*BI_BITFIELDS */) {
		fclose(f);
		throw "Not an uncompressed bitmap!";
	}

	BMP_BITFIELDSHDR bitFields;
	if (ihdr.biCompression == 3 /*BI_BITFIELDS */) {
		if (fread(&bitFields, 1, sizeof(bitFields), f) != sizeof(bitFields)) {
			fclose(f);
			throw "Invalid BMP file - Unable to read bitfields header";
		}
	}

	// Well, lets assume the bitmap is OK. Load and store data
	_sizeX = ihdr.biWidth;
	_sizeY = ihdr.biHeight;
	_strideX = _sizeX;

	// Reserve memory for the bitmap data assuming a 32bits per pixel bitmap
	_data = static_cast<uint32_t*>(malloc((_sizeY * _strideX) * sizeof(uint32_t)));
	if (!_data) {
		fclose(f);
		throw "Not enough memory for the color bitmap";
	}

	// Let's try to estimate offset if not given
	if (!hdr.bfOffBits) {
		hdr.bfOffBits = sizeof(hdr) + ihdr.biSize + ihdr.biClrUsed * 4;
	}

	// Load the image data
	if (fseek(f, hdr.bfOffBits, SEEK_SET)) {
		fclose(f);
		throw "Unable to seek to the pixel data";
	}

	// Compute the stride of the rows of data.
	int imgStride = (ihdr.biBitCount == 24) ? (ihdr.biWidth * 3 + 3) & (-4) : ihdr.biWidth * 4;

	// Load the data!
	if (fread(_data, 1, imgStride * _sizeY, f) != imgStride * _sizeY) {
		fclose(f);
		throw "Unable to load pixel data";
	}

	// If we loaded a 24 bit image, now we must convert it to a 32bit image. Do it inplace
	if (ihdr.biBitCount == 24) {
		// Go backwards
		for (int y = _sizeY - 1; y >= 0; --y) {
			// Compute pointers
			uint32_t* dst = &_data[_strideX * y]; // Destination pointer
			uint8_t* src = ((uint8_t*)_data) + y * imgStride; // Source pointer

			for (int x = _sizeX - 1; x >= 0; --x) {
				// Get color
				const uint8_t blue = src[x * 3];
				const uint8_t green = src[x * 3 + 1];
				const uint8_t red = src[x * 3 + 2];

				// And store it
				dst[x] = blue | (green << 8) | (red << 16) | (0xFF << 24);
			}
		}
	} else
	if (ihdr.biBitCount == 32 && ihdr.biCompression == 3 /*BI_BITFIELDS */ &&
		(bitFields.redMask  != 0x00FF0000 || bitFields.greenMask != 0x0000FF00 ||
		 bitFields.blueMask != 0x000000FF || bitFields.alphaMask != 0xFF000000)) {
		// We have a 32bit BMP, but color components are not where we expect them to be. Reorder them

		// Get shift count		
		int m, redShift = 0;
		for (m = bitFields.redMask, redShift = 0; m && !(m & 0xFF); redShift += 8, m >>= 8);

		int greenShift = 0;
		for (m = bitFields.greenMask; m && !(m & 0xFF);  greenShift += 8, m >>= 8);

		int blueShift = 0;
		for (m = bitFields.blueMask; m && !(m & 0xFF); blueShift += 8, m >>= 8);

		int alphaShift = 0;
		for (m = bitFields.alphaMask; m && !(m & 0xFF); alphaShift += 8, m >>= 8);

		// Alpha channel override, in case alpha channel is not present
		const uint8_t alphaOverride = bitFields.alphaMask ? 0x00 : 0xFF;

		int totalPixels = _sizeX * _sizeY;
		uint32_t* p = _data;
		while (totalPixels--) {
			const uint32_t v = *p;
			const uint8_t blue = (v & bitFields.blueMask) >> blueShift;
			const uint8_t green = (v & bitFields.greenMask) >> greenShift;
			const uint8_t red = (v & bitFields.redMask) >> redShift;
			const uint8_t alpha = alphaOverride | ((v & bitFields.alphaMask) >> alphaShift);

			// And store it
			*p++ = blue | (green << 8) | (red << 16) | (alpha << 24);
		};
	}

	// Now cleanup the color channels. 
	int totalPixels = _sizeX * _sizeY;
	uint32_t* p = _data;
	while (totalPixels--) {
		uint32_t v = *p;
		if (!(v & 0xFF000000)) {
			v = 0;
		}
		// And store it
		*p++ = v;
	};

	// Done!
	fclose(f);
}

bool ColorImage::save(const char* bmpfile) const
{
	if (!_data)
		return true;

	struct COLOR_BMP bmp;
	memset(&bmp, 0, sizeof(bmp));

	bmp.hdr.bfType = 'B' | ('M' << 8);
	bmp.hdr.bfSize = sizeof(bmp) + (_sizeX * _sizeY * 4);
	bmp.hdr.bfOffBits = sizeof(bmp);
	bmp.img.biSize = sizeof(bmp.img);
	bmp.img.biWidth = _sizeX;
	bmp.img.biHeight = _sizeY;
	bmp.img.biPlanes = 1;
	bmp.img.biBitCount = 32; // Always truecolor
	bmp.img.biSizeImage = (_sizeX * _sizeY * 4);
	bmp.img.biClrUsed = 0;
	bmp.img.biClrImportant = 0;

	FILE* f = fopen(bmpfile, "wb");
	if (!f) return false;

	// Write bitmap header
	fwrite(&bmp, sizeof(bmp), 1, f);

	// Write bitmap data ..
	// order is down to top, b7 ... b0 pixels
	fwrite(_data, _sizeX * _sizeY * 4, 1, f);

	// Done!
	fclose(f);

	return true;
}

inline uint8_t Clamp(int n)
{
	n = n>255 ? 255 : n;
	return n<0 ? 0 : n;
}

struct RGBTriplet
{
	int r;
	int g;
	int b;
};

//https://stackoverflow.com/questions/11640017/what-is-a-good-optimized-c-c-algorithm-for-converting-a-24-bit-bitmap-to-16-b
// Floyd-Steinberg dithering algorithm. We convert RGB24 to RGB565 (but keep each color component in a byte, to speed up access)
void ColorImage::ditherTo16Bpp()
{
	uint8_t * pPix = (uint8_t*) _data;
	int width = _sizeX;
	int height = _sizeY;
	int strideIn = _sizeX * 4;

	RGBTriplet* oldErrors = (RGBTriplet*) malloc((width + 2) * sizeof(RGBTriplet));
	RGBTriplet* newErrors = (RGBTriplet*) malloc((width + 2) * sizeof(RGBTriplet));
	memset(oldErrors, 0, (width + 2) * sizeof(RGBTriplet));

	for (int y = 0; y < height; ++y)
	{
		// Initialize all errors to 0
		memset(newErrors, 0, (width + 2) * sizeof(RGBTriplet));

		RGBTriplet errorAhead = { 0 };
		for (int x = 0; x < width; ++x)
		{
			int b = (int) (unsigned int) pPix[4 * x] + (errorAhead.b + oldErrors[x + 1].b) / 16;
			int g = (int) (unsigned int) pPix[4 * x + 1] + (errorAhead.g + oldErrors[x + 1].g) / 16;
			int r = (int) (unsigned int) pPix[4 * x + 2] + (errorAhead.r + oldErrors[x + 1].r) / 16;
			int a = (int) (unsigned int) pPix[4 * x + 3];

			int bAfter = Clamp(b) >> 3;
			int gAfter = Clamp(g) >> 2;
			int rAfter = Clamp(r) >> 3;
			int aAfter = Clamp(a) >> 3; // 5 bits of alpha channel

#if 0
			int pixel16 = (rAfter << 11) | (gAfter << 5) | bAfter;
			pOut[2 * x] = (uint8_t) pixel16;
			pOut[2 * x + 1] = (uint8_t) (pixel16 >> 8);
#else
			// Store as a 32bit pixel, but dithering in place
			if (!aAfter) {
				pPix[4 * x] = 0;
				pPix[4 * x + 1] = 0;
				pPix[4 * x + 2] = 0;
				pPix[4 * x + 3] = 0;
			} else {
				pPix[4 * x] = bAfter;
				pPix[4 * x + 1] = gAfter;
				pPix[4 * x + 2] = rAfter;
				pPix[4 * x + 3] = aAfter;
			}
#endif

			int error = r - ((rAfter * 255) / 31);
			errorAhead.r = error * 7;
			newErrors[x].r += error * 3;
			newErrors[x + 1].r += error * 5;
			newErrors[x + 2].r = error * 1;
			error = g - ((gAfter * 255) / 63);
			errorAhead.g = error * 7;
			newErrors[x].g += error * 3;
			newErrors[x + 1].g += error * 5;
			newErrors[x + 2].g = error * 1;
			error = b - ((bAfter * 255) / 31);
			errorAhead.b = error * 7;
			newErrors[x].b += error * 3;
			newErrors[x + 1].b += error * 5;
			newErrors[x + 2].b = error * 1;
		}

		pPix += strideIn;

		// swap errors
		RGBTriplet* tmpErrors = oldErrors;
		oldErrors = newErrors;
		newErrors = tmpErrors;
	}

	// free allocated memory
	free(oldErrors);
	free(newErrors);
}

void ColorImage::truncateTo16Bpp()
{
	uint8_t * pPix = (uint8_t*) _data;
	int width = _sizeX;
	int height = _sizeY;
	int strideIn = _sizeX * 4;

	for (int y = 0; y < height; ++y)
	{
		for (int x = 0; x < width; ++x)
		{
			int b = (int) (unsigned int) pPix[4 * x];
			int g = (int) (unsigned int) pPix[4 * x + 1];
			int r = (int) (unsigned int) pPix[4 * x + 2];
			int a = (int) (unsigned int) pPix[4 * x + 3];

			int bAfter = Clamp(b) >> 3;
			int gAfter = Clamp(g) >> 2;
			int rAfter = Clamp(r) >> 3;
			int aAfter = Clamp(a) >> 3;

#if 0
			int pixel16 = (rAfter << 11) | (gAfter << 5) | bAfter;
			pOut[2 * x] = (uint8_t) pixel16;
			pOut[2 * x + 1] = (uint8_t) (pixel16 >> 8);
#else
			if (!aAfter) {
				pPix[4 * x] = 0;
				pPix[4 * x + 1] = 0;
				pPix[4 * x + 2] = 0;
				pPix[4 * x + 3] = 0;
			}
			else {
				pPix[4 * x] = bAfter;
				pPix[4 * x + 1] = gAfter;
				pPix[4 * x + 2] = rAfter;
				pPix[4 * x + 3] = aAfter;
			}
#endif
		
		}
		pPix += strideIn;
	}
}