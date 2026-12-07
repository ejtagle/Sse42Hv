#include "ByteStream.h"
#include "Point.h"
#include "CompressMonoImage.h"
#include "PixelArea.h"
#include <string.h>
#include "CompressFont.h"
#include "ImportFNT.h"
#include "ImportU8GFNT.h"
#include "ImportBDF.h"
#include "ImportFreeType.h"
#include "ImportAntialiasedFreeType.h"

/**
  Case-insensitive suffix test, so a source's extension decides the importer the
  same way on Windows and on Linux.
**/
static bool hasSuffix(const char* file, const char* suffix)
{
	const size_t fileLength = strlen(file);
	const size_t suffixLength = strlen(suffix);
	if (fileLength < suffixLength) {
		return false;
	}
	for (size_t index = 0; index < suffixLength; index++) {
		char a = file[fileLength - suffixLength + index];
		char b = suffix[index];
		if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
		if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
		if (a != b) {
			return false;
		}
	}
	return true;
}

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
				  bool antialias,
				  const char* sourceKind)
{
	//
	// Which importer runs: an explicit sourceKind wins, otherwise the suffix
	// selects it (.bdf, .h, .ttf/.woff/.woff2, anything else = Windows .FON).
	// The BDF path is a plain-text parser - no FreeType - and always emits a
	// proportional face, because a BDF's DWIDTH is a real per-glyph advance.
	//
	if ((sourceKind != NULL && hasSuffix(sourceKind, "bdf")) || hasSuffix(file, ".bdf")) {
		int used = 0;
		Point sz;
		const auto r = importBDF(order, file, sz, used, startCode, endCode);
		dumpFontToInclude(order, outfile, symbol, sz, used, true, r);
		return;
	}

	if (hasSuffix(file, ".h")) {
		int used = 0;
		Point sz;
		const auto r = importU8GFNT(order, file, asProportional, sz, used, startCode, endCode);
		dumpFontToInclude(order, outfile, symbol, sz, used, asProportional, r);
	} else if (hasSuffix(file, ".ttf") || hasSuffix(file, ".woff") || hasSuffix(file, ".woff2")) {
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
