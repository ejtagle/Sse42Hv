#include "CompressAlphaImage.h"
#include "ByteStream.h"
#include "ImagePredictor.h"

// ##### RLGR Encoder #####

// Include the RLGR encoder/decoder algorithms
#include "RLGR.h"

// Decode a row component
static void DecodeRow(DecodeCtx* ctx, int width, uint8_t* NR, int pred)
{
	uint8_t W = 0;

	// Now, for each column, decompress the delta value
	// 0-sub
	// 1-up
	// 2-average
	// 3-paeth
	// 4-endian-adaptive
	// 5-lin3
	// 6-median_adaptive_v2

	// At row 1+, W,NW = N

	switch (pred) {
	case 0: // sub predictor
	{
		uint8_t W = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			uint8_t P = W;
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store new pixel value
			NR[x] = v;
			// And store predictor
			W = v;
		}
	}
	break;
	case 1: // up predictor
	{
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			printf("%d ", D);
			// Predicted value
			uint8_t P = NR[x];
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store new pixel value and predictor
			NR[x] = v;
		}
	}
	break;
	case 2: // average predictor
	{
		uint8_t W = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			uint8_t P = (NR[x] + W) >> 1;
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store new pixel value
			NR[x] = v;
			// And store predictor
			W = v;
		}
	}
	break;
	case 3: // paeth predictor
	{
		uint8_t W = NR[0], NW = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			int P = pix_predictor_paeth(NW, NR[x], W);
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store the pixel value that will become northwest
			NW = NR[x];
			// Store the pixel value that will become west
			W = v;
			// Store new pixel value
			NR[x] = v;

		}
	}
	break;
	case 4: // median adaptive predictor
	{
		uint8_t W = NR[0], NW = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			int P = pix_predictor_median_adaptive(NW, NR[x], W);
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store the pixel value that will become northwest
			NW = NR[x];
			// Store the pixel value that will become west
			W = v;
			// Store new pixel value
			NR[x] = v;
		}
	}
	break;
	case 5: // lin3 predictor
	{
		uint8_t W = NR[0], NW = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			int P = pix_predictor_lin3(NW, NR[x], W);
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store the pixel value that will become northwest
			NW = NR[x];
			// Store the pixel value that will become west
			W = v;
			// Store new pixel value
			NR[x] = v;
		}
	}
	break;
	case 6: // median adaptive v2
	{
		uint8_t W = NR[0], NW = NR[0];
		for (int x = 0; x < width; x++) {
			int D = RLGR_Decode(ctx);
			// Predicted value
			int P = pix_predictor_median_adaptive_v2(NW, NR[x], W);
			// Predicted value - encoded value = new value
			uint8_t v = P - D;
			// Store the pixel value that will become northwest
			NW = NR[x];
			// Store the pixel value that will become west
			W = v;
			// Store new pixel value
			NR[x] = v;
		}
	}
	break;
	}
#ifdef _DEBUG_DELTAS
	printf("\n");
#endif
#ifdef _DEBUG_SYMS
	printf("\n");
#endif
}

// Decodes an already encoded image 
static void DecodeImage(void* px, int maxPaletteEntries = 256)
{
	// Get a pointer to the image stream
	uint8_t* p = (uint8_t*) px;

	// Start decoding the bitmap width and height
	uint8_t b = *p++;
	int width = (b >> 4) + 1;
	int height = (b & 0xF) + 1;
	if (width == 16) {
		// If we need to extract extra bytes to decode width, extract them now
		b = *p++;
		width += b;
		if (width == (255 + 16)) {
			b = *p++;
			width += b;
		}
	}
	if (height == 16) {
		// If we need to extract extra bytes to decode height, extract them now
		b = *p++;
		height += b;
	}

	// Now decode the bitmap offset
	b = *p++;
	int offx = (b >> 4);
	int offy = (b & 0xF);
	if (offx == 15) {
		// If we need to extract extra bytes to decode offset x, extract them now
		b = *p++;
		offx += b;
		if (offx == (255 + 15)) {
			b = *p++;
			offx += b;
		}
	}
	if (offy == 15) {
		// If we need to extract extra bytes to decode offset y, extract them now
		b = *p++;
		offy += b;
	}

	// Configure a bitstream for the stream
	DecodeCtx ctxA;
	RLGR_DecodeInit(&ctxA, p);

	// Create an image where we will decode
	AlphaImage img(width, height);

	// ROW buffer to store the previous row of pixels
	uint8_t NA[320] = { 0 };

	// Decode the alpha component
	// Get the predictor used 
	const int pred = RLGR_Decode(&ctxA) + 3;

	// Go row by row
	for (int y = 0; y < height; y++) {

		DecodeRow(&ctxA, width, NA, pred);

		// Draw them into the screen
		for (int x = 0; x < width; x++) {
			img.setPixel(x, y, NA[x]);
		}
	}

	img.save("decoded.bmp", maxPaletteEntries);
}

