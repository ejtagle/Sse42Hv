#include "CompressColorImage.h"
#include <stdio.h>
#include <string.h>

// Compress an already loaded color image.
//  Images are always 32bit truecolor with alpha channel
//  
// We use a fixed predictor, but selected per row, then encode deltas using and adative RLE-Rice-Golomb coding
// 


#include <limits.h>
#include <malloc.h>
#include "ByteStream.h"
#include "ImagePredictor.h"


// Include the RLGR encoder/decoder algorithms
#include "RLGR.h"

// Decode a row component
static void DecodeRow(DecodeCtx* ctx, int width, uint8_t* NR, uint8_t* lastPred)
{
	uint8_t W = 0;

	// Get the predictor used 
	*lastPred += RLGR_Decode(ctx);

	// Now, for each column, decompress the delta value
	// 0-sub
	// 1-up
	// 2-average
	// 3-paeth
	// 4-endian-adaptive
	// 5-lin3
	// 6-median_adaptive_v2

	// At row 1+, W,NW = N

	switch (*lastPred) {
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

//
// N : N[-1] = 0
// W : W[-1] = N
// NW: NW[-1] = N

// Decodes an already encoded image 
static void DecodeImage(void* px)
{
	// Get a pointer to the image stream
	uint8_t* p = (uint8_t*)px;

	// Get the image width and height
	int width = *p++;
	width |= (*p++) << 8;
	int height = *p++;
	height |= (*p++) << 8;

	// Get bytestream offsets
	int lenR = *p++;
	lenR |= (*p++) << 8;
	int lenG = *p++;
	lenG |= (*p++) << 8;
	int lenB = *p++;
	lenB |= (*p++) << 8;

	// Configure a bitstream for each stream
	DecodeCtx ctxR, ctxG, ctxB, ctxA;
	RLGR_DecodeInit(&ctxR, p);
	p += lenR;
	RLGR_DecodeInit(&ctxG, p);
	p += lenG;
	RLGR_DecodeInit(&ctxB, p);
	p += lenB;
	RLGR_DecodeInit(&ctxA, p);

	// Create an image where we will decode
	ColorImage img(width, height);

	// ROW buffer to store the previous row of pixels
	uint8_t NR[320] = {0};
	uint8_t NG[320] = {0};
	uint8_t NB[320] = {0};
	uint8_t NA[320] = {0};

	uint8_t lastPredR = 0;
	uint8_t lastPredG = 0;
	uint8_t lastPredB = 0;
	uint8_t lastPredA = 0;

	// Go row by row
	for (int y = 0; y < height; y++) {

		// Decode the red component
		DecodeRow(&ctxR, width, NR, &lastPredR);

		// Decode the green component
		DecodeRow(&ctxG, width, NG, &lastPredG);

		// Decode the blue component
		DecodeRow(&ctxB, width, NB, &lastPredB);

		// Decode the alpha component
		DecodeRow(&ctxA, width, NA, &lastPredA);

		// Draw them into the screen
		for (int x = 0; x < width; x++) {
			img.setPixel(x, y, NB[x] | (NG[x] << 8) | (NR[x] << 16) | (NA[x] << 24));
		}

	}

	img.save("decoded.bmp");
}


#if 0
// Transform from RGB space to YCoCg space (Reversible transform)
// (Based on paper: YCoCg-R: A Color Space with RGB Reversibility and Low Dynamic Range)
// If R,G,B uses 8 bits,  Y requires 8 bits, Co, Cg require 9 bits
static void RGBtoYCoCg(uint8_t R, uint8_t G, uint8_t B, short& Y, short& Co, short& Cg)
{
	Co = R - B;
	int t = B + (Co >> 1);
	Cg = G - t;
	Y = t + (Cg >> 1);
}

// Transform from YCoCg space to RGB space (Reversible transform)
static void YCoCgtoRGB(short Y, short Co, short Cg, uint8_t& R, uint8_t& G, uint8_t& B)
{
	int t = Y - (Cg >> 1);
	G = Cg + t;
	B = t - (Co >> 1);
	R = B + Co;
}
#endif
//70709

void CompressColorBitmap(const ColorImage& img, const char* outfile, const char* symbol)
{
	int fLen = 0;
	MemBuffer<short> inBufR;
	MemBuffer<short> inBufG;
	MemBuffer<short> inBufB;
	MemBuffer<short> inBufA;

#ifdef _DEBUG_STATS
	int PUR[7] = {0}, PUG[7] = {0}, PUB[7] = {0}, PUA[7] = {0};
#endif

	uint8_t lastPredR = 0, lastPredG = 0, lastPredB = 0, lastPredA = 0;
	for (int y = 0; y < img.height(); y++) {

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
		int bestRpred = -1;
		int bestGpred = -1;
		int bestBpred = -1;
		int bestApred = -1;
		int bestSADR = 0, bestSADG = 0, bestSADB = 0, bestSADA = 0;

		for (int pred = 0; pred < (sizeof(predictor) / sizeof(predictor[0])); pred++) {

			// Using the specified predictor, compress the row
			int SADR = 0, SADG = 0, SADB = 0, SADA = 0;
			for (int x = 0; x < img.width(); x++) {


				// Get pixels
				uint32_t NW = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y - 1);
				uint8_t NW_B = (NW >> 0) & 0xFF;
				uint8_t NW_G = (NW >> 8) & 0xFF;
				uint8_t NW_R = (NW >> 16) & 0xFF;
				uint8_t NW_A = (NW >> 24) & 0xFF;

				uint32_t N = img.getPixel(x, y - 1);
				uint8_t N_B = (N >> 0) & 0xFF;
				uint8_t N_G = (N >> 8) & 0xFF;
				uint8_t N_R = (N >> 16) & 0xFF;
				uint8_t N_A = (N >> 24) & 0xFF;

				uint32_t W = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y);
				uint8_t W_B = (W >> 0) & 0xFF;
				uint8_t W_G = (W >> 8) & 0xFF;
				uint8_t W_R = (W >> 16) & 0xFF;
				uint8_t W_A = (W >> 24) & 0xFF;


				uint32_t C = img.getPixel(x, y);
				uint8_t C_B = (C >> 0) & 0xFF;
				uint8_t C_G = (C >> 8) & 0xFF;
				uint8_t C_R = (C >> 16) & 0xFF;
				uint8_t C_A = (C >> 24) & 0xFF;

#if 1
				// Calculate predictor for R and difference
				int PR = predictor[pred](NW_R, N_R, W_R) - C_R;

				// Calculate predictor for G and difference
				int PG = predictor[pred](NW_G, N_G, W_G) - C_G;

				// Calculate predictor for B and difference
				int PB = predictor[pred](NW_B, N_B, W_B) - C_B;

				// Calculate predictor for A and difference
				int PA = predictor[pred](NW_A, N_A, W_A) - C_A;
#else
				// Decorrelate color space - Color decorrelation worsens compression here
				short NW_Y, NW_Co, NW_Cg;
				RGBtoYCoCg(NW_R, NW_G, NW_B, NW_Y, NW_Co, NW_Cg);

				short N_Y, N_Co, N_Cg;
				RGBtoYCoCg(N_R, N_G, N_B, N_Y, N_Co, N_Cg);

				short W_Y, W_Co, W_Cg;
				RGBtoYCoCg(W_R, W_G, W_B, W_Y, W_Co, W_Cg);

				short C_Y, C_Co, C_Cg;
				RGBtoYCoCg(C_R, C_G, C_B, C_Y, C_Co, C_Cg);

				// Calculate predictor for Y and difference
				int PR = predictor[pred](NW_Y, N_Y, W_Y) - C_Y;

				// Calculate predictor for Co and difference
				int PG = predictor[pred](NW_Co, N_Co, W_Co) - C_Co;

				// Calculate predictor for Cg and difference
				int PB = predictor[pred](NW_Cg, N_Cg, W_Cg) - C_Cg;

				// Calculate predictor for A and difference
				int PA = predictor[pred](NW_A, N_A, W_A) - C_A;
#endif

#if 0
				if (abs(PR) > 255) {
					printf("R predictor error!");
				}
				if (abs(PG) > 255) {
					printf("G predictor error!");
				}
				if (abs(PB) > 255) {
					printf("B predictor error!");
				}
				if (abs(PA) > 255) {
					printf("A predictor error!");
				}
#endif

				// Accumulate sum of absolute differences
				SADR += abs(PR);
				SADG += abs(PG);
				SADB += abs(PB);
				SADA += abs(PA);
			}


			if (bestRpred == -1 || bestSADR > SADR) {
				bestRpred = pred;
				bestSADR = SADR;
			}
			if (bestGpred == -1 || bestSADG > SADG) {
				bestGpred = pred;
				bestSADG = SADG;
			}
			if (bestBpred == -1 || bestSADB > SADB) {
				bestBpred = pred;
				bestSADB = SADB;
			}
			if (bestApred == -1 || bestSADA > SADA) {
				bestApred = pred;
				bestSADA = SADA;
			}
		}

#ifdef _DEBUG_STATS
		PUR[bestRpred]++;
		PUG[bestGpred]++;
		PUB[bestBpred]++;
		PUA[bestApred]++;
#endif

		// At this point, we have the best predictor for each component,
		// for each color component. Calculate the actual deltas

#ifdef _DEBUG_DELTAS
		int lenR = inBufR.len();
		int lenG = inBufG.len();
		int lenB = inBufB.len();
		int lenA = inBufA.len();
#endif

		// Store the used predictors into the stream
		inBufR.append(bestRpred - lastPredR);
		inBufG.append(bestGpred - lastPredG);
		inBufB.append(bestBpred - lastPredB);
		inBufA.append(bestApred - lastPredA);
		lastPredR = bestRpred;
		lastPredG = bestGpred;
		lastPredB = bestBpred;
		lastPredA = bestApred;

		for (int x = 0; x < img.width(); x++) {

			// Get pixels
			uint32_t NW = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y - 1);
			uint8_t NW_B = (NW >> 0) & 0xFF;
			uint8_t NW_G = (NW >> 8) & 0xFF;
			uint8_t NW_R = (NW >> 16) & 0xFF;
			uint8_t NW_A = (NW >> 24) & 0xFF;

			uint32_t N = img.getPixel(x, y - 1);
			uint8_t N_B = (N >> 0) & 0xFF;
			uint8_t N_G = (N >> 8) & 0xFF;
			uint8_t N_R = (N >> 16) & 0xFF;
			uint8_t N_A = (N >> 24) & 0xFF;

			uint32_t W = x == 0 ? img.getPixel(x, y - 1) : img.getPixel(x - 1, y);
			uint8_t W_B = (W >> 0) & 0xFF;
			uint8_t W_G = (W >> 8) & 0xFF;
			uint8_t W_R = (W >> 16) & 0xFF;
			uint8_t W_A = (W >> 24) & 0xFF;


			uint32_t C = img.getPixel(x, y);
			uint8_t C_B = (C >> 0) & 0xFF;
			uint8_t C_G = (C >> 8) & 0xFF;
			uint8_t C_R = (C >> 16) & 0xFF;
			uint8_t C_A = (C >> 24) & 0xFF;

#if 1
			// Calculate predictor for R and difference
			int PR = predictor[bestRpred](NW_R, N_R, W_R) - C_R;

			// Calculate predictor for G and difference
			int PG = predictor[bestGpred](NW_G, N_G, W_G) - C_G;

			// Calculate predictor for B and difference
			int PB = predictor[bestBpred](NW_B, N_B, W_B) - C_B;

			// Calculate predictor for A and difference
			int PA = predictor[bestApred](NW_A, N_A, W_A) - C_A;

#else
			// Decorrelate color space - Color decorrelation worsens compression here
			short NW_Y, NW_Co, NW_Cg;
			RGBtoYCoCg(NW_R, NW_G, NW_B, NW_Y, NW_Co, NW_Cg);

			short N_Y, N_Co, N_Cg;
			RGBtoYCoCg(N_R, N_G, N_B, N_Y, N_Co, N_Cg);

			short W_Y, W_Co, W_Cg;
			RGBtoYCoCg(W_R, W_G, W_B, W_Y, W_Co, W_Cg);

			short C_Y, C_Co, C_Cg;
			RGBtoYCoCg(C_R, C_G, C_B, C_Y, C_Co, C_Cg);

			// Calculate predictor for Y and difference
			int PR = predictor[bestRpred](NW_Y, N_Y, W_Y) - C_Y;

			// Calculate predictor for Co and difference
			int PG = predictor[bestGpred](NW_Co, N_Co, W_Co) - C_Co;

			// Calculate predictor for Cg and difference
			int PB = predictor[bestBpred](NW_Cg, N_Cg, W_Cg) - C_Cg;

			// Calculate predictor for A and difference
			int PA = predictor[bestApred](NW_A, N_A, W_A) - C_A;
#endif

#if 0
			if (abs(PR) > 255) {
				printf("R predictor error!");
			}
			if (abs(PG) > 255) {
				printf("G predictor error!");
			}
			if (abs(PB) > 255) {
				printf("B predictor error!");
			}
			if (abs(PA) > 255) {
				printf("A predictor error!");
			}
#endif

			// Store predicted differences
			inBufR.append(PR);
			inBufG.append(PG);
			inBufB.append(PB);
			inBufA.append(PA);

			// printf("%4d %4d %4d %4d|", PY, PCo, PCg, PA);
		}

#ifdef _DEBUG_DELTAS
		for (int pp = lenR; pp < inBufR.len(); ++pp) {
			printf("%d,", inBufR[pp]);
		}
		printf("\n");
		for (int pp = lenG; pp < inBufG.len(); ++pp) {
			printf("%d,", inBufG[pp]);
		}
		printf("\n");
		for (int pp = lenB; pp < inBufB.len(); ++pp) {
			printf("%d,", inBufB[pp]);
		}
		printf("\n");
		for (int pp = lenA; pp < inBufA.len(); ++pp) {
			printf("%d,", inBufA[pp]);
		}
		printf("\n");
#endif
	}

	// Proceed to compress using RLE-Golomb-Rice
	InStream bsR(inBufR.data(), inBufR.len());
	InStream bsG(inBufG.data(), inBufG.len());
	InStream bsB(inBufB.data(), inBufB.len());
	InStream bsA(inBufA.data(), inBufA.len());

	EncodeCtx ecR;
	EncodeCtx ecG;
	EncodeCtx ecB;
	EncodeCtx ecA;

	RLGR_EncodeInit(&ecR);
	RLGR_EncodeInit(&ecG);
	RLGR_EncodeInit(&ecB);
	RLGR_EncodeInit(&ecA);

	OutBitstream cpxR;
	OutBitstream cpxG;
	OutBitstream cpxB;
	OutBitstream cpxA;

	RLGR_Encode(&ecR, &cpxR, &bsR);
	RLGR_Encode(&ecG, &cpxG, &bsG);
	RLGR_Encode(&ecB, &cpxB, &bsB);
	RLGR_Encode(&ecA, &cpxA, &bsA);

