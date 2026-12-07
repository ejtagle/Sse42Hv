#pragma once

#include "AlphaImage.h"
#include "Rect.h"
#include "ByteStream.h"

ByteStream Compress(const AlphaImage& img, const Rect& rc, const Point& off, int maxPaletteEntries);
void CompressAlphaBitmap(const AlphaImage& img, const char* outfile, const char* symbol);



