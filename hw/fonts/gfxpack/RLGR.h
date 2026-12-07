#pragma once

#include "Stream.h"

// ##### RLGR Encoder #####

// Constants used within the RLGR algorithm

#define KPMAX   (80)   // max value for kp or krp
#define LSGR    (3)    // shift count to convert kp to k

#define UP_GR   (5)    // increase in kp after a zero run in RL mode
#define DN_GR   (14)   // decrease in kp after a nonzero symbol in RL mode
#define UQ_GR   (4)    // increase in kp after nonzero symbol in GR mode
#define DQ_GR   (4)    // decrease in kp after zero symbol in GR mode


// 
// Converts the input value to (2 * abs(input) - sign(input)), 
// where sign(input) = (input < 0 ? 1 : 0) and returns it
//
static unsigned int Get2MagSign(
	int input // input value
)
{
	//return input < 0 ? (((-input) << 1) | 1) : (input << 1);

	/*
	00000011 << 1 ^ 00000000 = 00000110 ^ 00000000 -> 00000110
	00000010 << 1 ^ 00000000 = 00000100 ^ 00000000 -> 00000100
	00000001 << 1 ^ 00000000 = 00000010 ^ 00000000 -> 00000010
	00000000 << 1 ^ 00000000 = 00000000 ^ 00000000 -> 00000000
	11111111 << 1 ^ 11111111 = 11111110 ^ 11111111 -> 00000001
	11111110 << 1 ^ 11111111 = 11111100 ^ 11111111 -> 00000011
	11111101 << 1 ^ 11111111 = 11111010 ^ 11111111 -> 00000101
	*/
	return (input << 1) ^ (input >> (sizeof(int) * 8 - 1));
}

// 
// Converts from (2 * magnitude - sign) to integer
//
static int GetIntFrom2MagSign(unsigned int twoMs)
{
	return (twoMs >> 1) ^ (-(twoMs & 1));
}

//
// Update the passed parameter and clamp it to the range [0,KPMAX]
// Return the value of parameter right-shifted by LSGR
//
static int UpdateParam(
	int* p, // parameter to update
	int deltaP // update delta
)
{
	int param = *p;
	param += deltaP; // adjust parameter
	param = min(param, KPMAX); // max clamp
	param = max(param, 0); // min clamp
	*p = param;
	return (param >> LSGR);
}

//#define _DEBUG_SYMS
//#define _DEBUG_DELTAS
//#define _DEBUG_STATS

//
// Outputs the Golomb/Rice encoding of a non-negative integer
//
static void CodeGR(OutBitstream* out,
	int* krp, // GR parameter, used and updated based on the input value
	unsigned int val // input non-negative value to be encoded
)
{
	int kr = *krp >> LSGR;

	// unary part of GR code
	unsigned int vk = val >> kr;
	out->OutputBit(vk, 1);
	out->OutputBit(1, 0);

	// remainder part of GR code, if needed
	if (kr) {
		out->OutputBits(kr, val & ((1 << kr) - 1));
	}

#ifdef _DEBUG_SYMS
	// DEBUG
	printf("[G:%d,%d]", vk, val & ((1 << kr) - 1));
#endif

	// update krp, only if it is not equal to 1
	if (vk == 0) {
		UpdateParam(krp, -2);
	}
	else if (vk > 1) {
		UpdateParam(krp, vk);
	}
}

struct EncodeCtx {
	int k;
	int kp;
	int krp;
};

static void RLGR_EncodeInit(EncodeCtx* ctx)
{
	// initialize the parameters
	ctx->k = 1;
	ctx->kp = 1 << LSGR;
	ctx->krp = 1 << LSGR;
}

