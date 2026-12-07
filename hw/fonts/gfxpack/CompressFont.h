#pragma once
#include "CompressMonoImage.h"

//
// sourceKind: NULL = pick the importer from the file's suffix (.bdf, .h,
// .ttf/.woff/.woff2, anything else = Windows .FON); "bdf" = force the BDF
// parser even when the file has no .bdf suffix.
//
void CompressFont(PixelScanOrder order, const char* file, const char* outfile, const char* symbol, bool asProportional,
                  int startCode = -1, int endCode = -1, int pointSize = 10, bool antialias = false,
                  const char* sourceKind = nullptr);
