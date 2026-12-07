#include "PixelArea.h"

Rect getPixelArea(const MonoImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}

	// We have the starting and ending lines where data starts
	// Now check for space at left and right borders of the image

	// right...
	foundSetPixels = false;
	int rightMargin = 0;
	int endX;
	for (endX = bmp.width() - 1; endX != -1; endX--) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(endX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		rightMargin++;
	}
	endX++; // Last right blank line

	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < endX; startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(endX, endY));
}

// This gets the pixel area, cropping top, bottom and left blank areas, 
//  but not right, as it is being used as advance!
Rect getRightPixelArea(const MonoImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}


	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < bmp.width(); startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(bmp.width(), endY));
}

Rect getPixelArea(const AlphaImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}

	// We have the starting and ending lines where data starts
	// Now check for space at left and right borders of the image

	// right...
	foundSetPixels = false;
	int rightMargin = 0;
	int endX;
	for (endX = bmp.width() - 1; endX != -1; endX--) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(endX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		rightMargin++;
	}
	endX++; // Last right blank line

	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < endX; startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(endX, endY));
}

// This gets the pixel area, cropping top, bottom and left blank areas, 
//  but not right, as it is being used as advance!
Rect getRightPixelArea(const AlphaImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}


	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < bmp.width(); startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(bmp.width(), endY));
}

Rect getPixelArea(const ColorImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}

	// We have the starting and ending lines where data starts
	// Now check for space at left and right borders of the image

	// right...
	foundSetPixels = false;
	int rightMargin = 0;
	int endX;
	for (endX = bmp.width() - 1; endX != -1; endX--) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(endX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		rightMargin++;
	}
	endX++; // Last right blank line

	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < endX; startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(endX, endY));
}

// This gets the pixel area, cropping top, bottom and left blank areas, 
//  but not right, as it is being used as advance!
Rect getRightPixelArea(const ColorImage& bmp)
{
	// Count number of blank lines at the bottom
	bool foundSetPixels = false;
	int bottomMargin = 0;
	int endY;
	for (endY = bmp.height() - 1; endY != -1; endY--) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, endY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		bottomMargin++;
	}
	endY++; // Last bottom blank line

	// Count number of blank lines at the top
	foundSetPixels = false;
	int topMargin = 0;
	int startY;
	for (startY = 0; startY < endY; startY++) {
		for (int x = 0; x < bmp.width(); x++) {
			if (bmp.getPixel(x, startY)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		topMargin++;
	}


	// left...
	foundSetPixels = false;
	int leftMargin = 0;
	int startX;
	for (startX = 0; startX < bmp.width(); startX++) {
		for (int y = startY; y < endY; y++) {
			if (bmp.getPixel(startX, y)) {
				foundSetPixels = true;
				break;
			}
		}
		if (foundSetPixels) break;
		leftMargin++;
	}

	return Rect(Point(startX, startY), Point(bmp.width(), endY));
}
