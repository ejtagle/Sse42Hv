#pragma once

#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"

ByteStream importFNT(PixelScanOrder order, const char* fntfile, bool asProportional, Point& fontSize,
                     int& usedSpace,
                     int forcedStartCode, int forcedEndCode);
