#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"
#include "PixelArea.h"
#include <string.h>
#include "CompressFont.h"
#include "ImportFNT.h"
#include "ImportU8GFNT.h"
#include "ImportFreeType.h"
#include "ImportAntialiasedFreeType.h"

static void dumpFontToInclude(PixelScanOrder order, const char* incfile, const char* symbol, const Point& sz, int used,
                              bool asProportional,
                              const ByteStream& b)
{
	FILE* f = fopen(incfile, "wt");
	if (!f) throw "Unable to create output file";

	fprintf(f, "#pragma once\n");
	fprintf(f, "/* Font Dimensions: %d x %d %s*/\n", sz.getX(), sz.getY(), asProportional ? "Proportional Font" : "");
	fprintf(f, "/* Font Size: %d bytes */\n", used);
	fprintf(f, "/* Compressed Size: %d bytes , %d%% of original size */\n", b.len(), b.len() * 100 / used);
	fprintf(f, "/* Scan order: %s */\n", OrderName(order));
	fprintf(f, "static const unsigned char %s[] PROGMEM = {\n", symbol);
	b.dump(f);
	fprintf(f, "};\n");
}

void CompressFont(PixelScanOrder order, const char* file, const char* outfile, const char* symbol, bool asProportional,
                  int startCode,
                  int endCode,
                  int pointSize,
				  bool antialias)
{
	const int l = strlen(file);
	if (l > 1 && strcmp(&file[l - 2], ".h") == 0) {
		int used = 0;
		Point sz;
		const auto r = importU8GFNT(order, file, asProportional, sz, used, startCode, endCode);
		dumpFontToInclude(order, outfile, symbol, sz, used, asProportional, r);
	} else if ((l > 3 && strcmp(&file[l - 4], ".ttf") == 0) ||
		(l > 4 && strcmp(&file[l - 5], ".woff") == 0) ||
		(l > 5 && strcmp(&file[l - 6], ".woff2") == 0)
	) {
		if (antialias) {
			int used = 0;
			Point sz;
			const auto r = importAntialiasedFreeType(file, asProportional, sz, used, startCode, endCode, pointSize);
			dumpFontToInclude(order, outfile, symbol, sz, used, asProportional, r);
		}
		else {
			int used = 0;
			Point sz;
			const auto r = importFreeType(order, file, asProportional, sz, used, startCode, endCode, pointSize);
			dumpFontToInclude(order, outfile, symbol, sz, used, asProportional, r);
		}
	} else {
		int used = 0;
		Point sz;
		const auto r = importFNT(order, file, asProportional, sz, used, startCode, endCode);
		dumpFontToInclude(order, outfile, symbol, sz, used, asProportional, r);
	}
}