//
// Routine that outputs a stream of RLGR-encoded bits
//
static void RLGR_Encode(EncodeCtx* ctx, OutBitstream* out, InStream* in)
{
	// process all the input coefficients
	while (in->HasInput()) {
		int input;

		if (ctx->k) {
			// RUN-LENGTH MODE

			// collect the run of zeros in the input stream
			int numZeros = 0;
			while (in->HasInput() && (input = in->GetNextInput()) == 0) {
				++numZeros;
			}

			// emit output zeros
			int runmax = 1 << ctx->k;
			while (numZeros >= runmax) {
				out->OutputBit(1, 0); // output a zero bit
#ifdef _DEBUG_SYMS
				printf("[0]");
#endif
				numZeros -= runmax;
				ctx->k = UpdateParam(&ctx->kp, UP_GR); // update kp, k 
				runmax = 1 << ctx->k;
			}

			// output a 1 to terminate runs
			out->OutputBit(1, 1);
#ifdef _DEBUG_SYMS
			printf("[1]");
#endif

			// output the remaining run length using k bits
			out->OutputBits(ctx->k, numZeros);
#ifdef _DEBUG_SYMS
			printf("[R:%d]", numZeros);
#endif

			// Only if we managed to get a value
			if (input != 0) {
				// encode the nonzero value using GR coding
				int mag = abs(input); // absolute value of input coefficient
				int sign = (input < 0 ? 1 : 0); // sign of input coefficient

				out->OutputBit(1, sign); // output the sign bit
#ifdef _DEBUG_SYMS
				printf("[S:%d]", sign);
#endif
				CodeGR(out, &ctx->krp, mag - 1); // output GR code for (mag - 1)

				ctx->k = UpdateParam(&ctx->kp, -DN_GR);
			}
		}
		else {
			// GOLOMB-RICE MODE

			// convert input to (2*magnitude - sign), encode using GR code
			const unsigned int twoMs = Get2MagSign(in->GetNextInput());
			CodeGR(out, &ctx->krp, twoMs);

			// update k, kp
			ctx->k = UpdateParam(&ctx->kp, (!twoMs) ? UQ_GR : -DQ_GR);
		}
	}
#ifdef _DEBUG_SYMS
	printf("\n");
#endif
}

struct DecodeCtx {
	int ZeroCount; // Count of pending 0s to be emitted
	int Value; // Value to emit after all 0s. 0 means no value

	int k; // Model parameter k
	int kp; // Model parameter kp
	int kr; // Model parameter kr
	int krp; // Model parameter krp

	uint32_t bitShifter;
	int avBits; // Count of available bits
	uint8_t* streamPtr; // 
};

static unsigned int GetBits(DecodeCtx* ctx, int count)
{
	// Create mask and return bits
	unsigned int v = ctx->bitShifter & ((1 << count) - 1);

	// Remove the bits we will return
	ctx->bitShifter >>= count;

	// And decrement the count of available bits
	ctx->avBits -= count;

	// Fill up bits
	while (ctx->avBits <= 24) {
		ctx->bitShifter |= *ctx->streamPtr++ << ctx->avBits;
		ctx->avBits += 8;
	}

	// Return the decoded bits
	return v;
}

// Get count of trailing ones
#ifdef __GNUC__
int CountTrailingOnes(uint32_t in) {
	return ~in == 0 ? 32 : __builtin_ctz(~in);
}
#elif defined(_MSC_VER)
#include <intrin.h>

static int CountTrailingOnes(uint32_t value)
{
	unsigned long trailing_zero = 0;
	if (_BitScanForward(&trailing_zero, ~value)) {
		return (int) trailing_zero;
	}
	// This is undefined, I better choose 32 than 0
	return 32;
}
#else
static int CountTrailingOnes(uint32_t i)
{
	uint32_t b;
	b = ~i & (i + 1);   // this gives a 1 to the left of the trailing 1's
	b--;				// this gets us just the trailing 1's that need counting
	b = (b & 0x55555555) + ((b >> 1) & 0x55555555);  // 2 bit sums of 1 bit numbers [range 0-2]
	b = (b & 0x33333333) + ((b >> 2) & 0x33333333);  // 4 bit sums of 2 bit numbers [range 0-4], with 4 bits per number
	b = (b & 0x0f0f0f0f) + ((b >> 4) & 0x0f0f0f0f);  // 8 bit sums of 4 bit numbers [range 0-8], with 8 bits per number

	b = b + (b >> 8);								 // 8 bit sums of 8 bit numbers
	b = b + (b >> 16);								 // 8 bit sums of 16 bit numbers
	b &= 0xFF;										 // Isolate the result

													 //b = (b & 0x00ff00ff) + ((b >> 8) & 0x00ff00ff);  // 16 bit sums of 8 bit numbers
													 //b = (b & 0x0000ffff) + ((b >> 16) & 0x0000ffff); // sum of 16 bit numbers
	return b;
}
#endif

// Get the count of 1s followed by a 0 and remove them from the bitstream
static int GetTrailingOnesCount(DecodeCtx* ctx)
{
	// We can count having at least 24, but up to 32 bits available
	int bits, totalbits = 0;
	while ((bits = CountTrailingOnes(ctx->bitShifter)) == ctx->avBits) {
		totalbits += ctx->avBits;

		// Our buffer is empty. There is now room for 32 extra bits
		ctx->bitShifter = *ctx->streamPtr++;
		ctx->bitShifter |= *ctx->streamPtr++ << 8;
		ctx->bitShifter |= *ctx->streamPtr++ << 16;
		ctx->bitShifter |= *ctx->streamPtr++ << 24;

		ctx->avBits = 32;
	}

	// At this point, at least an extra 0 bit is available

	// We have the count of 1s, and following to it a 0.
	totalbits += bits;

	// Remove the last 0 - We split into 2 shifts, as the shift
	// would overflow if bits equals 31 (>>32 is undefined on C/C++)
	ctx->bitShifter >>= bits;
	ctx->bitShifter >>= 1;

	// And decrement the count of available bits
	ctx->avBits -= 1 + bits;

	// Fill up bits to keep shift register as filled as possible
	while (ctx->avBits <= 24) {
		ctx->bitShifter |= *ctx->streamPtr++ << ctx->avBits;
		ctx->avBits += 8;
	}

	// Return the count of bits
	return totalbits;
}

