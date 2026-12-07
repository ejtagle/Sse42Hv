#pragma once

#include <stdint.h>

#pragma pack(push, r1, 1)

// Bitmap header
struct BMP_HDR {
	uint16_t bfType; // 2	The characters "BM"
	uint32_t bfSize; // 4	The size of the file in bytes
	uint16_t bfReserved1; // 2	Unused - must be zero
	uint16_t bfReserved2; // 2	Unused - must be zero
	uint32_t bfOffBits; // 4	Offset to start of Pixel Data
};

// Bitmap image header
struct BMP_IMGHDR {
	uint32_t biSize; // 4 Header Size - Must be at least 40
	uint32_t biWidth; // 4 Image _displayWidth in pixels
	uint32_t biHeight; // 4	Image height in pixels
	uint16_t biPlanes; // 2	Must be 1
	uint16_t biBitCount; // 2	Bits per pixel - 1, 4, 8, 16, 24, or 32
	uint32_t biCompression; // 4	Compression type(0 = uncompressed)
	uint32_t biSizeImage; // 4	Image Size - may be zero for uncompressed images
	uint32_t biXPelsPerMeter; // 4	Preferred resolution in pixels per meter
	uint32_t biYPelsPerMeter; // 4	Preferred resolution in pixels per meter
	uint32_t biClrUsed; // 4	Number Color Map entries that are actually used
	uint32_t biClrImportant; // 4	Number of significant colors
};

// Bitfields header
struct BMP_BITFIELDSHDR {
	uint32_t redMask;
	uint32_t greenMask;
	uint32_t blueMask;
	uint32_t alphaMask;
};

// Bitmap palette
struct BMP_PAL {
	uint8_t blue;
	uint8_t green;
	uint8_t red;
	uint8_t reserved;
};

#pragma pack(pop, r1)