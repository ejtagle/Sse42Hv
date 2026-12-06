/** @file
  Software IEEE-754 primitives for the SSE4.1 floating-point emulators.

  ROUNDPS/ROUNDPD/ROUNDSS/ROUNDSD and DPPS/DPPD are the only SSE4.1
  instructions that perform floating-point arithmetic.  The target CPUs for
  this hypervisor (65 nm Core 2) have SSE2 - enough to *decode* these
  instructions into #UD - but not SSE4.1, so the emulator cannot ask the host
  FPU to do the work: it has to compute the result itself.  This header is
  that computation.

  It is deliberately free of EDK2 headers and of emulator state so that the
  differential test in scripts/sse41_diff.cc compiles this same code and
  compares it against Bochs's SoftFloat (the oracle), which is exactly the
  arrangement scripts/pcmpxstr_diff.cc uses for the string instructions.

  Requirements from the includer: UINT8/UINT16/UINT32/UINT64/INT8/INT16/
  INT32/INT64/UINTN, BOOLEAN, TRUE, FALSE, STATIC, IN, OUT, CONST and a
  compiler that provides a 64x64->128 bit multiply type.  CLANGPDB (the
  toolchain this driver is built with) and the host C++ compiler both
  provide unsigned __int128 on x86-64; SSE41_FP_NO_INT128 selects the
  portable-but-slower 32-bit-limb path.

  Semantics, all from the SDM (Vol. 1, 4.8 and the ROUNDPS/DPPS instruction
  pages) and cross-checked against Bochs:

    * every primitive reports the MXCSR exception-flag bits it would set
      (IE/DE/ZE/OE/UE/PE, the low six bits of MXCSR) in *Flags;
    * "masked" behaviour: results are always produced, as they are when the
      corresponding MXCSR exception masks are 1 - the state every OS this
      hypervisor supports runs in.  The caller decides whether an unmasked
      flag must raise #XM, in which case the architectural result is the
      unchanged destination and the value computed here is discarded;
    * DAZ (Ctl bit 2) flushes denormal *inputs* to zero without raising DE;
    * FZ (Ctl bit 3) flushes denormal *results* to zero and raises UE|PE,
      matching MXCSR.FZ on SSE;
    * rounding is selected by Ctl bits 1:0 using the MXCSR.RC encoding
      (0 = nearest-even, 1 = down, 2 = up, 3 = truncate);
    * tininess is detected after rounding, as the SDM specifies and as
      Bochs/SoftFloat does, so underflow is raised exactly when the rounded
      result is subnormal (or zero) and inexact;
    * NaN propagation follows the SSE rule Bochs implements
      (softfloat_propagateNaNF32UI/64UI in its 8086-SSE specialization):
      a signalling NaN raises IE and is quieted, otherwise the first NaN
      operand is quieted and returned, and an invalid operation produces
      the x86 "QNaN floating-point indefinite" (0xFFC00000 / 0xFFF8...).

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef EMULATOR_SSE41_FP_H_
#define EMULATOR_SSE41_FP_H_

//
// MXCSR exception-flag bits (MXCSR[5:0]); these are also the values the
// primitives OR into *Flags.
//
#define SSE41_FP_IE  0x01   // invalid
#define SSE41_FP_DE  0x02   // denormal operand
#define SSE41_FP_ZE  0x04   // divide-by-zero (not produced here)
#define SSE41_FP_OE  0x08   // overflow
#define SSE41_FP_UE  0x10   // underflow
#define SSE41_FP_PE  0x20   // precision (inexact)

//
// Control word (the subset of MXCSR the primitives need, rebuilt by the
// caller from the guest's MXCSR).
//
#define SSE41_FP_RC(Ctl)  ((Ctl) & 0x3)
#define SSE41_FP_DAZ      0x4
#define SSE41_FP_FZ       0x8

#define SSE41_F32_DEFAULT_NAN  0xFFC00000u
#define SSE41_F64_DEFAULT_NAN  0xFFF8000000000000ull

#define SSE41_RC_NEAREST  0
#define SSE41_RC_DOWN     1
#define SSE41_RC_UP       2
#define SSE41_RC_TRUNC    3

//
// Shift right with "jam": the bits shifted out are OR-ed into bit 0 so that
// the value stays sticky for rounding.  Distances >= the width collapse to
// "1 if anything was lost".
//
STATIC
UINT32
Sse41ShiftRightJam32 (
  IN UINT32  Value,
  IN UINT32  Dist
  )
{
  if (Dist == 0) {
    return Value;
  }
  if (Dist < 31) {
    return (Value >> Dist) | (UINT32)((Value << (32 - Dist)) != 0);
  }
  return (UINT32)(Value != 0);
}

STATIC
UINT64
Sse41ShiftRightJam64 (
  IN UINT64  Value,
  IN UINT32  Dist
  )
{
  if (Dist == 0) {
    return Value;
  }
  if (Dist < 63) {
    return (Value >> Dist) | (UINT64)((Value << (64 - Dist)) != 0);
  }
  return (UINT64)(Value != 0);
}

//
// Index of the most significant set bit (undefined for zero, never called
// with zero: both multiply operands are non-zero at that point).
//

STATIC
UINT32
Sse41Msb64 (
  IN UINT64  Value
  )
{
  UINT32  Bit;

  Bit = 63;
  while (((Value >> Bit) & 1) == 0) {
    Bit--;
  }
  return Bit;
}

//
// The "rounding increment" for a sign/mode pair: the amount added to the
// significand before truncating the low 7 (f32) / 11 (f64) round bits.
// 0x40 / 0x400 implements nearest-even; the directed modes add all-ones in
// the direction they round toward (so any nonzero round bits carry) and
// zero otherwise.
//
STATIC
UINT32
Sse41RoundIncrement32 (
  IN BOOLEAN  Sign,
  IN UINT32   Ctl
  )
{
  switch (SSE41_FP_RC (Ctl)) {
    case SSE41_RC_DOWN:
      return Sign ? 0x7F : 0;
    case SSE41_RC_UP:
      return Sign ? 0 : 0x7F;
    case SSE41_RC_TRUNC:
      return 0;
    default:
      return 0x40;
  }
}

STATIC
UINT64
Sse41RoundIncrement64 (
  IN BOOLEAN  Sign,
  IN UINT32   Ctl
  )
{
  switch (SSE41_FP_RC (Ctl)) {
    case SSE41_RC_DOWN:
      return Sign ? 0x3FF : 0;
    case SSE41_RC_UP:
      return Sign ? 0 : 0x3FF;
    case SSE41_RC_TRUNC:
      return 0;
    default:
      return 0x200;
  }
}

/**
  Pack a single-precision result.

  Precondition: Sig != 0 and Sig is normalised so its most significant bit is
  bit 30 (the value is Sig * 2^(Exp-157), i.e. a 1.xxx fixed-point number with
  the binary point after bit 30).  Exp is the biased exponent the operand
  would have if the significand were exactly 1.0.

  Handles the subnormal (Exp < 1), overflow (Exp > 0xFD) and inexact cases and
  reports the MXCSR flags the architectural operation would set.

  @return the f32 bit pattern.
**/
STATIC
UINT32
Sse41F32RoundPack (
  IN  BOOLEAN  Sign,
  IN  INT32    Exp,
  IN  UINT32   Sig,
  IN  UINT32   Ctl,
  OUT UINT32   *Flags
  )
{
  UINT32  RoundIncrement;
  UINT32  RoundBits;
  UINT32  Result;
  BOOLEAN IsTiny;

  RoundIncrement = Sse41RoundIncrement32 (Sign, Ctl);
  RoundBits      = Sig & 0x7F;

  if ((Exp < 0) || (Exp >= 0xFD)) {
    if (Exp < 0) {
      //
      // Subnormal result.  Detect tininess after rounding: the result is
      // tiny unless rounding would push it up to the smallest normal.
      //
      IsTiny = (Exp < -1) || ((Sig + RoundIncrement) < 0x80000000u);
      if (IsTiny) {
        if ((Ctl & SSE41_FP_FZ) != 0) {
          *Flags |= SSE41_FP_UE | SSE41_FP_PE;
          return (UINT32)(Sign ? 0x80000000u : 0);
        }
        Sig = Sse41ShiftRightJam32 (Sig, (UINT32)(-Exp));
        Exp = 0;
        RoundBits = Sig & 0x7F;
        if (RoundBits != 0) {
          *Flags |= SSE41_FP_UE;
        }
      } else {
        Sig = Sse41ShiftRightJam32 (Sig, (UINT32)(-Exp));
        Exp = 0;
        RoundBits = Sig & 0x7F;
      }
    } else if ((Exp > 0xFD) || ((Sig + RoundIncrement) >= 0x80000000u)) {
      //
      // Overflow.  The result is infinity for nearest/up (in the direction of
      // the overflow) and the largest finite magnitude otherwise; OE and PE
      // are raised either way.
      //
      *Flags |= SSE41_FP_OE | SSE41_FP_PE;
      if (RoundIncrement != 0) {
        return (UINT32)((Sign ? 0xFF800000u : 0x7F800000u));
      }
      return (UINT32)((Sign ? 0xFF7FFFFFu : 0x7F7FFFFFu));
    }
  }

  Result = (Sig + RoundIncrement) >> 7;
  if (RoundBits == 0x40) {
    //
    // Exactly halfway: nearest-even keeps the even significand.
    //
    if (SSE41_FP_RC (Ctl) == SSE41_RC_NEAREST) {
      Result &= ~1u;
    }
  }
  if (Result == 0) {
    Exp = 0;
  }
  if (RoundBits != 0) {
    *Flags |= SSE41_FP_PE;
  }
  return (UINT32)(((UINT32)(Sign ? 1u : 0u) << 31) +
                  ((UINT32)Exp << 23) + Result);
}