//
// Outputs the Golomb/Rice encoding of a non-negative integer
//
static unsigned int GetGRCode(DecodeCtx* ctx, int* krp, int* kr)
{
	// chew up/count leading 1s and escape 0
	int vk = GetTrailingOnesCount(ctx);

	// get next *kr bits, and combine with leading 1s
	unsigned int rem = GetBits(ctx, *kr);

#ifdef _DEBUG_SYMS
	// DEBUG
	printf("[G:%d,%d]", vk, rem);

	// G:31, 0
	if (vk == 31 && rem == 0) {
		vk++;
		vk--;
	}

	// G:31, 15
	if (vk == 31 && rem == 15) {
		vk++;
		vk--;
	}
#endif

	// Reconstruct magnitude
	unsigned int mag = (vk << *kr) | rem;

	// adjust kpr and kr based on vk
	if (!vk) {
		*kr = UpdateParam(krp, -2);
	}
	else if (vk != 1) {
		// at 1, no change!
		*kr = UpdateParam(krp, vk);
	}

	return mag;
}

static void RLGR_DecodeInit(DecodeCtx* ctx, void* ptr)
{
	// initialize the parameters
	memset(ctx, 0, sizeof(*ctx));
	ctx->k = 1;
	ctx->kp = ctx->k << LSGR;
	ctx->kr = 1;
	ctx->krp = ctx->kr << LSGR;

	ctx->streamPtr = (uint8_t*) ptr;

	// Start filling 32bits
	ctx->bitShifter = *ctx->streamPtr++;
	ctx->bitShifter |= *ctx->streamPtr++ << 8;
	ctx->bitShifter |= *ctx->streamPtr++ << 16;
	ctx->bitShifter |= *ctx->streamPtr++ << 24;

	ctx->avBits = 32;
}

static int RLGR_Decode(DecodeCtx* ctx)
{
	while (true) {
		// If some zeros still pending to be output, do so.
		if (ctx->ZeroCount) {
			--ctx->ZeroCount;
#ifdef _DEBUG_DELTAS
			printf("%d,", 0);
#endif
			return 0;
		}

		// If a value is present, output it
		if (ctx->Value) {
			int v = ctx->Value;
			ctx->Value = 0;
#ifdef _DEBUG_DELTAS
			printf("%d,", v);
#endif
			return v;
		}

		// No zero, no value, decode next pattern
		if (ctx->k) {
			// RL MODE
			while (GetBits(ctx, 1) == 0) {
				// we have an RL escape "0", which translates to a run (1<<k) of zeros
				const int run = 1 << ctx->k;
				ctx->ZeroCount += run;
#ifdef _DEBUG_SYMS
				printf("[0]");
#endif
				ctx->k = UpdateParam(&ctx->kp, UP_GR); // raise k and kp up because of zero run
			}
#ifdef _DEBUG_SYMS
			printf("[1]");
#endif

			// next k bits will contain remaining run of zeros
			const int run = GetBits(ctx, ctx->k);
#ifdef _DEBUG_SYMS
			printf("[R:%d]", run);
#endif
			ctx->ZeroCount += run;

			// get nonzero value, starting with sign bit and 
			// then GRCode for magnitude - 1
			const int sign = GetBits(ctx, 1);
#ifdef _DEBUG_SYMS
			printf("[S:%d]", sign);
#endif
			// magnitude - 1 was coded (because it was nonzero)
			int mag = (int) GetGRCode(ctx, &ctx->krp, &ctx->kr) + 1;
			ctx->Value = sign ? -mag : mag;
			ctx->k = UpdateParam(&ctx->kp, -DN_GR); // lower k and kp because of nonzero term
		}
		else {
			// GR (GOLOMB-RICE) MODE
			const unsigned int mag = GetGRCode(ctx, &ctx->krp, &ctx->kr); // values coded are 2*magnitude - sign

			if (!mag) {
				++ctx->ZeroCount;
				ctx->k = UpdateParam(&ctx->kp, UQ_GR); // raise k and kp due to zero
			}
			else {
				ctx->Value = GetIntFrom2MagSign(mag);
				ctx->k = UpdateParam(&ctx->kp, -DQ_GR); // lower k and kp due to nonzero
			}
		}
	}
}
