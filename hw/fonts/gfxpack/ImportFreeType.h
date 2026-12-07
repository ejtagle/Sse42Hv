#pragma once

#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"

ByteStream importFreeType(PixelScanOrder order, const char* fntfile, bool asProportional, Point& fontSize,
                          int& usedSpace,
                          int forcedStartCode, int forcedEndCode, int pointSize);
