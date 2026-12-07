#pragma once
#include "ByteStream.h"
#include "MonoImage.h"
#include "Rect.h"

enum PixelScanOrder {
	VRUDLR0 = 0,
	// [Vertical Row b7-b0: Up->Down]->Left->Right,     0 degress rotation
	VRUDLR180 = 1,
	// [Vertical Row b0-b7: Down->Up]->Right->Left,   180 degress rotation
	HRLRUD0 = 2,
	// [Horizontal Row b0-b7: Left->Right]->Up->Down,   0 degress rotation
	HRLRUD180 = 3,
	// [Horizontal Row b7-b0: Right->Left]->Down->Up, 180 degress rotation
};

ByteStream Compress(PixelScanOrder order, const MonoImage& img, const Rect& rc, const Point& off = Point());
const char* OrderName(PixelScanOrder order);
