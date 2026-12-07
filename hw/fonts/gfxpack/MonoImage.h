#pragma once

#include <stdint.h>

/// This represents a monochromw bitmap
class MonoImage {
	int _sizeX; // X image size
	int _sizeY; // Y image size
	int _strideX; // X stride in bytes
	uint8_t* _data; // Pointer to pixel data

public:
	MonoImage(int x, int y);
	MonoImage(const char* bmpfile);
	~MonoImage();
	MonoImage(const MonoImage&) = delete;
	void operator=(const MonoImage&) = delete;

	void create(int w, int h);
	void load(const char* bmpfile);
	bool save(const char* bmpfile) const;
	void import(const char* incfile);

	// Get image data
	const int width() const { return _sizeX; }
	const int height() const { return _sizeY; }

	// Read pixel value
	bool getPixel(int x, int y) const
	{
		return _data[(_sizeY - 1 - y) * _strideX + (x >> 3)] & (0x80U >> (x & 7));
	}

	// Set pixel value
	void setPixel(int x, int y, bool color)
	{
		if (x < 0 || y < 0 || x >= _sizeX || y >= _sizeY)
			return;
		if (color)
			_data[(_sizeY - 1 - y) * _strideX + (x >> 3)] |= (0x80U >> (x & 7));
		else
			_data[(_sizeY - 1 - y) * _strideX + (x >> 3)] &= ~((0x80U >> (x & 7)));
	}

};
