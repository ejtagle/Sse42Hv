#pragma once

#include "ByteStream.h"
#include "Point.h"
#include "CompressAlphaImage.h"

ByteStream importAntialiasedFreeType(const char* fntfile, bool asProportional, Point& fontSize,
                          int& usedSpace,
                          int forcedStartCode, int forcedEndCode, int pointSize);
