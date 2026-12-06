/** @file
  Semantics of the SSE4.1 instruction set, as pure functions over 16-byte
  XMM values.

  Emulator.c decodes the instruction, resolves and reads/writes guest memory
  and applies the architectural guards; every arithmetic / lane-selection rule
  lives here.  The differential harness in scripts/sse41_diff.cc compiles this
  same header and compares it against a transcription of Bochs's handlers
  (cpu/sse.cc, cpu/sse_pfp.cc, cpu/sse_move.cc, cpu/simd_int.h,
  cpu/simd_pfp.h), so the test measures the shipped algorithm.

  Operand conventions, all taken from the SDM instruction pages and verifiable
  against the transcriber in the harness:

    * "Dst" is the XMM of ModR/M.reg (the instruction's first operand) and is
      in/out: most SSE4.1 forms read it.  "Src" is xmm2/m128 and is read-only.
    * A memory source narrower than 16 bytes is handed in through a zeroed
      16-byte buffer whose low bytes are the guest bytes; the model never
      looks past the part the SDM says the instruction reads.
    * Lane indices come from imm8 exactly as the SDM specifies (PEXTRB uses
      imm8[3:0], PEXTRW imm8[2:0], PEXTRD imm8[1:0], PEXTRQ/PINSRQ imm8[0]).
    * Memory destination forms are handled by the caller: the model returns
      the value to store and the caller chooses the store width (byte, word,
      dword, qword), which is exactly the difference between PEXTRB's
      register and memory forms.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef EMULATOR_SSE41_H_
#define EMULATOR_SSE41_H_

#include "EmulatorSse41Fp.h"

//
// ---------------------------------------------------------------------------
// Little-endian lane accessors.  Byte lane 0 is the least significant byte,
// which is what every SSE instruction sees.
// ---------------------------------------------------------------------------
//
STATIC
UINT16
Sse41GetU16 (
  IN CONST UINT8  *P,
  IN UINTN         Lane
  )
{
  return (UINT16)((UINT16)P[Lane * 2] | ((UINT16)P[Lane * 2 + 1] << 8));
}


STATIC
VOID
Sse41SetU16 (
  IN UINT8  *P,
  IN UINTN  Lane,
  IN UINT16 Value
  )
{
  P[Lane * 2]     = (UINT8)(Value & 0xFF);
  P[Lane * 2 + 1] = (UINT8)(Value >> 8);
}

STATIC
UINT32
Sse41GetU32 (
  IN CONST UINT8  *P,
  IN UINTN         Lane
  )
{
  return (UINT32)P[Lane * 4] |
         ((UINT32)P[Lane * 4 + 1] << 8) |
         ((UINT32)P[Lane * 4 + 2] << 16) |
         ((UINT32)P[Lane * 4 + 3] << 24);
}

STATIC
INT32
Sse41GetS32 (
  IN CONST UINT8  *P,
  IN UINTN         Lane
  )
{
  return (INT32)Sse41GetU32 (P, Lane);
}

STATIC
VOID
Sse41SetU32 (
  IN UINT8  *P,
  IN UINTN  Lane,
  IN UINT32 Value
  )
{
  P[Lane * 4]     = (UINT8)(Value & 0xFF);
  P[Lane * 4 + 1] = (UINT8)((Value >> 8) & 0xFF);
  P[Lane * 4 + 2] = (UINT8)((Value >> 16) & 0xFF);
  P[Lane * 4 + 3] = (UINT8)((Value >> 24) & 0xFF);
}

STATIC
UINT64
Sse41GetU64 (
  IN CONST UINT8  *P,
  IN UINTN         Lane
  )
{
  return (UINT64)Sse41GetU32 (P, Lane * 2) |
         ((UINT64)Sse41GetU32 (P, Lane * 2 + 1) << 32);
}

STATIC
INT64
Sse41GetS64 (
  IN CONST UINT8  *P,
  IN UINTN         Lane
  )
{
  return (INT64)Sse41GetU64 (P, Lane);
}

STATIC
VOID
Sse41SetU64 (
  IN UINT8  *P,
  IN UINTN  Lane,
  IN UINT64 Value
  )
{
  Sse41SetU32 (P, Lane * 2, (UINT32)(Value & 0xFFFFFFFFu));
  Sse41SetU32 (P, Lane * 2 + 1, (UINT32)(Value >> 32));
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 0C / 0D - BLENDPS / BLENDPD.
//
// imm8 bits select lanes from the source; bit 0 is lane 0.  Bits above the
// lane count are ignored (BLENDPD only looks at imm8[1:0]).
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41BlendPs (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (((Imm >> n) & 1) != 0) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41BlendPd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm
  )
{
  UINTN  n;

  for (n = 0; n < 2; n++) {
    if (((Imm >> n) & 1) != 0) {
      Sse41SetU64 (Dst, n, Sse41GetU64 (Src, n));
    }
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 38 14 / 15 / 10 - BLENDVPS / BLENDVPD / PBLENDVB.
//
// The mask is the implicit XMM0 operand, never an immediate.  A lane is taken
// from the source when the *sign bit* of the corresponding mask element is 1,
// which is what makes "all-zero mask" keep every destination lane and
// "all-ones mask" replace every lane.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41BlendVps (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN CONST UINT8      *Mask
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (Sse41GetS32 (Mask, n) < 0) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41BlendVpd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN CONST UINT8      *Mask
  )
{
  UINTN  n;

  for (n = 0; n < 2; n++) {
    if (Sse41GetS64 (Mask, n) < 0) {
      Sse41SetU64 (Dst, n, Sse41GetU64 (Src, n));
    }
  }
}

STATIC
VOID
Sse41PblendVb (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN CONST UINT8      *Mask
  )
{
  UINTN  n;

  for (n = 0; n < 16; n++) {
    UINT8  M;

    //
    // The sign bit of mask byte n expanded to a full byte mask.
    //
    M = (UINT8)((INT8)Mask[n] >> 7);
    Dst[n] = (UINT8)((Dst[n] & ~M) | (Src[n] & M));
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 38 41 - PHMINPOSUW.
//
// Scans the eight unsigned 16-bit elements of the source, writes the minimum
// to element 0 and its index to element 1, and zeroes the rest.  The scan
// keeps index 0 unless a strictly smaller element is found, so an all-0xFFFF
// source yields the architectural "no minimum" answer 0xFFFF / index 0.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Phminposuw (
  OUT UINT8         *Dst,
  IN CONST UINT8    *Src
  )
{
  UINTN  n;
  UINTN  MinIndex;

  MinIndex = 0;
  for (n = 1; n < 8; n++) {
    if (Sse41GetU16 (Src, n) < Sse41GetU16 (Src, MinIndex)) {
      MinIndex = n;
    }
  }
  Sse41SetU16 (Dst, 0, Sse41GetU16 (Src, MinIndex));
  Sse41SetU16 (Dst, 1, (UINT16)MinIndex);
  Sse41SetU32 (Dst, 1, 0);
  Sse41SetU64 (Dst, 1, 0);
}

//
// ---------------------------------------------------------------------------
// 66 0F 38 2B - PACKUSDW.  Signed dword -> unsigned word with saturation.
// ---------------------------------------------------------------------------
//
STATIC
UINT16
Sse41SaturateDwordSToWordU (
  IN INT32  Value
  )
{
  if (Value < 0) {
    return 0;
  }
  if (Value > 65535) {
    return 0xFFFF;
  }
  return (UINT16)Value;
}

STATIC
VOID
Sse41Packusdw (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    Sse41SetU16 (Dst, n, Sse41SaturateDwordSToWordU (Sse41GetS32 (Dst, n)));
  }
  for (n = 0; n < 4; n++) {
    Sse41SetU16 (Dst, n + 4, Sse41SaturateDwordSToWordU (Sse41GetS32 (Src, n)));
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 38 38..3F - PMINSB/PMINSD/PMINUD/PMINUW and PMAXSB/PMAXSD/PMAXUD/
// PMAXUW.  All eight are two-operand lane-wise min/max in place on the
// destination's element width; only the comparison signedness differs.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Pminsb (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 16; n++) {
    if ((INT8)Src[n] < (INT8)Dst[n]) {
      Dst[n] = Src[n];
    }
  }
}

STATIC
VOID
Sse41Pminsd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (Sse41GetS32 (Src, n) < Sse41GetS32 (Dst, n)) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41Pminud (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (Sse41GetU32 (Src, n) < Sse41GetU32 (Dst, n)) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41Pminuw (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 8; n++) {
    if (Sse41GetU16 (Src, n) < Sse41GetU16 (Dst, n)) {
      Sse41SetU16 (Dst, n, Sse41GetU16 (Src, n));
    }
  }
}

STATIC
VOID
Sse41Pmaxsb (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 16; n++) {
    if ((INT8)Src[n] > (INT8)Dst[n]) {
      Dst[n] = Src[n];
    }
  }
}

STATIC
VOID
Sse41Pmaxsd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (Sse41GetS32 (Src, n) > Sse41GetS32 (Dst, n)) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41Pmaxud (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 4; n++) {
    if (Sse41GetU32 (Src, n) > Sse41GetU32 (Dst, n)) {
      Sse41SetU32 (Dst, n, Sse41GetU32 (Src, n));
    }
  }
}

STATIC
VOID
Sse41Pmaxuw (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  UINTN  n;

  for (n = 0; n < 8; n++) {
    if (Sse41GetU16 (Src, n) > Sse41GetU16 (Dst, n)) {
      Sse41SetU16 (Dst, n, Sse41GetU16 (Src, n));
    }
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 38 20..25 / 30..35 - PMOVSX* / PMOVZX*.
//
// Elems is the number of destination elements, Bytes the source element size.
// The destination element size is 16/Elems bytes.  Only the low Elems*Bytes
// bytes of the source are read; everything else in the destination is zero,
// which is what BX_WRITE_XMM_REGZ writes and what the SDM's "the upper bits
// are zeroed" rule says (the *source's* unused high bytes are the undefined
// ones, and a register form simply ignores them).
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41PmovExtend (
  OUT UINT8         *Dst,
  IN CONST UINT8    *Src,
  IN UINTN           Elems,
  IN UINTN           Bytes,
  IN BOOLEAN         Signed
  )
{
  UINTN   n;
  UINTN   OutBytes;
  UINT64  Value;
  UINTN   b;

  OutBytes = 16 / Elems;
  for (n = 0; n < Elems; n++) {
    UINT64  UnsignedValue;

    UnsignedValue = 0;
    for (b = 0; b < Bytes; b++) {
      UnsignedValue |= (UINT64)Src[n * Bytes + b] << (8 * b);
    }
    if (Signed) {
      //
      // Sign-extend from Bytes*8 bits to the full 64-bit lane.
      //
      UINT64  SignBit;

      SignBit = 1ull << (Bytes * 8 - 1);
      if ((UnsignedValue & SignBit) != 0) {
        Value = UnsignedValue | ~((SignBit << 1) - 1);
      } else {
        Value = UnsignedValue;
      }
    } else {
      Value = UnsignedValue;
    }
    //
    // OutBytes is at most 8 (16 elements of 1 byte .. 2 elements of 8
    // bytes), so the 64-bit value above already covers the whole lane.
    //
    for (b = 0; b < OutBytes; b++) {
      Dst[n * OutBytes + b] = (UINT8)((Value >> (8 * b)) & 0xFF);
    }
  }
}

#define SSE41_DEFINE_PMOV(Name, Elems, Bytes, Signed)                  \
  STATIC VOID Name (OUT UINT8 *Dst, IN CONST UINT8 *Src)               \
  {                                                                    \
    Sse41PmovExtend ((Dst), (Src), (Elems), (Bytes), (Signed));        \
  }

SSE41_DEFINE_PMOV (Sse41Pmovsxbw, 8, 1, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovsxbd, 4, 1, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovsxbq, 2, 1, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovsxwd, 4, 2, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovsxwq, 2, 2, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovsxdq, 2, 4, TRUE)
SSE41_DEFINE_PMOV (Sse41Pmovzxbw, 8, 1, FALSE)
SSE41_DEFINE_PMOV (Sse41Pmovzxbd, 4, 1, FALSE)
SSE41_DEFINE_PMOV (Sse41Pmovzxbq, 2, 1, FALSE)
SSE41_DEFINE_PMOV (Sse41Pmovzxwd, 4, 2, FALSE)
SSE41_DEFINE_PMOV (Sse41Pmovzxwq, 2, 2, FALSE)
SSE41_DEFINE_PMOV (Sse41Pmovzxdq, 2, 4, FALSE)

//
// ---------------------------------------------------------------------------
// 66 0F 38 28 - PMULDQ.  Signed dword x signed dword -> signed qword, taking
// source lanes 0 and 2 (the even lanes).
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Pmuldq (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src
  )
{
  Sse41SetU64 (Dst, 0, (UINT64)((INT64)Sse41GetS32 (Dst, 0) * (INT64)Sse41GetS32 (Src, 0)));
  Sse41SetU64 (Dst, 1, (UINT64)((INT64)Sse41GetS32 (Dst, 2) * (INT64)Sse41GetS32 (Src, 2)));
}

//
// ---------------------------------------------------------------------------
// 66 0F C4 / 66 0F C5 / 66 0F 3A 15 - PINSRW / PEXTRW.
//
// PINSRW takes its source from a 32-bit GPR (or m16) and uses the low word;
// PEXTRW writes a 32-bit GPR zero-extended or a 16-bit memory location.
// The 0F 3A 15 form is the SSE4.1 one and additionally allows m16; the 0F C5
// form is register-only (the handler rejects other ModR/M mod values).
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Pinsrw (
  IN OUT UINT8        *Dst,
  IN UINT32            Value,
  IN UINT8             Imm
  )
{
  Sse41SetU16 (Dst, (UINTN)(Imm & 7), (UINT16)Value);
}

STATIC
UINT32
Sse41Pextrw (
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  return (UINT32)Sse41GetU16 (Src, (UINTN)(Imm & 7));
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 14 / 17 / 16 - PEXTRB / EXTRACTPS / PEXTRD (PEXTRQ with REX.W).
//
// All of these name the XMM source in ModR/M.reg and the GPR/memory
// destination in ModR/M.rm (the operand order is reversed relative to the
// usual encoding).  The model returns the extracted value zero-extended; the
// handler truncates it for the byte/word memory forms.
// ---------------------------------------------------------------------------
//
STATIC
UINT32
Sse41Pextrb (
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  return (UINT32)Src[Imm & 0xF];
}

STATIC
UINT32
Sse41Extractps (
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  return Sse41GetU32 (Src, (UINTN)(Imm & 3));
}

STATIC
UINT32
Sse41Pextrd (
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  return Sse41GetU32 (Src, (UINTN)(Imm & 3));
}

STATIC
UINT64
Sse41Pextrq (
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  return Sse41GetU64 (Src, (UINTN)(Imm & 1));
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 20 / 22 - PINSRB / PINSRD (PINSRQ with REX.W).
//
// The value comes from a GPR (low 8 bits for PINSRB, all 32 for PINSRD, all
// 64 for PINSRQ with the lane selected by imm8[0]) or from memory; the model
// receives it already read and places it in the selected lane, zero-extending
// it across that lane's full width.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Pinsrb (
  IN OUT UINT8        *Dst,
  IN UINT32            Value,
  IN UINT8             Imm
  )
{
  Dst[Imm & 0xF] = (UINT8)Value;
}

STATIC
VOID
Sse41Pinsrd (
  IN OUT UINT8        *Dst,
  IN UINT32            Value,
  IN UINT8             Imm
  )
{
  Sse41SetU32 (Dst, (UINTN)(Imm & 3), Value);
}

STATIC
VOID
Sse41Pinsrq (
  IN OUT UINT8        *Dst,
  IN UINT64            Value,
  IN UINT8             Imm
  )
{
  Sse41SetU64 (Dst, (UINTN)(Imm & 1), Value);
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 21 - INSERTPS.
//
// imm8[5:4] selects the destination dword, imm8[7:6] the source dword for
// the register form, and imm8[3:0] is the zero mask: a 1 in bit j zeroes
// destination element j.  The memory form supplies only 32 bits and ignores
// imm8[7:6].
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Insertps (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm,
  IN BOOLEAN           MemoryForm
  )
{
  UINTN  DstLane;
  UINTN  SrcLane;
  UINTN  n;

  DstLane = (UINTN)((Imm >> 4) & 3);
  if (MemoryForm) {
    Sse41SetU32 (Dst, DstLane, Sse41GetU32 (Src, 0));
  } else {
    SrcLane = (UINTN)((Imm >> 6) & 3);
    Sse41SetU32 (Dst, DstLane, Sse41GetU32 (Src, SrcLane));
  }
  for (n = 0; n < 4; n++) {
    if (((Imm >> n) & 1) != 0) {
      Sse41SetU32 (Dst, n, 0);
    }
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 42 - MPSADBW.
//
// imm8[1:0] selects one of the four 4-byte windows of the *source*, imm8[2]
// one of two windows of the *destination*; each of the eight 16-bit results
// is the sum of absolute differences of four consecutive destination bytes
// against that one fixed source window.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Mpsadbw (
  OUT UINT8         *Dst,
  IN CONST UINT8    *Src,
  IN UINT8           Imm
  )
{
  UINT8  A[16];
  UINTN  SrcOffset;
  UINTN  DstOffset;
  UINTN  j;
  UINTN  k;
  UINT32 Sum;

  //
  // The destination is read while the eight sums are written back, so keep a
  // private copy of the original operand (Bochs computes into a separate
  // "result" register for the same reason).
  //
  for (j = 0; j < 16; j++) {
    A[j] = Dst[j];
  }
  SrcOffset = (UINTN)(Imm & 3) * 4;
  DstOffset = (UINTN)((Imm >> 2) & 1) * 4;

  for (j = 0; j < 8; j++) {
    Sum = 0;
    for (k = 0; k < 4; k++) {
      INT32  X;
      INT32  Y;

      X = (INT32)A[DstOffset + j + k];
      Y = (INT32)Src[SrcOffset + k];
      Sum += (UINT32)((X > Y) ? (X - Y) : (Y - X));
    }
    Sse41SetU16 (Dst, j, (UINT16)Sum);
  }
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 08..0B - ROUNDPS / ROUNDPD / ROUNDSS / ROUNDSD.
//
// imm8[1:0] selects the rounding mode, imm8[2] says "use MXCSR.RC instead",
// imm8[3] suppresses the precision exception.  The packed forms replace the
// whole destination (they read only the source); the scalar forms replace
// element 0 only and preserve the rest of the destination.
// ---------------------------------------------------------------------------
//
STATIC
UINT32
Sse41RoundControl (
  IN  UINT8   Imm,
  IN  UINT32  Ctl
  )
{
  UINT32  Rc;

  if ((Imm & 0x4) != 0) {
    Rc = SSE41_FP_RC (Ctl);
  } else {
    Rc = (UINT32)(Imm & 0x3);
  }
  return Rc;
}

STATIC
VOID
Sse41RoundPs (
  OUT UINT8         *Dst,
  IN CONST UINT8    *Src,
  IN UINT8           Imm,
  IN UINT32          Ctl,
  IN OUT UINT32     *Flags
  )
{
  UINTN    n;
  UINT32   Rc;
  BOOLEAN  Suppress;
  BOOLEAN  Daz;

  Rc       = Sse41RoundControl (Imm, Ctl);
  Suppress = (BOOLEAN)((Imm & 0x8) != 0);
  Daz      = (BOOLEAN)((Ctl & SSE41_FP_DAZ) != 0);

  for (n = 0; n < 4; n++) {
    Sse41SetU32 (Dst, n,
      Sse41F32RoundToInt (Sse41GetU32 (Src, n), Rc, Suppress, Daz, Flags));
  }
}

STATIC
VOID
Sse41RoundPd (
  OUT UINT8         *Dst,
  IN CONST UINT8    *Src,
  IN UINT8           Imm,
  IN UINT32          Ctl,
  IN OUT UINT32     *Flags
  )
{
  UINTN    n;
  UINT32   Rc;
  BOOLEAN  Suppress;
  BOOLEAN  Daz;

  Rc       = Sse41RoundControl (Imm, Ctl);
  Suppress = (BOOLEAN)((Imm & 0x8) != 0);
  Daz      = (BOOLEAN)((Ctl & SSE41_FP_DAZ) != 0);

  for (n = 0; n < 2; n++) {
    Sse41SetU64 (Dst, n,
      Sse41F64RoundToInt (Sse41GetU64 (Src, n), Rc, Suppress, Daz, Flags));
  }
}

STATIC
VOID
Sse41RoundSs (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm,
  IN UINT32            Ctl,
  IN OUT UINT32       *Flags
  )
{
  UINT32   Rc;
  BOOLEAN  Suppress;
  BOOLEAN  Daz;

  Rc       = Sse41RoundControl (Imm, Ctl);
  Suppress = (BOOLEAN)((Imm & 0x8) != 0);
  Daz      = (BOOLEAN)((Ctl & SSE41_FP_DAZ) != 0);

  Sse41SetU32 (Dst, 0,
    Sse41F32RoundToInt (Sse41GetU32 (Src, 0), Rc, Suppress, Daz, Flags));
}

STATIC
VOID
Sse41RoundSd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm,
  IN UINT32            Ctl,
  IN OUT UINT32       *Flags
  )
{
  UINT32   Rc;
  BOOLEAN  Suppress;
  BOOLEAN  Daz;

  Rc       = Sse41RoundControl (Imm, Ctl);
  Suppress = (BOOLEAN)((Imm & 0x8) != 0);
  Daz      = (BOOLEAN)((Ctl & SSE41_FP_DAZ) != 0);

  Sse41SetU64 (Dst, 0,
    Sse41F64RoundToInt (Sse41GetU64 (Src, 0), Rc, Suppress, Daz, Flags));
}

//
// ---------------------------------------------------------------------------
// 66 0F 3A 40 / 41 - DPPS / DPPD.
//
// The high nibble of imm8 selects which products are computed (a cleared bit
// yields +0.0, and the multiply is not performed, so it raises no exception);
// the four products are then summed pairwise exactly as Bochs does
// ((p0+p1)+(p2+p3) with the operands commuted per lane, which is bit-identical
// for IEEE addition); finally the low nibble selects which destination lanes
// receive the broadcast sum and which are zeroed.
// ---------------------------------------------------------------------------
//
STATIC
VOID
Sse41Dpps (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm,
  IN UINT32            Ctl,
  IN OUT UINT32       *Flags
  )
{
  UINT32  P[4];
  UINT32  Q[4];
  UINTN   n;

  for (n = 0; n < 4; n++) {
    if (((Imm >> (4 + n)) & 1) != 0) {
      P[n] = Sse41F32Mul (Sse41GetU32 (Dst, n), Sse41GetU32 (Src, n), Ctl, Flags);
    } else {
      P[n] = 0;
    }
  }

  Q[0] = P[1];
  Q[1] = P[0];
  Q[2] = P[3];
  Q[3] = P[2];
  for (n = 0; n < 4; n++) {
    Q[n] = Sse41F32Add (Q[n], P[n], Ctl, Flags);
  }

  P[0] = Q[2];
  P[1] = Q[3];
  P[2] = Q[0];
  P[3] = Q[1];
  for (n = 0; n < 4; n++) {
    Q[n] = Sse41F32Add (Q[n], P[n], Ctl, Flags);
  }

  for (n = 0; n < 4; n++) {
    if (((Imm >> n) & 1) != 0) {
      Sse41SetU32 (Dst, n, Q[n]);
    } else {
      Sse41SetU32 (Dst, n, 0);
    }
  }
}

STATIC
VOID
Sse41Dppd (
  IN OUT UINT8        *Dst,
  IN CONST UINT8      *Src,
  IN UINT8             Imm,
  IN UINT32            Ctl,
  IN OUT UINT32       *Flags
  )
{
  UINT64  P[2];
  UINT64  Q[2];
  UINTN   n;

  for (n = 0; n < 2; n++) {
    if (((Imm >> (4 + n)) & 1) != 0) {
      P[n] = Sse41F64Mul (Sse41GetU64 (Dst, n), Sse41GetU64 (Src, n), Ctl, Flags);
    } else {
      P[n] = 0;
    }
  }

  Q[0] = P[0];
  Q[1] = P[1];
  P[0] = Q[1];
  P[1] = Q[0];
  for (n = 0; n < 2; n++) {
    Q[n] = Sse41F64Add (Q[n], P[n], Ctl, Flags);
  }

  for (n = 0; n < 2; n++) {
    if (((Imm >> n) & 1) != 0) {
      Sse41SetU64 (Dst, n, Q[n]);
    } else {
      Sse41SetU64 (Dst, n, 0);
    }
  }
}

#endif // EMULATOR_SSE41_H_