/**
  Pack a double-precision result.  Same contract as Sse41F32RoundPack with a
  64-bit significand normalised on bit 62 and binary point after bit 62
  (value = Sig * 2^(Exp-1085)).
**/
STATIC
UINT64
Sse41F64RoundPack (
  IN  BOOLEAN  Sign,
  IN  INT32    Exp,
  IN  UINT64   Sig,
  IN  UINT32   Ctl,
  OUT UINT32   *Flags
  )
{
  UINT64  RoundIncrement;
  UINT64  RoundBits;
  UINT64  Result;
  BOOLEAN IsTiny;

  RoundIncrement = Sse41RoundIncrement64 (Sign, Ctl);
  RoundBits      = Sig & 0x3FF;

  if ((Exp < 0) || (Exp >= 0x7FD)) {
    if (Exp < 0) {
      IsTiny = (Exp < -1) || ((Sig + RoundIncrement) < 0x8000000000000000ull);
      if (IsTiny) {
        if ((Ctl & SSE41_FP_FZ) != 0) {
          *Flags |= SSE41_FP_UE | SSE41_FP_PE;
          return Sign ? 0x8000000000000000ull : 0;
        }
        Sig = Sse41ShiftRightJam64 (Sig, (UINT32)(-Exp));
        Exp = 0;
        RoundBits = Sig & 0x3FF;
        if (RoundBits != 0) {
          *Flags |= SSE41_FP_UE;
        }
      } else {
        Sig = Sse41ShiftRightJam64 (Sig, (UINT32)(-Exp));
        Exp = 0;
        RoundBits = Sig & 0x3FF;
      }
    } else if ((Exp > 0x7FD) || ((Sig + RoundIncrement) >= 0x8000000000000000ull)) {
      *Flags |= SSE41_FP_OE | SSE41_FP_PE;
      if (RoundIncrement != 0) {
        return Sign ? 0xFFF0000000000000ull : 0x7FF0000000000000ull;
      }
      return Sign ? 0xFFEFFFFFFFFFFFFFull : 0x7FEFFFFFFFFFFFFFull;
    }
  }

  Result = (Sig + RoundIncrement) >> 10;
  if (RoundBits == 0x200) {
    if (SSE41_FP_RC (Ctl) == SSE41_RC_NEAREST) {
      Result &= ~1ull;
    }
  }
  if (Result == 0) {
    Exp = 0;
  }
  if (RoundBits != 0) {
    *Flags |= SSE41_FP_PE;
  }
  return ((UINT64)(Sign ? 1ull : 0ull) << 63) +
         ((UINT64)Exp << 52) + Result;
}

