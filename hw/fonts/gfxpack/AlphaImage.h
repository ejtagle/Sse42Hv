#pragma once

#include <stdint.h>
#include "Point.h"

// Alpha image (8bit channel)
class AlphaImage {
	int _sizeX;		// X image size
	int _sizeY;		// Y image size
	int _strideX;	// X stride in BYTES
	uint8_t* _data;	// Pointer to pixel data

public:
	AlphaImage(int x, int y);
	AlphaImage(const char* bmpfile);
	~AlphaImage();
	AlphaImage(const AlphaImage&) = delete;
	void operator=(const AlphaImage&) = delete;

	void create(int w, int h);
	void load(const char* bmpfile);
	bool save(const char* bmpfile, int reducePaletteTo = 256) const;

	// Get image data
	const int width() const { return _sizeX; }
	const int height() const { return _sizeY; }
	Point size() const { return Point(width(), height()); }

	// Read pixel value
	uint8_t getPixel(int x, int y) const
	{
		if (x < 0 || y < 0 || x >= _sizeX || y >= _sizeY)
			return 0;
		return _data[(_sizeY - 1 - y) * _strideX + x];
	}

	// Set pixel value
	void setPixel(int x, int y, uint8_t value)
	{
		if (x < 0 || y < 0 || x >= _sizeX || y >= _sizeY)
			return;
		_data[(_sizeY - 1 - y) * _strideX + x] = value;
	}


};
