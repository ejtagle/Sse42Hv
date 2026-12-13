/** @file
  Aggregation model for the PCMPxSTRx family (PCMPESTRI/PCMPESTRM/
  PCMPISTRI/PCMPISTRM, imm8 control byte).

  Deliberately free of EDK2 headers and of emulator state: the handler in
  Emulator.c and the differential test in scripts/pcmpxstr_diff.cc compile this
  same code, so the test measures the shipped algorithm instead of a copy of it.
  The includer provides UINT8/UINT16/UINT32/UINTN/INT32/BOOLEAN/TRUE/FALSE/BITn.

  The model is the SDM's, which is also what Bochs implements in
  bochs/cpu/sse_string.cc: every (A element, B element) pair is compared, then
  an aggregation step keeps or clears the per-B-element result bits using
  "data invalid" overrides for elements past the end of their string, and
  finally a polarity step is applied once to the whole 16-bit result.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef EMULATOR_PCMPXSTR_H_
#define EMULATOR_PCMPXSTR_H_

#define PCMPXSTR_MAX_ELEMENTS  16

//
// imm8 layout (SDM Vol. 2B 4.1): [0] element size, [1] signedness, [3:2]
// aggregation, [5:4] polarity, [6] index/mask select.
//
#define PCMPXSTR_UNIT_WORD     BIT0
#define PCMPXSTR_SIGNED        BIT1
#define PCMPXSTR_OP(Imm)       (((Imm) >> 2) & 0x3)
#define PCMPXSTR_POLARITY(Imm) (((Imm) >> 4) & 0x3)

#define PCMPXSTR_OP_EQUAL_ANY      0
#define PCMPXSTR_OP_RANGES         1
#define PCMPXSTR_OP_EQUAL_EACH     2
#define PCMPXSTR_OP_EQUAL_ORDERED  3

#define PCMPXSTR_POL_POSITIVE        0
#define PCMPXSTR_POL_NEGATIVE        1
#define PCMPXSTR_POL_MASKED_POSITIVE 2
#define PCMPXSTR_POL_MASKED_NEGATIVE 3

/**
  Number of elements in one operand for this imm8 (16 bytes or 8 words).
**/
STATIC
UINTN
PcmpxstrNumElements (
  IN UINT8  Imm
  )
{
  return (Imm & PCMPXSTR_UNIT_WORD) ? 8 : PCMPXSTR_MAX_ELEMENTS;
}

/**
  Element Index of Op, widened to INT32.

  The widening type matters: an unsigned word lane of 0x8000 or above must stay
  positive, so the value is taken through UINT16/INT16 into an INT32 and the
  comparison is done there.  Widening an *unsigned* word through INT16 (which
  the emulator used to do) makes every lane >= 0x8000 compare as negative, so a
  "ranges" comparison in unsigned word mode is silently wrong for those lanes.
**/
STATIC
INT32
PcmpxstrElement (
  IN CONST UINT8  *Op,
  IN UINTN         Index,
  IN UINTN         Width,
  IN BOOLEAN       Signed
  )
{
  if (Width == 1) {
    return Signed ? (INT32)(INT8)Op[Index] : (INT32)Op[Index];
  }
  {
    UINT16  Word = (UINT16)(Op[2 * Index] | ((UINT16)Op[2 * Index + 1] << 8));
    return Signed ? (INT32)(INT16)Word : (INT32)Word;
  }
}

/**
  Length of an implicit-length operand: the index of the first NUL element.

  The scan is per element, not per byte: word data such as L"AB" has a zero
  high byte in every lane and is not null-terminated.
**/
STATIC
UINTN
PcmpxstrImplicitLength (
  IN CONST UINT8  *Op,
  IN UINT8         Imm
  )
{
  UINTN  Width = (Imm & PCMPXSTR_UNIT_WORD) ? 2 : 1;
  UINTN  Max   = 16 / Width;
  UINTN  i;

  for (i = 0; i < Max; i++) {
    if (PcmpxstrElement (Op, i, Width, FALSE) == 0) {
      break;
    }
  }
  return i;
}