//
// ---------------------------------------------------------------------------
// Classification helpers.
// ---------------------------------------------------------------------------
//
#define SSE41_F32_EXP(A)    (((A) >> 23) & 0xFFu)
#define SSE41_F32_FRAC(A)   ((A) & 0x7FFFFFu)
#define SSE41_F32_SIGN(A)   ((A) >> 31)
#define SSE41_F32_ISNAN(A)  ((SSE41_F32_EXP (A) == 0xFFu) && (SSE41_F32_FRAC (A) != 0))
#define SSE41_F32_ISSNAN(A) (SSE41_F32_ISNAN (A) && (((A) & 0x00400000u) == 0))
#define SSE41_F32_ISINF(A)  ((SSE41_F32_EXP (A) == 0xFFu) && (SSE41_F32_FRAC (A) == 0))
#define SSE41_F32_ISZERO(A) (((A) & 0x7FFFFFFFu) == 0)
#define SSE41_F32_ISDEN(A)  ((SSE41_F32_EXP (A) == 0) && (SSE41_F32_FRAC (A) != 0))

#define SSE41_F64_EXP(A)    (((A) >> 52) & 0x7FFull)
#define SSE41_F64_FRAC(A)   ((A) & 0xFFFFFFFFFFFFFull)
#define SSE41_F64_SIGN(A)   ((A) >> 63)
#define SSE41_F64_ISNAN(A)  ((SSE41_F64_EXP (A) == 0x7FFull) && (SSE41_F64_FRAC (A) != 0))
#define SSE41_F64_ISSNAN(A) (SSE41_F64_ISNAN (A) && (((A) & 0x0008000000000000ull) == 0))
#define SSE41_F64_ISINF(A)  ((SSE41_F64_EXP (A) == 0x7FFull) && (SSE41_F64_FRAC (A) == 0))
#define SSE41_F64_ISZERO(A) (((A) & 0x7FFFFFFFFFFFFFFFull) == 0)
#define SSE41_F64_ISDEN(A)  ((SSE41_F64_EXP (A) == 0) && (SSE41_F64_FRAC (A) != 0))

/**
  SSE NaN propagation: raise IE for a signalling NaN and return the first NaN
  operand quieted (Bochs softfloat_propagateNaNF32UI, 8086-SSE specialization).
**/
STATIC
UINT32
Sse41F32PropagateNaN (
  IN  UINT32  A,
  IN  UINT32  B,
  OUT UINT32  *Flags
  )
{
  BOOLEAN ASig;

  ASig = (BOOLEAN)SSE41_F32_ISSNAN (A);
  if (ASig || SSE41_F32_ISSNAN (B)) {
    *Flags |= SSE41_FP_IE;
    if (ASig) {
      return A | 0x00400000u;
    }
  }
  return (SSE41_F32_ISNAN (A) ? A : B) | 0x00400000u;
}

STATIC
UINT64
Sse41F64PropagateNaN (
  IN  UINT64  A,
  IN  UINT64  B,
  OUT UINT32  *Flags
  )
{
  BOOLEAN ASig;

  ASig = (BOOLEAN)SSE41_F64_ISSNAN (A);
  if (ASig || SSE41_F64_ISSNAN (B)) {
    *Flags |= SSE41_FP_IE;
    if (ASig) {
      return A | 0x0008000000000000ull;
    }
  }
  return (SSE41_F64_ISNAN (A) ? A : B) | 0x0008000000000000ull;
}

//
// ---------------------------------------------------------------------------
// Multiply.
// ---------------------------------------------------------------------------
//

