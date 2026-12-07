#pragma once

#include <stdint.h>

class ColorImage {
	int _sizeX;		// X image size
	int _sizeY;		// Y image size
	int _strideX;	// X stride in DWORDS
	uint32_t* _data;	// Pointer to pixel data

public:
	ColorImage(int x, int y);
	ColorImage(const char* bmpfile);
	~ColorImage();
	ColorImage(const ColorImage&) = delete;
	void operator=(const ColorImage&) = delete;

	void create(int w, int h);
	void load(const char* bmpfile);
	bool save(const char* bmpfile) const;
	void ditherTo16Bpp(); // dither the image to 16bpp
	void truncateTo16Bpp(); // truncate the image to 16bpp

	// Get image data
	const int width() const { return _sizeX; }
	const int height() const { return _sizeY; }

	// Read pixel value
	uint32_t getPixel(int x, int y) const
	{
		if (x < 0 || y < 0 || x >= _sizeX || y >= _sizeY)
			return 0;
		return _data[(_sizeY - 1 - y) * _strideX + x];
	}

	// Set pixel value
	void setPixel(int x, int y, uint32_t color)
	{
		if (x < 0 || y < 0 || x >= _sizeX || y >= _sizeY)
			return;
		_data[(_sizeY - 1 - y) * _strideX + x] = color;
	}


};