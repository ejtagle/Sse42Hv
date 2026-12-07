#pragma once

#include <limits.h>
#include <malloc.h>
#include <string.h>

// Predictors in Image Coding
// This is a short one.I'm talking about heuristics for predicting the 
// value of a pixel based on its neighbours, for the purposes of generating
// residuals with less entropy than the input pixels, and which are thus more
// compressible. 
//
// I'm going to define the predictors in terms of pixels called N, W and NW, 
// being the pixels lying to the north, west and northwest of the target,
// respectively. I'll call the predicted value P.
//
// PNG defines five predictors :
// 
// None: P = 0
// Sub, aka West : P = W
// Up, aka North : P = N
// Average : P = (N + W) / 2
// Paeth : Q = N + W - NW; dN = | N - Q | ; dW = | W - Q | ; dNW = | NW - Q | ; P = (if dN < dW, dNW) N, (if dW < dN, dNW) W, (if dNW < dN, dW) NW.In English, compute a meta - predictor, Q, as N + W - NW(which corresponds to the value P would have if there was a constant gradient of colour in this part of the image), then pick the neighbouring pixel whose value is closest to the meta - predictor to use as a predictor.
// Paeth is a weird one; i would have thought the meta - predictor would itself make quite a good predictor!I think the point is that sticking to an already - used value makes more sense in images like drawings, where there are big blocks of constant colour.
//
// A popular new predictor is :
// Median Adaptive : P = (if NW > max(N, W)) min(N, W), (if NW < min(N, W)) max(N, W), (else) N + W - NW
// Basically, this is applying the Paeth meta - predictor, but clamping the value to the range[min(N, W), max(N, W)].
//
// https://locklessinc.com/articles/lossless_image_compression/
// https://msdn.microsoft.com/en-us/library/ff635165.aspx
//
// We want the fastest decompressor here, with the least possible RAM usage

// Return 0xFFFFFFFF if x < 0, 0 otherwise
static inline unsigned int sex(int x)
{
	return x >> (CHAR_BIT * sizeof(int) - 1);
}

static inline unsigned int abs(int x)
{
	return (x ^ sex(x)) - sex(x);
}

static inline int min(int a, int b)
{
	return b + ((a - b) & sex(a - b));
}

static inline int max(int a, int b)
{
	return a + ((b - a) & ~sex(b - a));
}

// #### pixel Predictors ####

static int pix_predictor_sub(unsigned int NW, unsigned int N, unsigned int W)
{
	return W;
}

static int pix_predictor_up(unsigned int NW, unsigned int N, unsigned int W)
{
	return N;
}

static int pix_predictor_average(unsigned int NW, unsigned int N, unsigned int W)
{
	return (N + W) >> 1;
}

// Paeth predictor
static int pix_predictor_paeth(unsigned int NW, unsigned int N, unsigned int W)
{
	int p = (int) W + N - NW;
	unsigned int pa = abs(p - W);
	unsigned int pb = abs(p - N);
	unsigned int pc = abs(p - NW);
	if ((pa <= pb) && (pa <= pc)) return W;

	if (pb <= pc) return N;

	return NW;
}

// Median adaptive -- The best one
static int pix_predictor_median_adaptive(unsigned int NW, unsigned int N, unsigned int W)
{
	unsigned int maxNW = max(N, W);
	unsigned int minNW = min(N, W);
	if (NW > maxNW) return minNW;
	if (NW < minNW) return maxNW;
	return N + W - NW;
}

// lin3 predictor, seems to be better than paeth sometimes
static int pix_predictor_lin3(unsigned int NW, unsigned int N, unsigned int W)
{
	// Calculate predictor
	return int(5 * int(W + N) - 2 * int(NW)) >> 3;
}

// Median adaptive -- The best one
static int pix_predictor_median_adaptive_v2(unsigned int NW, unsigned int N, unsigned int W)
{
	unsigned int maxNW = max(N, W);
	unsigned int minNW = min(N, W);
	if (NW > maxNW) return minNW;
	if (NW < minNW) return maxNW;
	return int(5 * int(W + N) - 2 * int(NW)) >> 3;
}


typedef int(*predictor_t)(unsigned int, unsigned int, unsigned int);

static const predictor_t predictor [] = {
	pix_predictor_sub,
	pix_predictor_up,
	pix_predictor_average,
	pix_predictor_paeth,
	pix_predictor_median_adaptive,
	pix_predictor_lin3,
	pix_predictor_median_adaptive_v2
};