/**
  Multiply two f32 bit patterns.

  @param[in]  A      multiplicand
  @param[in]  B      multiplier
  @param[in]  Ctl    rounding mode + DAZ + FZ
  @param[out] Flags  MXCSR exception flags the operation raises (OR-ed in)
  @return the f32 product, rounded per Ctl.
**/
STATIC
UINT32
Sse41F32Mul (
  IN  UINT32  A,
  IN  UINT32  B,
  IN  UINT32  Ctl,
  OUT UINT32  *Flags
  )
{
  BOOLEAN  Sign;
  UINT32   ExpA;
  UINT32   ExpB;
  UINT32   FracA;
  UINT32   FracB;
  UINT32   SigA;
  UINT32   SigB;
  UINT64   Product;
  INT32    ExpZ;
  INT32    Shift;
  UINT32   Sig;

  //
  // NaN first: DAZ must not turn a NaN into a zero.
  //
  if (SSE41_F32_ISNAN (A) || SSE41_F32_ISNAN (B)) {
    return Sse41F32PropagateNaN (A, B, Flags);
  }

  Sign = (BOOLEAN)(SSE41_F32_SIGN (A) ^ SSE41_F32_SIGN (B));
  ExpA = SSE41_F32_EXP (A);
  ExpB = SSE41_F32_EXP (B);
  FracA = SSE41_F32_FRAC (A);
  FracB = SSE41_F32_FRAC (B);

  if ((Ctl & SSE41_FP_DAZ) != 0) {
    if (ExpA == 0) {
      FracA = 0;
    }
    if (ExpB == 0) {
      FracB = 0;
    }
  } else if ((SSE41_F32_ISDEN (A)) || (SSE41_F32_ISDEN (B))) {
    //
    // The denormal-operand flag is raised even when the exception is masked;
    // with DAZ set the operands are architecturally zero and DE is not raised.
    //
    *Flags |= SSE41_FP_DE;
  }

  //
  // Infinities and zeros: 0 * inf is invalid.
  //
  if ((ExpA == 0xFFu) || (ExpB == 0xFFu) ||
      (((ExpA | FracA) == 0) || ((ExpB | FracB) == 0))) {
    if (((ExpA == 0xFFu) && (FracA == 0) && ((ExpB | FracB) == 0)) ||
        ((ExpB == 0xFFu) && (FracB == 0) && ((ExpA | FracA) == 0)))
    {
      *Flags |= SSE41_FP_IE;
      return SSE41_F32_DEFAULT_NAN;
    }
    if ((ExpA == 0xFFu) || (ExpB == 0xFFu)) {
      return (UINT32)(((UINT32)(Sign ? 1u : 0u) << 31) | 0x7F800000u);
    }
    return (UINT32)((UINT32)(Sign ? 1u : 0u) << 31);
  }

  //
  // Finite non-zero operands: normalise both to a 24-bit significand and a
  // biased exponent (a denormal behaves as exponent 1, i.e. value = Frac *
  // 2^-149 = Frac * 2^(1-150)).
  //
  if (ExpA == 0) {
    SigA = FracA;
    ExpA = 1;
  } else {
    SigA = FracA | 0x00800000u;
  }
  if (ExpB == 0) {
    SigB = FracB;
    ExpB = 1;
  } else {
    SigB = FracB | 0x00800000u;
  }

  Product = (UINT64)SigA * (UINT64)SigB;

  //
  // Normalise the product so its most significant bit lands on bit 30 (the
  // binary point of the packing convention), jamming the bits shifted out
  // into the sticky bit.  The product can be as small as 1 when both operands
  // are denormal, so the shift follows the actual MSB.
  //
  Shift = (INT32)Sse41Msb64 (Product) - 30;
  if (Shift >= 0) {
    Sig = Sse41ShiftRightJam64 (Product, (UINT32)Shift);
  } else {
    //
    // Product < 2^30: left-shift so the MSB lands on bit 30.  Shift stays
    // negative because it is part of the exponent computation below.
    //
    Sig = (UINT32)(Product << (UINT32)(-Shift));
  }
  //
  // value = Product * 2^(ExpA+ExpB-300); after the shift above
  // value = Sig * 2^(Shift + ExpA + ExpB - 300) and the packing convention is
  // value = Sig * 2^(ExpZ-156), hence ExpZ = Shift + ExpA + ExpB - 144.
  //
  ExpZ = Shift + (INT32)ExpA + (INT32)ExpB - 144;

  return Sse41F32RoundPack (Sign, ExpZ, Sig, Ctl, Flags);
}