ByteStream Compress(const AlphaImage& img, const Rect& rc, const Point& off,int maxPaletteEntries)
{
	ByteStream stream;

	// We need to store the bounding box and offsets
	int startX = rc.getTopLeft().getX();
	int startY = rc.getTopLeft().getY();
	int endX = rc.getBottomRight().getX();
	int endY = rc.getBottomRight().getY();

	// Satinize them
	if (endX - startX > 320) {
		throw "Bitmap too wide (>320).";
	}

	if (endY - startY > 271) {
		throw "Bitmap too tall (>271).";
	}

	if (endX - startX == 0) {
		endX = 1;
		startX = 0;
	}

	if (endY - startY == 0) {
		endY = 1;
		startY = 0;
	}

	// ### Dump bitmap dimensions ###
	{
		const int W = endX - startX;
		const int H = endY - startY;
		uint8_t b1 = (((W >= 16) ? 0xF : (W - 1)) << 4) | ((H > 15) ? 0xF : (H - 1)); // First byte
		stream << b1;

		// If we need to use other bytes to encode width, use them
		if (W >= 16) {
			b1 = (((W - 16) >= 255) ? 0xFF : (W - 16));
			stream << b1;
			if ((W - 16) >= 255) {
				b1 = W - 16 - 255;
				stream << b1;
			}
		}

		// If we need to use other bytes to encode height, use them
		if (H >= 16) {
			b1 = (((H - 16) >= 255) ? 0xFF : (H - 16));
			stream << b1;
		}
	}

	// ### Dump bitmap offset ###
	{
		const int offX = startX + off.getX();
		const int offY = startY + off.getY();
		uint8_t b1 = (((offX >= 15) ? 0xF : offX) << 4) | ((offY >= 15) ? 0xF : offY); // First byte
		stream << b1;

		// If we need to use other bytes to encode offset, use them
		if (offX >= 15) {
			b1 = (((offX - 15) >= 255) ? 0xFF : (offX - 15));
			stream << b1;
			if ((offX - 15) >= 255) {
				b1 = offX - 15 - 255;
				stream << b1;
			}
		}

		// If we need to use other bytes to encode offset, use them
		if (offY >= 15) {
			b1 = (((offY - 15) >= 255) ? 0xFF : (offY - 15));
			stream << b1;
		}
	}


	MemBuffer<short> inBufA;

#ifdef _DEBUG_STATS
	int PUA[7] = { 0 };
#endif

	// Different predictors 
	// 0-sub
	// 1-up
	// 2-average
	// 3-paeth
	// 4-endian-adaptive
	// 5-lin3
	// 6-median_adaptive_v2

	// Go predictor by predictor
	// Select the best predictor
	int bestApred = -1;
	int bestSADA = 0;

	for (int pred = 0; pred < (sizeof(predictor) / sizeof(predictor[0])); pred++) {

		// Using the specified predictor, compress the row
		int SADA = 0;

		for (int y = startY; y < endY; y++) {
			for (int x = startX; x < endX; x++) {


				// Get pixels
				uint8_t NW_A = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y - 1);
				uint8_t N_A = img.getPixel(x, y - 1);
				uint8_t W_A = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y);
				uint32_t C_A = img.getPixel(x, y);


				// Calculate predictor for A and difference
				int PA = predictor[pred](NW_A, N_A, W_A) - C_A;

#if 0
				if (abs(PA) > 255) {
					printf("A predictor error!");
				}
#endif

				// Accumulate sum of absolute differences
				SADA += abs(PA);
			}
		}

		if (bestApred == -1 || bestSADA > SADA) {
			bestApred = pred;
			bestSADA = SADA;
		}
	}

#ifdef _DEBUG_STATS
	PUA[bestApred]++;
#endif

	// At this point, we have the best predictor: Calculate the actual deltas
#ifdef _DEBUG_DELTAS
	int lenA = inBufA.len();
#endif

	// Store the used predictors into the stream
	inBufA.append(bestApred - 3);

	for (int y = startY; y < endY; y++) {
		for (int x = startX; x < endX; x++) {

			// Get pixels
			uint8_t NW_A = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y - 1);
			uint8_t N_A = img.getPixel(x, y - 1);
			uint8_t W_A = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y);
			uint8_t C_A = img.getPixel(x, y);

			// Calculate predictor for A and difference
			int PA = predictor[bestApred](NW_A, N_A, W_A) - C_A;

			printf("%d ", PA);
#if 0
			if (abs(PA) > 255) {
				printf("A predictor error!");
			}
#endif

			// Store predicted differences
			inBufA.append(PA);
			// printf("%4d %4d %4d %4d|", PY, PCo, PCg, PA);
		}
	}

	printf("\n");

#ifdef _DEBUG_DELTAS
	for (int pp = lenA; pp < inBufA.len(); ++pp) {
		printf("%d,", inBufA[pp]);
	}
	printf("\n");
#endif

	printf("\n--\n");

	// Proceed to compress using RLE-Golomb-Rice
	InStream bsA(inBufA.data(), inBufA.len());

	EncodeCtx ecA;

	RLGR_EncodeInit(&ecA);

	OutBitstream cpxA;

	RLGR_Encode(&ecA, &cpxA, &bsA);

#ifdef _DEBUG_STATS
	for (int k = 0; k < 7; k++) {
		printf("%d] PUA=%d\n", k, PUA[k]);
	}
#endif

	// Store bytestream
	int lenA = 0;
	void* ptrA = cpxA.Flush(lenA);
	stream << ByteStream(ptrA, lenA);

	// DEBUGGING: Decode image
	DecodeImage(stream.data(), maxPaletteEntries);

	return stream;
}

void CompressAlphaBitmap(const AlphaImage& img, const char* outfile, const char* symbol)
{
	auto out = Compress(img, Rect(Point(), img.size()), Point(), 256);

	FILE* f = fopen(outfile, "wt");
	if (!f) throw "Unable to create output file";

	const int orgSize = (img.width() * 4) * img.height();
	fprintf(f, "#pragma once\n");
	fprintf(f, "/* Image Dimensions: %d x %d */\n", img.width(), img.height());
	fprintf(f, "/* Image Size: %d bytes */\n", orgSize);
	fprintf(f, "/* Compressed Size: %d bytes , %d%% of original size */\n", out.len(), out.len() * 100 / orgSize);
	fprintf(f, "static const unsigned char %s[] PROGMEM = {\n", symbol);
	out.dump(f);
	fprintf(f, "};\n");
	fclose(f);

	DecodeImage(out.data());
}