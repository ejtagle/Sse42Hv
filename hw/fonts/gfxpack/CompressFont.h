#pragma once
#include "CompressMonoImage.h"

void CompressFont(PixelScanOrder order, const char* file, const char* outfile, const char* symbol, bool asProportional,
                  int startCode = -1, int endCode = -1, int pointSize = 10, bool antialias = false);