/**
  Multiply two f64 bit patterns.  Same contract as Sse41F32Mul.
**/
STATIC
UINT64
Sse41F64Mul (
  IN  UINT64  A,
  IN  UINT64  B,
  IN  UINT32  Ctl,
  OUT UINT32  *Flags
  )
{
  BOOLEAN  Sign;
  UINT32   ExpA;
  UINT32   ExpB;
  UINT64   FracA;
  UINT64   FracB;
  UINT64   SigA;
  UINT64   SigB;
  UINT64   ProductHi;
  UINT64   ProductLo;
  UINT64   Sig;
  INT32    ExpZ;
  UINT32   Msb;
  UINT32   Shift;
  INT32    ShiftSigned;

  if (SSE41_F64_ISNAN (A) || SSE41_F64_ISNAN (B)) {
    return Sse41F64PropagateNaN (A, B, Flags);
  }

  Sign = (BOOLEAN)(SSE41_F64_SIGN (A) ^ SSE41_F64_SIGN (B));
  ExpA = (UINT32)SSE41_F64_EXP (A);
  ExpB = (UINT32)SSE41_F64_EXP (B);
  FracA = SSE41_F64_FRAC (A);
  FracB = SSE41_F64_FRAC (B);

  if ((Ctl & SSE41_FP_DAZ) != 0) {
    if (ExpA == 0) {
      FracA = 0;
    }
    if (ExpB == 0) {
      FracB = 0;
    }
  } else if ((SSE41_F64_ISDEN (A)) || (SSE41_F64_ISDEN (B))) {
    *Flags |= SSE41_FP_DE;
  }

  if ((ExpA == 0x7FFu) || (ExpB == 0x7FFu) ||
      (((ExpA == 0) && (FracA == 0)) || ((ExpB == 0) && (FracB == 0)))) {
    if (((ExpA == 0x7FFu) && (FracA == 0) && (ExpB == 0) && (FracB == 0)) ||
        ((ExpB == 0x7FFu) && (FracB == 0) && (ExpA == 0) && (FracA == 0)))
    {
      *Flags |= SSE41_FP_IE;
      return SSE41_F64_DEFAULT_NAN;
    }
    if ((ExpA == 0x7FFu) || (ExpB == 0x7FFu)) {
      return ((UINT64)(Sign ? 1ull : 0ull) << 63) | 0x7FF0000000000000ull;
    }
    return ((UINT64)(Sign ? 1ull : 0ull) << 63);
  }

  if (ExpA == 0) {
    SigA = FracA;
    ExpA = 1;
  } else {
    SigA = FracA | 0x0010000000000000ull;
  }
  if (ExpB == 0) {
    SigB = FracB;
    ExpB = 1;
  } else {
    SigB = FracB | 0x0010000000000000ull;
  }

  {
#if !defined (SSE41_FP_NO_INT128)
    unsigned __int128  Product;

    Product = (unsigned __int128)SigA * (unsigned __int128)SigB;
    ProductHi = (UINT64)(Product >> 64);
    ProductLo = (UINT64)Product;
#else
    UINT64  A0;
    UINT64  A1;
    UINT64  B0;
    UINT64  B1;
    UINT64  P00;
    UINT64  P01;
    UINT64  P10;
    UINT64  P11;
    UINT64  Middle;
    UINT64  Carry;

    A0 = SigA & 0xFFFFFFFFull;
    A1 = SigA >> 32;
    B0 = SigB & 0xFFFFFFFFull;
    B1 = SigB >> 32;
    P00 = A0 * B0;
    P01 = A0 * B1;
    P10 = A1 * B0;
    P11 = A1 * B1;
    Middle = (P00 >> 32) + (P01 & 0xFFFFFFFFull) + (P10 & 0xFFFFFFFFull);
    ProductLo = (P00 & 0xFFFFFFFFull) | (Middle << 32);
    Carry = Middle >> 32;
    ProductHi = P11 + (P01 >> 32) + (P10 >> 32) + Carry;
#endif
  }

  //
  // Normalise the product so its most significant bit lands on bit 62, jamming
  // the bits shifted out into the sticky bit.  The product can be as small as
  // 1 when both operands are denormal, so the shift follows the actual MSB.
  //
  Msb = (ProductHi != 0) ? (Sse41Msb64 (ProductHi) + 64) : Sse41Msb64 (ProductLo);
  ShiftSigned = (INT32)Msb - 62;
  if (ShiftSigned >= 0) {
    Shift = (UINT32)ShiftSigned;
    Sig = (ProductLo >> Shift) | (ProductHi << (64 - Shift));
    if ((ProductLo & ((1ull << Shift) - 1)) != 0) {
      Sig |= 1;
    }
  } else {
    //
    // Product < 2^62, so ProductHi is zero and a plain left shift suffices.
    // ShiftSigned stays negative: it is part of the exponent computation.
    //
    Sig = ProductLo << (UINT32)(-ShiftSigned);
    Shift = 0;
  }
  //
  // value = Product * 2^(ExpA+ExpB-2150); after the shift above
  // value = Sig * 2^(Shift + ExpA + ExpB - 2150) and the packing convention is
  // value = Sig * 2^(ExpZ-1084), hence ExpZ = Shift + ExpA + ExpB - 1066.
  //
  ExpZ = ShiftSigned + (INT32)ExpA + (INT32)ExpB - 1066;

  return Sse41F64RoundPack (Sign, ExpZ, Sig, Ctl, Flags);
}

//
// ---------------------------------------------------------------------------
// Add.
// ---------------------------------------------------------------------------
//

