// Compress a monochrome bitmap into a byte stream
#include "ByteStream.h"
#include "MonoImage.h"
#include "PixelArea.h"
#include "CompressMonoImage.h"
#include "CompressMonoBitmap.h"

static ByteStream compressBMP(PixelScanOrder order, const MonoImage& bmp)
{
	// Get the active pixel area
	const auto rc = getPixelArea(bmp);

	// Encode the image itself
	return Compress(order, bmp, rc);
}

static void dumpBMPToInclude(PixelScanOrder order, const char* incfile, const char* symbol, const MonoImage& img,
                             const ByteStream& b)
{
	FILE* f = fopen(incfile, "wt");
	if (!f) throw "Unable to create output file";

	const int orgSize = ((img.width() + 7) >> 3) * img.height();
	fprintf(f, "#pragma once\n");
	fprintf(f, "/* Image Dimensions: %d x %d */\n", img.width(), img.height());
	fprintf(f, "/* Image Size: %d bytes */\n", orgSize);
	fprintf(f, "/* Compressed Size: %d bytes , %d%% of original size */\n", b.len(), b.len() * 100 / orgSize);
	fprintf(f, "/* Scan order: %s */\n", OrderName(order));
	fprintf(f, "static const unsigned char %s[] PROGMEM = {\n", symbol);
	b.dump(f);
	fprintf(f, "};\n");
}

void CompressBitmap(PixelScanOrder order, const char* file, const char* outfile, const char* symbol)
{
	const MonoImage img(file);
	const auto b = compressBMP(order, img);
	dumpBMPToInclude(order, outfile, symbol, img, b);
}