#ifdef _DEBUG_STATS
	for (int k = 0; k < 7; k++) {
		printf("%d] PUR=%d PUG=%d PUB=%d PUA=%d\n", k, PUR[k], PUG[k], PUB[k], PUA[k]);
	}
#endif

	int lenR = 0, lenG = 0, lenB = 0, lenA = 0;
	void* ptrR = cpxR.Flush(lenR);
	void* ptrG = cpxG.Flush(lenG);
	void* ptrB = cpxB.Flush(lenB);
	void* ptrA = cpxA.Flush(lenA);

	ByteStream out;
	int w = img.width();
	int h = img.height();
	// Store image size
	out << (w & 0xFF) << ((w >> 8) & 0xff);
	out << (h & 0xFF) << ((h >> 8) & 0xff);

	// Store bytestream offsets
	out << (lenR & 0xFF) << ((lenR >> 8) & 0xff);

	// Store bytestream offsets
	out << (lenG & 0xFF) << ((lenG >> 8) & 0xff);

	// Store bytestream offsets
	out << (lenB & 0xFF) << ((lenB >> 8) & 0xff);

	// Store bytestreams
	out << ByteStream(ptrR, lenR);
	out << ByteStream(ptrG, lenG);
	out << ByteStream(ptrB, lenB);
	out << ByteStream(ptrA, lenA);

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

	printf("Channel Length: R=%d G=%d B=%d A=%d\n", lenR, lenG, lenB, lenA);

	fLen += lenR + lenG + lenB + lenA;

	printf("Total image Length: %d\n", fLen);
}