/**
  Add two f32 bit patterns.  Contract as Sse41F32Mul.
**/
STATIC
UINT32
Sse41F32Add (
  IN  UINT32  A,
  IN  UINT32  B,
  IN  UINT32  Ctl,
  OUT UINT32  *Flags
  )
{
  BOOLEAN  SignA;
  BOOLEAN  SignB;
  BOOLEAN  Sign;
  UINT32   ExpA;
  UINT32   ExpB;
  UINT32   FracA;
  UINT32   FracB;
  UINT32   SigA;
  UINT32   SigB;
  UINT32   Sig;
  UINT32   Exp;
  UINT32   Dist;

  if (SSE41_F32_ISNAN (A) || SSE41_F32_ISNAN (B)) {
    return Sse41F32PropagateNaN (A, B, Flags);
  }

  SignA = (BOOLEAN)SSE41_F32_SIGN (A);
  SignB = (BOOLEAN)SSE41_F32_SIGN (B);
  ExpA  = SSE41_F32_EXP (A);
  ExpB  = SSE41_F32_EXP (B);
  FracA = SSE41_F32_FRAC (A);
  FracB = SSE41_F32_FRAC (B);

  if ((Ctl & SSE41_FP_DAZ) != 0) {
    if (ExpA == 0) {
      FracA = 0;
      A = SignA ? 0x80000000u : 0;
    }
    if (ExpB == 0) {
      FracB = 0;
      B = SignB ? 0x80000000u : 0;
    }
  } else if ((SSE41_F32_ISDEN (A)) || (SSE41_F32_ISDEN (B))) {
    //
    // The denormal-operand flag is raised even when the exception is masked;
    // with DAZ set the operands are architecturally zero and DE is not raised.
    //
    *Flags |= SSE41_FP_DE;
  }

  //
  // Infinities: inf + inf with opposite signs is invalid; otherwise the
  // infinity wins.
  //
  if (ExpA == 0xFFu) {
    if (FracA != 0) {
      return Sse41F32PropagateNaN (A, B, Flags);
    }
    if (SSE41_F32_ISINF (B) && (SignA != SignB)) {
      *Flags |= SSE41_FP_IE;
      return SSE41_F32_DEFAULT_NAN;
    }
    return A;
  }
  if (ExpB == 0xFFu) {
    if (FracB != 0) {
      return Sse41F32PropagateNaN (A, B, Flags);
    }
    return B;
  }

  if (((ExpA | FracA) == 0) && ((ExpB | FracB) == 0)) {
    //
    // Both zero: the sum of +0 and -0 is +0 except when rounding toward
    // negative infinity (SDM Vol. 1, 4.8.3.5).
    //
    if (SignA == SignB) {
      return A;
    }
    return (UINT32)((SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x80000000u : 0);
  }
  if ((ExpA | FracA) == 0) {
    if (((Ctl & SSE41_FP_FZ) != 0) && SSE41_F32_ISDEN (B)) {
      *Flags |= SSE41_FP_UE | SSE41_FP_PE;
      return (UINT32)(SignB ? 0x80000000u : 0);
    }
    return B;
  }
  if ((ExpB | FracB) == 0) {
    if (((Ctl & SSE41_FP_FZ) != 0) && SSE41_F32_ISDEN (A)) {
      *Flags |= SSE41_FP_UE | SSE41_FP_PE;
      return (UINT32)(SignA ? 0x80000000u : 0);
    }
    return A;
  }

  //
  // Align onto the larger exponent.  A is swapped to be the larger so that
  // the subtraction below never goes negative; the sign follows the larger
  // operand (or the A sign when the magnitudes are equal).
  //
  if (ExpA < ExpB) {
    UINT32  T;
    T = A; A = B; B = T;
    T = ExpA; ExpA = ExpB; ExpB = T;
    T = FracA; FracA = FracB; FracB = T;
    Sign = SignB; SignB = SignA; SignA = Sign;
  }
  Sign = SignA;
  Exp  = ExpA - 1;
  if (ExpA == 0) {
    SigA = FracA;
    ExpA = 1;
  } else {
    SigA = FracA | 0x00800000u;
  }
  if (ExpB == 0) {
    SigB = FracB;
    ExpB = 1;
  } else {
    SigB = FracB | 0x00800000u;
  }
  Exp = ExpA - 1;
  Dist = ExpA - ExpB;

  SigA <<= 7;
  SigB = Sse41ShiftRightJam32 (SigB << 7, Dist);

  if (SignA == SignB) {
    Sig = SigA + SigB;
  } else {
    //
    // Equal magnitudes cancel exactly to zero; the sign of an exact zero sum
    // is negative only when rounding toward negative infinity.
    //
    if (SigA == SigB) {
      return (UINT32)((SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x80000000u : 0);
    }
    if (SigA > SigB) {
      Sig = SigA - SigB;
    } else {
      Sig = SigB - SigA;
      Sign = SignB;
    }
  }

  if (Sig == 0) {
    return (UINT32)((SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x80000000u : 0);
  }

  //
  // Normalise: bring the most significant bit to bit 30.
  //
  if ((Sig & 0x80000000u) != 0) {
    Sig = (Sig >> 1) | (Sig & 1);
    Exp++;
  }
  while ((Sig & 0x40000000u) == 0) {
    Sig <<= 1;
    Exp--;
  }

  return Sse41F32RoundPack (Sign, (INT32)Exp, Sig, Ctl, Flags);
}

/**
  Add two f64 bit patterns.  Contract as Sse41F64Mul.
**/
STATIC
UINT64
Sse41F64Add (
  IN  UINT64  A,
  IN  UINT64  B,
  IN  UINT32  Ctl,
  OUT UINT32  *Flags
  )
{
  BOOLEAN  SignA;
  BOOLEAN  SignB;
  BOOLEAN  Sign;
  UINT32   ExpA;
  UINT32   ExpB;
  UINT64   FracA;
  UINT64   FracB;
  UINT64   SigA;
  UINT64   SigB;
  UINT64   Sig;
  UINT32   Exp;
  UINT32   Dist;

  if (SSE41_F64_ISNAN (A) || SSE41_F64_ISNAN (B)) {
    return Sse41F64PropagateNaN (A, B, Flags);
  }

  SignA = (BOOLEAN)SSE41_F64_SIGN (A);
  SignB = (BOOLEAN)SSE41_F64_SIGN (B);
  ExpA  = (UINT32)SSE41_F64_EXP (A);
  ExpB  = (UINT32)SSE41_F64_EXP (B);
  FracA = SSE41_F64_FRAC (A);
  FracB = SSE41_F64_FRAC (B);

  if ((Ctl & SSE41_FP_DAZ) != 0) {
    if (ExpA == 0) {
      FracA = 0;
      A &= 0x8000000000000000ull;
    }
    if (ExpB == 0) {
      FracB = 0;
      B &= 0x8000000000000000ull;
    }
  } else if ((SSE41_F64_ISDEN (A)) || (SSE41_F64_ISDEN (B))) {
    *Flags |= SSE41_FP_DE;
  }

  if (ExpA == 0x7FFu) {
    if (FracA != 0) {
      return Sse41F64PropagateNaN (A, B, Flags);
    }
    if (SSE41_F64_ISINF (B) && (SignA != SignB)) {
      *Flags |= SSE41_FP_IE;
      return SSE41_F64_DEFAULT_NAN;
    }
    return A;
  }
  if (ExpB == 0x7FFu) {
    if (FracB != 0) {
      return Sse41F64PropagateNaN (A, B, Flags);
    }
    return B;
  }

  if ((FracA == 0) && (ExpA == 0) && (FracB == 0) && (ExpB == 0)) {
    if (SignA == SignB) {
      return A;
    }
    return (SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x8000000000000000ull : 0;
  }
  if ((ExpA == 0) && (FracA == 0)) {
    if (((Ctl & SSE41_FP_FZ) != 0) && SSE41_F64_ISDEN (B)) {
      *Flags |= SSE41_FP_UE | SSE41_FP_PE;
      return SignB ? 0x8000000000000000ull : 0;
    }
    return B;
  }
  if ((ExpB == 0) && (FracB == 0)) {
    if (((Ctl & SSE41_FP_FZ) != 0) && SSE41_F64_ISDEN (A)) {
      *Flags |= SSE41_FP_UE | SSE41_FP_PE;
      return SignA ? 0x8000000000000000ull : 0;
    }
    return A;
  }

  if (ExpA < ExpB) {
    UINT64  T64;
    UINT32  T32;
    T64 = A; A = B; B = T64;
    T64 = FracA; FracA = FracB; FracB = T64;
    T32 = ExpA; ExpA = ExpB; ExpB = T32;
    Sign = SignB; SignB = SignA; SignA = Sign;
  }
  Sign = SignA;
  if (ExpA == 0) {
    SigA = FracA;
    ExpA = 1;
  } else {
    SigA = FracA | 0x0010000000000000ull;
  }
  if (ExpB == 0) {
    SigB = FracB;
    ExpB = 1;
  } else {
    SigB = FracB | 0x0010000000000000ull;
  }
  Exp  = ExpA - 1;
  Dist = ExpA - ExpB;

  SigA <<= 10;
  SigB = Sse41ShiftRightJam64 (SigB << 10, Dist);

  if (SignA == SignB) {
    Sig = SigA + SigB;
  } else {
    if (SigA == SigB) {
      return (SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x8000000000000000ull : 0;
    }
    if (SigA > SigB) {
      Sig = SigA - SigB;
    } else {
      Sig = SigB - SigA;
      Sign = SignB;
    }
  }

  if (Sig == 0) {
    return (SSE41_FP_RC (Ctl) == SSE41_RC_DOWN) ? 0x8000000000000000ull : 0;
  }

  if ((Sig & 0x8000000000000000ull) != 0) {
    Sig = (Sig >> 1) | (Sig & 1);
    Exp++;
  }
  while ((Sig & 0x4000000000000000ull) == 0) {
    Sig <<= 1;
    Exp--;
  }

  return Sse41F64RoundPack (Sign, (INT32)Exp, Sig, Ctl, Flags);
}

//
// ---------------------------------------------------------------------------
// Round to integral value (ROUNDPS/ROUNDPD/ROUNDSS/ROUNDSD).
// ---------------------------------------------------------------------------
//

/**
  Round one f32 to an integral value.

  @param[in]  A      value
  @param[in]  Rc     MXCSR.RC rounding mode (0..3)
  @param[in]  SuppressInexact  TRUE when imm8[3] suppresses the precision
                     exception (the invalid exception from a signalling NaN
                     is still reported, per the SDM)
  @param[in]  Daz    TRUE when MXCSR.DAZ is set: denormal inputs are zero
  @param[out] Flags  MXCSR exception flags (OR-ed in)
  @return the rounded value.
**/
STATIC
UINT32
Sse41F32RoundToInt (
  IN  UINT32  A,
  IN  UINT32  Rc,
  IN  BOOLEAN SuppressInexact,
  IN  BOOLEAN Daz,
  OUT UINT32  *Flags
  )
{
  UINT32   Exp;
  UINT32   Frac;
  UINT32   Sign;
  UINT32   Shift;
  UINT32   IntPart;
  UINT32   FracPart;
  UINT32   Mask;
  BOOLEAN  RoundUp;

  if (SSE41_F32_ISNAN (A)) {
    if (SSE41_F32_ISSNAN (A)) {
      *Flags |= SSE41_FP_IE;
    }
    return A | 0x00400000u;
  }
  if (SSE41_F32_ISINF (A)) {
    return A;
  }

  Sign = SSE41_F32_SIGN (A);
  Exp  = SSE41_F32_EXP (A);
  Frac = SSE41_F32_FRAC (A);

  //
  // |x| >= 2^23: every such float is already an integer.
  //
  if (Exp >= 150) {
    return A;
  }

  //
  // |x| < 1: the result is 0, or +-1 when the rounding mode rounds away from
  // zero.  A zero operand (or a denormal with DAZ set) is already integral.
  //
  if (Exp < 127) {
    if ((Frac == 0) && (Exp == 0)) {
      return A;
    }
    if (Daz && (Exp == 0)) {
      return A & 0x80000000u;
    }
    RoundUp = FALSE;
    if ((Rc == SSE41_RC_UP) && !Sign) {
      RoundUp = TRUE;
    }
    if ((Rc == SSE41_RC_DOWN) && Sign) {
      RoundUp = TRUE;
    }
    if ((Rc == SSE41_RC_NEAREST) && (Exp == 126) && (Frac != 0)) {
      //
      // |x| is in (0.5, 1): nearest rounds to +-1.  Exactly 0.5 (Frac == 0)
      // is a tie and rounds to the even value, zero.
      //
      RoundUp = TRUE;
    }
    if (!SuppressInexact) {
      *Flags |= SSE41_FP_PE;
    }
    if (RoundUp) {
      return (Sign << 31) | 0x3F800000u;    // +-1.0
    }
    return Sign << 31;
  }

  Shift    = 150 - Exp;               // 1..23
  Mask     = (1u << Shift) - 1;
  IntPart  = (Frac | 0x00800000u) >> Shift;
  FracPart = (Frac | 0x00800000u) & Mask;

  if (FracPart == 0) {
    return A;
  }
  if (!SuppressInexact) {
    *Flags |= SSE41_FP_PE;
  }

  RoundUp = FALSE;
  switch (Rc) {
    case SSE41_RC_NEAREST:
      if (FracPart > (1u << (Shift - 1))) {
        RoundUp = TRUE;
      } else if (FracPart == (1u << (Shift - 1))) {
        RoundUp = (BOOLEAN)((IntPart & 1) != 0);
      }
      break;
    case SSE41_RC_DOWN:
      RoundUp = (BOOLEAN)(Sign != 0);
      break;
    case SSE41_RC_UP:
      RoundUp = (BOOLEAN)(Sign == 0);
      break;
    default:
      RoundUp = FALSE;
      break;
  }

  if (RoundUp) {
    IntPart++;
  }
  if (IntPart == 0) {
    return Sign << 31;
  }
  //
  // IntPart is < 2^23, so it is exactly representable: pack it back.
  //
  {
    UINT32  Lz;

    Lz = 0;
    while ((IntPart & 0x00800000u) == 0) {
      IntPart <<= 1;
      Lz++;
    }
    return (Sign << 31) | ((150 - Lz) << 23) | (IntPart & 0x007FFFFFu);
  }
}

/**
  Round one f64 to an integral value.  Contract as Sse41F32RoundToInt.
**/
STATIC
UINT64
Sse41F64RoundToInt (
  IN  UINT64  A,
  IN  UINT32  Rc,
  IN  BOOLEAN SuppressInexact,
  IN  BOOLEAN Daz,
  OUT UINT32  *Flags
  )
{
  UINT32   Exp;
  UINT64   Frac;
  UINT64   Sign;
  UINT32   Shift;
  UINT64   IntPart;
  UINT64   FracPart;
  UINT64   Mask;
  BOOLEAN  RoundUp;

  if (SSE41_F64_ISNAN (A)) {
    if (SSE41_F64_ISSNAN (A)) {
      *Flags |= SSE41_FP_IE;
    }
    return A | 0x0008000000000000ull;
  }
  if (SSE41_F64_ISINF (A)) {
    return A;
  }

  Sign = SSE41_F64_SIGN (A);
  Exp  = (UINT32)SSE41_F64_EXP (A);
  Frac = SSE41_F64_FRAC (A);

  if (Exp >= 1075) {
    return A;
  }

  //
  // |x| < 1: the result is 0, or +-1 when the rounding mode rounds away from
  // zero.  A zero operand (or a denormal with DAZ set) is already integral.
  //
  if (Exp < 1023) {
    if ((Frac == 0) && (Exp == 0)) {
      return A;
    }
    if (Daz && (Exp == 0)) {
      return A & 0x8000000000000000ull;
    }
    RoundUp = FALSE;
    if ((Rc == SSE41_RC_UP) && !Sign) {
      RoundUp = TRUE;
    }
    if ((Rc == SSE41_RC_DOWN) && Sign) {
      RoundUp = TRUE;
    }
    if ((Rc == SSE41_RC_NEAREST) && (Exp == 1022) && (Frac != 0)) {
      RoundUp = TRUE;
    }
    if (!SuppressInexact) {
      *Flags |= SSE41_FP_PE;
    }
    if (RoundUp) {
      return (Sign << 63) | 0x3FF0000000000000ull;
    }
    return Sign << 63;
  }

  Shift    = 1075 - Exp;              // 1..52
  Mask     = (1ull << Shift) - 1;
  IntPart  = (Frac | 0x0010000000000000ull) >> Shift;
  FracPart = (Frac | 0x0010000000000000ull) & Mask;

  if (FracPart == 0) {
    return A;
  }
  if (!SuppressInexact) {
    *Flags |= SSE41_FP_PE;
  }

  RoundUp = FALSE;
  switch (Rc) {
    case SSE41_RC_NEAREST:
      if (FracPart > (1ull << (Shift - 1))) {
        RoundUp = TRUE;
      } else if (FracPart == (1ull << (Shift - 1))) {
        RoundUp = (BOOLEAN)((IntPart & 1) != 0);
      }
      break;
    case SSE41_RC_DOWN:
      RoundUp = (BOOLEAN)(Sign != 0);
      break;
    case SSE41_RC_UP:
      RoundUp = (BOOLEAN)(Sign == 0);
      break;
    default:
      RoundUp = FALSE;
      break;
  }

  if (RoundUp) {
    IntPart++;
  }
  if (IntPart == 0) {
    return Sign << 63;
  }
  {
    UINT32  Lz;

    Lz = 0;
    while ((IntPart & 0x0010000000000000ull) == 0) {
      IntPart <<= 1;
      Lz++;
    }
    return (Sign << 63) | ((UINT64)(1075 - Lz) << 52) |
           (IntPart & 0x000FFFFFFFFFFFFFull);
  }
}

#endif // EMULATOR_SSE41_FP_H_