/**
  Explicit length for the *E* forms (EAX/EDX): |Length|, saturated to the
  element count.

  The length is a signed quantity - the SDM defines it as the absolute value,
  so EAX = -1 means one element, not 0xFFFFFFFF clamped to 16.  Linux's
  memchr/strlen style callers do pass negative lengths, and a lane count of 16
  instead of 1 changes both the result bits and SF/ZF.
**/
STATIC
UINTN
PcmpxstrExplicitLength (
  IN INT32  Length,
  IN UINT8  Imm
  )
{
  UINTN  Max = PcmpxstrNumElements (Imm);
  UINTN  Magnitude;

  if (Length < 0) {
    //
    // -Length would overflow at INT32_MIN; the saturation below makes the
    // distinction irrelevant, so clamp before negating.
    //
    Magnitude = (Length <= -(INT32)Max) ? Max : (UINTN)(-Length);
  } else {
    Magnitude = (UINTN)Length;
  }
  return (Magnitude > Max) ? Max : Magnitude;
}

/**
  Aggregate the comparison of two operands into IntRes2.

  @param[in] A      First operand (the XMM of the instruction's ModR/M reg).
  @param[in] B      Second operand (xmm/m128).
  @param[in] Imm    imm8 control byte.
  @param[in] LenA   Valid elements in A (0..PcmpxstrNumElements (Imm)).
  @param[in] LenB   Valid elements in B.

  @return IntRes2, 16 bits; the word forms only ever set bits 7:0.

  Equal-each and equal-ordered need the "data invalid" override from the SDM:
  a pair where *both* elements are past the end of their string is a MATCH for
  equal-each, and inside equal-ordered an out-of-range A element never fails the
  comparison.  Both fall out of comparing all element pairs and applying the
  override per pair, which is why this is a direct transcription of that rule
  rather than a loop bound: loop bounds cannot express "the result depends on
  which of the two operands ran out".
**/
STATIC
UINT16
PcmpxstrAggregate (
  IN CONST UINT8  *A,
  IN CONST UINT8  *B,
  IN UINT8         Imm,
  IN UINTN         LenA,
  IN UINTN         LenB
  )
{
  UINTN    Width  = (Imm & PCMPXSTR_UNIT_WORD) ? 2 : 1;
  BOOLEAN  Signed = (BOOLEAN)((Imm & PCMPXSTR_SIGNED) != 0);
  UINTN    Num    = 16 / Width;
  UINTN    Op     = PCMPXSTR_OP (Imm);
  UINTN    Pol    = PCMPXSTR_POLARITY (Imm);
  UINT16   Result = 0;
  UINTN    i;
  UINTN    j;
  UINTN    k;

  if (LenA > Num) {
    LenA = Num;
  }
  if (LenB > Num) {
    LenB = Num;
  }

  for (j = 0; j < Num; j++) {
    BOOLEAN  Match = FALSE;

    switch (Op) {
      case PCMPXSTR_OP_EQUAL_ANY:
        //
        // Bit j is set if B[j] equals any valid A element.  "Data invalid" on
        // either side clears the pair, so a B element past the end of its
        // string can never match.
        //
        // v37: B[j] is loop-invariant, so it is widened ONCE per j instead of
        // once per candidate A element.  This is the aggregate the SSE4.2
        // string routines actually run (equal-any/equal-each for strcmp-like
        // scans), and the inner scan already breaks on the first match - the
        // remaining redundancy was re-reading the same B element for every A
        // element.  Same comparison, same result, fewer emulated instructions.
        //
        if (j < LenB) {
          INT32  BValue = PcmpxstrElement (B, j, Width, Signed);

          for (i = 0; (i < Num) && (i < LenA); i++) {
            if (PcmpxstrElement (A, i, Width, Signed) == BValue) {
              Match = TRUE;
              break;
            }
          }
        }
        break;

      case PCMPXSTR_OP_RANGES:
        //
        // A holds [low, high] pairs; bit j is set if B[j] falls inside any of
        // them.  Both bounds must be valid, which is what the i+1 test adds.
        //
        // v37: B[j] is widened once per j (it does not depend on the pair).
        //
        if (j < LenB) {
          INT32  BValue = PcmpxstrElement (B, j, Width, Signed);

          for (i = 0; i + 1 < Num; i += 2) {
            INT32  Low;
            INT32  High;

            if (i + 1 >= LenA) {
              break;
            }
            Low   = PcmpxstrElement (A, i, Width, Signed);
            High  = PcmpxstrElement (A, i + 1, Width, Signed);
            if ((BValue >= Low) && (BValue <= High)) {
              Match = TRUE;
              break;
            }
          }
        }
        break;

      case PCMPXSTR_OP_EQUAL_EACH:
        //
        // Element-by-element equality, with the SDM override: when element j
        // of A is invalid the pair matches if and only if element j of B is
        // also invalid.  Hence two strings that are equal and shorter than the
        // operand set every bit from their common end to bit 15.
        //
        if (j >= LenA) {
          Match = (BOOLEAN)(j >= LenB);
        } else if (j < LenB) {
          Match = (BOOLEAN)(PcmpxstrElement (A, j, Width, Signed) ==
                            PcmpxstrElement (B, j, Width, Signed));
        }
        break;

      case PCMPXSTR_OP_EQUAL_ORDERED:
        //
        // B[j..] starts with A.  The window is truncated at the end of the
        // operand, so a pattern longer than the remaining window is compared
        // over the elements that exist (hardware scans B to its end; requiring
        // j + LenA <= LenB drops those tail matches).  Inside the window an
        // out-of-range A element is skipped (override = match), while an
        // out-of-range B element fails the comparison.
        //
        Match = TRUE;
        for (i = 0, k = j; (i < Num - j) && (k < Num); i++, k++) {
          if (i >= LenA) {
            continue;
          }
          if (k >= LenB) {
            Match = FALSE;
            break;
          }
          if (PcmpxstrElement (A, i, Width, Signed) !=
              PcmpxstrElement (B, k, Width, Signed)) {
            Match = FALSE;
            break;
          }
        }
        break;

      default:
        break;
    }

    if (Match) {
      Result |= (UINT16)(1u << j);
    }
  }

  //
  // Polarity, applied once to the aggregate.  Negative flips exactly the
  // elements the operand has: 8 bits in word mode, not all 16 - IntRes2 is
  // architecturally 8 bits wide for word data, and a 16-bit flip sets bits the
  // SDM says are zero (PCMPISTRM then stores them, 0xFFFF instead of 0x00FF).
  // Masked negative flips only the bits of *valid* B elements, leaving the
  // bits beyond LenB exactly as the aggregation left them.
  //
  // v46 (audit) CONSUMER WARNING: the value returned here is this emulator's
  // INTERNAL aggregate for the instructions it implements (PCMPISTRI/PCMPESTRI,
  // and the mask register for PCMPISTRM/PCMPESTRM).  In word mode the upper 8
  // bits of the returned UINT16 are always zero.  It is NOT the SDM's 16-bit
  // IntRes2 register: a future PCMPxSTRM-style consumer that needs the
  // architectural register must apply the SDM's own width/zeroing and
  // polarity rules rather than reuse this 8-bit word result as if it were the
  // full 16-bit value.  The current mask-store consumers are silicon-verified
  // with this width; do not widen the flip above without re-running them.
  //
  switch (Pol) {
    case PCMPXSTR_POL_NEGATIVE:
      Result ^= (UINT16)((Num == 8) ? 0x00FF : 0xFFFF);
      break;

    case PCMPXSTR_POL_MASKED_NEGATIVE:
      for (j = 0; (j < Num) && (j < LenB); j++) {
        Result ^= (UINT16)(1u << j);
      }
      break;

    default:
      break;
  }

  return Result;
}

#endif
