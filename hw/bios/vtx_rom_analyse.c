/** @file
  VT-x auto-enable, milestone 1: the ROM analyser.  See vtx_rom_analyse.h.

  This file is the whole analysis: AMIBIOS8 container + part chain + LH5, the
  MSR-0x3A writer/token derivation, the CMOS checksum derivation, and the
  Award/Phoenix 6.00PG container + F-segment item parser.  It is freestanding:
  no libc, no allocation, no recursion.

  EVERYTHING BELOW IS A PATTERN, NOT A TABLE
  ------------------------------------------
  There is no per-version token, no per-version offset and no per-board
  constant in this file.  What is matched is *code shape*:

    * "AMIBIOSC" + a backwards part chain (docs/ASUS_AMI_MSR3A_VTX_TRACE.md
      section 14.3);
    * in the decoded SLAB: `mov ecx,0x3A` ... `and al,0xF9` ...
      `mov ax,<imm16>` `lcall <setup reader>` ... `or al,1` `wrmsr`
      (section 14.5 B/C).  Neither the token nor the setup-reader entry is
      hard-coded: the token is the immediate in front of the call, and the
      callee is whatever that call targets (it moves between builds: 0x8F08 in
      1101, 0x8EE8 in 0604-1001, 0x9018 in 0503/0602, 0x9188 in 0304-0403);
    * a second, wider token read through the SAME setup-reader entry and
      consumed byte-wise (`cmp al,r8` then an equality branch) in its basic
      block - the width cross-check of section 17.4;
    * the RUN_CSEG decoder arithmetic `and bx,0FFFh` / `shr bx,3` /
      `shr dx,0Ch` / `div bx` (section 17.4);
    * the extended-bank reader `cmp al,0x80` / `jae` / `sub al,0x80` and the
      `out 0x72` / `out 0x73` primitives (section 17.4 "Bank evidence");
    * the checksum writer `pushal; mov cx,0x1E; mov si,0x10` whose bound comes
      from `mov cx,cs:[Vw]`, plus the exclusion table at the located site
      (docs/CMOS_TOGGLE_DESIGN.md sections 2.2-2.3);
    * Award: the LZH member table (section 4), the CMOS checksum loop(s) and
      their store sequences (docs/CMOS_TOGGLE_DESIGN.md section 3.1), and the
      25-byte ItemAward records in `_ITEM.BIN` or an embedded F-segment page
      table (docs/AWARD_PHOENIX_VTX_TRACE.md section 6.1);

  The one thing this module may NOT do is read hw/bios/known-boards.json; that
  file is a test-only cross-check, so a ROM not in it still gets a full answer
  (labelled as derived, not confirmed) and a disagreement is a test failure.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "vtx_rom_analyse.h"

//
// ---------------------------------------------------------------------------
// 0. Small freestanding helpers
// ---------------------------------------------------------------------------
//

STATIC
VOID
VtxZero (
  OUT VOID   *Buffer,
  IN  UINTN  Size
  )
{
  UINT8  *Bytes;
  UINTN  Index;

  Bytes = (UINT8 *)Buffer;
  for (Index = 0; Index < Size; Index++) {
    Bytes[Index] = 0;
  }
}

STATIC
BOOLEAN
VtxEqual (
  IN CONST UINT8  *A,
  IN CONST UINT8  *B,
  IN UINTN        Size
  )
{
  UINTN  Index;

  for (Index = 0; Index < Size; Index++) {
    if (A[Index] != B[Index]) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
UINT32
VtxTextLen (
  IN CONST CHAR8  *Text
  )
{
  UINT32  Len;

  Len = 0;
  while (Text[Len] != 0) {
    Len++;
  }
  return Len;
}

STATIC
UINT16
VtxLe16 (
  IN CONST UINT8  *P
  )
{
  return (UINT16)((UINT16)P[0] | ((UINT16)P[1] << 8));
}

STATIC
UINT32
VtxLe32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] |
         ((UINT32)P[1] << 8) |
         ((UINT32)P[2] << 16) |
         ((UINT32)P[3] << 24);
}

//
// First occurrence of Needle in Hay[From..To), or VTX_OFFSET_NONE.
//
STATIC
UINT32
VtxFind (
  IN CONST UINT8  *Hay,
  IN UINT32       HayLen,
  IN CONST UINT8  *Needle,
  IN UINT32       NeedleLen,
  IN UINT32       From,
  IN UINT32       To
  )
{
  UINT32  Index;

  if (To > HayLen) {
    To = HayLen;
  }
  if ((NeedleLen == 0) || (From > To) || (NeedleLen > (To - From))) {
    return VTX_OFFSET_NONE;
  }
  for (Index = From; (Index + NeedleLen) <= To; Index++) {
    if ((Hay[Index] == Needle[0]) && VtxEqual (Hay + Index, Needle, NeedleLen)) {
      return Index;
    }
  }
  return VTX_OFFSET_NONE;
}

//
// Last occurrence of Needle starting in Hay[From..To), or VTX_OFFSET_NONE.
//
STATIC
UINT32
VtxRFind (
  IN CONST UINT8  *Hay,
  IN UINT32       From,
  IN UINT32       To,
  IN CONST UINT8  *Needle,
  IN UINT32       NeedleLen
  )
{
  UINT32  Index;

  if ((NeedleLen == 0) || (To < NeedleLen)) {
    return VTX_OFFSET_NONE;
  }
  Index = To - NeedleLen;
  for (;;) {
    if (Index < From) {
      return VTX_OFFSET_NONE;
    }
    if ((Hay[Index] == Needle[0]) && VtxEqual (Hay + Index, Needle, NeedleLen)) {
      return Index;
    }
    if (Index == 0) {
      return VTX_OFFSET_NONE;
    }
    Index--;
  }
}

STATIC
CONST UINT8 *
VtxFindText (
  IN CONST UINT8  *Hay,
  IN UINT32       HayLen,
  IN CONST CHAR8  *Needle
  )
{
  UINT32  At;

  At = VtxFind (Hay, HayLen, (CONST UINT8 *)Needle, VtxTextLen (Needle), 0, HayLen);
  if (At == VTX_OFFSET_NONE) {
    return NULL;
  }
  return Hay + At;
}

STATIC
BOOLEAN
VtxHasText (
  IN CONST UINT8  *Hay,
  IN UINT32       HayLen,
  IN CONST CHAR8  *Needle
  )
{
  return (BOOLEAN)(VtxFindText (Hay, HayLen, Needle) != NULL);
}

//
// Copy a byte run into a fixed NUL-terminated field, truncating.
//
STATIC
VOID
VtxSetText (
  OUT CHAR8        *Dst,
  IN  UINTN        DstSize,
  IN  CONST UINT8  *Src,
  IN  UINTN        SrcLen
  )
{
  UINTN  Index;

  if (DstSize == 0) {
    return;
  }
  for (Index = 0; ((Index + 1) < DstSize) && (Index < SrcLen) && (Src[Index] != 0); Index++) {
    Dst[Index] = (CHAR8)Src[Index];
  }
  Dst[Index] = 0;
}

/**
  Case-insensitive equality for the item-title grammar (ASCII only; no locale).
**/
STATIC
BOOLEAN
VtxEqualsNoCase (
  IN CONST UINT8  *A,
  IN CONST UINT8  *B,
  IN UINT32       Len
  )
{
  UINT32  Index;
  UINT8   Ca;
  UINT8   Cb;

  for (Index = 0; Index < Len; Index++) {
    Ca = A[Index];
    Cb = B[Index];
    if ((Ca >= 'A') && (Ca <= 'Z')) {
      Ca = (UINT8)(Ca - 'A' + 'a');
    }
    if ((Cb >= 'A') && (Cb <= 'Z')) {
      Cb = (UINT8)(Cb - 'A' + 'a');
    }
    if (Ca != Cb) {
      return FALSE;
    }
  }
  return TRUE;
}

/**
  Is Body the vendor-neutral body of the virtualization item title?

  This is the part after any optional vendor prefix, and it is the exact
  vocabulary the corpus carries: `Virtualization Technology`,
  `Virtualization Tech`, `Vanderpool Technology`, `Vanderpool` and `VT`.  The
  body is matched whole, so a help sentence that contains the phrase is not a
  title.
**/
STATIC
BOOLEAN
VtxTitleBodyIsVtx (
  IN CONST UINT8  *Text,
  IN UINT32       Body
  )
{
  if ((Body == 25) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Virtualization Technology", 25))
  {
    return TRUE;
  }
  if ((Body == 19) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Virtualization Tech", 19))
  {
    return TRUE;
  }
  if ((Body == 21) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Vanderpool Technology", 21))
  {
    return TRUE;
  }
  if ((Body == 10) && VtxEqualsNoCase (Text, (CONST UINT8 *)"Vanderpool", 10)) {
    return TRUE;
  }
  if ((Body == 2) && VtxEqualsNoCase (Text, (CONST UINT8 *)"VT", 2)) {
    return TRUE;
  }
  return FALSE;
}

/**
  Does one complete string name the VT-x setup item?

  The grammar, read from what the corpus actually carries, is:

    [ "Intel(R) " | "Intel " ] ( "Virtualization Technology"
                               | "Virtualization Tech"
                               | "Vanderpool Technology"
                               | "Vanderpool"
                               | "VT" )
    optionally followed by trailing spaces and sentence punctuation (. , : ;)

  ...compared case-insensitively.  The corpus spellings this accepts are
  `Intel(R) Virtualization Tech` (ASUS/Biostar), `Intel(R) Virtualization tech.`
  (ASRock), `Intel Virtualization Technology` (ECS) and `Vanderpool Technology`
  (P5K).  `Intel VT` is Intel's own abbreviation for the same feature and is the
  title ECS/ACER's AMI builds carry; it is matched as a whole title, so the
  adjacent `Intel VT-d` item (directed I/O, a different MSR) does not match.

  Why this cannot match help text or another language:
    * the whole NUL-terminated string must match: the help strings in the same
      parts start "When enabled, a VMM..." and only contain the phrase in the
      middle, so they fail;
    * the body is English and exact after the optional vendor prefix; a
      translated title (`Virtualisierungstechnik`, `Virtualisation`, ...) does
      not contain these words and fails;
    * a bare "Virtualization" is not a title: the Technology/Tech word is
      required.
  A match is therefore an item title, not a substring of a sentence.
**/
STATIC
BOOLEAN
VtxTitleIsVtx (
  IN CONST UINT8  *Text,
  IN UINT32       Len
  )
{
  UINT32  Body;
  UINT32  At;

  //
  // Trim trailing spaces and sentence punctuation.  ASRock writes
  // "Intel(R) Virtualization tech." - the period belongs to the label, not to
  // the item name.
  //
  while (Len != 0) {
    UINT8  Last;

    Last = Text[Len - 1];
    if ((Last == ' ') || (Last == '\t') || (Last == '.') || (Last == ',') ||
        (Last == ':') || (Last == ';'))
    {
      Len--;
    } else {
      break;
    }
  }
  if (Len == 0) {
    return FALSE;
  }

  At = 0;
  if ((Len >= 9) && VtxEqualsNoCase (Text, (CONST UINT8 *)"Intel(R) ", 9)) {
    At = 9;
  } else if ((Len >= 6) && VtxEqualsNoCase (Text, (CONST UINT8 *)"Intel ", 6)) {
    At = 6;
  }
  Body = Len - At;
  if (VtxTitleBodyIsVtx (Text + At, Body)) {
    return TRUE;
  }

  //
  // AMD's vocabulary.  Three spellings are measured in the K8/K10 corpus:
  //
  //   `AMD Virtualization`           Award 6.00PG on the ASUS M2A-VM and
  //                                  Crosshair (the string precedes the help
  //                                  sentence "Enabling processor
  //                                  virtualization ...");
  //   `Secure Virtual Machine Mode`  AMI on the ASUS M3A32-MVP Deluxe (its help
  //                                  string is "Enable/Disable\rSecure Virtual
  //                                  Machine\rMode (SVM)", a different string);
  //   `SVM Mode` / `SVM`             the short form some AMI AMD builds use.
  //
  // The AMD title is not "Virtualization Technology": on these boards that
  // phrase belongs to the Intel item (or to the help text), so it is not
  // accepted bare.  Whole-string matching is what keeps the help sentence out.
  //
  if ((At == 0) && (Len >= 4) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"AMD ", 4))
  {
    UINT32  AmdBody;

    AmdBody = Len - 4;
    if ((AmdBody == 14) &&
        VtxEqualsNoCase (Text + 4, (CONST UINT8 *)"Virtualization", 14))
    {
      return TRUE;
    }
    if ((AmdBody == 29) &&
        VtxEqualsNoCase (Text + 4, (CONST UINT8 *)"Virtualization Technology", 25))
    {
      return TRUE;
    }
    if (((AmdBody == 8) && VtxEqualsNoCase (Text + 4, (CONST UINT8 *)"SVM Mode", 8)) ||
        ((AmdBody == 3) && VtxEqualsNoCase (Text + 4, (CONST UINT8 *)"SVM", 3)))
    {
      return TRUE;
    }
  }
  if ((Body == 27) &&
      VtxEqualsNoCase (Text + At, (CONST UINT8 *)"Secure Virtual Machine Mode", 27))
  {
    return TRUE;
  }
  if ((Body == 22) &&
      VtxEqualsNoCase (Text + At, (CONST UINT8 *)"Secure Virtual Machine", 22))
  {
    return TRUE;
  }
  if ((Body == 8) && VtxEqualsNoCase (Text + At, (CONST UINT8 *)"SVM Mode", 8)) {
    return TRUE;
  }
  if ((Body == 3) && VtxEqualsNoCase (Text + At, (CONST UINT8 *)"SVM", 3)) {
    return TRUE;
  }
  return FALSE;
}

/**
  Does one complete string name an AMD SVM setup item?

  The measured spellings are `AMD Virtualization` (Award 6.00PG on the ASUS
  M2A-VM and Crosshair), `Secure Virtual Machine Mode` (AMI on the M3A32-MVP
  Deluxe) and the short `SVM Mode` / `SVM`.  The grammar is whole-string, so
  the help sentences that contain these words are not titles.
**/
STATIC
BOOLEAN
VtxTitleIsAmd (
  IN CONST UINT8  *Text,
  IN UINT32       Len
  )
{
  UINT32  At;
  UINT32  Body;

  while (Len != 0) {
    UINT8  Last;

    Last = Text[Len - 1];
    if ((Last == ' ') || (Last == '\t') || (Last == '.') || (Last == ',') ||
        (Last == ':') || (Last == ';'))
    {
      Len--;
    } else {
      break;
    }
  }
  if (Len == 0) {
    return FALSE;
  }

  At = 0;
  if ((Len >= 4) && VtxEqualsNoCase (Text, (CONST UINT8 *)"AMD ", 4)) {
    At   = 4;
    Body = Len - 4;
    if ((Body == 14) &&
        VtxEqualsNoCase (Text + At, (CONST UINT8 *)"Virtualization", 14))
    {
      return TRUE;
    }
    if ((Body == 29) &&
        VtxEqualsNoCase (Text + At, (CONST UINT8 *)"Virtualization Technology", 25))
    {
      return TRUE;
    }
    if (((Body == 8) && VtxEqualsNoCase (Text + At, (CONST UINT8 *)"SVM Mode", 8)) ||
        ((Body == 3) && VtxEqualsNoCase (Text + At, (CONST UINT8 *)"SVM", 3)))
    {
      return TRUE;
    }
    return FALSE;
  }
  Body = Len;
  if ((Body == 27) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Secure Virtual Machine Mode", 27))
  {
    return TRUE;
  }
  if ((Body == 22) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Secure Virtual Machine", 22))
  {
    return TRUE;
  }
  if ((Body == 8) && VtxEqualsNoCase (Text, (CONST UINT8 *)"SVM Mode", 8)) {
    return TRUE;
  }
  if ((Body == 3) && VtxEqualsNoCase (Text, (CONST UINT8 *)"SVM", 3)) {
    return TRUE;
  }
  return FALSE;
}

/**
  Find the next complete, NUL-terminated string that is an AMD SVM item title.
**/
STATIC
BOOLEAN
VtxFindAmdTitleString (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  IN  UINT32       From,
  OUT UINT32       *FoundAt
  )
{
  UINT32  At;
  UINT32  End;

  At = From;
  while (At < Size) {
    if ((At != 0) && (Data[At - 1] != 0)) {
      At++;
      continue;
    }
    End = At;
    while ((End < Size) && (Data[End] != 0)) {
      End++;
    }
    if (End >= Size) {
      return FALSE;
    }
    if ((End > At) && VtxTitleIsAmd (Data + At, End - At)) {
      *FoundAt = At;
      return TRUE;
    }
    At = End + 1;
  }
  return FALSE;
}

/**
  Find the next complete, NUL-terminated string that is the VT-x item title.

  The string boundary is the structure that does the filtering: a title starts
  at offset 0 or after a NUL and ends at the next NUL, and the whole of it must
  satisfy VtxTitleIsVtx.  A phrase inside a longer help string is therefore
  never a candidate.
**/
STATIC
BOOLEAN
VtxFindTitleString (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  IN  UINT32       From,
  OUT UINT32       *FoundAt
  )
{
  UINT32  At;
  UINT32  End;

  At = From;
  while (At < Size) {
    if ((At != 0) && (Data[At - 1] != 0)) {
      At++;
      continue;
    }
    End = At;
    while ((End < Size) && (Data[End] != 0)) {
      End++;
    }
    if (End >= Size) {
      return FALSE;                // an unterminated run cannot be a title
    }
    if ((End > At) && VtxTitleIsVtx (Data + At, End - At)) {
      *FoundAt = At;
      return TRUE;
    }
    At = End;
    At++;                          // continue after this string's NUL
  }
  return FALSE;
}

/**
  Does one complete string name the virtualization item with no vendor prefix?

  The Award 6.00PG builds on Gigabyte's AMD boards title the SVM item
  `Virtualization Technology` - the Intel spelling, with no AMD word in it:
  `_EN_CODE.BIN` carries the same string pool for either silicon.  It is not
  AMD identity by itself and this test is not used as identity: it is only
  consulted by AmdApplyAward, i.e. after a `VM_CR` writer on MSR 0xC0010114 has
  already been proved from the image's own code.  The writer is the evidence;
  this title is corroboration.

  Only the two `Virtualization Tech*` bodies and the single-word
  `Virtualization` label qualify, unprefixed.  The short forms ("VT",
  "Vanderpool") and the vendor-prefixed spellings are not this rule: a
  two-letter string is too weak to corroborate a field that decides whether the
  item is reported visible.
**/
STATIC
BOOLEAN
VtxTitleIsGenericVtx (
  IN CONST UINT8  *Text,
  IN UINT32       Len
  )
{
  while (Len != 0) {
    UINT8  Last;

    Last = Text[Len - 1];
    if ((Last == ' ') || (Last == '\t') || (Last == '.') || (Last == ',') ||
        (Last == ':') || (Last == ';'))
    {
      Len--;
    } else {
      break;
    }
  }
  if ((Len == 25) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Virtualization Technology", 25))
  {
    return TRUE;
  }
  if ((Len == 19) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Virtualization Tech", 19))
  {
    return TRUE;
  }
  //
  // The Gigabyte K8/K10 builds title the AMD item with the single word
  // `Virtualization`, and put `Hardware assisted Virtualization Technology
  // which help improve...` in the *help* string.  The label is a complete,
  // NUL-terminated string and the help sentence is a different one, so
  // whole-string equality keeps them apart; the help sentence is 120+ bytes
  // and can never match a 14-byte comparison.
  //
  if ((Len == 14) &&
      VtxEqualsNoCase (Text, (CONST UINT8 *)"Virtualization", 14))
  {
    return TRUE;
  }
  return FALSE;
}

/**
  Find the next complete, NUL-terminated string that is the generic (unprefixed)
  virtualization item title.
**/
STATIC
BOOLEAN
VtxFindGenericTitleString (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  IN  UINT32       From,
  OUT UINT32       *FoundAt
  )
{
  UINT32  At;
  UINT32  End;

  At = From;
  while (At < Size) {
    if ((At != 0) && (Data[At - 1] != 0)) {
      At++;
      continue;
    }
    End = At;
    while ((End < Size) && (Data[End] != 0)) {
      End++;
    }
    if (End >= Size) {
      return FALSE;
    }
    if ((End > At) && VtxTitleIsGenericVtx (Data + At, End - At)) {
      *FoundAt = At;
      return TRUE;
    }
    At = End;
    At++;
  }
  return FALSE;
}

STATIC
UINT8
VtxLowestBit (
  IN UINT16  Mask
  )
{
  UINT8  Bit;

  if (Mask == 0) {
    return 0;
  }
  for (Bit = 0; Bit < 16; Bit++) {
    if ((Mask & (UINT16)(1u << Bit)) != 0) {
      return Bit;
    }
  }
  return 0;
}

//
// Number of contiguous one bits starting at Bit (0 when the mask is not a
// contiguous field, e.g. 0x0005).
//
STATIC
UINT8
VtxFieldWidth (
  IN UINT16  Mask,
  IN UINT8   Bit
  )
{
  UINT8  Width;

  Width = 0;
  while ((Bit + Width) < 16) {
    if ((Mask & (UINT16)(1u << (Bit + Width))) == 0) {
      break;
    }
    Width++;
  }
  return Width;
}

STATIC
BOOLEAN
VtxIsPrint (
  IN UINT8  C
  )
{
  return (BOOLEAN)((C >= 0x20) && (C < 0x7F));
}

//
// ---------------------------------------------------------------------------
// 1. LH5 ("-lh5-", LZHUFF5) decoder
//
// A from-scratch C port of tools/bios/lh5.py, which is itself a from-scratch
// Python port of LHA's decoder.  The two pitfalls that make a naive port
// silently wrong are carried across deliberately:
//
//   * the bit buffer is a 16-bit LEFT-shifting register fed MSB-first from the
//     next input byte (Lh5FillBuf), not a conventional LSB-first reader;
//   * Lh5MakeTable's walk starts in the first-level table and continues into
//     the Left[]/Right[] tree arrays - writing the leaf into Table[]
//     unconditionally corrupts the first entry exactly as the Python note says.
//
// The Kraft sum test (total & 0xFFFF) != 0 is the only reliable "not LH5"
// signal and is what rejects the known false part entry at 0xB9308 in the
// 0802+ images.
//
// tools/bios/test_vtx_analyser.py decodes every part of every ROM with both
// implementations and requires the bytes to be identical; that differential
// test, not this comment, is why the port is trusted.
// ---------------------------------------------------------------------------
//

typedef enum {
  VTX_LH5_OK = 0,
  VTX_LH5_ERR_KRAFT,          ///< table lengths are not a valid prefix code
  VTX_LH5_ERR_BITLEN,         ///< a code length > 16
  VTX_LH5_ERR_TABLE_INDEX,    ///< a table index outside the table
  VTX_LH5_ERR_TREE,           ///< the Left[]/Right[] pool overflowed
  VTX_LH5_ERR_SYMBOL,         ///< a c_len run overran the array
  VTX_LH5_ERR_WINDOW,         ///< a match offset outside the 8 KiB window
  VTX_LH5_ERR_NO_SPACE,       ///< the decoded size does not fit the caller buffer
  VTX_LH5_ERR_STALLED         ///< a zero block-length cannot make progress
} VTX_LH5_STATUS;

//
// Fill the 16-bit bit buffer with N more bits (N <= 16).  Reading past the end
// of the stream yields zero bits, exactly as the Python decoder does: the
// dictionary is zero-initialised, so a stream may legitimately reference
// "negative" output positions.
//
STATIC
VOID
Lh5FillBuf (
  IN OUT VTX_LH5_STATE  *S,
  IN UINT32             N
  )
{
  UINT32  Feed;

  while (N > S->BitCount) {
    N          -= S->BitCount;
    Feed        = (UINT32)S->SubBitBuf >> (8 - S->BitCount);
    S->BitBuf   = (UINT16)(((UINT32)S->BitBuf << S->BitCount) + Feed);
    if (S->Pos < S->SrcLen) {
      S->SubBitBuf = S->Src[S->Pos];
      S->Pos++;
    } else {
      S->SubBitBuf = 0;
    }
    S->BitCount = 8;
  }
  S->BitCount -= (UINT8)N;
  Feed         = (UINT32)S->SubBitBuf >> (8 - N);
  S->BitBuf    = (UINT16)(((UINT32)S->BitBuf << N) + Feed);
  S->SubBitBuf = (UINT8)(((UINT32)S->SubBitBuf << N) & 0xFFu);
}

STATIC
UINT32
Lh5GetBits (
  IN OUT VTX_LH5_STATE  *S,
  IN UINT32             N
  )
{
  UINT32  Value;

  Value = (UINT32)S->BitBuf >> (16 - N);
  Lh5FillBuf (S, N);
  return Value;
}

STATIC
UINT32
Lh5PeekBits (
  IN CONST VTX_LH5_STATE  *S,
  IN UINT32               N
  )
{
  return (UINT32)S->BitBuf >> (16 - N);
}

STATIC
VOID
Lh5Fill (
  OUT UINT16  *Table,
  IN UINT32   Entries,
  IN UINT16   Value
  )
{
  UINT32  Index;

  for (Index = 0; Index < Entries; Index++) {
    Table[Index] = Value;
  }
}

//
// Build a decode table from a canonical code-length array.
//
STATIC
VTX_LH5_STATUS
Lh5MakeTable (
  IN  UINT32        NChar,
  IN  CONST UINT16  *BitLen,
  IN  UINT32        TableBits,
  OUT UINT16        *Table,
  IN  UINT32        TableLen,
  IN OUT UINT16     *Left,
  IN OUT UINT16     *Right
  )
{
  UINT32  Count[17];
  UINT32  Weight[17];
  UINT32  Start[17];
  UINT32  Avail;
  UINT32  Total;
  UINT32  Index;
  UINT32  Symbol;
  UINT32  Len;
  UINT32  M;
  UINT32  Limit;
  UINT32  Length;
  UINT32  SlotKind;   // 0 = Table, 1 = Left, 2 = Right
  UINT32  Slot;
  UINT32  Step;

  if ((TableBits == 0) || (TableBits > 15) || (NChar == 0)) {
    return VTX_LH5_ERR_TABLE_INDEX;
  }

  for (Index = 0; Index < 17; Index++) {
    Count[Index]  = 0;
    Weight[Index] = (Index == 0) ? 0 : (1u << (16 - Index));
  }
  for (Index = 0; Index < NChar; Index++) {
    if (BitLen[Index] > 16) {
      return VTX_LH5_ERR_BITLEN;
    }
    Count[BitLen[Index]]++;
  }

  Total = 0;
  for (Index = 1; Index <= 16; Index++) {
    Start[Index] = Total;
    Total       += Weight[Index] * Count[Index];
  }
  if ((Total & 0xFFFFu) != 0) {
    return VTX_LH5_ERR_KRAFT;
  }

  M = 16 - TableBits;
  for (Index = 1; Index <= TableBits; Index++) {
    Start[Index]  >>= M;
    Weight[Index] >>= M;
  }

  Limit = Start[TableBits + 1] >> M;
  if (Limit != 0) {
    for (Index = Limit; Index < TableLen; Index++) {
      Table[Index] = 0;
    }
  }

  Avail = NChar;
  for (Symbol = 0; Symbol < NChar; Symbol++) {
    Len = BitLen[Symbol];
    if (Len == 0) {
      continue;
    }
    Length = Start[Len] + Weight[Len];
    if (Len <= TableBits) {
      if (Length > TableLen) {
        Length = TableLen;
      }
      if (Start[Len] > TableLen) {
        return VTX_LH5_ERR_TABLE_INDEX;
      }
      for (Index = Start[Len]; Index < Length; Index++) {
        Table[Index] = (UINT16)Symbol;
      }
    } else {
      Index = Start[Len];
      if ((Index >> M) >= TableLen) {
        return VTX_LH5_ERR_TABLE_INDEX;
      }
      SlotKind = 0;
      Slot     = Index >> M;
      Index  <<= TableBits;
      //
      // Python's loop is `n = k - tablebits; while True: n -= 1; if n < 0
      // break; ...` - exactly (k - tablebits) iterations.
      //
      for (Step = 0; Step < (Len - TableBits); Step++) {
        if (SlotKind == 0) {
          if (Slot >= TableLen) {
            return VTX_LH5_ERR_TABLE_INDEX;
          }
          if (Table[Slot] == 0) {
            if (Avail >= VTX_LH5_TREE) {
              return VTX_LH5_ERR_TREE;
            }
            Left[Avail]  = 0;
            Right[Avail] = 0;
            Table[Slot]  = (UINT16)Avail;
            Avail++;
          }
          Slot = Table[Slot];
        } else if (SlotKind == 1) {
          if (Left[Slot] == 0) {
            if (Avail >= VTX_LH5_TREE) {
              return VTX_LH5_ERR_TREE;
            }
            Left[Avail]  = 0;
            Right[Avail] = 0;
            Left[Slot]   = (UINT16)Avail;
            Avail++;
          }
          Slot = Left[Slot];
        } else {
          if (Right[Slot] == 0) {
            if (Avail >= VTX_LH5_TREE) {
              return VTX_LH5_ERR_TREE;
            }
            Left[Avail]  = 0;
            Right[Avail] = 0;
            Right[Slot]  = (UINT16)Avail;
            Avail++;
          }
          Slot = Right[Slot];
        }
        SlotKind = ((Index & 0x8000u) != 0) ? 2 : 1;
        Index    = (Index << 1) & 0xFFFFu;
      }
      if (SlotKind == 0) {
        if (Slot >= TableLen) {
          return VTX_LH5_ERR_TABLE_INDEX;
        }
        Table[Slot] = (UINT16)Symbol;
      } else if (SlotKind == 1) {
        Left[Slot] = (UINT16)Symbol;
      } else {
        Right[Slot] = (UINT16)Symbol;
      }
    }
    Start[Len] = Length;
  }

  return VTX_LH5_OK;
}

//
// read_pt_len(nn, nbit, i_special)
//
STATIC
VTX_LH5_STATUS
Lh5ReadPtLen (
  IN OUT VTX_LH5_STATE  *S,
  IN UINT32             Nn,
  IN UINT32             NBit,
  IN INT32              ISpecial
  )
{
  UINT32  N;
  UINT32  I;
  UINT32  C;
  UINT32  Mask;
  UINT32  Special;

  Special = (UINT32)ISpecial;
  N       = Lh5GetBits (S, NBit);
  if (N == 0) {
    C = Lh5GetBits (S, NBit);
    Lh5Fill (S->PtLen, Nn, 0);
    Lh5Fill (S->PtTable, VTX_LH5_PT_TABLE, (UINT16)C);
    return VTX_LH5_OK;
  }

  I = 0;
  while (I < ((N < VTX_LH5_PT_LEN) ? N : VTX_LH5_PT_LEN)) {
    C = Lh5PeekBits (S, 3);
    if (C != 7) {
      Lh5FillBuf (S, 3);
    } else {
      Mask = 1u << (16 - 4);
      while (((S->BitBuf & Mask) != 0) && (Mask != 0)) {
        Mask >>= 1;
        C++;
      }
      Lh5FillBuf (S, C - 3);
    }
    S->PtLen[I] = (UINT16)C;
    I++;
    if (I == Special) {
      C = Lh5GetBits (S, 2);
      while ((C > 0) && (I < VTX_LH5_PT_LEN)) {
        S->PtLen[I] = 0;
        I++;
        C--;
      }
    }
  }
  while (I < Nn) {
    S->PtLen[I] = 0;
    I++;
  }
  return Lh5MakeTable (Nn, S->PtLen, 8, S->PtTable, VTX_LH5_PT_TABLE, S->Left, S->Right);
}

//
// read_c_len()
//
STATIC
VTX_LH5_STATUS
Lh5ReadCLen (
  IN OUT VTX_LH5_STATE  *S
  )
{
  UINT32  N;
  UINT32  I;
  UINT32  C;
  UINT32  Mask;

  N = Lh5GetBits (S, 9);
  if (N == 0) {
    C = Lh5GetBits (S, 9);
    Lh5Fill (S->CLen, VTX_LH5_C_LEN, 0);
    Lh5Fill (S->CTable, VTX_LH5_C_TABLE, (UINT16)C);
    return VTX_LH5_OK;
  }

  I = 0;
  while (I < ((N < VTX_LH5_NC) ? N : VTX_LH5_NC)) {
    C = S->PtTable[Lh5PeekBits (S, 8)];
    if (C >= VTX_LH5_NT) {
      Mask = 1u << (16 - 9);
      for (;;) {
        if (C >= VTX_LH5_TREE) {
          return VTX_LH5_ERR_TABLE_INDEX;
        }
        if ((S->BitBuf & Mask) != 0) {
          C = S->Right[C];
        } else {
          C = S->Left[C];
        }
        Mask >>= 1;
        if (!((C >= VTX_LH5_NT) && ((Mask != 0) || (C != S->Left[C])))) {
          break;
        }
      }
    }
    Lh5FillBuf (S, S->PtLen[C]);
    if (C <= 2) {
      if (C == 0) {
        C = 1;
      } else if (C == 1) {
        C = Lh5GetBits (S, 4) + 3;
      } else {
        C = Lh5GetBits (S, 9) + 20;
      }
      while (C > 0) {
        if (I >= VTX_LH5_C_LEN) {
          return VTX_LH5_ERR_SYMBOL;
        }
        S->CLen[I] = 0;
        I++;
        C--;
      }
    } else {
      if (I >= VTX_LH5_C_LEN) {
        return VTX_LH5_ERR_SYMBOL;
      }
      S->CLen[I] = (UINT16)(C - 2);
      I++;
    }
  }
  while (I < VTX_LH5_NC) {
    S->CLen[I] = 0;
    I++;
  }

  return Lh5MakeTable (VTX_LH5_NC, S->CLen, 12, S->CTable, VTX_LH5_C_TABLE,
                       S->Left, S->Right);
}

STATIC
VTX_LH5_STATUS
Lh5DecodeC (
  IN OUT VTX_LH5_STATE  *S,
  OUT UINT32            *Symbol
  )
{
  UINT32  J;
  UINT32  Mask;

  J = S->CTable[Lh5PeekBits (S, 12)];
  if (J < VTX_LH5_NC) {
    Lh5FillBuf (S, S->CLen[J]);
    *Symbol = J;
    return VTX_LH5_OK;
  }
  Lh5FillBuf (S, 12);
  Mask = 1u << 15;
  for (;;) {
    if (J >= VTX_LH5_TREE) {
      return VTX_LH5_ERR_TABLE_INDEX;
    }
    if ((S->BitBuf & Mask) != 0) {
      J = S->Right[J];
    } else {
      J = S->Left[J];
    }
    Mask >>= 1;
    if (!((J >= VTX_LH5_NC) && ((Mask != 0) || (J != S->Left[J])))) {
      break;
    }
  }
  if (J >= VTX_LH5_C_LEN) {
    return VTX_LH5_ERR_TABLE_INDEX;
  }
  Lh5FillBuf (S, S->CLen[J] - 12);
  *Symbol = J;
  return VTX_LH5_OK;
}

STATIC
VTX_LH5_STATUS
Lh5DecodeP (
  IN OUT VTX_LH5_STATE  *S,
  OUT UINT32            *Distance
  )
{
  UINT32  J;
  UINT32  Mask;

  J = S->PtTable[Lh5PeekBits (S, 8)];
  if (J < VTX_LH5_NP) {
    Lh5FillBuf (S, S->PtLen[J]);
  } else {
    Lh5FillBuf (S, 8);
    Mask = 1u << 15;
    for (;;) {
      if (J >= VTX_LH5_TREE) {
        return VTX_LH5_ERR_TABLE_INDEX;
      }
      if ((S->BitBuf & Mask) != 0) {
        J = S->Right[J];
      } else {
        J = S->Left[J];
      }
      Mask >>= 1;
      if (!((J >= VTX_LH5_NP) && ((Mask != 0) || (J != S->Left[J])))) {
        break;
      }
    }
    if (J >= VTX_LH5_PT_LEN) {
      return VTX_LH5_ERR_TABLE_INDEX;
    }
    Lh5FillBuf (S, S->PtLen[J] - 8);
  }
  if (J != 0) {
    J = (1u << (J - 1)) + Lh5GetBits (S, J - 1);
  }
  *Distance = J;
  return VTX_LH5_OK;
}

/**
  Decode Src into Dst, producing exactly DstSize bytes.

  @param[out] Consumed  Packed bytes the decoder read.  Evidence only: the
                        measured parts leave a 7-byte trailer unread, so this
                        is not required to equal SrcLen.
**/
STATIC
VTX_LH5_STATUS
Lh5DecodeFill (
  IN  CONST UINT8   *Src,
  IN  UINT32        SrcLen,
  OUT UINT8         *Dst,
  IN  UINT32        DstSize,
  IN  UINT8         FillByte,
  IN  VTX_LH5_STATE *S,
  OUT UINT32        *Consumed
  )
{
  UINT32          Blocksize;
  UINT32          Produced;
  UINT32          Symbol;
  UINT32          Length;
  UINT32          Distance;
  UINT32          Index;
  VTX_LH5_STATUS  Status;

  VtxZero (S, sizeof (*S));
  S->Src    = Src;
  S->SrcLen = SrcLen;

  Lh5FillBuf (S, 16);
  Blocksize = 0;
  Produced  = 0;
  while (Produced < DstSize) {
    if (Blocksize == 0) {
      Blocksize = Lh5GetBits (S, 16);
      Status    = Lh5ReadPtLen (S, VTX_LH5_NT, 5, 3);
      if (Status != VTX_LH5_OK) {
        return Status;
      }
      Status = Lh5ReadCLen (S);
      if (Status != VTX_LH5_OK) {
        return Status;
      }
      Status = Lh5ReadPtLen (S, VTX_LH5_NP, 4, -1);
      if (Status != VTX_LH5_OK) {
        return Status;
      }
      if (Blocksize == 0) {
        return VTX_LH5_ERR_STALLED;
      }
    }
    Blocksize--;

    Status = Lh5DecodeC (S, &Symbol);
    if (Status != VTX_LH5_OK) {
      return Status;
    }
    if (Symbol < 256) {
      Dst[Produced] = (UINT8)Symbol;
      Produced++;
      continue;
    }

    Length = Symbol - 256 + VTX_LH5_THRESHOLD;
    Status = Lh5DecodeP (S, &Distance);
    if (Status != VTX_LH5_OK) {
      return Status;
    }
    Distance++;
    if (Distance > (Produced + VTX_LH5_DICSIZ)) {
      return VTX_LH5_ERR_WINDOW;
    }
    for (Index = 0; (Index < Length) && (Produced < DstSize); Index++) {
      if (Produced < Distance) {
        Dst[Produced] = FillByte;
      } else {
        Dst[Produced] = Dst[Produced - Distance];
      }
      Produced++;
    }
  }

  if (Consumed != NULL) {
    *Consumed = S->Pos;
  }
  return VTX_LH5_OK;
}

//
// The AMIBIOS8/Award dictionary is initialised to zero.  The Phoenix LZINT
// decoder initialises its 8 KiB ring to spaces, so a match in the first
// 8 KiB of a Phoenix module can legitimately reach "before the start"; that
// is the only difference, and it is a parameter so the AMI path cannot move.
//
STATIC
VTX_LH5_STATUS
Lh5Decode (
  IN  CONST UINT8   *Src,
  IN  UINT32        SrcLen,
  OUT UINT8         *Dst,
  IN  UINT32        DstSize,
  IN  VTX_LH5_STATE *S,
  OUT UINT32        *Consumed
  )
{
  return Lh5DecodeFill (Src, SrcLen, Dst, DstSize, 0, S, Consumed);
}

//
// ---------------------------------------------------------------------------
// 2. AMIBIOS8: ABC header and part chain
// ---------------------------------------------------------------------------
//

//
// seg:off -> ROM offset.  AMI95 uses 16-byte paragraphs for images up to 1 MiB
// and a 64 KiB bank above that; this mirrors tools/bios/ami_parts.py, which was
// verified against the ten 1 MiB images and 1101.
//
// The combination is an ADD, not an OR: the low half is a bias inside the
// paragraph (0x14 for the measured images), so (hi << 4) | lo would truncate
// 0xAFFE:0x0014 to 0xAFFF4 only by luck and then mis-walk the next link as
// 0x14 instead of 0x24.
//
// AMI95 part links are not file offsets: they are real-mode seg:off pointers
// into the 1 MiB address space the flash is mapped in at reset.  A 1 MiB image
// fills that space (base 0); a 512 KiB image is mapped at its top
// (0x80000-0xFFFFF), so every link needs that load base subtracted.  The base
// is derived from the image size and the convention (physical vs already
// image-relative) from the ABC header's own first link; see AmiLoadBase.
//
STATIC
UINT32
AmiPartOffset (
  IN UINT16  Lo,
  IN UINT16  Hi,
  IN UINT32  ImageSize,
  IN UINT32  LoadBase
  )
{
  UINT32  Raw;

  if (ImageSize > 0x100000u) {
    return ((UINT32)Hi << 16) + Lo;
  }
  Raw = ((UINT32)Hi << 4) + Lo;
  if (Raw < LoadBase) {
    return VTX_OFFSET_NONE;      // below the mapped window: not a part of this image
  }
  Raw -= LoadBase;
  if (Raw >= ImageSize) {
    return VTX_OFFSET_NONE;      // link leaves the image
  }
  return Raw;
}

/**
  Where an AMIBIOS8 image is mapped in the 1 MiB real-mode address space.

  The image occupies the top of that space, so the load base is
  0x100000 - ImageSize: 0 for a 1 MiB image, 0x80000 for the 512 KiB G31/G41
  builds, 0xF8000 for a 32 KiB fixture.  Deriving it from the image size is the
  rule; the remaining question is whether this image's links are physical
  addresses or already image-relative.  The ABC header's own first link answers
  that without a vendor or a board constant:

    * link inside the image          -> image-relative chain, base 0;
    * link in the top-mapped window  -> physical chain, subtract the base.

  Evidence for the top-mapped case (docs/VTX_ROM_CORPUS_VALIDATION.md section
  4.3 shape 4): bio_g31m7.ROM (512 KiB) has its ABC header at 0x5FFEA and its
  first link is 0xDF83C; the part header it names is at file offset 0x5F83C,
  exactly 0xDF83C - 0x80000.  The four 512 KiB images all carry a valid part
  header there, and the 1 MiB images cannot be affected because their links are
  always < 0x100000 = ImageSize, so their base is 0.
**/
STATIC
UINT32
AmiLoadBase (
  IN CONST UINT8  *Rom,
  IN UINT32       AbcOffset,
  IN UINT32       ImageSize
  )
{
  UINT32  Base;
  UINT32  First;

  if (ImageSize > 0x100000u) {
    return 0;
  }
  Base  = 0x100000u - ImageSize;
  First = ((UINT32)VtxLe16 (Rom + AbcOffset + 0x14) << 4) +
          VtxLe16 (Rom + AbcOffset + 0x12);
  if (First < ImageSize) {
    return 0;                    // the chain is already image-relative
  }
  if ((First >= Base) && ((First - Base) < ImageSize)) {
    return Base;                 // a physical address in the top-mapped window
  }
  return 0;                      // no valid reading; the walk will refuse the link
}

STATIC
BOOLEAN
AmiFindAbc (
  IN  CONST UINT8  *Rom,
  IN  UINT32       RomSize,
  OUT UINT32       *AbcOffset
  )
{
  UINT32  At;
  UINT32  Index;
  UINT8   C;

  At = 0;
  for (;;) {
    At = VtxFind (Rom, RomSize, (CONST UINT8 *)"AMIBIOSC", 8, At, RomSize);
    if (At == VTX_OFFSET_NONE) {
      return FALSE;
    }
    if ((At + 0x18) <= RomSize) {
      //
      // The four version bytes after the marker are printable ASCII ("0800"),
      // or the string itself starts with "AMI".  This keeps an "AMIBIOSC"
      // inside a compressed stream from being taken as the header.
      //
      for (Index = 0; Index < 4; Index++) {
        C = Rom[At + 8 + Index];
        if (!VtxIsPrint (C)) {
          break;
        }
      }
      if ((Index == 4) ||
          ((Rom[At + 8] == 'A') && (Rom[At + 9] == 'M') && (Rom[At + 10] == 'I')))
      {
        *AbcOffset = At;
        return TRUE;
      }
    }
    At++;
  }
}

BOOLEAN
VtxAmiPartWalk (
  IN  CONST UINT8   *Rom,
  IN  UINT32        RomSize,
  OUT VTX_AMI_PART  *Parts,
  IN  UINT32        Capacity,
  OUT UINT32        *PartCount
  )
{
  UINT32   AbcOffset;
  UINT32   LoadBase;
  UINT32   Offset;
  UINT32   Index;
  UINT32   Seen[VTX_MAX_PARTS];
  UINT16   PreLo;
  UINT16   PreHi;
  UINT16   CSize;
  UINT8    PartId;
  UINT8    IsComprs;
  UINT32   RomPartSize;
  UINT32   ExpSize;
  UINT32   DataOffset;
  UINT32   PayloadSize;

  *PartCount = 0;
  if ((Parts == NULL) || (Capacity == 0) || (Capacity > VTX_MAX_PARTS)) {
    return FALSE;
  }
  if (!AmiFindAbc (Rom, RomSize, &AbcOffset)) {
    return FALSE;
  }
  LoadBase = AmiLoadBase (Rom, AbcOffset, RomSize);
  Offset = AmiPartOffset (VtxLe16 (Rom + AbcOffset + 0x12),
                          VtxLe16 (Rom + AbcOffset + 0x14), RomSize, LoadBase);
  for (Index = 0; Index < Capacity; Index++) {
    UINT32  J;

    if ((Offset == VTX_OFFSET_NONE) || (Offset + 0x14) > RomSize) {
      return FALSE;
    }
    for (J = 0; J < Index; J++) {
      if (Seen[J] == Offset) {
        return FALSE;   // chain loop
      }
    }
    Seen[Index] = Offset;

    PreLo       = VtxLe16 (Rom + Offset + 0x00);
    PreHi       = VtxLe16 (Rom + Offset + 0x02);
    CSize       = VtxLe16 (Rom + Offset + 0x04);
    PartId      = Rom[Offset + 0x06];
    IsComprs    = Rom[Offset + 0x07];
    RomPartSize = VtxLe32 (Rom + Offset + 0x0C);
    ExpSize     = VtxLe32 (Rom + Offset + 0x10);

    Parts[Index].PartId  = PartId;
    Parts[Index].Offset  = Offset;
    Parts[Index].ExpSize = ExpSize;
    //
    // The stored flag is inverted (0x80 = stored), and the two AMD CIM-X
    // binaries are stored whatever the flag says.  Provenance:
    // hw/bios_extract/src/ami.c and tools/bios/ami_parts.py.
    //
    Parts[Index].Stored = (BOOLEAN)(((IsComprs & 0x80) != 0) ||
                                    (PartId == 0x40) || (PartId == 0x60));
    if (Parts[Index].Stored) {
      PayloadSize = CSize;
      if ((PayloadSize == 0) || (PayloadSize == 0xFFFF)) {
        if (Offset < 8) {
          *PartCount = Index + 1;
          return FALSE;
        }
        PayloadSize = VtxLe32 (Rom + Offset - 8);
      }
      DataOffset = Offset + 0x0C;
    } else {
      PayloadSize = RomPartSize;
      DataOffset  = Offset + 0x14;
    }
    Parts[Index].DataOffset  = DataOffset;
    Parts[Index].PayloadSize = 0;
    *PartCount = Index + 1;
    if ((DataOffset > RomSize) || (PayloadSize > (RomSize - DataOffset))) {
      return FALSE;
    }
    Parts[Index].PayloadSize = PayloadSize;

    if ((PreLo == 0xFFFF) || (PreHi == 0xFFFF)) {
      return TRUE;
    }
    Offset = AmiPartOffset (PreLo, PreHi, RomSize, LoadBase);
  }
  return TRUE;
}

/**
  Make one part's decoded bytes available.

  A stored part is a view into the image (no copy).  A compressed part is
  LH5-decoded into Work->DecodeBuffer.
**/
STATIC
BOOLEAN
AmiDecodePartEx (
  IN  CONST UINT8        *Rom,
  IN  UINT32             RomSize,
  IN  CONST VTX_AMI_PART *Part,
  IN  VTX_WORKSPACE      *Work,
  OUT CONST UINT8        **Data,
  OUT UINT32             *DataSize,
  OUT UINT32             *Consumed,
  OUT VTX_LH5_STATUS     *Status OPTIONAL
  )
{
  VTX_LH5_STATUS  Local;

  if (Consumed != NULL) {
    *Consumed = 0;
  }
  Local = VTX_LH5_OK;
  if (Part->Stored) {
    if ((Part->DataOffset > RomSize) || (Part->PayloadSize > (RomSize - Part->DataOffset))) {
      if (Status != NULL) {
        *Status = VTX_LH5_ERR_STALLED;
      }
      return FALSE;
    }
    *Data     = Rom + Part->DataOffset;
    *DataSize = Part->PayloadSize;
    if (Status != NULL) {
      *Status = VTX_LH5_OK;
    }
    return TRUE;
  }
  if (Part->ExpSize == 0) {
    if (Status != NULL) {
      *Status = VTX_LH5_ERR_STALLED;
    }
    return FALSE;
  }
  if (Part->ExpSize > Work->DecodeSize) {
    if (Status != NULL) {
      *Status = VTX_LH5_ERR_NO_SPACE;
    }
    return FALSE;
  }
  Local = Lh5Decode (Rom + Part->DataOffset, Part->PayloadSize,
                     Work->DecodeBuffer, Part->ExpSize, &Work->Lh5, Consumed);
  if (Status != NULL) {
    *Status = Local;
  }
  if (Local != VTX_LH5_OK) {
    return FALSE;
  }
  *Data     = Work->DecodeBuffer;
  *DataSize = Part->ExpSize;
  return TRUE;
}

BOOLEAN
VtxAmiPartDecode (
  IN  CONST UINT8        *Rom,
  IN  UINT32             RomSize,
  IN  CONST VTX_AMI_PART *Part,
  IN  VTX_WORKSPACE      *Work,
  OUT CONST UINT8        **Data,
  OUT UINT32             *DataSize,
  OUT UINT32             *Consumed
  )
{
  return AmiDecodePartEx (Rom, RomSize, Part, Work, Data, DataSize, Consumed, NULL);
}

STATIC
CONST CHAR8 *
Lh5StatusName (
  IN VTX_LH5_STATUS Status
  )
{
  switch (Status) {
    case VTX_LH5_OK:
      return "ok";
    case VTX_LH5_ERR_KRAFT:
      return "LH5 Kraft sum is not 0x10000 (not an LH5 table)";
    case VTX_LH5_ERR_BITLEN:
      return "LH5 code length > 16";
    case VTX_LH5_ERR_TABLE_INDEX:
      return "LH5 table index out of range";
    case VTX_LH5_ERR_TREE:
      return "LH5 tree pool overflowed";
    case VTX_LH5_ERR_SYMBOL:
      return "LH5 literal run overran the table";
    case VTX_LH5_ERR_WINDOW:
      return "LH5 match offset outside the 8 KiB window";
    case VTX_LH5_ERR_NO_SPACE:
      return "the decoded size does not fit the workspace";
    case VTX_LH5_ERR_STALLED:
      return "the LH5 stream ended before ExpSize bytes";
    default:
      return "unknown LH5 failure";
  }
}

//
// ---------------------------------------------------------------------------
// 3. Decoded SLAB container
// ---------------------------------------------------------------------------
//

typedef struct {
  UINT32   Start;      ///< decoded offset of the block's data
  UINT32   End;
  UINT32   Load;       ///< destination (flat load address)
  UINT32   NameAt;     ///< decoded offset of the block name, or VTX_OFFSET_NONE
  UINT32   NameLen;
  BOOLEAN  HasData;
} VTX_SLAB_SPAN;

typedef struct {
  UINT32        BlockCount;
  UINT32        HeaderSize;
  UINT32        SpanCount;
  VTX_SLAB_SPAN Spans[VTX_MAX_BLOCKS];
  CONST UINT8   *Data;
  UINT32        Size;
} VTX_SLAB;

STATIC
BOOLEAN
SlabNameEquals (
  IN CONST VTX_SLAB  *Slab,
  IN UINT32          SpanIndex,
  IN CONST CHAR8     *Name
  )
{
  if (Slab->Spans[SpanIndex].NameAt == VTX_OFFSET_NONE) {
    return FALSE;
  }
  if ((UINT32)VtxTextLen (Name) != Slab->Spans[SpanIndex].NameLen) {
    return FALSE;
  }
  return VtxEqual (Slab->Data + Slab->Spans[SpanIndex].NameAt,
                   (CONST UINT8 *)Name, Slab->Spans[SpanIndex].NameLen);
}

/**
  Parse the decoded SLAB header: entry count, header size, the block table and
  the block-name pool, then turn the table into decoded-offset spans.

  Provenance: docs/ASUS_AMI_MSR3A_VTX_TRACE.md section 14.4 (the SLAB parses as
  entries=42, headersize=0x3D2, 42 named segments).
**/
STATIC
BOOLEAN
SlabParse (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  OUT VTX_SLAB     *Slab
  )
{
  UINT32  Entries;
  UINT32  HeaderSize;
  UINT32  Index;
  UINT32  Offset;
  UINT32  Cursor;
  UINT32  NameLimit;
  UINT32  NameCount;

  VtxZero (Slab, sizeof (*Slab));
  if (Size < 8) {
    return FALSE;
  }
  Entries    = VtxLe16 (Data);
  HeaderSize = VtxLe16 (Data + 2);
  if ((Entries == 0) || (Entries > VTX_MAX_BLOCKS) || (HeaderSize > Size) ||
      ((4 + (8 * Entries)) > HeaderSize))
  {
    return FALSE;
  }
  Slab->Data       = Data;
  Slab->Size       = Size;
  Slab->BlockCount = Entries;
  Slab->HeaderSize = HeaderSize;

  //
  // Name pool: NUL-terminated strings from 8*Entries+37 up to HeaderSize, one
  // per table entry, in table order.
  //
  NameLimit = (8 * Entries) + 37;
  if (NameLimit > HeaderSize) {
    return FALSE;
  }
  Cursor    = NameLimit;
  NameCount = 0;
  while ((Cursor + 4) < HeaderSize) {
    UINT32  End;

    End = Cursor + 3;
    while ((End < HeaderSize) && (Data[End] != 0)) {
      End++;
    }
    if ((End >= HeaderSize) || (End == (Cursor + 3))) {
      break;
    }
    NameCount++;
    Cursor = End + 1;
  }

  Cursor    = NameLimit;
  Offset    = HeaderSize;
  for (Index = 0; Index < Entries; Index++) {
    UINT32   BlockDest;
    UINT32   BlockLen;
    BOOLEAN  BlockHasData;
    UINT32   NameAt;
    UINT32   NameLen;

    if (Slab->SpanCount >= VTX_MAX_BLOCKS) {
      return FALSE;
    }
    BlockDest    = VtxLe32 (Data + 4 + (8 * Index));
    BlockLen     = VtxLe32 (Data + 8 + (8 * Index));
    BlockHasData = (BOOLEAN)((BlockLen & 0x80000000u) != 0);
    BlockLen    &= 0x7FFFFFFFu;

    NameAt  = VTX_OFFSET_NONE;
    NameLen = 0;
    if (Index < NameCount) {
      UINT32  End;

      End = Cursor + 3;
      while ((End < HeaderSize) && (Data[End] != 0)) {
        End++;
      }
      if ((End < HeaderSize) && (End > (Cursor + 3))) {
        NameAt  = Cursor + 3;
        NameLen = End - (Cursor + 3);
      }
      Cursor = End + 1;
    }

    Slab->Spans[Slab->SpanCount].Load    = BlockDest;
    Slab->Spans[Slab->SpanCount].HasData = BlockHasData;
    Slab->Spans[Slab->SpanCount].Start   = Offset;
    Slab->Spans[Slab->SpanCount].End     = Offset;
    Slab->Spans[Slab->SpanCount].NameAt  = NameAt;
    Slab->Spans[Slab->SpanCount].NameLen = NameLen;
    if (BlockHasData) {
      if ((Offset > Size) || (BlockLen > (Size - Offset))) {
        return FALSE;
      }
      Slab->Spans[Slab->SpanCount].End = Offset + BlockLen;
      Offset += BlockLen;
    }
    Slab->SpanCount++;
  }
  return TRUE;
}

STATIC
UINT32
SlabFindBlock (
  IN CONST VTX_SLAB  *Slab,
  IN CONST CHAR8     *Name
  )
{
  UINT32  Index;

  for (Index = 0; Index < Slab->SpanCount; Index++) {
    if (Slab->Spans[Index].HasData && SlabNameEquals (Slab, Index, Name)) {
      return Index;
    }
  }
  return VTX_OFFSET_NONE;
}

//
// ---------------------------------------------------------------------------
// 4. Evidence and refusal
// ---------------------------------------------------------------------------
//

STATIC
VOID
AddEvidence (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN CONST CHAR8           *Fact,
  IN UINT32                RomOffset,
  IN UINT32                PartRomOffset,
  IN UINT32                DecodedOffset,
  IN UINT32                Value,
  IN UINT32                Aux
  )
{
  VTX_EVIDENCE  *Item;

  if (Result->EvidenceCount >= VTX_MAX_EVIDENCE) {
    return;
  }
  Item                = &Result->Evidence[Result->EvidenceCount];
  Item->Fact          = Fact;
  Item->RomOffset     = RomOffset;
  Item->PartRomOffset = PartRomOffset;
  Item->DecodedOffset = DecodedOffset;
  Item->Value         = Value;
  Item->Aux           = Aux;
  Result->EvidenceCount++;
}

STATIC
VOID
Refuse (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN VTX_REFUSAL           Refusal,
  IN CONST CHAR8           *Detail OPTIONAL
  )
{
  UINT32  Index;

  Result->Refused = TRUE;
  Result->Refusal = Refusal;
  Result->Reason  = VtxRefusalName (Refusal);
  Result->Target  = VTX_TARGET_NONE;
  if (Detail != NULL) {
    for (Index = 0; ((Index + 1) < sizeof (Result->ReasonDetail)) && (Detail[Index] != 0); Index++) {
      Result->ReasonDetail[Index] = Detail[Index];
    }
    Result->ReasonDetail[Index] = 0;
  }
}

/**
  Compose "A: B" into Dst, truncating.  Used only to build a refusal detail.
**/
STATIC
VOID
VtxDetail (
  OUT CHAR8        *Dst,
  IN  UINTN        DstSize,
  IN  CONST CHAR8  *A,
  IN  CONST CHAR8  *B
  )
{
  UINTN  Out;

  Out = 0;
  if (DstSize == 0) {
    return;
  }
  while ((A != NULL) && (*A != 0) && ((Out + 1) < DstSize)) {
    Dst[Out] = *A;
    Out++;
    A++;
  }
  if (((Out + 1) < DstSize) && (B != NULL)) {
    Dst[Out] = ':';
    Out++;
    Dst[Out] = ' ';
    Out++;
    while ((*B != 0) && ((Out + 1) < DstSize)) {
      Dst[Out] = *B;
      Out++;
      B++;
    }
  }
  Dst[Out] = 0;
}

/**
  Append Text to the NUL-terminated Dst, truncating at DstSize - 1.
**/
STATIC
VOID
VtxAppendText (
  OUT CHAR8        *Dst,
  IN  UINTN        DstSize,
  IN  CONST CHAR8  *Text
  )
{
  UINTN  Out;

  if (DstSize == 0) {
    return;
  }
  Out = 0;
  while ((Out + 1) < DstSize) {
    if (Dst[Out] == 0) {
      break;
    }
    Out++;
  }
  while ((*Text != 0) && ((Out + 1) < DstSize)) {
    Dst[Out] = *Text;
    Out++;
    Text++;
  }
  Dst[Out] = 0;
}

/**
  Append "0x<hex>" to the NUL-terminated Dst, truncating at DstSize - 1.

  Only used to build refusal details and the provenance sentence ("which two
  items claim this bit"), which is why this module carries a two-dozen-line hex
  writer instead of a printf.
**/
STATIC
VOID
VtxAppendHex (
  OUT CHAR8   *Dst,
  IN  UINTN   DstSize,
  IN  UINT32  Value,
  IN  UINT8   Digits
  );

STATIC
VOID
VtxAppendHexRaw (
  OUT CHAR8   *Dst,
  IN  UINTN   DstSize,
  IN  UINT32  Value,
  IN  UINT8   Digits
  )
{
  static CONST CHAR8  Hex[17] = "0123456789ABCDEF";
  CHAR8               Text[10];
  UINT8               Index;

  if (Digits > 8) {
    Digits = 8;
  }
  for (Index = 0; Index < Digits; Index++) {
    Text[Index] = Hex[(Value >> ((Digits - 1 - Index) * 4)) & 0xFu];
  }
  Text[Digits] = 0;
  VtxAppendText (Dst, DstSize, Text);
}

STATIC
VOID
VtxAppendHex (
  OUT CHAR8   *Dst,
  IN  UINTN   DstSize,
  IN  UINT32  Value,
  IN  UINT8   Digits
  )
{
  VtxAppendText (Dst, DstSize, "0x");
  VtxAppendHexRaw (Dst, DstSize, Value, Digits);
}

/**
  Append an unsigned decimal number.
**/
STATIC
VOID
VtxAppendDec (
  OUT CHAR8   *Dst,
  IN  UINTN   DstSize,
  IN  UINT32  Value
  )
{
  CHAR8   Text[12];
  UINT8   Count;
  UINT8   Index;

  Count = 0;
  do {
    Text[Count++] = (CHAR8)('0' + (Value % 10u));
    Value /= 10u;
  } while ((Value != 0) && (Count < (sizeof (Text) - 1)));
  for (Index = 0; (Index * 2) < Count; Index++) {
    CHAR8  Swap;

    Swap = Text[Index];
    Text[Index] = Text[Count - 1 - Index];
    Text[Count - 1 - Index] = Swap;
  }
  Text[Count] = 0;
  VtxAppendText (Dst, DstSize, Text);
}

//
// ---------------------------------------------------------------------------
// 5. AMI: the MSR-0x3A writer and its setup token
// ---------------------------------------------------------------------------
//

//
// End of the routine that starts at Site: the first ret/retf/iret, plus one.
// The Python reference stops disassembling at the same mnemonics, so both
// implementations look at the same byte range.
//
//
// The instruction-boundary helpers are defined after the writer scanner; the
// scanner's window bound needs them first.
//
STATIC
UINT32
VtxOpcodeAt (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  );

STATIC
UINT32
VtxInsnLength (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  );

/**
  End of the routine that contains Site, at an instruction boundary.

  The decoded SLAB is code, so a routine ends at a `ret`/`retf`/`iret`
  *instruction*, not at the first byte that happens to hold one of those
  values: an immediate or a ModR/M byte can carry 0xCB.  The ASUS P5KPL/P5W
  writer's `test byte [0x6DCB],1` is the measured case - a raw byte scan stops
  twelve bytes into the routine, before the routine's own `wrmsr`, and the
  image is then misread as a read-only 0x3A path.  The length decoder decides
  the boundary.  If it meets an opcode it cannot measure, the old byte scan
  bounds the window from there, so an unknown encoding cannot widen the window.
**/
STATIC
UINT32
WindowEnd (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       Site,
  IN UINT32       Limit
  )
{
  UINT32  Index;
  UINT32  End;
  UINT32  Cursor;
  UINT32  Length;
  UINT32  OpcodeAt;

  End = Site + Limit;
  if (End > CodeSize) {
    End = CodeSize;
  }
  Cursor = Site;
  while (Cursor < End) {
    Length = VtxInsnLength (Code, CodeSize, Cursor);
    if (Length == 0) {
      break;
    }
    OpcodeAt = VtxOpcodeAt (Code, CodeSize, Cursor);
    if (OpcodeAt != VTX_OFFSET_NONE) {
      if ((Code[OpcodeAt] == 0xCB) ||   // retf
          (Code[OpcodeAt] == 0xC3) ||   // ret
          (Code[OpcodeAt] == 0xCF))     // iret
      {
        return Cursor + Length;
      }
    }
    Cursor += Length;
  }
  for (Index = Cursor; Index < End; Index++) {
    if ((Code[Index] == 0xCB) || (Code[Index] == 0xC3) || (Code[Index] == 0xCF)) {
      return Index + 1;
    }
  }
  return End;
}

/**
  Does this `and al,imm8` immediate clear the VMX-enable bit and keep the lock?

  MSR 0x3A (IA32_FEATURE_CONTROL) bit 0 is the lock and bit 2 is VMX-outside-
  SMX.  The writer clears the enable bit, then ORs bit 0 back in before `wrmsr`;
  the measured masks are 0xF9 (clears bits 1-2) and 0xFB (clears bit 2).  The
  rule is the two bit positions, not one constant byte.
**/
STATIC
BOOLEAN
AmiAndClearsVmx (
  IN UINT8  Mask
  )
{
  return (BOOLEAN)(((Mask & 0x01u) != 0) && ((Mask & 0x04u) == 0));
}

//
// Decode the setup token: byte = (T & 0xFFF) >> 3, bit = (T & 0xFFF) & 7,
// width = T >> 12 (0 means 16), mask = ((1 << width) - 1) << bit.  A logical
// byte >= 0x80 is the extended bank, index byte-0x80.
//
// This arithmetic is not assumed: it is read out of the image's own RUN_CSEG
// decoder (AmiCheckDecoder) before it is applied.
//
STATIC
VOID
TokenToCmos (
  IN  UINT16          Token,
  OUT VTX_CMOS_BANK   *Bank,
  OUT UINT8           *Index,
  OUT UINT8           *Bit,
  OUT UINT8           *Width,
  OUT UINT16          *Mask
  )
{
  UINT32  Low;
  UINT32  Byte;
  UINT32  WidthBits;
  UINT32  MaskValue;

  Low       = Token & 0x0FFFu;
  Byte      = Low >> 3;
  *Bit      = (UINT8)(Low & 7u);
  WidthBits = (UINT32)(Token >> 12);
  if (WidthBits == 0) {
    WidthBits = 16;
  }
  *Width    = (UINT8)WidthBits;
  MaskValue = ((1u << WidthBits) - 1u) << (*Bit);
  *Mask     = (UINT16)(MaskValue & 0xFFFFu);
  if (Byte >= 0x80) {
    *Bank  = VTX_BANK_EXTENDED;
    *Index = (UINT8)(Byte - 0x80);
  } else {
    *Bank  = VTX_BANK_STANDARD;
    *Index = (UINT8)Byte;
  }
}

typedef struct {
  UINT32   Site;          ///< decoded-SLAB offset of `mov ecx,0x3A`
  UINT32   Wrmsr;         ///< decoded-SLAB offset of the last wrmsr
  UINT32   TokenSite;     ///< decoded-SLAB offset of `mov ax,<token>`
  UINT32   CallSite;      ///< decoded-SLAB offset of the `lcall <reader>`
  UINT16   Token;
  UINT32   ReaderAddress; ///< lcall target as (segment << 16) | offset
  UINT8    AndMask;       ///< the `and al,imm8` byte that clears VMX, 0 if absent
  BOOLEAN  LockImmediate;
} VTX_AMI_WRITER;

//
// ---------------------------------------------------------------------------
// The setup-item bit map
// ---------------------------------------------------------------------------
//
// Why a map, and why this one
// ---------------------------
// The derivation answers "which CMOS bit gates VT-x?".  Its failure mode is
// arithmetic: if the token->CMOS decode were wrong for an image, a plausible
// bit would still come out.  The four existing checks corroborate the
// arithmetic from the image's own code.  This map corroborates it from a
// different direction, inside the same image: if the image decodes *every*
// setup question it reads with that arithmetic, the derived bit must be one of
// the bits those questions claim - and no *other* question may claim it.  A
// collision means the same CMOS bit is two items, which no AMI image does, so
// it is a strong signal the arithmetic (or the token) is wrong for that image.
//
// What is enumerated, per core
// ----------------------------
// AMI: every `mov ax,<token>`; `lcall <segment>:<offset>` whose target is the
// writer's own setup-reader entry, anywhere in the decoded SLAB.  The reader
// entry is not assumed: it is the callee the MSR-0x3A writer itself calls, and
// the writer consumes the byte that comes back.  Every other call to that same
// function is therefore an item read with the same calling convention, and the
// image's own token->CMOS arithmetic (proved by AmiCheckDecoder before this
// map is built) turns the token into (byte, bit, width).
//
// Award: every 25-byte ItemAward record in the module that carries the table -
// `_ITEM.BIN` as a whole, the F-segment page ranges of the embedded layout, or
// the caller's F-segment dump.  The record's cmosIndex (+8) and cmosMask (+9)
// are the claim; the mask's lowest bit and contiguous width are the field.
//
// The map is bounded and says so: MapComplete is FALSE when the enumeration may
// have missed items, and a collision test that cannot see every item never
// reports FREE.  The stored claim array is a separate bound: a table with more
// records than it holds loses map detail, not the verdict, because every claim
// is examined whether or not it fits.
//

/**
  The bank-absolute bit address of a derived (index, bit) pair.

  CmosIndex is relative to the bank, so the extended bank adds 0x80 to the byte
  before it becomes a bit address.  A field that would run past the end of the
  packed space is clamped to a width that fits, so a corrupt mask cannot make
  the overlap test wrap.
**/
STATIC
UINT32
MapTargetStartBit (
  IN CONST VTX_ROM_ANALYSIS  *Result
  )
{
  UINT32  Byte;

  Byte = (UINT32)Result->CmosIndex;
  if (Result->Bank == VTX_BANK_EXTENDED) {
    Byte += 0x80u;
  }
  return (Byte * 8u) + Result->CmosBit;
}

/**
  Begin a fresh map: no claims, nothing truncated, no collision.
**/
STATIC
VOID
MapReset (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN BOOLEAN               Truncated
  )
{
  Result->MapClaimCount     = 0;
  Result->MapClaimsSeen     = 0;
  Result->MapCallSites      = 0;
  Result->MapTruncated      = Truncated;
  Result->MapComplete       = FALSE;
  Result->MapVerdict        = VTX_MAP_UNKNOWN;
  Result->MapCollisionCount = 0;
  Result->MapCollisionToken = 0;
  Result->MapCollisionBank  = VTX_BANK_NONE;
  Result->MapCollisionIndex = 0;
  Result->MapCollisionMask  = 0;
  Result->MapCollisionSite  = VTX_OFFSET_NONE;
}

/**
  Examine one setup item: test it against the derived bit, and keep it in the
  map when there is room.

  Two counts, on purpose.  MapClaimsSeen is how many items were *examined* - it
  is unbounded and it is what makes the collision verdict sound: a free bit
  means no examined item overlaps it, whether or not the reporting array had
  room for all of them.  MapClaimCount is how many were *stored* (bounded by
  VTX_MAX_MAP_CLAIMS, which keeps the result a fixed-size struct); a table with
  more records than that loses map detail, never the check.

  IsSelf marks the item being derived (the writer's own token, or the Award
  record the selector found).  It is the one claim expected to overlap, so it is
  stored and not tested.
**/
STATIC
VOID
MapAddClaim (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN UINT16                Token,
  IN UINT8                 Source,
  IN UINT32                Site,
  IN UINT16                StartBit,
  IN UINT8                 Width,
  IN BOOLEAN               IsSelf
  )
{
  UINT32  Index;
  UINT32  A;
  UINT32  B;

  if ((Width == 0) || (StartBit >= 0x800u)) {
    return;
  }

  //
  // Store it (deduplicated) when the reporting array has room, and count it as
  // examined once.  A repeated read of the same item is one item: the map is a
  // map of items, not of call sites (MapCallSites counts those for AMI).
  //
  for (Index = 0; Index < Result->MapClaimCount; Index++) {
    if ((Result->MapClaims[Index].Source == Source) &&
        (Result->MapClaims[Index].Token == Token) &&
        (Result->MapClaims[Index].StartBit == StartBit) &&
        (Result->MapClaims[Index].Width == Width) &&
        ((Source != (UINT8)VTX_CLAIM_AWARD_RECORD) ||
         (Result->MapClaims[Index].Site == Site)))
    {
      return;
    }
  }
  Result->MapClaimsSeen++;
  if (Result->MapClaimCount < VTX_MAX_MAP_CLAIMS) {
    Result->MapClaims[Result->MapClaimCount].Token    = Token;
    Result->MapClaims[Result->MapClaimCount].StartBit = StartBit;
    Result->MapClaims[Result->MapClaimCount].Width    = Width;
    Result->MapClaims[Result->MapClaimCount].Source   = Source;
    Result->MapClaims[Result->MapClaimCount].Site     = Site;
    Result->MapClaimCount++;
  } else {
    //
    // The reporting array is full: the map cannot deduplicate any further, so
    // every further read is examined and counted.  The verdict stays sound (the
    // overlap test runs on each), only the stored detail is bounded.
    //
  }

  if (IsSelf) {
    return;
  }

  //
  // The AMD direct gate is one item read by the code; a setup token that
  // decodes to exactly the same bit is the same item read through the token
  // API, not a second claimant.  It corroborates the gate instead of
  // colliding with it.
  //
  if (Result->MapGateKnown &&
      (StartBit == Result->MapGateStartBit) &&
      (Width == Result->MapGateWidth))
  {
    AddEvidence (Result, "amd.bitmap.token_agrees", VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Site, Token, StartBit);
    return;
  }

  //
  // The fifth check: does this item claim the derived bit?  The comparison is
  // on bank-absolute bit intervals, so a field that spans two bytes is tested
  // over both and a standard-bank byte never collides with the same relative
  // extended-bank byte.
  //
  A = MapTargetStartBit (Result);
  B = (UINT32)((Result->FieldWidth == 0) ? 16u : Result->FieldWidth);
  if ((A + B) > 0x800u) {
    B = 0x800u - A;
  }
  if ((StartBit < (A + B)) && (A < ((UINT32)StartBit + Width))) {
    Result->MapCollisionCount++;
    if (Result->MapCollisionSite == VTX_OFFSET_NONE) {
      UINT32  BitInByte;
      UINT32  Bits;

      Result->MapCollisionToken = Token;
      Result->MapCollisionIndex = (UINT8)((StartBit / 8u) & 0x7Fu);
      Result->MapCollisionBank  = (VTX_CMOS_BANK)(
        ((StartBit / 8u) >= 0x80u) ? VTX_BANK_EXTENDED : VTX_BANK_STANDARD);
      Result->MapCollisionSite  = Site;
      BitInByte = StartBit % 8u;
      Bits      = Width;
      if (Bits > (8u - BitInByte)) {
        Bits = 8u - BitInByte;
      }
      Result->MapCollisionMask = (UINT16)(((1u << Bits) - 1u) << BitInByte);
    }
  }
}

/**
  Record one AMI setup token the image reads, as the CMOS bits it claims.

  The arithmetic is TokenToCmos's - the image's own - and a field wide enough to
  cross a byte boundary (a width-16 question at bit 7, for instance) is kept as
  one interval so the overlap test sees both bytes.

  The bit address is BANK-ABSOLUTE: token 0x8300 claims byte 0x60 of the
  standard bank, and token 0x8B00 claims byte 0xE0 (extended index 0x60).  The
  two are different CMOS bytes and must never collide; collapsing them to the
  bank-relative index would report a false collision on every board whose VT
  bit sits at the same relative index in the other bank (measured: the P5K-VM,
  RAMPAGE FORMULA, P5B-DE and MSI MG43M builds, 47 images, before this fix).
**/
STATIC
VOID
MapAddToken (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN UINT16                Token,
  IN UINT32                Site
  )
{
  UINT32  Byte;
  UINT8   Bit;
  UINT8   Width;

  Byte  = (UINT32)(Token & 0x0FFFu) >> 3;
  Bit   = (UINT8)(Token & 7u);
  Width = (UINT8)(((Token >> 12) == 0) ? 16u : (Token >> 12));
  if (Byte > 0xFFu) {
    //
    // A byte index past the packed 256-byte logical CMOS space is not a setup
    // question.  It is not a truncation either: it is one call site this map
    // declines to attribute.
    //
    return;
  }
  MapAddClaim (Result, Token, (UINT8)VTX_CLAIM_AMI_TOKEN, Site,
               (UINT16)(Byte * 8u + Bit), Width,
               (BOOLEAN)(Token == Result->SetupToken));
}

/**
  Turn the examined claims into the map verdict.

  COLLIDES and FREE are decided from the claim set that was *examined* - every
  item MapAddClaim saw, not only the stored ones - so the reporting bound never
  weakens the check.  UNKNOWN means the enumeration itself is suspect (a bound
  hit, a table that could not be read, or fewer than two items, which makes a
  "free" bit vacuous).

  The map is useful even on a refused image, which is why it is resolved before
  the remaining gates: that is what lets the corpus measure whether a collision
  test answers where the width gate did not.
**/
STATIC
VOID
MapResolve (
  IN OUT VTX_ROM_ANALYSIS  *Result
  )
{
  if (Result->MapCollisionCount != 0) {
    Result->MapVerdict = VTX_MAP_COLLIDES;
  } else if (Result->MapTruncated || (Result->MapClaimsSeen < 2)) {
    Result->MapVerdict = VTX_MAP_UNKNOWN;
  } else {
    Result->MapVerdict = VTX_MAP_FREE;
  }
  Result->MapComplete = (BOOLEAN)((!Result->MapTruncated) &&
                                  (Result->MapClaimsSeen >= 2));

  if (Result->MapVerdict == VTX_MAP_COLLIDES) {
    AddEvidence (Result, "ami.bitmap.collision", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Result->MapCollisionSite,
                 Result->MapCollisionToken,
                 ((UINT32)Result->MapCollisionIndex << 16) | Result->MapCollisionMask);
  } else if (Result->MapVerdict == VTX_MAP_FREE) {
    AddEvidence (Result, "ami.bitmap.free", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Result->MapClaimsSeen,
                 Result->SetupToken, Result->MapCallSites);
  } else {
    AddEvidence (Result, "ami.bitmap.unknown", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Result->MapClaimsSeen,
                 (UINT32)(Result->MapTruncated ? 1u : 0u), Result->MapCallSites);
  }
}

/**
  Build the AMI map: every setup token the image reads through the writer's own
  setup reader, and the fifth check that follows from it.

  Runs before the cross-check and the checksum gates, so a refused image still
  carries its map verdict (that is what lets the corpus measure whether a
  collision test answers where the width gate did not).  The refusal itself is
  applied at the end of AmiAnalyse, only when every other gate passed.
**/
STATIC
VOID
AmiBuildMap (
  IN  CONST VTX_SLAB       *Slab,
  IN  OUT VTX_ROM_ANALYSIS *Result,
  IN  BOOLEAN              GateKnown,
  IN  UINT16               GateStartBit,
  IN  UINT8                GateWidth
  )
{
  UINT32  Scan;
  UINT32  End;
  UINT32  TokenSite;
  UINT16  Token;
  UINT32  ReaderAddress;

  MapReset (Result, FALSE);

  //
  // Register the AMD direct gate before the token walk, so a token that reads
  // the same item is treated as agreement rather than as a collision.
  //
  Result->MapGateKnown    = GateKnown;
  Result->MapGateStartBit = GateStartBit;
  Result->MapGateWidth    = GateWidth;

  if (Result->SetupReaderAddress == 0) {
    return;
  }
  ReaderAddress = Result->SetupReaderAddress;
  End           = Slab->Size;

  for (Scan = 0; (Scan + 5) < End; Scan++) {
    if (Slab->Data[Scan] != 0x9A) {
      continue;
    }
    if ((Scan < 3) || (Slab->Data[Scan - 3] != 0xB8)) {
      continue;
    }
    if ((((UINT32)VtxLe16 (Slab->Data + Scan + 3) << 16) |
         VtxLe16 (Slab->Data + Scan + 1)) != ReaderAddress)
    {
      continue;
    }
    TokenSite = Scan - 3;
    Token     = VtxLe16 (Slab->Data + Scan - 2);
    Result->MapCallSites++;
    MapAddToken (Result, Token, TokenSite);
  }

  //
  // The writer's own token is a claim too - it is the item being derived.  It
  // is added explicitly even when the scan did not see the writer's own site
  // (it always does, but the map must not depend on scan order).  A direct
  // AMD gate has no token (0), and a synthetic claim at byte 0 would be a
  // phantom item, so it is skipped.
  //
  if (Result->SetupToken != 0) {
    MapAddToken (Result, Result->SetupToken, Result->TokenSites[0]);
  }

  if (GateKnown) {
    MapAddClaim (Result, 0, (UINT8)VTX_CLAIM_AMD_CMOS, Result->SvmGateSite,
                 GateStartBit, GateWidth, TRUE);
  }

  MapResolve (Result);
}


/**
  Locate every `mov ecx,0x3A` site and classify it.

  A writer is exactly the shape of docs/ASUS_AMI_MSR3A_VTX_TRACE.md section
  14.5 B/C: `mov ecx,0x3A`; `rdmsr`; a LOCK test with an early-out;
  `and al,0xF9`; `mov ax,<token>`; `lcall <setup reader>`; then `or al,1`
  immediately before `wrmsr`.  A site that reads the MSR but never writes it is
  a read site and is recorded, not used.
**/
STATIC
VOID
AmiFindWriters (
  IN  CONST VTX_SLAB       *Slab,
  IN  OUT VTX_ROM_ANALYSIS *Result,
  OUT VTX_AMI_WRITER       *Writers,
  IN  UINT32               WriterCapacity,
  OUT UINT32               *WriterCount,
  OUT BOOLEAN              *ShapeFailure
  )
{
  CONST UINT8  *Code;
  UINT32       CodeSize;
  UINT32       Site;
  UINT32       End;
  UINT32       Scan;
  UINT32       LastWrmsr;
  UINT32       TokenSite;
  UINT16       Token;
  UINT32       Reader;
  BOOLEAN      AnyWrmsr;
  UINT8        AndMask;
  UINT32       ReadSites;

  Code          = Slab->Data;
  CodeSize      = Slab->Size;
  *WriterCount  = 0;
  *ShapeFailure = FALSE;
  ReadSites     = 0;

  Site = 0;
  for (;;) {
    Site = VtxFind (Code, CodeSize, (CONST UINT8 *)"\x66\xB9\x3A\x00\x00\x00", 6,
                    Site, CodeSize);
    if (Site == VTX_OFFSET_NONE) {
      break;
    }
    End = WindowEnd (Code, CodeSize, Site, 200);

    //
    // The last wrmsr in the routine is the one that programs MSR 0x3A; the
    // earlier instructions are the rdmsr and the masking.
    //
    AnyWrmsr  = FALSE;
    LastWrmsr = VTX_OFFSET_NONE;
    for (Scan = Site; (Scan + 1) < End; Scan++) {
      if ((Code[Scan] == 0x0F) && (Code[Scan + 1] == 0x30)) {
        AnyWrmsr  = TRUE;
        LastWrmsr = Scan;
      }
    }

    if (!AnyWrmsr) {
      ReadSites++;
      AddEvidence (Result, "ami.msr3a.read_only", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, Site, 0, 0);
      Site++;
      continue;
    }

    //
    // The setup token: mov ax,<imm16> ; lcall far <seg>:<off>.  Scanning for
    // "9A" and looking back three bytes for "B8" is exactly the shape the ROM
    // uses; neither the token nor the callee is hard-coded.
    //
    TokenSite = VTX_OFFSET_NONE;
    Token     = 0;
    Reader    = 0;
    for (Scan = Site; (Scan + 5) < End; Scan++) {
      if (Code[Scan] != 0x9A) {
        continue;
      }
      if ((Scan < 3) || (Code[Scan - 3] != 0xB8)) {
        continue;
      }
      if ((Code[Scan + 3] != 0x00) || (Code[Scan + 4] != 0xF0)) {
        //
        // Only a call into the F000 segment can be the setup reader; this is a
        // cheap pre-filter, not an address assumption (the offset is derived).
        //
        continue;
      }
      TokenSite = Scan - 3;
      Token     = VtxLe16 (Code + Scan - 2);
      Reader    = ((UINT32)VtxLe16 (Code + Scan + 3) << 16) | VtxLe16 (Code + Scan + 1);
      break;
    }

    //
    // The `and al,imm8` that clears the VMX-enable bit.  The corpus carries
    // 0xF9 (ASUS P5K/P5KPL reader/writer block) and 0xFB (P5W); both clear
    // bit 2 and keep the lock bit, which is the operation, not the constant.
    //
    AndMask = 0;
    for (Scan = Site; (Scan + 1) < End; Scan++) {
      if ((Code[Scan] == 0x24) && AmiAndClearsVmx (Code[Scan + 1])) {
        AndMask = Code[Scan + 1];
        break;
      }
    }

    if ((TokenSite == VTX_OFFSET_NONE) || (AndMask == 0) || (LastWrmsr < 2) ||
        (Code[LastWrmsr - 2] != 0x0C) || (Code[LastWrmsr - 1] != 0x01))
    {
      //
      // Something writes the MSR but does not have the analysed shape.  That is
      // a different ROM generation; refuse rather than guess.
      //
      *ShapeFailure = TRUE;
      AddEvidence (Result, "ami.msr3a.shape_mismatch", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, Site,
                   (UINT32)((TokenSite == VTX_OFFSET_NONE) ? 0u : 1u) |
                   ((UINT32)(AndMask != 0) << 1), LastWrmsr);
      Site++;
      continue;
    }

    if (*WriterCount >= WriterCapacity) {
      *ShapeFailure = TRUE;
      break;
    }
    Writers[*WriterCount].Site          = Site;
    Writers[*WriterCount].Wrmsr         = LastWrmsr;
    Writers[*WriterCount].TokenSite     = TokenSite;
    Writers[*WriterCount].CallSite      = TokenSite + 3u;
    Writers[*WriterCount].Token         = Token;
    Writers[*WriterCount].ReaderAddress = Reader;
    Writers[*WriterCount].AndMask       = AndMask;
    Writers[*WriterCount].LockImmediate = TRUE;

    AddEvidence (Result, "ami.msr3a.writer", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Site, Token, Reader);
    AddEvidence (Result, "ami.msr3a.writer.token", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, TokenSite, Token, Reader);
    AddEvidence (Result, "ami.msr3a.writer.call", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Writers[*WriterCount].CallSite,
                 Reader, Token);
    (*WriterCount)++;
    Site++;
  }

  if ((*WriterCount == 0) && (ReadSites != 0)) {
    AddEvidence (Result, "ami.msr3a.read_sites_only", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, ReadSites, 0, 0);
  }
}

//
// ---------------------------------------------------------------------------
// Instruction-boundary helpers for the AMI cross-check.
// ---------------------------------------------------------------------------
//
// This is a length decoder, not an emulator.  The cross-check needs instruction
// boundaries for two structural reasons:
//
//   * the compare may sit at +18 because a ten-byte DS load precedes it, so a
//     fixed byte window is the wrong bound.  The right bound is the end of the
//     enclosing basic block: the first branch or return after the `lcall`;
//   * a raw byte search for `38 C0` finds the immediate of `and al,0x38`
//     immediately followed by the opcode C0 (`shr al,3`), and calls that
//     `cmp al,al`.  It is not an instruction, and comparing AL with AL is not
//     byte-wise corroboration of anything.
//
// Only the legacy 16/32-bit forms that occur in AMI setup code are decoded.  An
// unknown opcode returns 0; the caller then refuses rather than guessing.
//
STATIC
BOOLEAN
VtxInsnPrefix (
  IN UINT8  Byte
  )
{
  return (BOOLEAN)((Byte == 0x26) || (Byte == 0x2E) || (Byte == 0x36) ||
                   (Byte == 0x3E) || (Byte == 0x64) || (Byte == 0x65) ||
                   (Byte == 0x66) || (Byte == 0x67) ||
                   (Byte == 0xF0) || (Byte == 0xF2) || (Byte == 0xF3));
}

//
// Offset of the first opcode byte at or after At (prefixes skipped), or
// VTX_OFFSET_NONE if the prefix run is implausible or runs off the code.
//
STATIC
UINT32
VtxOpcodeAt (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  )
{
  UINT32  Cursor;
  UINT32  Count;

  Cursor = At;
  for (Count = 0; Count < 8; Count++) {
    if (Cursor >= CodeSize) {
      return VTX_OFFSET_NONE;
    }
    if (!VtxInsnPrefix (Code[Cursor])) {
      return Cursor;
    }
    Cursor++;
  }
  return VTX_OFFSET_NONE;
}

/**
  Length in bytes of the ModR/M operand at At, or 0 if it runs off the code.

  Address32 is the 0x67 state: 16-bit addressing is the 8086 form the AMI setup
  code uses, and the 32-bit form is decoded only so a stray prefix cannot make
  the walker desynchronise.
**/
STATIC
UINT32
VtxModRmLength (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At,
  IN BOOLEAN      Address32
  )
{
  UINT8   ModRm;
  UINT8   Mod;
  UINT8   Rm;
  UINT32  Length;

  if (At >= CodeSize) {
    return 0;
  }
  ModRm  = Code[At];
  Mod    = (UINT8)(ModRm >> 6);
  Rm     = (UINT8)(ModRm & 7);
  Length = 1;
  if (Mod == 3) {
    return Length;
  }
  if (!Address32) {
    if (Mod == 0) {
      if (Rm == 6) {
        Length += 2;
      }
    } else if (Mod == 1) {
      Length += 1;
    } else {
      Length += 2;
    }
    return Length;
  }
  if ((Mod == 0) && (Rm == 5)) {
    Length += 4;
  } else if (Rm == 4) {
    UINT8  Sib;

    if ((At + 1) >= CodeSize) {
      return 0;
    }
    Sib = Code[At + 1];
    Length += 1;
    if ((Mod == 0) && ((Sib & 7) == 5)) {
      Length += 4;
    } else if (Mod == 1) {
      Length += 1;
    } else if (Mod == 2) {
      Length += 4;
    }
  } else if (Mod == 1) {
    Length += 1;
  } else if (Mod == 2) {
    Length += 4;
  }
  return Length;
}

/**
  Length in bytes of the instruction at At, or 0 if it cannot be decoded.

  The operand and address sizes follow the 0x66/0x67 prefixes.  The immediate
  sizes therefore follow the CPU's mode, not a per-ROM constant.
**/
STATIC
UINT32
VtxInsnLength (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  )
{
  UINT32   Cursor;
  UINT32   Prefix;
  UINT8    Opcode;
  BOOLEAN  Operand32;
  BOOLEAN  Address32;
  BOOLEAN  HasModRm;
  UINT32   Immediate;
  UINT32   ModRmLength;

  if (At >= CodeSize) {
    return 0;
  }
  Cursor    = At;
  Operand32 = FALSE;
  Address32 = FALSE;
  for (Prefix = 0; Prefix < 8; Prefix++) {
    if (Cursor >= CodeSize) {
      return 0;
    }
    Opcode = Code[Cursor];
    if (!VtxInsnPrefix (Opcode)) {
      break;
    }
    if (Opcode == 0x66) {
      Operand32 = TRUE;
    } else if (Opcode == 0x67) {
      Address32 = TRUE;
    }
    Cursor++;
  }
  if (Prefix == 8) {
    return 0;
  }
  if (Cursor >= CodeSize) {
    return 0;
  }
  Opcode = Code[Cursor++];
  HasModRm  = FALSE;
  Immediate = 0;

  if (Opcode == 0x0F) {
    if (Cursor >= CodeSize) {
      return 0;
    }
    Opcode = Code[Cursor++];
    if ((Opcode >= 0x80) && (Opcode <= 0x8F)) {
      Immediate = Operand32 ? 4u : 2u;
    } else {
      switch (Opcode) {
        case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0B:
        case 0x0E: case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: case 0x77: case 0xA0: case 0xA1: case 0xA2:
        case 0xA8: case 0xA9: case 0xAA:
          break;
        case 0x1F: case 0xA3: case 0xAB: case 0xAF: case 0xB0: case 0xB1:
        case 0xB3: case 0xB6: case 0xB7: case 0xBB: case 0xBE: case 0xBF:
        case 0xC7:
          HasModRm = TRUE;
          break;
        case 0xBA:
          HasModRm  = TRUE;
          Immediate = 1;
          break;
        default:
          return 0;
      }
    }
  } else if (Opcode < 0x40) {
    switch (Opcode) {
      case 0x00: case 0x01: case 0x02: case 0x03:
      case 0x08: case 0x09: case 0x0A: case 0x0B:
      case 0x10: case 0x11: case 0x12: case 0x13:
      case 0x18: case 0x19: case 0x1A: case 0x1B:
      case 0x20: case 0x21: case 0x22: case 0x23:
      case 0x28: case 0x29: case 0x2A: case 0x2B:
      case 0x30: case 0x31: case 0x32: case 0x33:
      case 0x38: case 0x39: case 0x3A: case 0x3B:
        HasModRm = TRUE;
        break;
      case 0x04: case 0x0C: case 0x14: case 0x1C:
      case 0x24: case 0x2C: case 0x34: case 0x3C:
        Immediate = 1;
        break;
      case 0x05: case 0x0D: case 0x15: case 0x1D:
      case 0x25: case 0x2D: case 0x35: case 0x3D:
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0x06: case 0x07: case 0x0E: case 0x16: case 0x17:
      case 0x1E: case 0x1F: case 0x27: case 0x2F: case 0x37: case 0x3F:
        break;
      default:
        return 0;
    }
  } else if (Opcode < 0x50) {
    // inc/dec reg16/32
  } else if (Opcode < 0x60) {
    // push/pop reg16/32
  } else if (Opcode < 0x70) {
    switch (Opcode) {
      case 0x60: case 0x61: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        break;
      case 0x62: case 0x63:
        HasModRm = TRUE;
        break;
      case 0x68:
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0x69:
        HasModRm  = TRUE;
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0x6A:
        Immediate = 1;
        break;
      case 0x6B:
        HasModRm  = TRUE;
        Immediate = 1;
        break;
      default:
        return 0;
    }
  } else if (Opcode < 0x80) {
    Immediate = 1;                           // jcc rel8
  } else if (Opcode < 0x90) {
    switch (Opcode) {
      case 0x80: case 0x82:
        HasModRm  = TRUE;
        Immediate = 1;
        break;
      case 0x81:
        HasModRm  = TRUE;
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0x83:
        HasModRm  = TRUE;
        Immediate = 1;
        break;
      default:                               // 84-8F are ModR/M forms
        HasModRm = TRUE;
        break;
    }
  } else if (Opcode < 0xA0) {
    switch (Opcode) {
      case 0x9A:
        Immediate = Operand32 ? 6u : 4u;
        break;
      case 0x98: case 0x99: case 0x9B: case 0x9C: case 0x9D:
      case 0x9E: case 0x9F:
        break;
      default:
        break;                               // nop/xchg/pushf/popf/sahf/lahf
    }
  } else if (Opcode < 0xB0) {
    switch (Opcode) {
      case 0xA0: case 0xA1: case 0xA2: case 0xA3:
        Immediate = Address32 ? 4u : 2u;
        break;
      case 0xA8:
        Immediate = 1;
        break;
      case 0xA9:
        Immediate = Operand32 ? 4u : 2u;
        break;
      default:
        break;                               // string ops
    }
  } else if (Opcode < 0xC0) {
    if (Opcode < 0xB8) {
      Immediate = 1;
    } else {
      Immediate = Operand32 ? 4u : 2u;
    }
  } else if (Opcode < 0xD0) {
    switch (Opcode) {
      case 0xC0: case 0xC1:
        HasModRm  = TRUE;
        Immediate = 1;
        break;
      case 0xC2:
        Immediate = 2;
        break;
      case 0xC3:
        break;
      case 0xC4: case 0xC5:
        HasModRm = TRUE;
        break;
      case 0xC6:
        HasModRm  = TRUE;
        Immediate = 1;
        break;
      case 0xC7:
        HasModRm  = TRUE;
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0xC8:
        Immediate = 3;                       // enter imm16, imm8
        break;
      case 0xC9: case 0xCB: case 0xCC: case 0xCE: case 0xCF:
        break;
      case 0xCA:
        Immediate = 2;
        break;
      case 0xCD:
        Immediate = 1;
        break;
      default:
        return 0;
    }
  } else if (Opcode < 0xE0) {
    switch (Opcode) {
      case 0xD0: case 0xD1: case 0xD2: case 0xD3:
        HasModRm = TRUE;
        break;
      case 0xD4: case 0xD5:
        Immediate = 1;
        break;
      case 0xD6: case 0xD7:
        break;
      default:                               // D8-DF x87
        HasModRm = TRUE;
        break;
    }
  } else if (Opcode < 0xF0) {
    switch (Opcode) {
      case 0xE0: case 0xE1: case 0xE2: case 0xE3:
        Immediate = 1;
        break;
      case 0xE4: case 0xE5: case 0xE6: case 0xE7:
        Immediate = 1;
        break;
      case 0xE8: case 0xE9:
        Immediate = Operand32 ? 4u : 2u;
        break;
      case 0xEA:
        Immediate = Operand32 ? 6u : 4u;
        break;
      case 0xEB:
        Immediate = 1;
        break;
      case 0xEC: case 0xED: case 0xEE: case 0xEF:
        break;
      default:
        return 0;
    }
  } else {
    switch (Opcode) {
      case 0xF1: case 0xF4: case 0xF5:
      case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD:
        break;
      case 0xF6:
      case 0xF7:
        HasModRm = TRUE;
        if ((Cursor < CodeSize) && (((Code[Cursor] >> 3) & 7) < 2)) {
          Immediate = (Opcode == 0xF6) ? 1u : (Operand32 ? 4u : 2u);
        }
        break;
      case 0xFE: case 0xFF:
        HasModRm = TRUE;
        break;
      default:
        return 0;
    }
  }

  if (HasModRm) {
    ModRmLength = VtxModRmLength (Code, CodeSize, Cursor, Address32);
    if (ModRmLength == 0) {
      return 0;
    }
    Cursor += ModRmLength;
  }
  if ((Cursor + Immediate) > CodeSize) {
    return 0;
  }
  return (Cursor + Immediate) - At;
}

//
// True if the instruction at At is a conditional branch that tests equality:
// short JZ/JNZ (74/75) or near JZ/JNZ (0F 84/85).  A magnitude branch (JBE and
// friends) is deliberately not equality: P5K's 3700 site is
// `cmp al,bl; jbe; xchg bl,al`, a min/clamp helper, not the setup reader's
// cross-check.
//
STATIC
BOOLEAN
VtxInsnIsEqualityBranch (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  )
{
  UINT32  OpcodeAt;

  OpcodeAt = VtxOpcodeAt (Code, CodeSize, At);
  if (OpcodeAt == VTX_OFFSET_NONE) {
    return FALSE;
  }
  if ((Code[OpcodeAt] == 0x74) || (Code[OpcodeAt] == 0x75)) {
    return TRUE;
  }
  if (((OpcodeAt + 1) < CodeSize) && (Code[OpcodeAt] == 0x0F) &&
      ((Code[OpcodeAt + 1] == 0x84) || (Code[OpcodeAt + 1] == 0x85)))
  {
    return TRUE;
  }
  return FALSE;
}

//
// True if the instruction at At ends a basic block: branch, return, interrupt
// or halt.  A call is not a block end - it returns to the next instruction.
//
STATIC
BOOLEAN
VtxInsnEndsBlock (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  )
{
  UINT32  OpcodeAt;
  UINT8   Opcode;

  OpcodeAt = VtxOpcodeAt (Code, CodeSize, At);
  if (OpcodeAt == VTX_OFFSET_NONE) {
    return TRUE;
  }
  Opcode = Code[OpcodeAt];
  if (((Opcode >= 0x70) && (Opcode <= 0x7F)) ||
      ((Opcode >= 0xE0) && (Opcode <= 0xE3)) ||
      (Opcode == 0xE9) || (Opcode == 0xEA) || (Opcode == 0xEB) ||
      (Opcode == 0xC2) || (Opcode == 0xC3) || (Opcode == 0xCA) ||
      (Opcode == 0xCB) || (Opcode == 0xCC) || (Opcode == 0xCD) ||
      (Opcode == 0xCE) || (Opcode == 0xCF) || (Opcode == 0xF4))
  {
    return TRUE;
  }
  if (((OpcodeAt + 1) < CodeSize) && (Opcode == 0x0F) &&
      (Code[OpcodeAt + 1] >= 0x80) && (Code[OpcodeAt + 1] <= 0x8F))
  {
    return TRUE;
  }
  return FALSE;
}

/**
  If the instruction at At is `cmp al, r8` with r8 != AL, return r8's encoding
  (0..7, where AH is 4) and the compare's opcode offset; else return 0xFF.

  38 /r is `cmp r/m8,r8` with rm == AL (`cmp al,r8`); 3A /r is `cmp r8,r/m8`
  with reg == AL, the same comparison written the other way round.  Both are
  accepted because equality is symmetric; the corpus uses 38 E0 (AH), 38 F8
  (BH) and 38 D8 (BL).  AL against AL is rejected: it compares the value with
  itself and corroborates nothing.
**/
STATIC
UINT8
VtxCmpAlOther (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       At,
  OUT UINT32       *CmpAt
  )
{
  UINT32  OpcodeAt;
  UINT8   ModRm;
  UINT8   Mod;
  UINT8   Reg;
  UINT8   Rm;

  OpcodeAt = VtxOpcodeAt (Code, CodeSize, At);
  if ((OpcodeAt == VTX_OFFSET_NONE) || ((OpcodeAt + 1) >= CodeSize)) {
    return 0xFF;
  }
  if ((Code[OpcodeAt] != 0x38) && (Code[OpcodeAt] != 0x3A)) {
    return 0xFF;
  }
  ModRm = Code[OpcodeAt + 1];
  Mod   = (UINT8)(ModRm >> 6);
  Reg   = (UINT8)((ModRm >> 3) & 7);
  Rm    = (UINT8)(ModRm & 7);
  if (Mod != 3) {
    return 0xFF;
  }
  if ((Code[OpcodeAt] == 0x38) && (Rm == 0) && (Reg != 0)) {
    *CmpAt = OpcodeAt;
    return Reg;
  }
  if ((Code[OpcodeAt] == 0x3A) && (Reg == 0) && (Rm != 0)) {
    *CmpAt = OpcodeAt;
    return Rm;
  }
  return 0xFF;
}

/**
  Find the byte-wide consumer of the setup token read at TokenSite.

  The `mov ax,<token>` and its `lcall <reader>` are 8 bytes.  From there the
  walker decodes instructions until the compare is found or the basic block
  ends.  The bound is the first branch or return, not a byte count: the corpus
  inserts a ten-byte DS/segment load before `cmp al,ah`, which puts the compare
  at +18, and any fixed 14- or 128-byte window is a guess about that prologue.

  A compare counts only when its flags are consumed by the immediately following
  equality branch.  That is the cross-check shape (`cmp al,ah; je`) and it is
  what separates it from P5K's `cmp al,bl; jbe; xchg bl,al` clamp helper.
**/
STATIC
BOOLEAN
AmiCrossConsumer (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       TokenSite,
  OUT UINT32       *CmpSite,
  OUT UINT8        *CmpReg,
  OUT BOOLEAN      *SawNonEquality
  )
{
  UINT32  At;
  UINT32  Length;
  UINT32  CompareAt;
  UINT8   Other;

  *CmpSite        = VTX_OFFSET_NONE;
  *CmpReg         = 0;
  *SawNonEquality = FALSE;

  //
  // B8 imm16 (3) + 9A ptr16:16 (5).
  //
  At = TokenSite + 8;
  while (At < CodeSize) {
    Length = VtxInsnLength (Code, CodeSize, At);
    if (Length == 0) {
      return FALSE;
    }

    Other = VtxCmpAlOther (Code, CodeSize, At, &CompareAt);
    if (Other != 0xFF) {
      UINT32  Next;

      Next = At + Length;
      if (VtxInsnIsEqualityBranch (Code, CodeSize, Next)) {
        *CmpSite = CompareAt;
        *CmpReg  = Other;
        return TRUE;
      }
      if (VtxInsnEndsBlock (Code, CodeSize, Next)) {
        *CmpSite        = CompareAt;
        *CmpReg         = Other;
        *SawNonEquality = TRUE;
        return FALSE;
      }
    }

    if (VtxInsnEndsBlock (Code, CodeSize, At)) {
      return FALSE;
    }
    At += Length;
  }
  return FALSE;
}

/**
  The second-token cross-check (ROM_SELF_ANALYSIS section 3.5 C1).

  The same ROM reads a second setup question through the SAME setup reader and
  consumes it byte-wise.  That token must decode to a different width class; a
  decoder with the width rule wrong cannot pass both.

  Three structural tolerances are applied, and only these three:

    1. the compare register is not fixed - `cmp al,ah`, `cmp al,bh` and
       `cmp al,bl` all compare the returned byte with another 8-bit value;
    2. the consumer is bounded by its basic block, not by 14 (or 128) bytes;
    3. several wide tokens may match.  Two different width-8 tokens agree on
       the width class, so they corroborate it.  Different widths would be a
       genuine disagreement and are ambiguous.

  P5K / P5K SE are the trap: their 0x3700/0x36E0 width-3 reads end in
  `cmp al,bl; jbe; xchg bl,al`, a clamp helper, and the old code used them only
  because it wanted any `38 D8`.  That is not the setup reader's cross-check:
  it never tests equality.  The width-8 pair (`0x8300`/`cmp al,ah` and
  `0x82C0`/`cmp al,bh`) is the real cross-check, and it is accepted here.
**/
STATIC
BOOLEAN
AmiCrossCheck (
  IN  CONST VTX_SLAB       *Slab,
  IN  OUT VTX_ROM_ANALYSIS *Result,
  IN  UINT16               WriterToken,
  IN  UINT8                WriterWidth,
  IN  UINT32               ReaderAddress,
  IN  UINT32               WriterCount,
  IN  CONST UINT32         *WriterTokenSites,
  OUT UINT16               *CrossToken,
  OUT UINT32               *CrossSite
  )
{
  CONST UINT8  *Code;
  UINT32       CodeSize;
  UINT32       Scan;
  UINT32       TokenSite;
  UINT16       Token;
  UINT8        Width;
  UINT32       MatchCount;
  UINT16       MatchToken;
  UINT32       MatchSite;
  UINT8        MatchWidth;
  UINT32       CmpSite;
  UINT8        CmpReg;
  BOOLEAN      SawNonEquality;
  UINT32       Index;

  Code       = Slab->Data;
  CodeSize   = Slab->Size;
  MatchCount = 0;
  MatchToken = 0;
  MatchSite  = VTX_OFFSET_NONE;
  MatchWidth = 0;

  for (Scan = 0; (Scan + 5) < CodeSize; Scan++) {
    if (Code[Scan] != 0x9A) {
      continue;
    }
    if ((Scan < 3) || (Code[Scan - 3] != 0xB8)) {
      continue;
    }
    TokenSite = Scan - 3;
    if ((((UINT32)VtxLe16 (Code + Scan + 3) << 16) | VtxLe16 (Code + Scan + 1)) !=
        ReaderAddress)
    {
      continue;
    }
    Token = VtxLe16 (Code + Scan - 2);
    if (Token == WriterToken) {
      continue;
    }
    for (Index = 0; Index < WriterCount; Index++) {
      if (WriterTokenSites[Index] == TokenSite) {
        break;
      }
    }
    if (Index < WriterCount) {
      continue;
    }

    Width = (UINT8)(((Token >> 12) == 0) ? 16 : (Token >> 12));
    if (Width == WriterWidth) {
      continue;
    }

    if (!AmiCrossConsumer (Code, CodeSize, TokenSite, &CmpSite, &CmpReg,
                           &SawNonEquality))
    {
      if (SawNonEquality) {
        AddEvidence (Result, "ami.cross_check.not_equality", VTX_OFFSET_NONE,
                     Result->AmiSlabPartRomOffset, TokenSite, Token, CmpSite);
      }
      continue;
    }

    if (MatchCount == 0) {
      MatchToken = Token;
      MatchSite  = TokenSite;
      MatchWidth = Width;
      MatchCount = 1;
    } else if (Width != MatchWidth) {
      AddEvidence (Result, "ami.cross_check.ambiguous", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, TokenSite, Token, MatchToken);
      return FALSE;
    } else {
      //
      // A second token of the same width class.  The token values are
      // different setup questions, so their bank/index/bit payloads are
      // expected to differ; the width is the derivation the cross-check tests.
      //
      MatchCount++;
      AddEvidence (Result, "ami.cross_check.agree", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, TokenSite, Token, Width);
    }
  }

  if (MatchCount == 0) {
    return FALSE;
  }
  *CrossToken = MatchToken;
  *CrossSite  = MatchSite;
  AddEvidence (Result, "ami.cross_check.token", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, MatchSite, MatchToken, WriterWidth);
  return TRUE;
}

/**
  Locate the RUN_CSEG token decoder arithmetic: `and bx,0FFFh` / `shr bx,3` /
  `shr dx,0Ch` / `mov bx,8; div bx`.  This is what makes the token arithmetic a
  fact read from the image instead of an assumption (section 17.4).
**/
STATIC
BOOLEAN
AmiCheckDecoder (
  IN  CONST VTX_SLAB       *Slab,
  IN  UINT32               RunStart,
  IN  UINT32               RunEnd,
  IN  OUT VTX_ROM_ANALYSIS *Result
  )
{
  CONST UINT8  *Code;
  UINT32       AndBx;
  UINT32       ShrBx;
  UINT32       ShrDx;
  UINT32       DivBx;
  UINT32       Scan;

  Code  = Slab->Data;
  AndBx = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\x81\xE3\xFF\x0F", 4, RunStart, RunEnd);
  if (AndBx == VTX_OFFSET_NONE) {
    return FALSE;
  }
  ShrBx = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\xC1\xEB\x03", 3, AndBx, AndBx + 0x20);
  ShrDx = VTX_OFFSET_NONE;
  for (Scan = (AndBx > 0x40) ? (AndBx - 0x40) : 0;
       (Scan + 2) < (AndBx + 0x40) && (Scan + 2) < Slab->Size;
       Scan++)
  {
    if ((Code[Scan] == 0xC1) && (Code[Scan + 1] == 0xEA) && (Code[Scan + 2] == 0x0C)) {
      ShrDx = Scan;
      break;
    }
  }
  //
  // The divide-by-8 helper.  It is NOT part of the function that carries the
  // anchor: in the ASUS images themselves there are five ret/retf instructions
  // between `and bx,0FFFh` and this helper, and in the ASRock/Biostar/ECS
  // builds the helper sits at anchor+129.  A "stop at the next function end"
  // bound would therefore cut off the instruction in the images that already
  // answer.  The structural bound is the enclosing RUN_CSEG code block (its
  // start and end are read from the SLAB container, not from a constant), and
  // the match is the complete arithmetic idiom
  //
  //   mov ax,bx ; xor dx,dx ; mov bx,8 ; div bx ; mov cl,dl
  //
  // which is the divide-by-8 whose quotient is the CMOS byte and whose
  // remainder is the bit.  It occurs exactly once per measured RUN_CSEG
  // (6 ASUS controls + 12 non-ASUS images that reach this point), so the
  // block-wide scan is more specific than the old 0x80 window, not less.
  //
  DivBx = VtxFind (Code, Slab->Size,
                   (CONST UINT8 *)"\x8B\xC3\x33\xD2\xBB\x08\x00\xF7\xF3\x8A\xCA", 11,
                   AndBx, RunEnd);
  if (DivBx != VTX_OFFSET_NONE) {
    DivBx += 4;                  // point at `mov bx,8`, as the evidence records it
  }
  if ((ShrBx == VTX_OFFSET_NONE) || (ShrDx == VTX_OFFSET_NONE) || (DivBx == VTX_OFFSET_NONE)) {
    AddEvidence (Result, "ami.decoder.partial", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, AndBx, ShrBx, ShrDx);
    return FALSE;
  }
  AddEvidence (Result, "ami.decoder.and_bx_0fff", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, AndBx, 0, 0);
  AddEvidence (Result, "ami.decoder.shr_bx_3", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, ShrBx, 0, 0);
  AddEvidence (Result, "ami.decoder.shr_dx_0c", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, ShrDx, 0, 0);
  AddEvidence (Result, "ami.decoder.div_bx_8", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, DivBx, 0, 0);
  return TRUE;
}

/**
  The extended-bank route: `cmp al,0x80` / `jae` / `sub al,0x80` and the
  `out 0x72` / `out 0x73` primitives.

  Required whenever the derived logical byte is >= 0x80, because then the answer
  is only correct if this image really routes that byte through ports 0x72/0x73
  (section 17.4 "Bank evidence").
**/
STATIC
BOOLEAN
AmiCheckBankRoute (
  IN  CONST VTX_SLAB       *Slab,
  IN  UINT32               RunStart,
  IN  UINT32               RunEnd,
  IN  OUT VTX_ROM_ANALYSIS *Result
  )
{
  CONST UINT8  *Code;
  UINT32       Wrapper;
  UINT32       Out72;
  UINT32       Out73;
  UINT32       Sub80;

  Code    = Slab->Data;
  Wrapper = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\x3C\x80\x73\x05", 4, RunStart, RunEnd);
  Out72   = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\xE6\x72", 2, 0, Slab->Size);
  Out73   = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\xE6\x73", 2, 0, Slab->Size);
  Sub80   = VTX_OFFSET_NONE;
  if (Wrapper != VTX_OFFSET_NONE) {
    Sub80 = VtxFind (Code, Slab->Size, (CONST UINT8 *)"\x2C\x80", 2, Wrapper, Wrapper + 0x20);
  }
  if ((Wrapper == VTX_OFFSET_NONE) || (Out72 == VTX_OFFSET_NONE) ||
      (Out73 == VTX_OFFSET_NONE) || (Sub80 == VTX_OFFSET_NONE))
  {
    AddEvidence (Result, "ami.bank_route.missing", VTX_OFFSET_NONE,
                 Result->AmiSlabPartRomOffset, Wrapper, Out72, Out73);
    return FALSE;
  }
  AddEvidence (Result, "ami.bank_route.wrapper", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Wrapper, 0, 0);
  AddEvidence (Result, "ami.bank_route.sub_80", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Sub80, 0, 0);
  AddEvidence (Result, "ami.bank_route.out_72", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Out72, 0, 0);
  AddEvidence (Result, "ami.bank_route.out_73", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Out73, 0, 0);
  return TRUE;
}

//
// ---------------------------------------------------------------------------
// 6. AMI: the CMOS checksums
// ---------------------------------------------------------------------------
//

/**
  Locate the two AMIBIOS8 checksum writers and the exclusion table.

  The writer is `pushal; mov cx,0x1E; mov si,0x10` followed, after the first
  sum, by `sub cx,0x36; mov si,0x37`.  The second sum's upper bound is the
  variable loaded by `mov cx,cs:[Vw]` just before the routine; Vw's static value
  is 0x00F5 in every measured image, so the second range is 0x37..0xF5.

  The table at the located site is the exclusion list of
  docs/CMOS_TOGGLE_DESIGN.md section 2.3; its length is read from the image, not
  assumed.  The located table must list the four checksum bytes themselves,
  which is what distinguishes the real table from a coincidence.
**/
STATIC
BOOLEAN
AmiFindChecksums (
  IN  CONST VTX_SLAB       *Slab,
  IN  UINT32               RunStart,
  IN  UINT32               RunEnd,
  IN  OUT VTX_ROM_ANALYSIS *Result
  )
{
  CONST UINT8  *Code;
  UINT32       CodeSize;
  UINT32       Writer;
  UINT32       Writer2;
  UINT32       VarSeq;
  UINT32       Var;
  UINT32       VarValue;
  UINT32       TableAt;
  UINT32       Count;
  UINT32       Index;
  UINT8        Exclusions[VTX_MAX_EXCLUSIONS];
  UINT32       CoverageStart;
  UINT32       CoverageEnd;
  UINT32       TargetByte;
  UINT32       LastSummed;
  UINT32       BytesSummed;
  BOOLEAN      Covers;
  BOOLEAN      Has2E;
  BOOLEAN      Has2F;
  BOOLEAN      Has3E;
  BOOLEAN      Has3F;

  Code     = Slab->Data;
  CodeSize = Slab->Size;

  //
  // The first sum's shape: pushal (optionally with the 0x66 operand prefix),
  // mov cx,0x1E, mov si,0x10.
  //
  Writer = VtxFind (Code, CodeSize, (CONST UINT8 *)"\x66\x60\xB9\x1E\x00\xBE\x10\x00",
                    8, RunStart, RunEnd);
  if (Writer == VTX_OFFSET_NONE) {
    Writer = VtxFind (Code, CodeSize, (CONST UINT8 *)"\x60\xB9\x1E\x00\xBE\x10\x00",
                      7, RunStart, RunEnd);
  }
  if (Writer == VTX_OFFSET_NONE) {
    return FALSE;
  }

  //
  // Vw: `mov cx,cs:[disp16]` (2E 8B 0E) within the 0x20 bytes before the
  // writer.  Vw is an offset inside RUN_CSEG (which loads at 0xF000), so the
  // value is read from RunStart + Vw.
  //
  VarSeq = VtxRFind (Code, (Writer > 0x20) ? (Writer - 0x20) : 0, Writer,
                     (CONST UINT8 *)"\x2E\x8B\x0E", 3);
  if (VarSeq == VTX_OFFSET_NONE) {
    return FALSE;
  }
  Var = VtxLe16 (Code + VarSeq + 3);
  if ((RunStart + Var + 2) > CodeSize) {
    return FALSE;
  }
  VarValue = VtxLe16 (Code + RunStart + Var);
  if ((VarValue <= 0x37) || (VarValue > 0xFF)) {
    return FALSE;
  }

  //
  // The second sum: `sub cx,0x36 ; mov si,0x37`, then `mov bx,0x2E` for the
  // first storage byte and `mov bx,0x3E` for the second.
  //
  Writer2 = VtxFind (Code, CodeSize, (CONST UINT8 *)"\x83\xE9\x36\xBE\x37\x00", 6,
                     Writer, Writer + 0x100);
  if (Writer2 == VTX_OFFSET_NONE) {
    return FALSE;
  }
  if ((VtxFind (Code, CodeSize, (CONST UINT8 *)"\xBB\x2E\x00", 3, Writer, Writer + 0x80) ==
       VTX_OFFSET_NONE) ||
      (VtxFind (Code, CodeSize, (CONST UINT8 *)"\xBB\x3E\x00", 3, Writer2, Writer2 + 0x80) ==
       VTX_OFFSET_NONE))
  {
    return FALSE;
  }

  //
  // The exclusion table: consecutive u16 entries, 0-terminated, starting with
  // 0x2E 0x2F 0x33 0x34 0x35 0x36 0x3E 0x3F.
  //
  TableAt = VtxFind (Code, CodeSize,
                     (CONST UINT8 *)"\x2E\x00\x2F\x00\x33\x00\x34\x00\x35\x00\x36\x00\x3E\x00\x3F\x00",
                     16, 0, CodeSize);
  if (TableAt == VTX_OFFSET_NONE) {
    return FALSE;
  }
  Count = 0;
  while ((Count < VTX_MAX_EXCLUSIONS) && ((TableAt + (2 * Count) + 2) <= CodeSize)) {
    UINT16  Value;

    Value = VtxLe16 (Code + TableAt + (2 * Count));
    if (Value == 0) {
      break;
    }
    if (Value > 0xFF) {
      return FALSE;
    }
    Exclusions[Count] = (UINT8)Value;
    Count++;
  }
  if (Count < 8) {
    return FALSE;
  }

  Has2E = FALSE;
  Has2F = FALSE;
  Has3E = FALSE;
  Has3F = FALSE;
  for (Index = 0; Index < Count; Index++) {
    if (Exclusions[Index] == 0x2E) {
      Has2E = TRUE;
    }
    if (Exclusions[Index] == 0x2F) {
      Has2F = TRUE;
    }
    if (Exclusions[Index] == 0x3E) {
      Has3E = TRUE;
    }
    if (Exclusions[Index] == 0x3F) {
      Has3F = TRUE;
    }
  }
  if (!(Has2E && Has2F && Has3E && Has3F)) {
    return FALSE;
  }

  //
  // Build the two checksums.
  //
  VtxZero (&Result->Checksums[0], sizeof (Result->Checksums[0]));
  Result->Checksums[0].Kind      = VTX_CHECKSUM_AMI_2E2F;
  Result->Checksums[0].StorageHi = 0x2E;
  Result->Checksums[0].StorageLo = 0x2F;
  Result->Checksums[0].Start     = 0x10;
  Result->Checksums[0].End       = 0x2D;
  Result->Checksums[0].Site      = Writer;

  VtxZero (&Result->Checksums[1], sizeof (Result->Checksums[1]));
  Result->Checksums[1].Kind           = VTX_CHECKSUM_AMI_3E3F;
  Result->Checksums[1].StorageHi      = 0x3E;
  Result->Checksums[1].StorageLo      = 0x3F;
  Result->Checksums[1].Start          = 0x37;
  Result->Checksums[1].End            = (UINT8)VarValue;
  Result->Checksums[1].Site           = Writer2;
  Result->Checksums[1].ExclusionCount = (UINT16)Count;
  for (Index = 0; Index < Count; Index++) {
    Result->Checksums[1].Exclusions[Index] = Exclusions[Index];
  }

  //
  // Effective coverage of the second sum, and whether it includes the target.
  //
  CoverageStart = Result->Checksums[1].Start;
  CoverageEnd   = Result->Checksums[1].End;
  TargetByte    = Result->CmosIndex;
  if (Result->Bank == VTX_BANK_EXTENDED) {
    TargetByte = 0x80u + Result->CmosIndex;
  }
  LastSummed  = 0;
  BytesSummed = 0;
  Covers      = FALSE;
  for (Index = CoverageStart; Index <= CoverageEnd; Index++) {
    BOOLEAN  Excluded;
    UINT32   J;

    Excluded = FALSE;
    for (J = 0; J < Count; J++) {
      if (Exclusions[J] == Index) {
        Excluded = TRUE;
        break;
      }
    }
    if (Excluded) {
      continue;
    }
    LastSummed = Index;
    BytesSummed++;
    if (Index == TargetByte) {
      Covers = TRUE;
    }
  }
  Result->Checksums[1].LastSummed   = (UINT8)LastSummed;
  Result->Checksums[1].BytesSummed  = (UINT16)BytesSummed;
  Result->Checksums[1].CoversTarget = Covers;

  //
  // The first sum: 0x10..0x2D, no exclusions.
  //
  LastSummed  = 0;
  BytesSummed = 0;
  Covers      = FALSE;
  for (Index = 0x10; Index <= 0x2D; Index++) {
    LastSummed = Index;
    BytesSummed++;
    if (Index == TargetByte) {
      Covers = TRUE;
    }
  }
  Result->Checksums[0].LastSummed   = (UINT8)LastSummed;
  Result->Checksums[0].BytesSummed  = (UINT16)BytesSummed;
  Result->Checksums[0].CoversTarget = Covers;

  Result->ChecksumCount = 2;
  AddEvidence (Result, "ami.checksum.writer_2e2f", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Writer, 0x2E, 0x10);
  AddEvidence (Result, "ami.checksum.writer_3e3f", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, Writer2, 0x3E, 0x37);
  AddEvidence (Result, "ami.checksum.bound_var", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, RunStart + Var, Var, VarValue);
  AddEvidence (Result, "ami.checksum.exclusion_table", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, TableAt, Count, 0U);
  AddEvidence (Result, "ami.checksum.coverage", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, CoverageStart, CoverageEnd, BytesSummed);
  AddEvidence (Result, "ami.checksum.last_summed", VTX_OFFSET_NONE,
               Result->AmiSlabPartRomOffset, LastSummed, 0, 0);

  //
  // Select the checksum that covers the derived byte.  If neither does, the
  // byte is not protected by a sum this module understands - refuse.
  //
  for (Index = 0; Index < 2; Index++) {
    if (Result->Checksums[Index].CoversTarget) {
      Result->ChecksumKind         = Result->Checksums[Index].Kind;
      Result->CoverageStart        = Result->Checksums[Index].Start;
      Result->CoverageEnd          = Result->Checksums[Index].End;
      Result->CoverageCoversTarget = TRUE;
      Result->ChecksumSites[0]     = Result->Checksums[Index].Site;
      Result->ChecksumSites[1]     = Result->Checksums[Index ^ 1].Site;
      AddEvidence (Result, "ami.checksum.selected", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, (UINT32)Result->ChecksumKind,
                   Result->Checksums[Index].Start, Result->Checksums[Index].End);
      break;
    }
  }
  if (Index == 2) {
    Refuse (Result, VTX_REFUSED_AMI_CHECKSUM_NOT_COVER,
            "the derived CMOS byte is outside both checksum ranges or excluded from them");
    return TRUE;
  }
  return TRUE;
}

//
// ---------------------------------------------------------------------------
// 6b. AMD SVM: the VM_CR writer (MSR 0xC0010114) and its setup gate
// ---------------------------------------------------------------------------
//
// The Intel gate is MSR 0x3A; the AMD gate is VM_CR, MSR 0xC0010114:
//
//   bit 4  SVMDIS  1 = SVM disabled
//   bit 3  LOCK    1 = SVMDIS cannot be changed until reset
//
// A BIOS that "disables AMD-V" sets SVMDIS and LOCK.  A BIOS that leaves VM_CR
// alone lets software set EFER.SVME itself, which is the better outcome and is
// reported as NO_GATE.  The writer shapes in the measured K8/K10 corpus are:
//
//   * bts/btr on AX (M3A32-MVP Deluxe): `mov ecx,0xC0010114; rdmsr; btr ax,4;
//     ... bts ax,4; bts ax,3; wrmsr` - a conditional writer whose path follows
//     a setup bit;
//   * bts on AX, unconditional once the setup bit is set (M2A-VM, Crosshair):
//     `mov ecx,VM_CR; rdmsr; bts eax,4; bts eax,3; wrmsr`, reached from a
//     caller that tests the item first;
//   * or/and immediate forms (`or eax,0x18`, `and eax,~0x10`, `or eax,0x08`)
//     which the task names; they are accepted by the same bit parser.
//
// The setup gate itself is read in one of three ways, all measured or named:
//   * the AMI token shape (`mov ax,<token>; lcall <setup reader>`) - the same
//     arithmetic and the same four gates as the Intel path;
//   * a direct call gate (`mov ax,(mask << 8) | index; call <CMOS helper>`) -
//     the Award 6.00PG shape on the ASUS AMD boards;
//   * an inline read (`mov al,<index>; out 0x70; in al,0x71; bt ax,<bit>`).
//
// The bit map and the checksum are properties of the image, not of the gate,
// so they run unchanged on every AMD answer that has a CMOS byte.
//

#define VTX_AMD_WINDOW  0x100u

typedef struct {
  UINT32   Site;          ///< first `mov ecx,0xC0010114` of the routine
  UINT32   Sites[VTX_MAX_WRITERS];  ///< all VM_CR sites that reach the same wrmsr
  UINT32   SiteCount;
  UINT32   Wrmsr;         ///< the `wrmsr` every site reaches
  UINT32   GateSite;      ///< the `mov ax,<imm>` / `mov al,<imm>` of the gate
  UINT32   GateReader;    ///< token shape: the setup-reader entry
  UINT32   TestSite;      ///< the instruction whose flag the gate branch tests
  UINT16   Token;         ///< token shape: the setup token
  UINT8    Index;         ///< direct shape: the logical CMOS byte
  UINT16   Mask;          ///< direct shape: the mask at that byte
  UINT8    GateValue;     ///< gate value that selects the SVMDIS-setting path
  UINT8    Source;        ///< VTX_AMD_GATE_SOURCE
  UINT32   ValueMax;      ///< expected VM_CR value on the SVMDIS path
  UINT32   ValueMin;      ///< expected value on the other path (0 if it skips)
  BOOLEAN  HasOther;
} VTX_AMD_WRITER;

/**
  Is the instruction at At preceded by an operand-size override (0x66)?
**/
STATIC
BOOLEAN
AmdOperand32 (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       At
  )
{
  UINT32  Cursor;

  Cursor = At;
  while ((Cursor < CodeSize) && VtxInsnPrefix (Code[Cursor])) {
    if (Code[Cursor] == 0x66) {
      return TRUE;
    }
    Cursor++;
  }
  return FALSE;
}

/**
  Is Mask a contiguous field?  On success *Bit is its lowest bit and *Width its
  bit count.  A non-contiguous mask is not a setup item.
**/
STATIC
BOOLEAN
AmdMaskField (
  IN  UINT16  Mask,
  OUT UINT8   *Bit,
  OUT UINT8   *Width
  )
{
  UINT8  Low;
  UINT8  Wide;

  if (Mask == 0) {
    return FALSE;
  }
  Low  = VtxLowestBit (Mask);
  Wide = VtxFieldWidth (Mask, Low);
  if ((Wide == 0) ||
      (((UINT16)(((1u << Wide) - 1u) << Low)) != Mask))
  {
    return FALSE;
  }
  *Bit   = Low;
  *Width = Wide;
  return TRUE;
}

/**
  Does the code at Addr look like a CMOS read helper?

  The measured Award helper (raw 0xE2B80 / 0xE6F40) starts with the standard
  bank pair and continues into the extended pair, so either pair is evidence.
  A `ret` close by keeps a random byte pair from qualifying.
**/
STATIC
BOOLEAN
AmdCmosHelperAt (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       Addr
  )
{
  UINT32  At;
  UINT32  Limit;
  BOOLEAN SawOut70;
  BOOLEAN SawIn71;
  BOOLEAN SawOut72;
  BOOLEAN SawIn73;
  BOOLEAN SawRet;

  if ((Addr >= CodeSize) || ((Addr + 0x40u) > CodeSize)) {
    return FALSE;
  }
  SawOut70 = FALSE;
  SawIn71  = FALSE;
  SawOut72 = FALSE;
  SawIn73  = FALSE;
  SawRet   = FALSE;
  Limit    = Addr + 0x40u;
  for (At = Addr; (At + 1) < Limit; At++) {
    if ((Code[At] == 0xE6) && (Code[At + 1] == 0x70)) {
      SawOut70 = TRUE;
    }
    if ((Code[At] == 0xE4) && (Code[At + 1] == 0x71)) {
      SawIn71 = TRUE;
    }
    if ((Code[At] == 0xE6) && (Code[At + 1] == 0x72)) {
      SawOut72 = TRUE;
    }
    if ((Code[At] == 0xE4) && (Code[At + 1] == 0x73)) {
      SawIn73 = TRUE;
    }
    if (Code[At] == 0xC3) {
      SawRet = TRUE;
    }
  }
  if (!SawRet) {
    return FALSE;
  }
  return (BOOLEAN)((SawOut70 && SawIn71) || (SawOut72 && SawIn73));
}

/**
  Resolve a near or far call to a CMOS helper.

  A near call is a 16-bit segment-relative transfer, so its target is
  `(call + 3 + rel16) & 0xFFFF` inside whatever segment the code is mapped at.
  The segment base is not stored in the call; the four bases Award and AMI
  images use (0xE0000, 0xF0000, 0xD0000 and 0xC0000) are tried, and the helper
  content decides.  The absolute file offset is tried too, for callers that
  pass a flat buffer.
**/
STATIC
BOOLEAN
AmdResolveCall (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       CallAt,
  OUT UINT32       *Target
  )
{
  UINT32   Rel;
  UINT32   Raw;
  UINT32   Addr;
  UINT32   Bases[5];
  UINT32   Index;
  UINT16   Off;
  UINT16   Seg;

  if ((CallAt + 3) > CodeSize) {
    return FALSE;
  }
  if (Code[CallAt] == 0xE8) {
    Rel = (UINT32)Code[CallAt + 1] | ((UINT32)Code[CallAt + 2] << 8);
    Raw = (CallAt + 3 + Rel) & 0xFFFFu;
    Bases[0] = 0xE0000u;
    Bases[1] = 0xF0000u;
    Bases[2] = 0xD0000u;
    Bases[3] = 0xC0000u;
    Bases[4] = 0;
    for (Index = 0; Index < 5; Index++) {
      Addr = Bases[Index] + Raw;
      if ((Addr < CodeSize) && AmdCmosHelperAt (Code, CodeSize, Addr)) {
        *Target = Addr;
        return TRUE;
      }
    }
    Addr = CallAt + 3 + Rel;
    if ((Addr < CodeSize) && AmdCmosHelperAt (Code, CodeSize, Addr)) {
      *Target = Addr;
      return TRUE;
    }
    return FALSE;
  }
  if (Code[CallAt] == 0x9A) {
    if ((CallAt + 5) > CodeSize) {
      return FALSE;
    }
    Off = VtxLe16 (Code + CallAt + 1);
    Seg = VtxLe16 (Code + CallAt + 3);
    Addr = ((UINT32)Seg << 4) + Off;
    if ((Addr < CodeSize) && AmdCmosHelperAt (Code, CodeSize, Addr)) {
      *Target = Addr;
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Find a bit test/compare that consumes a byte-wide setup answer.

  `bt ax,<n>` (0F BA E0 n), `test al,<mask>` (A8 n / F6 C0 n) and
  `and al,<mask>` (24 n) are the shapes the corpus uses.  The mask is returned
  as a contiguous field; the caller rejects a non-contiguous one.
**/
STATIC
BOOLEAN
AmdFindBitTest (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       From,
  IN  UINT32       To,
  OUT UINT32       *TestAt,
  OUT UINT16       *Mask
  )
{
  UINT32  At;
  UINT32  Limit;
  UINT8   Op;

  Limit = To;
  if (Limit > (From + 0x18u)) {
    Limit = From + 0x18u;
  }
  if (Limit > CodeSize) {
    Limit = CodeSize;
  }
  for (At = From; (At + 1) < Limit; At++) {
    Op = Code[At];
    if ((Op == 0x0F) && ((At + 3) < Limit) && (Code[At + 1] == 0xBA) &&
        ((Code[At + 2] == 0xE0) || (Code[At + 2] == 0xE8)))
    {
      if (Code[At + 3] < 16) {
        *TestAt = At;
        *Mask   = (UINT16)(1u << Code[At + 3]);
        return TRUE;
      }
    }
    if ((Op == 0xA8) || ((Op == 0x24) && ((At + 1) < Limit)) ||
        ((Op == 0xF6) && ((At + 2) < Limit) && (Code[At + 1] == 0xC0)))
    {
      UINT32  ImmAt;

      ImmAt = At + 1;
      if (Op == 0xF6) {
        ImmAt = At + 2;
      }
      if ((Code[ImmAt] != 0) && (Code[ImmAt] != 0xFF)) {
        *TestAt = At;
        *Mask   = Code[ImmAt];
        return TRUE;
      }
    }
  }
  return FALSE;
}

/**
  Walk the bit operations that touch VM_CR bits 3/4 between two offsets.

  The set/clear masks are reconstructed from every accepted operation, not
  from one encoding: `bts`/`btr` on AX or EAX, `or`/`and` with an 8-, 16- or
  32-bit immediate.  Only bits 3 and 4 are kept; the rest of VM_CR is not this
  gate.
**/
STATIC
BOOLEAN
AmdBitsBetween (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       From,
  IN  UINT32       To,
  OUT UINT32       *SetMask,
  OUT UINT32       *ClearMask,
  OUT UINT32       *OpCount
  )
{
  UINT32   At;
  UINT32   Length;
  UINT32   OpAt;
  UINT8    Op;
  UINT8    Op2;
  UINT8    ModRm;
  UINT8    Reg;
  UINT8    Rm;
  UINT8    Mod;
  UINT32   Value;
  UINT32   Bit;
  BOOLEAN  Operand32;

  *SetMask   = 0;
  *ClearMask = 0;
  *OpCount   = 0;
  At = From;
  while (At < To) {
    Length = VtxInsnLength (Code, CodeSize, At);
    if (Length == 0) {
      break;
    }
    OpAt = VtxOpcodeAt (Code, CodeSize, At);
    if (OpAt == VTX_OFFSET_NONE) {
      break;
    }
    Op       = Code[OpAt];
    Operand32 = AmdOperand32 (Code, CodeSize, At);

    if ((Op == 0x0F) && ((OpAt + 1) < CodeSize) && (Code[OpAt + 1] == 0xBA) &&
        ((OpAt + 3) < CodeSize))
    {
      ModRm = Code[OpAt + 2];
      Mod   = (UINT8)(ModRm >> 6);
      Reg   = (UINT8)((ModRm >> 3) & 7);
      Rm    = (UINT8)(ModRm & 7);
      if ((Mod == 3) && (Rm == 0) && ((Reg == 5) || (Reg == 6))) {
        Bit = Code[OpAt + 3];
        if (Bit < 32) {
          if (Reg == 5) {
            *SetMask |= (1u << Bit);
          } else {
            *ClearMask |= (1u << Bit);
          }
          (*OpCount)++;
        }
      }
    } else if ((Op == 0x0D) || (Op == 0x25)) {         // or/and ax/eax,imm
      if (Operand32) {
        if ((OpAt + 5) <= CodeSize) {
          Value = VtxLe32 (Code + OpAt + 1);
          if (Op == 0x0D) {
            *SetMask |= Value;
          } else {
            *ClearMask |= Value;
          }
          (*OpCount)++;
        }
      } else {
        if ((OpAt + 3) <= CodeSize) {
          Value = VtxLe16 (Code + OpAt + 1);
          if (Op == 0x0D) {
            *SetMask |= Value;
          } else {
            *ClearMask |= Value;
          }
          (*OpCount)++;
        }
      }
    } else if ((Op == 0x0C) || (Op == 0x24)) {         // or/and al,imm8
      if ((OpAt + 2) <= CodeSize) {
        Value = Code[OpAt + 1];
        if (Op == 0x0C) {
          *SetMask |= Value;
        } else {
          *ClearMask |= Value;
        }
        (*OpCount)++;
      }
    } else if ((Op == 0x80) || (Op == 0x83)) {         // or/and r/m8/r/m16,imm8
      if ((OpAt + 3) <= CodeSize) {
        ModRm = Code[OpAt + 1];
        Mod   = (UINT8)(ModRm >> 6);
        Reg   = (UINT8)((ModRm >> 3) & 7);
        Rm    = (UINT8)(ModRm & 7);
        if ((Mod == 3) && (Rm == 0) && ((Reg == 1) || (Reg == 4))) {
          Op2   = Code[OpAt + 2];
          Value = Op2;
          if ((Op == 0x83) && Operand32 && ((Op2 & 0x80u) != 0)) {
            Value |= 0xFFFFFF00u;
          }
          if (Reg == 1) {
            *SetMask |= Value;
          } else {
            *ClearMask |= Value;
          }
          (*OpCount)++;
        }
      }
    }
    At += Length;
  }

  *SetMask   &= 0x18u;
  *ClearMask &= 0x18u;
  return (BOOLEAN)(*SetMask != 0 || *ClearMask != 0);
}

/**
  The first `wrmsr` at an instruction boundary after Site.
**/
STATIC
UINT32
AmdFindWrmsr (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       Site
  )
{
  UINT32  At;
  UINT32  Limit;
  UINT32  Length;
  UINT32  OpAt;

  Limit = Site + VTX_AMD_WINDOW;
  if (Limit > CodeSize) {
    Limit = CodeSize;
  }
  At = Site;
  while (At < Limit) {
    Length = VtxInsnLength (Code, CodeSize, At);
    if (Length == 0) {
      break;
    }
    OpAt = VtxOpcodeAt (Code, CodeSize, At);
    if ((OpAt != VTX_OFFSET_NONE) && ((OpAt + 1) < CodeSize) &&
        (Code[OpAt] == 0x0F) && (Code[OpAt + 1] == 0x30))
    {
      return OpAt;
    }
    At += Length;
  }
  return VTX_OFFSET_NONE;
}

/**
  Is the instruction at At `mov ecx,0xC0010114`?  Both encodings occur: a
  32-bit `mov ecx,imm32` without a prefix in 32-bit code, and the same with the
  0x66 operand-size override in 16-bit code.
**/
STATIC
BOOLEAN
AmdVmCrAt (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       At,
  OUT UINT32       *Length
  )
{
  if (((At + 6) <= CodeSize) &&
      (Code[At] == 0x66) && (Code[At + 1] == 0xB9) &&
      (Code[At + 2] == 0x14) && (Code[At + 3] == 0x01) &&
      (Code[At + 4] == 0x01) && (Code[At + 5] == 0xC0))
  {
    *Length = 6;
    return TRUE;
  }
  if (((At + 5) <= CodeSize) &&
      (Code[At] == 0xB9) && (Code[At + 1] == 0x14) && (Code[At + 2] == 0x01) &&
      (Code[At + 3] == 0x01) && (Code[At + 4] == 0xC0))
  {
    *Length = 5;
    return TRUE;
  }
  return FALSE;
}

/**
  Does the CPUID block at At test CPUID.80000001H:ECX[2]?  Also recognises the
  CPUID.80000008H feature test the Award AMD builds put in front of the gate,
  and records it separately (it is not the architectural SVM bit).
**/
STATIC
BOOLEAN
AmdCpuidTest (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       At,
  OUT UINT32       *TestAt,
  OUT BOOLEAN      *SvmBit
  )
{
  UINT32  Scan;
  UINT32  Limit;
  UINT8   Op;

  *TestAt = VTX_OFFSET_NONE;
  *SvmBit = FALSE;
  Scan    = At + 7;                 // after mov eax,imm32 ; cpuid
  Limit   = Scan + 0x18u;
  if (Limit > CodeSize) {
    Limit = CodeSize;
  }
  for (; Scan < Limit; Scan++) {
    Op = Code[Scan];
    if ((Op == 0x0F) && ((Scan + 3) < CodeSize) && (Code[Scan + 1] == 0xBA) &&
        (Code[Scan + 2] == 0xE1) && (Code[Scan + 3] == 0x02))
    {
      *TestAt = Scan;
      *SvmBit = TRUE;
      return TRUE;
    }
    if ((Op == 0xF6) && ((Scan + 2) < CodeSize) && (Code[Scan + 1] == 0xC1) &&
        ((Code[Scan + 2] & 0x04u) != 0))
    {
      *TestAt = Scan;
      *SvmBit = TRUE;
      return TRUE;
    }
    if ((Op == 0x83) && ((Scan + 2) < CodeSize) && (Code[Scan + 1] == 0xE1) &&
        (Code[Scan + 2] == 0x04))
    {
      *TestAt = Scan;
      *SvmBit = TRUE;
      return TRUE;
    }
    if ((Op == 0xF7) && ((Scan + 4) < CodeSize) && (Code[Scan + 1] == 0xC1) &&
        (Code[Scan + 2] == 0x04) && (Code[Scan + 3] == 0x00))
    {
      *TestAt = Scan;
      *SvmBit = TRUE;
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Find the CPUID capability tests in a window.  The architectural SVM bit is
  CPUID.80000001H:ECX[2]; the Award builds also test CPUID.80000008H before
  reading the setup item, which is recorded as supporting evidence only.
**/
STATIC
VOID
AmdFindCpuid (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       From,
  IN  UINT32       To,
  OUT UINT32       *SvmSite,
  OUT UINT32       *OtherSite
  )
{
  UINT32   At;
  UINT32   TestAt;
  BOOLEAN  SvmBit;

  for (At = From; ((At + 7) <= To) && ((At + 7) <= CodeSize); At++) {
    if ((Code[At] != 0xB8) || (Code[At + 1] != 0x01) || (Code[At + 2] != 0x00) ||
        (Code[At + 3] != 0x00) || (Code[At + 4] != 0x80) ||
        (Code[At + 5] != 0x0F) || (Code[At + 6] != 0xA2))
    {
      continue;
    }
    if (AmdCpuidTest (Code, CodeSize, At, &TestAt, &SvmBit) && SvmBit &&
        (*SvmSite == VTX_OFFSET_NONE))
    {
      *SvmSite = At;
    }
  }
  for (At = From; ((At + 7) <= To) && ((At + 7) <= CodeSize); At++) {
    if ((Code[At] != 0xB8) || (Code[At + 1] != 0x08) || (Code[At + 2] != 0x00) ||
        (Code[At + 3] != 0x00) || (Code[At + 4] != 0x80) ||
        (Code[At + 5] != 0x0F) || (Code[At + 6] != 0xA2))
    {
      continue;
    }
    if (*OtherSite == VTX_OFFSET_NONE) {
      *OtherSite = At;
    }
  }
}

/**
  Resolve a short-branch target to a file offset.

  A 16-bit branch carries a segment-relative displacement, so the raw target
  must be rebased by the segment the code is mapped at.  The four bases the
  measured Award/AMI tails use are tried, and the one closest to the branch is
  taken: the target of a setup gate is in the same routine, not four segments
  away.  This is what stops 0xCF39 (a plausible offset elsewhere in a 1 MiB
  file) from being mistaken for the target of a branch at 0xECF14.
**/
STATIC
UINT32
AmdBranchTarget (
  IN UINT32  BranchAt,
  IN UINT8   Rel,
  IN UINT32  CodeSize
  )
{
  UINT32  Raw;
  UINT32  Bases[5];
  UINT32  Index;
  UINT32  Addr;
  UINT32  Best;
  UINT32  BestDistance;
  UINT32  Distance;

  Raw        = (BranchAt + 2 + (UINT32)Rel) & 0xFFFFu;
  Bases[0]   = 0xE0000u;
  Bases[1]   = 0xF0000u;
  Bases[2]   = 0xD0000u;
  Bases[3]   = 0xC0000u;
  Bases[4]   = 0;
  Best       = 0xFFFFFFFFu;
  BestDistance = 0xFFFFFFFFu;
  for (Index = 0; Index < 5; Index++) {
    Addr = Bases[Index] + Raw;
    if (Addr >= CodeSize) {
      continue;
    }
    Distance = (Addr > BranchAt) ? (Addr - BranchAt) : (BranchAt - Addr);
    if (Distance < BestDistance) {
      BestDistance = Distance;
      Best         = Addr;
    }
  }
  if (Best == 0xFFFFFFFFu) {
    return (BranchAt + 2 + (UINT32)Rel);
  }
  return Best;
}

/**
  Does control starting at Target reach a `bts`/`or` that sets SVMDIS before
  the writer's `wrmsr`?  This is how the gate branch's direction is decided:
  the branch target is either the SVMDIS-setting path or the skip.
**/
STATIC
BOOLEAN
AmdPathSetsSvmd (
  IN CONST UINT8  *Code,
  IN UINT32       CodeSize,
  IN UINT32       Target,
  IN UINT32       Wrmsr
  )
{
  UINT32   Limit;
  UINT32   SetMask;
  UINT32   ClearMask;
  UINT32   Ops;

  if ((Target >= Wrmsr) || (Target >= CodeSize)) {
    return FALSE;
  }
  Limit = Wrmsr + 4u;
  if (Limit > CodeSize) {
    Limit = CodeSize;
  }
  //
  // Walk the path once with the bit parser: any set of bit 4 before the wrmsr
  // means this target is the SVMDIS-setting path.  The parser stops at a byte
  // it cannot measure, which is the safe failure for a shape check.
  //
  SetMask   = 0;
  ClearMask = 0;
  Ops       = 0;
  (VOID)AmdBitsBetween (Code, CodeSize, Target, Limit, &SetMask, &ClearMask, &Ops);
  return (BOOLEAN)((SetMask & 0x10u) != 0);
}

/**
  Decode the conditional branch that follows a gate test.

  *TrueValue is the tested value that takes the branch.  Only the equality and
  carry forms are accepted: a magnitude branch is not a setup gate.
**/
STATIC
BOOLEAN
AmdBranchAfterTest (
  IN  CONST UINT8  *Code,
  IN  UINT32       CodeSize,
  IN  UINT32       TestAt,
  OUT UINT32       *BranchAt,
  OUT UINT8        *TrueValue
  )
{
  UINT32  At;
  UINT32  Length;
  UINT32  Limit;
  UINT8   Op;

  Length = VtxInsnLength (Code, CodeSize, TestAt);
  if (Length == 0) {
    return FALSE;
  }
  At    = TestAt + Length;
  Limit = At + 8u;
  if (Limit > CodeSize) {
    Limit = CodeSize;
  }
  for (; (At + 1) < Limit; At++) {
    Op = Code[At];
    if ((Op < 0x70) || (Op > 0x7F)) {
      continue;
    }
    if ((Op == 0x70) || (Op == 0x71) || (Op == 0x72) || (Op == 0x73)) {
      //
      // JO/JNO/JB/JAE.  Only JB (0x72) and JAE (0x73) are meaningful after a
      // bit test; 0x70/0x71 are accepted for the same solved flag (a bit test
      // sets CF and clears OF, so they are degenerate but harmless).
      //
      *BranchAt  = At;
      *TrueValue = (UINT8)((Op == 0x72) ? 1 : 0);
      return TRUE;
    }
    if ((Op == 0x74) || (Op == 0x75)) {
      *BranchAt  = At;
      *TrueValue = (UINT8)((Op == 0x75) ? 1 : 0);
      return TRUE;
    }
    return FALSE;
  }
  return FALSE;
}

/**
  Locate the setup gate near one VM_CR writer.

  Candidates are scored by distance to the writer's first `mov ecx` site; the
  nearest one wins.  A call gate's target must contain the CMOS port pairs, and
  an inline gate's index/mask are the instruction immediates.  A `mov ax,imm16`
  whose callee is not a CMOS helper is the AMI token shape, and its token is
  kept for the existing arithmetic.
**/
STATIC
BOOLEAN
AmdFindGate (
  IN  CONST UINT8   *Code,
  IN  UINT32        CodeSize,
  IN  UINT32        Site,
  IN  UINT32        Wrmsr,
  IN  OUT VTX_AMD_WRITER *Writer
  )
{
  UINT32   From;
  UINT32   To;
  UINT32   At;
  UINT32   Scan;
  UINT32   Imm;
  UINT32   CallAt;
  UINT32   Target;
  UINT32   BestDistance;
  UINT32   Distance;
  UINT32   TestAt;
  UINT16   Mask;
  UINT8    Bit;
  UINT8    Width;
  UINT8    Index;
  UINT8    Port70;
  UINT8    Port72;
  UINT8    In71;
  UINT8    In73;
  BOOLEAN  Found;

  From = (Site > VTX_AMD_WINDOW) ? (Site - VTX_AMD_WINDOW) : 0;
  To   = Wrmsr + 0x40u;
  if (To > CodeSize) {
    To = CodeSize;
  }
  BestDistance = 0xFFFFFFFFu;
  Found        = FALSE;

  //
  // 1. Inline read: mov al,<index>; out 0x70/0x72; in al,0x71/0x73; test/bt.
  //
  for (At = From; (At + 3) < To; At++) {
    if (Code[At] != 0xB0) {
      continue;
    }
    Index = Code[At + 1];
    Port70 = 0;
    Port72 = 0;
    In71   = 0;
    In73   = 0;
    for (Scan = At + 2; ((Scan + 1) < To) && (Scan < (At + 0x20u)); Scan++) {
      if ((Code[Scan] == 0xE6) && (Code[Scan + 1] == 0x70)) {
        Port70 = 1;
      }
      if ((Code[Scan] == 0xE6) && (Code[Scan + 1] == 0x72)) {
        Port72 = 1;
      }
      if ((Code[Scan] == 0xE4) && (Code[Scan + 1] == 0x71)) {
        In71 = 1;
      }
      if ((Code[Scan] == 0xE4) && (Code[Scan + 1] == 0x73)) {
        In73 = 1;
      }
    }
    if ((Index < 0x80) && !(Port70 && In71)) {
      continue;
    }
    if ((Index >= 0x80) && !(Port72 && In73)) {
      continue;
    }
    if (!AmdFindBitTest (Code, CodeSize, At + 2, To, &TestAt, &Mask)) {
      continue;
    }
    if (!AmdMaskField (Mask, &Bit, &Width)) {
      continue;
    }
    Distance = (At > Site) ? (At - Site) : (Site - At);
    if (Distance < BestDistance) {
      BestDistance       = Distance;
      Writer->GateSite   = At;
      Writer->TestSite   = TestAt;
      Writer->Index      = Index;
      Writer->Mask       = Mask;
      Writer->Source     = (UINT8)VTX_AMD_GATE_CMOS_INLINE;
      Found              = TRUE;
    }
  }

  //
  // 2. Call gate: mov ax,(mask << 8) | index; call <CMOS helper>, or the AMI
  //    token shape `mov ax,<token>; lcall F000:<setup reader>`.
  //
  for (At = From; (At + 8) <= To; At++) {
    if (Code[At] != 0xB8) {
      continue;
    }
    if ((At + 1) >= CodeSize) {
      continue;
    }
    CallAt  = At + 3;
    Imm     = (UINT32)Code[At + 1] | ((UINT32)Code[At + 2] << 8);
    if ((Code[CallAt] != 0xE8) && (Code[CallAt] != 0x9A)) {
      continue;
    }
    if (AmdResolveCall (Code, CodeSize, CallAt, &Target)) {
      Index = (UINT8)(Imm & 0xFFu);
      Mask  = (UINT16)(Imm >> 8);
      if (!AmdMaskField (Mask, &Bit, &Width)) {
        continue;
      }
      Distance = (At > Site) ? (At - Site) : (Site - At);
      if (Distance < BestDistance) {
        BestDistance     = Distance;
        Writer->GateSite = At;
        Writer->TestSite = CallAt + 3u;
        Writer->Index    = Index;
        Writer->Mask     = Mask;
        Writer->Source   = (UINT8)VTX_AMD_GATE_CMOS_IMM;
        Writer->GateReader = Target;
        Found            = TRUE;
      }
      continue;
    }
    //
    // No CMOS helper: a far call into F000 is the AMI setup reader, and the
    // immediate is a setup token.  (The measured AMD token shape is the far
    // call AMI uses; a near call whose target is a setup reader would need the
    // decoder arithmetic proved at the target, and no image uses it.)
    //
    if (Code[CallAt] == 0x9A) {
      UINT16  Seg;
      UINT16  Off;

      Off = VtxLe16 (Code + CallAt + 1);
      Seg = VtxLe16 (Code + CallAt + 3);
      if (Seg != 0xF000) {
        continue;
      }
      Distance = (At > Site) ? (At - Site) : (Site - At);
      if (Distance < BestDistance) {
        BestDistance     = Distance;
        Writer->GateSite = At;
        Writer->TestSite = CallAt + 5u;
        Writer->Token    = (UINT16)Imm;
        Writer->GateReader = 0xF0000000u | Off;
        Writer->Source   = (UINT8)VTX_AMD_GATE_TOKEN;
        Found            = TRUE;
      }
    }
  }

  //
  // 3. Award item-record gate: `mov si,<imm16>; call <item getter>`.
  //
  // The operand is neither a token nor a `(mask << 8) | index` pair: it is the
  // byte offset of a 25-byte sysbiosMenuStruct inside the image's own item
  // table, and the callee is the setup engine's item getter, which reads
  // cmosIndex at record +8 and cmosMask at +9.  The shape is recognised here
  // and proved in AmdApplyAward, where the page table and the decoded members
  // are available: the offset must land on a record of a page the image itself
  // names, and the getter's arithmetic must be present in the image.  Only an
  // F-segment offset can be a record, so anything >= 0x10000 is not this shape.
  //
  for (At = From; (At + 6) <= To; At++) {
    if (Code[At] != 0xBE) {
      continue;
    }
    CallAt = At + 3;
    if ((Code[CallAt] != 0xE8) && (Code[CallAt] != 0x9A)) {
      continue;
    }
    Imm = (UINT32)Code[At + 1] | ((UINT32)Code[At + 2] << 8);
    if (Imm >= 0x10000u) {
      continue;
    }
    Distance = (At > Site) ? (At - Site) : (Site - At);
    if (Distance < BestDistance) {
      BestDistance       = Distance;
      Writer->GateSite   = At;
      Writer->TestSite   = (Code[CallAt] == 0xE8) ? (CallAt + 3u) : (CallAt + 5u);
      Writer->Token      = (UINT16)Imm;
      Writer->GateReader = 0;
      if (Code[CallAt] == 0x9A) {
        Writer->GateReader = ((UINT32)VtxLe16 (Code + CallAt + 3) << 4) |
                             (UINT32)VtxLe16 (Code + CallAt + 1);
      }
      Writer->Source     = (UINT8)VTX_AMD_GATE_AWARD_RECORD;
      Found              = TRUE;
    }
  }

  if (!Found) {
    return FALSE;
  }

  //
  // The gate value that selects the SVMDIS-setting path.  The branch target is
  // the SVMDIS path when it sets bit 4 before the wrmsr; otherwise the branch
  // skips the writer and the fall-through is the SVMDIS path.
  //
  if (Writer->TestSite != VTX_OFFSET_NONE) {
    UINT32  BranchAt;
    UINT8   TrueValue;

    if (AmdBranchAfterTest (Code, CodeSize, Writer->TestSite, &BranchAt, &TrueValue)) {
      UINT32  TargetOffset;

      TargetOffset = AmdBranchTarget (BranchAt, Code[BranchAt + 1], CodeSize);
      if (AmdPathSetsSvmd (Code, CodeSize, TargetOffset, Wrmsr)) {
        Writer->GateValue = TrueValue;
      } else if (Writer->Source == (UINT8)VTX_AMD_GATE_AWARD_RECORD) {
        //
        // The award-record gate is one two-path construct whose two VM_CR
        // writers sit one per path, so a branch target past *this* writer's
        // wrmsr still names this gate's other path.  Walk that path to the
        // next VM_CR site at or after it before deciding the direction; the
        // first `wrmsr` after the target is the wrong bound, because the other
        // path writes EFER (0xC0000080) before it writes VM_CR.
        //
        UINT32  Scan;
        UINT32  NextSite;
        UINT32  Bound;
        UINT32  Length;

        NextSite = VTX_OFFSET_NONE;
        for (Scan = TargetOffset; (Scan + 5) <= CodeSize; Scan++) {
          if (AmdVmCrAt (Code, CodeSize, Scan, &Length)) {
            NextSite = Scan;
            break;
          }
        }
        Bound = (NextSite == VTX_OFFSET_NONE) ? VTX_OFFSET_NONE :
                AmdFindWrmsr (Code, CodeSize, NextSite);
        if ((Bound != VTX_OFFSET_NONE) && (Bound > TargetOffset) &&
            AmdPathSetsSvmd (Code, CodeSize, TargetOffset, Bound))
        {
          Writer->GateValue = TrueValue;
        } else {
          Writer->GateValue = (UINT8)(1u - TrueValue);
        }
      } else {
        Writer->GateValue = (UINT8)(1u - TrueValue);
      }
    } else {
      Writer->GateValue = 1;
    }
  } else {
    Writer->GateValue = 1;
  }
  return TRUE;
}



/**
  Guess the AMI setup-reader entry without an MSR-0x3A writer.

  The AMD direct-gate images still carry a setup token inventory: `mov
  ax,<token>; lcall F000:<reader>` appears once per question.  The reader is
  the target that appears most often, by a wide margin (165 sites versus 16 for
  the runner-up on the M3A32-MVP Deluxe).  This is only used to enumerate the
  setup-item map, never to derive the AMD gate itself: the gate's byte and mask
  are the instruction immediates.  A weak majority is refused (the map stays
  UNKNOWN), so a mis-guess cannot manufacture a collision.
**/
STATIC
UINT32
AmiGuessSetupReader (
  IN  CONST VTX_SLAB  *Slab,
  OUT UINT32          *Sites
  )
{
  UINT16   Targets[32];
  UINT32   Counts[32];
  UINT32   Count;
  UINT32   At;
  UINT16   Target;
  UINT32   Index;
  UINT32   Best;
  UINT16   BestTarget;

  Count      = 0;
  *Sites     = 0;
  Best       = 0;
  BestTarget = 0;
  for (At = 0; (At + 7) < Slab->Size; At++) {
    if ((Slab->Data[At] != 0xB8) || (Slab->Data[At + 3] != 0x9A) ||
        (Slab->Data[At + 6] != 0x00) || (Slab->Data[At + 7] != 0xF0))
    {
      continue;
    }
    Target = VtxLe16 (Slab->Data + At + 4);
    for (Index = 0; Index < Count; Index++) {
      if (Targets[Index] == Target) {
        Counts[Index]++;
        break;
      }
    }
    if ((Index == Count) && (Count < 32)) {
      Targets[Count] = Target;
      Counts[Count]  = 1;
      Count++;
    }
    (*Sites)++;
  }
  for (Index = 0; Index < Count; Index++) {
    if (Counts[Index] > Best) {
      Best       = Counts[Index];
      BestTarget = Targets[Index];
    }
  }
  //
  // A single call is not an inventory; eight is the measured gap between the
  // reader (165) and the second target (16), halved.
  //
  if (Best < 8) {
    return 0;
  }
  return 0xF0000000u | (UINT32)BestTarget;
}

/**
  Scan one code buffer for VM_CR writers.

  Every `mov ecx,0xC0010114` site is followed to the first `wrmsr` at an
  instruction boundary; sites that reach the same `wrmsr` are one conditional
  writer (M3A32 has two: the `btr` path and the `bts` path).  A site that never
  reaches a `wrmsr` is a read-only site and is counted, not used.  A `wrmsr`
  that does not touch LOCK or SVMDIS is not this gate.

  EvidencePartRomOffset says which offset space `Code` lives in: VTX_OFFSET_NONE
  means the raw image (a hit is a RomOffset), and any other value is the ROM
  offset of the decoded part's payload (a hit is a DecodedOffset inside that
  part).  The caller therefore names the module a fact came from; the scan
  itself never guesses one.
**/
STATIC
BOOLEAN
AmdScanWriters (
  IN  CONST UINT8          *Code,
  IN  UINT32               CodeSize,
  IN  UINT32               EvidencePartRomOffset,
  IN  OUT VTX_ROM_ANALYSIS *Result,
  OUT VTX_AMD_WRITER       *Writers,
  IN  UINT32               Capacity,
  OUT UINT32               *WriterCount,
  OUT UINT32               *ReadSites,
  OUT BOOLEAN              *SawVmCr,
  OUT BOOLEAN              *SawShape
  )
{
  UINT32          Sites[32];
  UINT32          SiteCount;
  UINT32          At;
  UINT32          Length;
  UINT32          Wrmsr;
  UINT32          GroupWrmsr[16];
  UINT32          GroupFirst[16];
  UINT32          GroupSites[16][VTX_MAX_WRITERS];
  UINT32          GroupSiteCount[16];
  UINT32          GroupCount;
  UINT32          Group;
  UINT32          Index;
  UINT32          SetMask;
  UINT32          ClearMask;
  UINT32          OpCount;
  UINT32          CpuidSite;
  UINT32          CpuidOther;
  UINT32          LocRom;
  UINT32          LocPart;
  UINT32          LocDecoded;
  VTX_AMD_WRITER  *Writer;

  *WriterCount = 0;
  *ReadSites   = 0;
  *SawVmCr     = FALSE;
  *SawShape    = FALSE;
  SiteCount    = 0;
  GroupCount   = 0;

  At = 0;
  while ((At + 5) <= CodeSize) {
    if (AmdVmCrAt (Code, CodeSize, At, &Length)) {
      *SawVmCr = TRUE;
      if (SiteCount < 32) {
        Sites[SiteCount] = At;
        SiteCount++;
      }
      At += Length;
      continue;
    }
    At++;
  }

  for (Index = 0; Index < SiteCount; Index++) {
    Wrmsr = AmdFindWrmsr (Code, CodeSize, Sites[Index]);
    if (Wrmsr == VTX_OFFSET_NONE) {
      (*ReadSites)++;
      continue;
    }
    for (Group = 0; Group < GroupCount; Group++) {
      if (GroupWrmsr[Group] == Wrmsr) {
        break;
      }
    }
    if (Group == GroupCount) {
      if (GroupCount >= 16) {
        *SawShape = TRUE;
        break;
      }
      GroupWrmsr[Group]     = Wrmsr;
      GroupFirst[Group]     = Sites[Index];
      GroupSiteCount[Group] = 0;
      GroupCount++;
    }
    if (Sites[Index] < GroupFirst[Group]) {
      GroupFirst[Group] = Sites[Index];
    }
    if (GroupSiteCount[Group] < VTX_MAX_WRITERS) {
      GroupSites[Group][GroupSiteCount[Group]] = Sites[Index];
      GroupSiteCount[Group]++;
    }
  }

  for (Group = 0; Group < GroupCount; Group++) {
    SetMask   = 0;
    ClearMask = 0;
    OpCount   = 0;
    if (!AmdBitsBetween (Code, CodeSize, GroupFirst[Group], GroupWrmsr[Group],
                         &SetMask, &ClearMask, &OpCount))
    {
      //
      // It writes VM_CR but not LOCK/SVMDIS: a different VM_CR field, not the
      // SVM gate.
      //
      (*ReadSites)++;
      continue;
    }
    if (*WriterCount >= Capacity) {
      *SawShape = TRUE;
      break;
    }
    Writer = &Writers[*WriterCount];
    VtxZero (Writer, sizeof (*Writer));
    Writer->Site      = GroupFirst[Group];
    Writer->Wrmsr     = GroupWrmsr[Group];
    Writer->SiteCount = GroupSiteCount[Group];
    for (Index = 0; Index < GroupSiteCount[Group]; Index++) {
      Writer->Sites[Index] = GroupSites[Group][Index];
    }
    Writer->ValueMax = SetMask & 0x18u;
    Writer->ValueMin = (SetMask & ~ClearMask) & 0x18u;
    Writer->HasOther = (BOOLEAN)(Writer->ValueMin != Writer->ValueMax);

    if (!AmdFindGate (Code, CodeSize, Writer->Site, Writer->Wrmsr, Writer)) {
      Writer->Source = (UINT8)VTX_AMD_GATE_NONE;
      *SawShape      = TRUE;
    } else if ((Writer->Source == (UINT8)VTX_AMD_GATE_CMOS_IMM) ||
               (Writer->Source == (UINT8)VTX_AMD_GATE_CMOS_INLINE))
    {
      UINT32  BranchAt;
      UINT8   TrueValue;

      if (AmdBranchAfterTest (Code, CodeSize, Writer->TestSite, &BranchAt,
                              &TrueValue))
      {
        UINT32  TargetOffset;

        TargetOffset = AmdBranchTarget (BranchAt, Code[BranchAt + 1], CodeSize);
        if (!AmdPathSetsSvmd (Code, CodeSize, TargetOffset, Writer->Wrmsr)) {
          //
          // The branch skips the writer: the other path writes nothing.
          //
          Writer->ValueMin = 0;
          Writer->HasOther = TRUE;
        }
      }
    }

    CpuidSite  = VTX_OFFSET_NONE;
    CpuidOther = VTX_OFFSET_NONE;
    AmdFindCpuid (Code, CodeSize,
                  (Writer->Site > VTX_AMD_WINDOW) ? (Writer->Site - VTX_AMD_WINDOW) : 0,
                  Writer->Wrmsr + 0x20u, &CpuidSite, &CpuidOther);
    if ((CpuidSite != VTX_OFFSET_NONE) && (Result->SvmCpuidSite == 0)) {
      Result->SvmCpuidCheck = TRUE;
      Result->SvmCpuidSite  = CpuidSite;
    }
    if ((CpuidOther != VTX_OFFSET_NONE) && (Result->SvmCpuidOtherSite == 0)) {
      Result->SvmCpuidOtherCheck = TRUE;
      Result->SvmCpuidOtherSite  = CpuidOther;
    }

    if (EvidencePartRomOffset == VTX_OFFSET_NONE) {
      LocRom      = GroupFirst[Group];
      LocPart     = VTX_OFFSET_NONE;
      LocDecoded  = VTX_OFFSET_NONE;
    } else {
      LocRom      = VTX_OFFSET_NONE;
      LocPart     = EvidencePartRomOffset;
      LocDecoded  = GroupFirst[Group];
    }
    AddEvidence (Result, "amd.vm_cr.writer", LocRom, LocPart,
                 LocDecoded, Writer->Site,
                 ((Writer->ValueMax << 8) | Writer->ValueMin));
    AddEvidence (Result, "amd.vm_cr.bits", LocRom, LocPart,
                 LocDecoded, SetMask, ClearMask);
    (*WriterCount)++;
  }
  if (*ReadSites > Result->SvmReadSites) {
    Result->SvmReadSites = *ReadSites;
  }
  return (BOOLEAN)(*WriterCount != 0);
}

/**
  The positive NO_GATE answer: the image tests CPUID.80000001H:ECX[2] and
  never writes VM_CR, so software can set EFER.SVME with no CMOS change.
**/
STATIC
BOOLEAN
AmdNoGate (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN UINT32                CpuidSite
  )
{
  Result->Target    = VTX_TARGET_AMD_SVM;
  Result->SvmNoGate = TRUE;
  Result->Presence  = VTX_ITEM_ABSENT;
  Result->Refused   = FALSE;
  Result->Refusal   = VTX_OK;
  Result->Reason    = VtxRefusalName (VTX_OK);
  AddEvidence (Result, "amd.no_vm_cr_writer", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, 0, 0);
  AddEvidence (Result, "amd.cpuid.svm", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, CpuidSite, 0);
  return TRUE;
}

/**
  Does any decoded 0x21 Multilanguage part carry an AMD SVM item title?

  The AMD target path already derives its presence from exactly this string
  (`AmdApplyAmi`), so it is also the second form of AMD identity the NO_GATE
  branch may use when the image does not carry the literal `AuthenticAMD`.

  Only the 0x21 parts are decoded, and a decode overwrites Work->DecodeBuffer,
  so the caller must not use the decoded SLAB after this returns.  Nothing is
  inferred from a missing title: FALSE is simply "this evidence is not there".

  @param[out] PartRomOffset  ROM offset of the part payload the title was in.
  @param[out] LabelOffset    decoded offset of the title inside that part.
  @param[out] PartSize       decoded size of that part.
  @retval TRUE  one of the image's own decoded string tables names the item.
**/
STATIC
BOOLEAN
AmiFindAmdItemTitle (
  IN  CONST UINT8         *Rom,
  IN  UINT32              RomSize,
  IN  CONST VTX_AMI_PART  *Parts,
  IN  UINT32              PartCount,
  IN  VTX_WORKSPACE       *Work,
  OUT UINT32              *PartRomOffset,
  OUT UINT32              *LabelOffset,
  OUT UINT32              *PartSize
  )
{
  UINT32         Index;
  UINT32         PartDataSize;
  UINT32         Consumed;
  CONST UINT8    *PartData;
  VTX_LH5_STATUS Lh5Status;

  for (Index = 0; Index < PartCount; Index++) {
    if (Parts[Index].PartId != 0x21) {
      continue;
    }
    if (!AmiDecodePartEx (Rom, RomSize, &Parts[Index], Work, &PartData,
                          &PartDataSize, &Consumed, &Lh5Status))
    {
      continue;
    }
    if (VtxFindAmdTitleString (PartData, PartDataSize, 0, LabelOffset)) {
      *PartRomOffset = Parts[Index].DataOffset;
      *PartSize      = PartDataSize;
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Apply one AMD writer on the AMI core.

  The token gate runs the same four gates as the Intel path (token decoder,
  bank route, cross-check, checksum) and the same map.  The direct gates have
  no token arithmetic to prove, so the byte and mask are the instruction's own
  immediates; the checksum and the map still run, and the map's collision test
  treats a token that decodes to the gate's bit as the same item.
**/
STATIC
BOOLEAN
AmdApplyAmi (
  IN  CONST UINT8          *Rom,
  IN  UINT32               RomSize,
  IN  CONST VTX_SLAB       *Slab,
  IN  UINT32               RunStart,
  IN  UINT32               RunEnd,
  IN  CONST VTX_AMI_PART   *Parts,
  IN  UINT32               PartCount,
  IN  VTX_WORKSPACE        *Work,
  IN  OUT VTX_ROM_ANALYSIS *Result,
  IN  CONST VTX_AMD_WRITER *Writer
  )
{
  UINT32         Index;
  BOOLEAN        StringFound;
  UINT16         CrossToken;
  UINT32         CrossSite;
  UINT32         GateStartBit;
  UINT32         TitlePart;
  UINT32         TitleSite;
  UINT32         TitleSize;
  UINT8          Bit;

  Result->SvmWriterCount     = 1;
  Result->SvmWriterSites[0]  = Writer->Site;
  Result->SvmWrmsrSites[0]   = Writer->Wrmsr;
  Result->SvmCrValueExpected = Writer->ValueMax;
  Result->SvmCrValueOther    = Writer->ValueMin;
  Result->SvmCrValueHasOther = Writer->HasOther;
  Result->SvmGateSource      = (VTX_AMD_GATE_SOURCE)Writer->Source;
  Result->SvmGateSite        = Writer->GateSite;
  Result->SvmGateValue       = Writer->GateValue;

  if (Writer->Source == (UINT8)VTX_AMD_GATE_TOKEN) {
    TokenToCmos (Writer->Token, &Result->Bank, &Result->CmosIndex,
                 &Result->CmosBit, &Result->FieldWidth, &Result->CmosMask);
    Result->SetupToken         = Writer->Token;
    Result->SetupReaderAddress = Writer->GateReader;
    Result->TokenSites[0]      = Writer->GateSite;
    AddEvidence (Result, "amd.token", Writer->GateSite, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Writer->Token, Writer->GateReader);
    if (!AmiCheckDecoder (Slab, RunStart, RunEnd, Result)) {
      Refuse (Result, VTX_REFUSED_AMD_GATE_SHAPE,
              "the AMD token gate's setup arithmetic was not located");
      return FALSE;
    }
    if ((Result->Bank == VTX_BANK_EXTENDED) &&
        !AmiCheckBankRoute (Slab, RunStart, RunEnd, Result))
    {
      Refuse (Result, VTX_REFUSED_AMD_GATE_SHAPE,
              "the AMD token gate maps to the extended bank but the 0x72/0x73 route was not located");
      return FALSE;
    }
    AmiBuildMap (Slab, Result, FALSE, 0, 0);
    if (!AmiCrossCheck (Slab, Result, Writer->Token, Result->FieldWidth,
                        Writer->GateReader, Writer->SiteCount, Writer->Sites,
                        &CrossToken, &CrossSite))
    {
      Refuse (Result, VTX_REFUSED_AMD_GATE_SHAPE,
              "no second setup token of a different width corroborates the AMD token gate");
      return FALSE;
    }
    Result->CrossCheckToken = CrossToken;
    Result->CrossCheckSite  = CrossSite;
  } else {
    Bit = VtxLowestBit (Writer->Mask);
    Result->CmosMask   = Writer->Mask;
    Result->CmosBit    = Bit;
    Result->FieldWidth = VtxFieldWidth (Writer->Mask, Bit);
    Result->Bank       = (VTX_CMOS_BANK)(
      (Writer->Index >= 0x80) ? VTX_BANK_EXTENDED : VTX_BANK_STANDARD);
    //
    // The byte in the instruction is the logical byte; the extended arm stores
    // index-0x80 and is reached through 0x72/0x73 by the same helper.
    //
    Result->CmosIndex = (Result->Bank == VTX_BANK_EXTENDED) ?
                        (UINT8)(Writer->Index - 0x80u) : Writer->Index;
    GateStartBit = (UINT32)Writer->Index * 8u + Bit;
    Result->SetupReaderAddress = AmiGuessSetupReader (Slab, &Index);
    if (Result->SetupReaderAddress != 0) {
      AddEvidence (Result, "amd.setup_reader.guessed", VTX_OFFSET_NONE,
                   VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                   Result->SetupReaderAddress, Index);
    }
    AmiBuildMap (Slab, Result, TRUE, (UINT16)GateStartBit, Result->FieldWidth);
  }

  AddEvidence (Result, "amd.gate", Writer->GateSite, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Writer->Source,
               ((UINT32)Result->CmosIndex << 16) | Result->CmosMask);
  AddEvidence (Result, "amd.gate.value", Writer->GateSite, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Writer->GateValue, Writer->ValueMax);

  if (!AmiFindChecksums (Slab, RunStart, RunEnd, Result)) {
    Refuse (Result, VTX_REFUSED_AMD_CHECKSUM_NOT_COVER,
            "the AMD gate byte's checksum writer or exclusion table was not located");
    return FALSE;
  }
  if (Result->Refused) {
    if ((Result->Refusal == VTX_REFUSED_AMI_NO_CHECKSUM) ||
        (Result->Refusal == VTX_REFUSED_AMI_CHECKSUM_NOT_COVER))
    {
      Refuse (Result, VTX_REFUSED_AMD_CHECKSUM_NOT_COVER,
              "the AMD gate byte is outside the image's checksum coverage or excluded from it");
    }
    return FALSE;
  }

  //
  // The item title, from the image's own string table.  The AMD vocabulary is
  // "Secure Virtual Machine Mode" (AMI) and "AMD Virtualization" (Award); both
  // are in VtxTitleIsVtx.
  //
  StringFound = AmiFindAmdItemTitle (Rom, RomSize, Parts, PartCount, Work,
                                     &TitlePart, &TitleSite, &TitleSize);
  if (StringFound) {
    AddEvidence (Result, "amd.item_string", VTX_OFFSET_NONE,
                 TitlePart, TitleSite, 0, TitleSize);
  }
  if (!StringFound) {
    if (Result->MapVerdict == VTX_MAP_FREE) {
      Result->Presence = VTX_ITEM_HIDDEN;
      AddEvidence (Result, "amd.item.hidden", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, Writer->GateSite,
                   ((UINT32)Result->CmosIndex << 16) | Result->CmosMask, 0);
    } else {
      Result->Presence = VTX_ITEM_UNKNOWN;
    }
    Refuse (Result, VTX_REFUSED_AMD_NO_ITEM_STRING,
            "no decoded string table carries an AMD SVM item title");
    return FALSE;
  }
  Result->Presence = VTX_ITEM_VISIBLE;

  if (Result->MapVerdict == VTX_MAP_COLLIDES) {
    CHAR8  Detail[96];

    Detail[0] = 0;
    VtxAppendText (Detail, sizeof (Detail), "AMD gate at CMOS ");
    VtxAppendHex (Detail, sizeof (Detail), Result->CmosIndex, 2);
    VtxAppendText (Detail, sizeof (Detail), "/");
    VtxAppendHex (Detail, sizeof (Detail), Result->CmosBit, 1);
    VtxAppendText (Detail, sizeof (Detail), " is also claimed by token ");
    VtxAppendHex (Detail, sizeof (Detail), Result->MapCollisionToken, 4);
    Refuse (Result, VTX_REFUSED_AMD_MAP_COLLIDES, Detail);
    return FALSE;
  }

  Result->Target  = VTX_TARGET_AMD_SVM;
  Result->Refused = FALSE;
  Result->Refusal = VTX_OK;
  Result->Reason  = VtxRefusalName (VTX_OK);
  return TRUE;
}

STATIC
BOOLEAN
AmiAnalyse (
  IN  CONST UINT8       *Rom,
  IN  UINT32            RomSize,
  IN  VTX_WORKSPACE     *Work,
  OUT VTX_ROM_ANALYSIS  *Result
  )
{
  UINT32          AbcOffset;
  UINT32          LoadBase;
  VTX_AMI_PART    Parts[VTX_MAX_PARTS];
  UINT32          PartCount;
  UINT32          Index;
  CONST UINT8     *SlabData;
  UINT32          SlabSize;
  UINT32          Consumed;
  VTX_LH5_STATUS  Lh5Status;
  VTX_SLAB        Slab;
  UINT32          PostIdx;
  UINT32          RunIdx;
  VTX_AMI_WRITER  Writers[VTX_MAX_WRITERS];
  UINT32          WriterCount;
  BOOLEAN         ShapeFailure;
  UINT16          Token;
  UINT32          Reader;
  UINT16          CrossToken;
  UINT32          CrossSite;
  CONST UINT8     *PartData;
  UINT32          PartSize;
  UINT32          FontPartIndex;
  BOOLEAN         StringFound;

  Result->Core = VTX_CORE_AMI95;
  VtxSetText (Result->Vendor, sizeof (Result->Vendor), (CONST UINT8 *)"AMI", 3);

  if (!AmiFindAbc (Rom, RomSize, &AbcOffset)) {
    Refuse (Result, VTX_REFUSED_AMI_NO_ABC, "no AMIBIOSC header");
    return FALSE;
  }
  Result->AmiAbcRomOffset = AbcOffset;
  Result->AmiAbcVersion   = (UINT16)(((UINT16)Rom[AbcOffset + 8] << 8) | Rom[AbcOffset + 9]);
  AddEvidence (Result, "ami.abc_header", AbcOffset, VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               (UINT32)Result->AmiAbcVersion, RomSize);
  LoadBase = AmiLoadBase (Rom, AbcOffset, RomSize);
  AddEvidence (Result, "ami.load_base", VTX_OFFSET_NONE, VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               LoadBase,
               ((UINT32)VtxLe16 (Rom + AbcOffset + 0x14) << 4) +
               VtxLe16 (Rom + AbcOffset + 0x12));

  if (!VtxAmiPartWalk (Rom, RomSize, Parts, VTX_MAX_PARTS, &PartCount)) {
    Refuse (Result, VTX_REFUSED_AMI_BAD_CHAIN,
            "the part chain leaves the image or loops");
    return FALSE;
  }
  Result->AmiPartCount = (UINT16)PartCount;
  AddEvidence (Result, "ami.part_chain", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, PartCount, Parts[0].Offset);

  //
  // The SLAB part (0x1B) carries POST_CSEG and RUN_CSEG.  Decode it first; a
  // part that fails LH5 is recorded and the chain continues, because the
  // measured 0802+ images carry a known false 0x20 entry.
  //
  SlabData = NULL;
  SlabSize = 0;
  Lh5Status = VTX_LH5_OK;
  for (Index = 0; Index < PartCount; Index++) {
    if (Parts[Index].PartId != 0x1B) {
      continue;
    }
    if (AmiDecodePartEx (Rom, RomSize, &Parts[Index], Work, &PartData, &PartSize,
                         &Consumed, &Lh5Status))
    {
      SlabData                     = PartData;
      SlabSize                     = PartSize;
      Result->AmiSlabPartRomOffset = Parts[Index].DataOffset;
      Result->AmiSlabSize          = PartSize;
      AddEvidence (Result, "ami.slab", VTX_OFFSET_NONE, Parts[Index].DataOffset,
                   VTX_OFFSET_NONE, PartSize, Consumed);
      break;
    }
    Result->AmiPartsRejected++;
    AddEvidence (Result, "ami.slab.rejected", VTX_OFFSET_NONE, Parts[Index].DataOffset,
                 VTX_OFFSET_NONE, (UINT32)Lh5Status, Parts[Index].ExpSize);
  }
  if (SlabData == NULL) {
    CHAR8  Detail[96];

    VtxDetail (Detail, sizeof (Detail), "the SLAB part did not decode", Lh5StatusName (Lh5Status));
    Refuse (Result, VTX_REFUSED_AMI_LH5_FAILED, Detail);
    return FALSE;
  }
  Result->AmiPartsDecoded++;

  if (!SlabParse (SlabData, SlabSize, &Slab)) {
    Refuse (Result, VTX_REFUSED_AMI_NO_SLAB, "the decoded SLAB header does not parse");
    return FALSE;
  }

  PostIdx = SlabFindBlock (&Slab, "POST_CSEG");
  if (PostIdx == VTX_OFFSET_NONE) {
    //
    // Structural fallback: POST_CSEG loads at 0x40000.  This keeps the
    // analyser working if a future image drops the block-name pool, while the
    // name match stays the primary evidence.
    //
    for (Index = 0; Index < Slab.SpanCount; Index++) {
      if (Slab.Spans[Index].HasData && (Slab.Spans[Index].Load == 0x40000u)) {
        PostIdx = Index;
        AddEvidence (Result, "ami.post_cseg.by_load_address", VTX_OFFSET_NONE,
                     Result->AmiSlabPartRomOffset, Slab.Spans[Index].Start,
                     Slab.Spans[Index].Load, 0);
        break;
      }
    }
  }
  if (PostIdx == VTX_OFFSET_NONE) {
    Refuse (Result, VTX_REFUSED_AMI_NO_POST_CSEG,
            "the decoded SLAB has no POST_CSEG block");
    return FALSE;
  }
  Result->AmiPostCsegDecoded = Slab.Spans[PostIdx].Start;
  Result->AmiPostCsegSize    = Slab.Spans[PostIdx].End - Slab.Spans[PostIdx].Start;
  AddEvidence (Result, "ami.post_cseg", VTX_OFFSET_NONE, Result->AmiSlabPartRomOffset,
               Slab.Spans[PostIdx].Start, Slab.Spans[PostIdx].Load,
               Result->AmiPostCsegSize);

  RunIdx = SlabFindBlock (&Slab, "RUN_CSEG");
  if (RunIdx == VTX_OFFSET_NONE) {
    Refuse (Result, VTX_REFUSED_AMI_NO_POST_CSEG,
            "the decoded SLAB has no RUN_CSEG block");
    return FALSE;
  }
  Result->AmiRunCsegDecoded = Slab.Spans[RunIdx].Start;
  AddEvidence (Result, "ami.run_cseg", VTX_OFFSET_NONE, Result->AmiSlabPartRomOffset,
               Slab.Spans[RunIdx].Start, Slab.Spans[RunIdx].Load,
               Slab.Spans[RunIdx].End - Slab.Spans[RunIdx].Start);

  //
  // The writer(s), their token, and the token's arithmetic.
  //
  AmiFindWriters (&Slab, Result, Writers, VTX_MAX_WRITERS, &WriterCount, &ShapeFailure);
  if (WriterCount == 0) {
    //
    // No MSR 0x3A writer.  Before refusing, try the AMD gate: the K8/K10
    // images gate SVM through VM_CR (MSR 0xC0010114), and their writer lives
    // either in the raw boot block (measured) or in the decoded SLAB (future
    // builds).  The raw image is scanned first, because the measured M3A32
    // writer is not in the compressed SLAB at all.
    //
    VTX_AMD_WRITER  AmdWriters[VTX_MAX_WRITERS];
    UINT32          AmdCount;
    UINT32          AmdReadSites;
    BOOLEAN         AmdSawVmCr;
    BOOLEAN         AmdSawVmCrSlab;
    BOOLEAN         AmdShape;
    BOOLEAN         AmdVendorNamed;
    UINT32          NoGateSite;
    UINT32          NoGateOther;
    UINT32          TitlePart;
    UINT32          TitleSite;
    UINT32          TitleSize;

    VtxZero (AmdWriters, sizeof (AmdWriters));
    AmdCount = 0;
    (VOID)AmdScanWriters (Rom, RomSize, VTX_OFFSET_NONE, Result, AmdWriters,
                          VTX_MAX_WRITERS, &AmdCount, &AmdReadSites,
                          &AmdSawVmCr, &AmdShape);
    if (AmdCount == 0) {
      AmdSawVmCrSlab = FALSE;
      (VOID)AmdScanWriters (Slab.Data, Slab.Size, VTX_OFFSET_NONE, Result,
                            AmdWriters, VTX_MAX_WRITERS, &AmdCount,
                            &AmdReadSites, &AmdSawVmCrSlab, &AmdShape);
      if (AmdSawVmCrSlab) {
        AmdSawVmCr = TRUE;
      }
    }

    if (AmdCount != 0) {
      UINT32  AmdIndex;

      for (AmdIndex = 1; AmdIndex < AmdCount; AmdIndex++) {
        if ((AmdWriters[AmdIndex].Index != AmdWriters[0].Index) ||
            (AmdWriters[AmdIndex].Mask != AmdWriters[0].Mask) ||
            (AmdWriters[AmdIndex].Token != AmdWriters[0].Token) ||
            (AmdWriters[AmdIndex].Source != AmdWriters[0].Source) ||
            (AmdWriters[AmdIndex].GateValue != AmdWriters[0].GateValue))
        {
          Refuse (Result, VTX_REFUSED_AMD_AMBIGUOUS_WRITER,
                  "two VM_CR writers disagree on the setup gate");
          return FALSE;
        }
      }
      if (AmdWriters[0].Source == (UINT8)VTX_AMD_GATE_NONE) {
        Result->SvmWriterCount     = AmdCount;
        Result->SvmWriterSites[0]  = AmdWriters[0].Site;
        Result->SvmWrmsrSites[0]   = AmdWriters[0].Wrmsr;
        Result->SvmCrValueExpected = AmdWriters[0].ValueMax;
        Result->SvmCrValueOther    = AmdWriters[0].ValueMin;
        Result->SvmCrValueHasOther = AmdWriters[0].HasOther;
        Result->SvmGateSource      = VTX_AMD_GATE_NONE;
        Refuse (Result, VTX_REFUSED_AMD_GATE_SHAPE,
                "a VM_CR writer sets LOCK/SVMDIS but no setup-item gate is in its shape");
        return FALSE;
      }
      return AmdApplyAmi (Rom, RomSize, &Slab, Slab.Spans[RunIdx].Start,
                          Slab.Spans[RunIdx].End, Parts, PartCount, Work,
                          Result, &AmdWriters[0]);
    }

    //
    // No VM_CR writer.  If the image also tests the architectural SVM bit
    // (CPUID.80000001H:ECX[2]) and carries AMD identity, the positive NO_GATE
    // answer applies: the BIOS never locks SVMDIS, so software can set
    // EFER.SVME with no CMOS change.  A VM_CR read with no CPUID proof is a
    // named refusal, not a guess.
    //
    // AMD identity has two forms, and both are evidence from this image:
    //
    //   * the CPU vendor string `AuthenticAMD` in the clear (raw or SLAB); or
    //   * the decoded 0x21 Multilanguage part's own AMD item title - the same
    //     evidence the AMD target path already derives presence from.  The
    //     ALiveNF6G-DVI K8 images test CPUID.80000001H:ECX[2] and title the
    //     item `Secure Virtual Machine`, but do not carry the vendor string in
    //     the clear.
    //
    // Identity is never inferred from an absence: the title alone (no CPUID
    // test) does not reach this block, a CPUID test alone falls through to the
    // refusals below, and the absence of a writer is only ever the third
    // condition, not the evidence.
    //
    AmdVendorNamed = (BOOLEAN)(VtxHasText (Rom, RomSize, "AuthenticAMD") ||
                               VtxHasText (Slab.Data, Slab.Size, "AuthenticAMD"));
    NoGateSite  = VTX_OFFSET_NONE;
    NoGateOther = VTX_OFFSET_NONE;
    AmdFindCpuid (Rom, RomSize, 0, RomSize, &NoGateSite, &NoGateOther);
    if (NoGateSite == VTX_OFFSET_NONE) {
      AmdFindCpuid (Slab.Data, Slab.Size, 0, Slab.Size, &NoGateSite, &NoGateOther);
    }
    if (NoGateSite != VTX_OFFSET_NONE) {
      Result->SvmCpuidCheck = TRUE;
      Result->SvmCpuidSite  = NoGateSite;
      if (AmdVendorNamed) {
        return AmdNoGate (Result, NoGateSite);
      }
      //
      // The title decode reuses Work->DecodeBuffer, i.e. it overwrites the
      // decoded SLAB; every fact this function still needs has been read out
      // of the SLAB above, and AmdVendorNamed is cached for the refusal below.
      //
      if (AmiFindAmdItemTitle (Rom, RomSize, Parts, PartCount, Work,
                               &TitlePart, &TitleSite, &TitleSize))
      {
        AddEvidence (Result, "amd.item_string", VTX_OFFSET_NONE, TitlePart,
                     TitleSite, 0, TitleSize);
        return AmdNoGate (Result, NoGateSite);
      }
    }
    if (AmdSawVmCr) {
      Refuse (Result, VTX_REFUSED_AMD_NO_VM_CR_WRITER,
              "VM_CR is read but never written, and no CPUID SVM test proves the CPU capability");
      return FALSE;
    }
    if (AmdVendorNamed) {
      Refuse (Result, VTX_REFUSED_AMD_NO_SVM_CPUID,
              "the image names an AMD CPU but carries no CPUID.80000001H:ECX[2] test");
      return FALSE;
    }

    if (ShapeFailure) {
      Result->Presence = VTX_ITEM_UNKNOWN;
      Refuse (Result, VTX_REFUSED_AMI_WRITER_SHAPE,
              "an MSR 0x3A writer is present but its shape is not the analysed one");
    } else {
      //
      // No writer reads a setup token for the gate at all: there is no item to
      // be hidden.  This is the ABSENT classification, and it is distinct from
      // "no title string", which the map may relabel HIDDEN.
      //
      Result->Presence = VTX_ITEM_ABSENT;
      Refuse (Result, VTX_REFUSED_AMI_NO_WRITER,
              "no MSR 0x3A writer was found in the decoded SLAB");
    }
    return FALSE;
  }

  Token  = Writers[0].Token;
  Reader = Writers[0].ReaderAddress;
  for (Index = 1; Index < WriterCount; Index++) {
    if ((Writers[Index].Token != Token) || (Writers[Index].ReaderAddress != Reader)) {
      AddEvidence (Result, "ami.writers.disagree", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, Writers[Index].TokenSite,
                   Writers[Index].Token, Token);
      Refuse (Result, VTX_REFUSED_AMI_AMBIGUOUS_WRITER,
              "the writers disagree on the setup token or the setup-reader entry");
      return FALSE;
    }
  }

  TokenToCmos (Token, &Result->Bank, &Result->CmosIndex, &Result->CmosBit,
               &Result->FieldWidth, &Result->CmosMask);
  Result->SetupToken         = Token;
  Result->SetupReaderAddress = Reader;
  Result->WriterCount        = WriterCount;
  for (Index = 0; Index < WriterCount; Index++) {
    Result->WriterSites[Index] = Writers[Index].Site;
    Result->TokenSites[Index]  = Writers[Index].TokenSite;
  }
  AddEvidence (Result, "ami.token", VTX_OFFSET_NONE, Result->AmiSlabPartRomOffset,
               Writers[0].TokenSite, Token, Reader);
  AddEvidence (Result, "ami.token.decode", VTX_OFFSET_NONE, Result->AmiSlabPartRomOffset,
               Writers[0].TokenSite,
               ((UINT32)Result->CmosIndex << 16) | Result->CmosMask,
               ((UINT32)Result->FieldWidth << 8) | Result->CmosBit);

  if (!AmiCheckDecoder (&Slab, Slab.Spans[RunIdx].Start, Slab.Spans[RunIdx].End, Result)) {
    Refuse (Result, VTX_REFUSED_AMI_NO_DECODER,
            "the RUN_CSEG token decoder arithmetic was not located");
    return FALSE;
  }

  if (Result->Bank == VTX_BANK_EXTENDED) {
    if (!AmiCheckBankRoute (&Slab, Slab.Spans[RunIdx].Start, Slab.Spans[RunIdx].End, Result)) {
      Refuse (Result, VTX_REFUSED_AMI_NO_BANK_ROUTE,
              "the token maps to the extended bank but the 0x72/0x73 route was not located");
      return FALSE;
    }
  }

  //
  // The setup-item bit map and its collision check.  Built here, so a refusal
  // further down still reports whether the derived bit was free; applied as a
  // veto at the end of this routine, so the four existing gates keep their
  // precedence.
  //
  AmiBuildMap (&Slab, Result, FALSE, 0, 0);

  //
  // The second token of a different width, read through the same setup reader
  // and consumed by a byte-wise equality compare inside its basic block: the
  // width-rule cross-check.
  //
  if (!AmiCrossCheck (&Slab, Result, Token, Result->FieldWidth, Reader,
                      WriterCount, Result->TokenSites, &CrossToken, &CrossSite))
  {
    Refuse (Result, VTX_REFUSED_AMI_NO_CROSS_CHECK,
            "no second setup token of a different width was confirmed by a byte-wise equality compare");
    return FALSE;
  }
  Result->CrossCheckToken = CrossToken;
  Result->CrossCheckSite  = CrossSite;

  //
  // The checksums.  AmiFindChecksums sets the refusal itself when neither sum
  // covers the derived byte.
  //
  if (!AmiFindChecksums (&Slab, Slab.Spans[RunIdx].Start, Slab.Spans[RunIdx].End, Result)) {
    Refuse (Result, VTX_REFUSED_AMI_NO_CHECKSUM,
            "the checksum writer or its exclusion table was not located");
    return FALSE;
  }
  if (Result->Refused) {
    return FALSE;
  }

  //
  // The option's own language string (ROM_SELF_ANALYSIS section 3.5 C3): the
  // decoded Multilanguage part must contain the item's title.  Done after the
  // SLAB analysis because the decode buffer is reused.
  //
  StringFound = FALSE;
  for (Index = 0; Index < PartCount; Index++) {
    UINT32  Label;

    if (Parts[Index].PartId != 0x21) {
      continue;
    }
    if (!AmiDecodePartEx (Rom, RomSize, &Parts[Index], Work, &PartData, &PartSize,
                        &Consumed, &Lh5Status))
    {
      continue;
    }
    if (VtxFindTitleString (PartData, PartSize, 0, &Label)) {
      AddEvidence (Result, "ami.item_string", VTX_OFFSET_NONE, Parts[Index].DataOffset,
                   Label, 0, PartSize);
      StringFound = TRUE;
      break;
    }
  }
  if (!StringFound) {
    //
    // No title anywhere in the image's own string table.  That is the moment
    // the map changes the meaning of the refusal: the code *does* read a setup
    // token for this gate (it got this far), and if no other item claims its
    // bit the item is present in the firmware and merely not shown - hidden,
    // not absent.  A refused result stays refused either way; the label is the
    // finding.
    //
    if (Result->MapVerdict == VTX_MAP_FREE) {
      Result->Presence = VTX_ITEM_HIDDEN;
      AddEvidence (Result, "ami.item.hidden", VTX_OFFSET_NONE,
                   Result->AmiSlabPartRomOffset, Result->TokenSites[0],
                   Result->SetupToken,
                   ((UINT32)Result->CmosIndex << 16) | Result->CmosMask);
    } else {
      Result->Presence = VTX_ITEM_UNKNOWN;
    }
    Refuse (Result, VTX_REFUSED_AMI_NO_ITEM_STRING,
            "no decoded Multilanguage part carries the VT-x item title");
    return FALSE;
  }
  Result->Presence = VTX_ITEM_VISIBLE;

  //
  // Informational identity: the $ASUSAMI$ record in the Font Database part.
  // Nothing depends on it; an image without the record reports an empty
  // version string.
  //
  FontPartIndex = VTX_OFFSET_NONE;
  for (Index = 0; Index < PartCount; Index++) {
    if (Parts[Index].PartId == 0x30) {
      FontPartIndex = Index;
      break;
    }
  }
  if (FontPartIndex != VTX_OFFSET_NONE) {
    if (AmiDecodePartEx (Rom, RomSize, &Parts[FontPartIndex], Work, &PartData, &PartSize,
                       &Consumed, &Lh5Status))
    {
      UINT32  At;

      At = VtxFind (PartData, PartSize, (CONST UINT8 *)"$ASUSAMI$", 9, 0, PartSize);
      if (At != VTX_OFFSET_NONE) {
        UINT32  Cursor;
        UINT32  Field;
        UINT32  FieldStart;

        Cursor = At + 9;
        Field  = 0;
        while ((Cursor < PartSize) && (Field < 2)) {
          FieldStart = Cursor;
          while ((Cursor < PartSize) && (PartData[Cursor] != 0)) {
            Cursor++;
          }
          if (Cursor > FieldStart) {
            if (Field == 1) {
              VtxSetText (Result->BiosVersion, sizeof (Result->BiosVersion),
                          PartData + FieldStart, Cursor - FieldStart);
              AddEvidence (Result, "ami.version_record", VTX_OFFSET_NONE,
                           Parts[FontPartIndex].DataOffset, FieldStart,
                           Cursor - FieldStart, Field);
            }
            Field++;
          }
          Cursor++;
        }
      }
    }
  }

  //
  // The fifth check, applied last: every one of the four existing gates has
  // passed, and the map says another setup item claims the derived bit.  The
  // four gates are not weakened by this - the image refuses either way - but
  // the refusal names both claimants, because a collision is the signature of a
  // wrong token->CMOS arithmetic, not of a board without VT-x.
  //
  if (Result->MapVerdict == VTX_MAP_COLLIDES) {
    CHAR8  Detail[96];

    Detail[0] = 0;
    VtxAppendText (Detail, sizeof (Detail), "token ");
    VtxAppendHex (Detail, sizeof (Detail), Result->SetupToken, 4);
    VtxAppendText (Detail, sizeof (Detail), " at CMOS ");
    VtxAppendHex (Detail, sizeof (Detail), Result->CmosIndex, 2);
    VtxAppendText (Detail, sizeof (Detail), "/");
    VtxAppendHex (Detail, sizeof (Detail), Result->CmosBit, 1);
    VtxAppendText (Detail, sizeof (Detail), " is also claimed by token ");
    VtxAppendHex (Detail, sizeof (Detail), Result->MapCollisionToken, 4);
    Refuse (Result, VTX_REFUSED_AMI_MAP_COLLIDES, Detail);
    return FALSE;
  }

  //
  // Last: the informational identity.  It is inferred from the same record the
  // version came from, so it is recorded as evidence, not as a decision input.
  //
  Result->Target = VTX_TARGET_AMI_CMOS;
  return TRUE;
}

//
// ---------------------------------------------------------------------------
// 8. Award / Phoenix 6.00PG
// ---------------------------------------------------------------------------
//

typedef struct {
  UINT32   HeaderOffset;   ///< ROM offset of the LHA member header
  UINT32   DataOffset;     ///< ROM offset of the member payload
  UINT32   PackedSize;
  UINT32   OriginalSize;
  UINT16   TypeId;
  BOOLEAN  Lh5;
} VTX_AWARD_MEMBER;

//
// Gigabyte's 6.00PG builds do not carry a 0x40B5 `_ITEM.BIN` member.  They
// embed the 25-byte records and their page table in the F-segment half of the
// 0x5000 System BIOS member: the 131072-byte component is E000:0000..E000:FFFF
// followed by F000:0000..F000:FFFF, the page-table pointer is the u16 at member
// offset 0x1F85D (F000:F85D), and the 6-byte page entries address records at
// F000:start.  Both the Intel item route and the AMD item-record gate use these
// two constants, so they are defined before either of them.
//
#define VTX_AWARD_FSEG_BASE       0x10000u
#define VTX_AWARD_FSEG_PAGE_PTR   0x1F85Du
#define VTX_AWARD_FSEG_RECORD     25u
#define VTX_AWARD_MAX_PAGES       64u
#define VTX_AWARD_MAX_GROUPS      32u

//
// The `_EN_CODE.BIN` group directory is the index space the item records use
// (a record's label selector is `(index, group)`, a byte pair).  Its parsers sit
// further down, next to the Intel item route; the AMD item-record gate resolves
// the same selector, so they are forward-declared here.
//
STATIC
BOOLEAN
AwardMemberByType (
  IN  CONST VTX_AWARD_MEMBER  *Members,
  IN  UINT32                  MemberCount,
  IN  UINT16                  TypeId,
  OUT UINT32                  *Index
  );

STATIC
BOOLEAN
AwardEnGroupDirectory (
  IN  CONST UINT8  *En,
  IN  UINT32       EnSize,
  OUT UINT32       *Tables,
  OUT UINT32       *GroupCount
  );

STATIC
BOOLEAN
AwardGroupString (
  IN  CONST UINT8  *En,
  IN  UINT32       EnSize,
  IN  UINT32       Table,
  IN  UINT32       Index,
  OUT UINT32       *Offset,
  OUT UINT32       *Length
  );

/**
  Classify the item titles an Award string pool carries.

  This is what keeps an AMD-only image from being answered by the Intel Award
  item route: `VtxTitleIsVtx` knows both vocabularies, so without this check the
  AMD item would be handed back as `VTX_TARGET_AWARD_CMOS`, which is the wrong
  mechanism (VM_CR, not MSR 0x3A).  An image that carries an Intel title is
  still answered by the Intel route; only an AMD-only pool reaches the AMD
  refusal.
**/
STATIC
BOOLEAN
AwardHasOnlyAmdTitle (
  IN  CONST UINT8           *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                MemberCount,
  IN  VTX_WORKSPACE         *Work,
  OUT UINT32                *LabelOffset
  )
{
  UINT32         Index;
  UINT32         At;
  UINT32         End;
  UINT32         Consumed;
  CONST UINT8    *Data;
  VTX_LH5_STATUS Lh5Status;
  BOOLEAN        Amd;
  BOOLEAN        Intel;

  *LabelOffset = VTX_OFFSET_NONE;
  Amd          = FALSE;
  Intel        = FALSE;
  for (Index = 0; Index < MemberCount; Index++) {
    if ((Members[Index].TypeId != 0x4029) || !Members[Index].Lh5 ||
        (Members[Index].OriginalSize > Work->DecodeSize))
    {
      continue;
    }
    Lh5Status = Lh5Decode (Rom + Members[Index].DataOffset,
                           Members[Index].PackedSize, Work->DecodeBuffer,
                           Members[Index].OriginalSize, &Work->Lh5, &Consumed);
    if (Lh5Status != VTX_LH5_OK) {
      continue;
    }
    Data = Work->DecodeBuffer;
    At   = 0;
    while (At < Members[Index].OriginalSize) {
      End = At;
      while ((End < Members[Index].OriginalSize) && (Data[End] != 0)) {
        End++;
      }
      if (End >= Members[Index].OriginalSize) {
        break;
      }
      if (End > At) {
        if (VtxTitleIsAmd (Data + At, End - At)) {
          Amd = TRUE;
          if (*LabelOffset == VTX_OFFSET_NONE) {
            *LabelOffset = At;
          }
        } else if (VtxTitleIsVtx (Data + At, End - At)) {
          Intel = TRUE;
        }
      }
      At = End + 1;
    }
  }
  return (BOOLEAN)(Amd && !Intel);
}

/**
  Resolve one F-segment offset to a 25-byte setup-item record, using the image's
  own page table.

  This is the AMD twin of AwardFindItemInEmbeddedTable's record walk, and the
  difference is deliberate: the Intel route *searches* for the record whose
  label selector resolves to the VT-x title, while the AMD gate is *handed* a
  record offset by the code (`mov si,<imm16>`).  So the question here is not
  "which record is the VT item" but "is this offset a record of a page this
  image names at all" - which is the property that makes the operand a record
  selector rather than a setup token.

  The page table is not assumed: the pointer and every row come from the image.
  A record is inside a page only when `(offset - start) % 25 == 0`, which is the
  stride the image's own walker uses (`add bx,0x19`).

  @param[out] Start   F-segment offset of the page the record lives in (inclusive)
  @param[out] End     its end (exclusive)
  @retval TRUE        the offset is a record of this image's table
**/
STATIC
BOOLEAN
AwardFsegRecordAt (
  IN  CONST UINT8  *Sys,
  IN  UINT32       SysSize,
  IN  UINT32       RecordOffset,
  OUT UINT8        *CmosIndex,
  OUT UINT16       *CmosMask,
  OUT UINT16       *Status,
  OUT UINT16       *ItemMin,
  OUT UINT16       *ItemMax,
  OUT UINT8        *LabelIndex,
  OUT UINT8        *LabelGroup,
  OUT UINT32       *PageStart,
  OUT UINT32       *PageEnd
  )
{
  UINT32  Pointer;
  UINT32  Row;
  UINT32  At;
  UINT32  Start;
  UINT32  End;
  UINT32  Record;

  if ((Sys == NULL) || (SysSize < (VTX_AWARD_FSEG_PAGE_PTR + 2)) ||
      (RecordOffset >= 0x10000u))
  {
    return FALSE;
  }
  Pointer = VtxLe16 (Sys + VTX_AWARD_FSEG_PAGE_PTR);
  if ((Pointer == 0) || (Pointer >= 0xFFF0u)) {
    return FALSE;
  }
  At    = VTX_AWARD_FSEG_BASE + Pointer;
  *PageStart = VTX_OFFSET_NONE;
  *PageEnd   = VTX_OFFSET_NONE;
  for (Row = 0; Row < VTX_AWARD_MAX_PAGES; Row++) {
    if ((At + 6) > SysSize) {
      return FALSE;
    }
    Start = VtxLe16 (Sys + At);
    End   = VtxLe16 (Sys + At + 2);
    if (Start == 0xFFFFu) {
      break;
    }
    if ((End < Start) || (((End - Start) % VTX_AWARD_FSEG_RECORD) != 0) ||
        (End > 0x10000u))
    {
      return FALSE;
    }
    if ((VTX_AWARD_FSEG_BASE + End) > SysSize) {
      return FALSE;
    }
    if ((RecordOffset >= Start) && (RecordOffset < End) &&
        (((RecordOffset - Start) % VTX_AWARD_FSEG_RECORD) == 0))
    {
      *PageStart = Start;
      *PageEnd   = End;
      Record     = VTX_AWARD_FSEG_BASE + RecordOffset;
      if ((Record + VTX_AWARD_FSEG_RECORD) > SysSize) {
        return FALSE;
      }
      *Status    = VtxLe16 (Sys + Record);
      *CmosIndex = Sys[Record + 8];
      *CmosMask  = VtxLe16 (Sys + Record + 9);
      *ItemMin   = VtxLe16 (Sys + Record + 0x0D);
      *ItemMax   = VtxLe16 (Sys + Record + 0x0F);
      *LabelIndex = Sys[Record + 2];
      *LabelGroup = Sys[Record + 3];
      return TRUE;
    }
    At += 6;
  }
  return FALSE;
}

/**
  Count the other records of the same table that claim the derived CMOS field.

  The Award twin of the AMI setup-item map's collision test: every 25-byte
  record the page table names is examined, and a second record whose
  (cmosIndex, cmosMask) covers the same bit means the offset the gate loaded is
  not the item the gate is asking about.  Only examined records count, so the
  verdict does not depend on the reporting array's size.

  @param[in]  Self   F-segment offset of the record being derived (skipped)
  @param[out] Other  F-segment offset of the first other claimant
  @retval The number of other claimants (0 = free).
**/
STATIC
UINT32
AwardCountRecordClaims (
  IN  CONST UINT8  *Sys,
  IN  UINT32       SysSize,
  IN  UINT32       Self,
  IN  UINT8        CmosIndex,
  IN  UINT16       CmosMask,
  OUT UINT32       *Other,
  OUT BOOLEAN      *Complete
  )
{
  UINT32  Pointer;
  UINT32  Row;
  UINT32  At;
  UINT32  Start;
  UINT32  End;
  UINT32  Record;
  UINT8   SelfLow;
  UINT8   SelfWidth;
  UINT8   Low2;
  UINT8   Width2;
  UINT32  Count;

  *Other    = VTX_OFFSET_NONE;
  *Complete = FALSE;
  Count     = 0;
  if ((Sys == NULL) || (SysSize < (VTX_AWARD_FSEG_PAGE_PTR + 2))) {
    return 0;
  }
  if (!AmdMaskField (CmosMask, &SelfLow, &SelfWidth)) {
    return 0;
  }
  Pointer   = VtxLe16 (Sys + VTX_AWARD_FSEG_PAGE_PTR);
  if ((Pointer == 0) || (Pointer >= 0xFFF0u)) {
    return 0;
  }
  At = VTX_AWARD_FSEG_BASE + Pointer;
  for (Row = 0; Row < VTX_AWARD_MAX_PAGES; Row++) {
    if ((At + 6) > SysSize) {
      return Count;
    }
    Start = VtxLe16 (Sys + At);
    End   = VtxLe16 (Sys + At + 2);
    if (Start == 0xFFFFu) {
      *Complete = TRUE;
      return Count;
    }
    if ((End < Start) || (((End - Start) % VTX_AWARD_FSEG_RECORD) != 0) ||
        (End > 0x10000u) || ((VTX_AWARD_FSEG_BASE + End) > SysSize))
    {
      return Count;
    }
    for (Record = Start; Record < End; Record += VTX_AWARD_FSEG_RECORD) {
      UINT8   Index;
      UINT16  Mask;

      if (Record == Self) {
        continue;
      }
      Index = Sys[VTX_AWARD_FSEG_BASE + Record + 8];
      Mask  = VtxLe16 (Sys + VTX_AWARD_FSEG_BASE + Record + 9);
      if (!AmdMaskField (Mask, &Low2, &Width2)) {
        continue;
      }
      if (Index != CmosIndex) {
        continue;
      }
      if ((Low2 < (SelfLow + SelfWidth)) && (SelfLow < (Low2 + Width2))) {
        Count++;
        if (*Other == VTX_OFFSET_NONE) {
          *Other = Record;
        }
      }
    }
    At += 6;
  }
  return Count;
}

/**
  Find the Award setup engine's item getter in the image's own decoded members.

  The getter is the routine the `mov si,<record>` gate calls.  It is recognised
  by its arithmetic, not by a member name and not by a fixed offset, because the
  member that carries it differs between releases:

      mov  al, byte [si+8]     ; cmosIndex            (8A 44 08)
      ...                      ; read CMOS[al] and CMOS[al+1]
      mov  cx, word [si+9]     ; cmosMask             (8B 4C 09)
      and  ax, cx              ; value &= mask        (23 C1)
      shr  cx, 1
      jb   done
      shr  ax, 1               ; value >>= lowest_bit(mask)
      ...
      ret

  Requiring all four facts keeps a random `mov cx,[si+9]` out: the byte read at
  +8 is the field the record layout defines, the word read at +9 is the mask,
  the `and`/`shr` pair is the shift-by-lowest-bit, and a `ret` closes the
  routine.  A member without all four is not the getter, and the caller refuses
  by name rather than guessing a different member's arithmetic.

  @param[out] PartRomOffset  ROM offset of the payload of the member that carries it
  @param[out] GetterOffset   decoded offset of its `mov al,[si+8]`
  @param[out] MaskSite       decoded offset of its `mov cx,[si+9]`
  @retval TRUE  one decoded member carries the getter
**/
STATIC
BOOLEAN
AwardFindItemGetter (
  IN  CONST UINT8            *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                 MemberCount,
  IN  VTX_WORKSPACE          *Work,
  OUT UINT32                 *PartRomOffset,
  OUT UINT32                 *GetterOffset,
  OUT UINT32                 *MaskSite
  )
{
  UINT32         Index;
  UINT32         At;
  UINT32         Consumed;
  CONST UINT8    *Data;
  VTX_LH5_STATUS Lh5Status;

  for (Index = 0; Index < MemberCount; Index++) {
    Data = NULL;
    if (Members[Index].Lh5) {
      if (Members[Index].OriginalSize > Work->DecodeSize) {
        continue;
      }
      Lh5Status = Lh5Decode (Rom + Members[Index].DataOffset,
                             Members[Index].PackedSize, Work->DecodeBuffer,
                             Members[Index].OriginalSize, &Work->Lh5, &Consumed);
      if (Lh5Status != VTX_LH5_OK) {
        continue;
      }
      Data = Work->DecodeBuffer;
    } else if (Members[Index].OriginalSize <= Work->DecodeSize) {
      Data = Rom + Members[Index].DataOffset;
    }
    if ((Data == NULL) || (Members[Index].OriginalSize < 0x20)) {
      continue;
    }
    for (At = 0; (At + 3) < Members[Index].OriginalSize; At++) {
      UINT32  ByteRead;
      UINT32  Ret;
      UINT32  Back;

      if ((Data[At] != 0x8B) || (Data[At + 1] != 0x4C) || (Data[At + 2] != 0x09)) {
        continue;
      }
      //
      // `mov al,[si+8]` must precede the mask read: it is the cmosIndex field
      // the 25-byte record layout defines, and it is what proves this routine
      // is reading that record rather than some other +9 field.  The nearest
      // one is taken, since the getter reads the byte twice.
      //
      ByteRead = VTX_OFFSET_NONE;
      {
        UINT32  From;

        From = (At > 0x20u) ? (At - 0x20u) : 0;
        for (Back = At; Back > From; Back--) {
          if (((Back + 3) <= At) && (Data[Back] == 0x8A) &&
              (Data[Back + 1] == 0x44) && (Data[Back + 2] == 0x08))
          {
            ByteRead = Back;
            break;
          }
        }
      }
      if (ByteRead == VTX_OFFSET_NONE) {
        continue;
      }
      if (VtxFind (Data, Members[Index].OriginalSize,
                   (CONST UINT8 *)"\x23\xC1\xD1\xE9", 4, At, At + 0x10u) == VTX_OFFSET_NONE)
      {
        continue;
      }
      Ret = VtxFind (Data, Members[Index].OriginalSize, (CONST UINT8 *)"\xC3", 1,
                     At, At + 0x20u);
      if (Ret == VTX_OFFSET_NONE) {
        continue;
      }
      *PartRomOffset = Members[Index].DataOffset;
      *GetterOffset  = ByteRead;
      *MaskSite      = At;
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Resolve one item record's own label selector to its string.

  A record's label is not a pointer: it is a byte pair - `index` at +2 and
  `group` at +3 - into `_EN_CODE.BIN`'s group directory.  This is the same
  `(index, group)` index space the Intel item route resolves its VT-x title
  through, reused unchanged: the difference is only which selector is asked
  about (the one the record carries, not the one the VT-x title resolves to).

  The title grammar is applied here, while the decoded pool is still in
  `Work->DecodeBuffer`, and only the verdict and the offsets are returned.  A
  linear scan for the bare label is not a substitute: measured Gigabyte pools
  prefix some labels with a one-byte marker (`... 0x01 "Virtualization" 0x00`),
  so a scan that requires a NUL before the string misses them, while the
  selector reaches the string exactly.

  @retval TRUE  the record's own selector names a string, and *IsVtx says
                whether that string is a virtualization item title.
**/
STATIC
BOOLEAN
AwardResolveRecordLabel (
  IN  CONST UINT8            *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                 MemberCount,
  IN  VTX_WORKSPACE          *Work,
  IN  UINT8                  Group,
  IN  UINT8                  Index,
  OUT UINT32                 *PartRomOffset,
  OUT UINT32                 *StringOffset,
  OUT UINT32                 *StringLength,
  OUT BOOLEAN                *IsVtx
  )
{
  UINT32         EnMember;
  UINT32         EnSize;
  UINT32         Consumed;
  UINT32         Tables[VTX_AWARD_MAX_GROUPS];
  UINT32         GroupCount;
  UINT32         Offset;
  UINT32         Length;
  VTX_LH5_STATUS Lh5Status;

  *IsVtx = FALSE;
  if (!AwardMemberByType (Members, MemberCount, 0x4029, &EnMember)) {
    return FALSE;
  }
  if (!Members[EnMember].Lh5) {
    return FALSE;
  }
  EnSize = Members[EnMember].OriginalSize;
  if (EnSize > Work->DecodeSize) {
    return FALSE;
  }
  Lh5Status = Lh5Decode (Rom + Members[EnMember].DataOffset,
                         Members[EnMember].PackedSize, Work->DecodeBuffer,
                         EnSize, &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    return FALSE;
  }
  if (!AwardEnGroupDirectory (Work->DecodeBuffer, EnSize, Tables, &GroupCount)) {
    return FALSE;
  }
  if (Group >= GroupCount) {
    return FALSE;
  }
  if (!AwardGroupString (Work->DecodeBuffer, EnSize, Tables[Group], Index,
                         &Offset, &Length))
  {
    return FALSE;
  }
  *PartRomOffset = Members[EnMember].DataOffset;
  *StringOffset  = Offset;
  *StringLength  = Length;
  *IsVtx = (BOOLEAN)(VtxTitleIsVtx (Work->DecodeBuffer + Offset, Length) ||
                     VtxTitleIsGenericVtx (Work->DecodeBuffer + Offset, Length));
  return TRUE;
}

/**
  Apply one AMD writer on the Award core.

  The Award gate is the direct call shape (`mov ax,(mask << 8) | index; call
  <CMOS helper>`), measured on the ASUS M2A-VM and Crosshair: the byte and the
  mask are immediates, so there is no token arithmetic to prove.  The Award
  checksum loops already located by AwardFindChecksum are reused for coverage.
  The item-record map is not available on these builds (no _ITEM.BIN and no
  page table the analyser can follow), so the collision verdict is UNKNOWN and
  says so rather than claiming FREE.
**/
STATIC
BOOLEAN
AmdApplyAward (
  IN  CONST UINT8           *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                MemberCount,
  IN  CONST UINT8           *Sys,
  IN  UINT32                SysSize,
  IN  UINT32                SysPartRomOffset,
  IN  VTX_WORKSPACE         *Work,
  IN  OUT VTX_ROM_ANALYSIS  *Result,
  IN  CONST VTX_AMD_WRITER  *Writer,
  IN  CONST VTX_AMD_WRITER  *Writers,
  IN  UINT32                WriterCount
  )
{
  UINT32         Index;
  UINT32         Site;
  CONST UINT8    *Data;
  UINT32         Consumed;
  VTX_LH5_STATUS Lh5Status;
  UINT8          Bit;
  UINT8          Width;
  BOOLEAN        StringFound;
  BOOLEAN        Covered;
  UINT32         GenericPart;
  UINT32         GenericSite;
  UINT32         GenericSize;
  BOOLEAN        RecordLabel;

  RecordLabel = FALSE;
  Result->SvmWriterCount = WriterCount;
  for (Site = 0; (Site < WriterCount) && (Site < VTX_MAX_WRITERS); Site++) {
    Result->SvmWriterSites[Site] = Writers[Site].Site;
    Result->SvmWrmsrSites[Site]  = Writers[Site].Wrmsr;
  }
  //
  // A two-writer gate has one writer per path, and the two paths produce two
  // different VM_CR values (0x08 on the enable path, 0x18 on the disable one).
  // The first writer's own ValueMax is the value on *its* path; the second
  // writer is the other path, so its value is the "other" one.  A single
  // writer with two internal paths reports its own ValueMin instead.
  //
  Result->SvmCrValueExpected = Writer->ValueMax;
  Result->SvmCrValueOther    = (WriterCount >= 2) ? Writers[1].ValueMax
                                                  : Writer->ValueMin;
  Result->SvmCrValueHasOther = (BOOLEAN)((WriterCount >= 2) || Writer->HasOther);
  Result->SvmGateSource      = (VTX_AMD_GATE_SOURCE)Writer->Source;
  Result->SvmGateSite        = Writer->GateSite;
  Result->SvmGateValue       = Writer->GateValue;

  if (Writer->Source == (UINT8)VTX_AMD_GATE_AWARD_RECORD) {
    //
    // The fourth shape: the operand is the F-segment offset of a 25-byte Award
    // item record, and the gate's byte and mask are that record's own
    // cmosIndex/cmosMask.  Nothing is taken on trust here - the offset must be
    // a record of a page the image's own table names, the image's own getter
    // must be present in a decoded member, and no other record of the same
    // table may claim the bit.  Any of the three failing is a named refusal,
    // never a fallback to the AMI token converter: that converter would turn
    // 0x1246 into a plausible-looking byte 0x48/bit 6 and be wrong.
    //
    UINT32  PageStart;
    UINT32  PageEnd;
    UINT32  GetterPart;
    UINT32  GetterSite;
    UINT32  MaskSite;
    UINT32  Other;
    BOOLEAN Complete;
    UINT16  Status;
    UINT16  ItemMin;
    UINT16  ItemMax;
    UINT16  Mask;
    UINT8   RecordIndex;
    UINT8   LabelIndex;
    UINT8   LabelGroup;
    UINT32  Claims;
    UINT32  LabelPart;
    UINT32  LabelOffset;
    UINT32  LabelLength;
    BOOLEAN LabelIsVtx;

    if (!AwardFsegRecordAt (Sys, SysSize, Writer->Token, &RecordIndex, &Mask,
                            &Status, &ItemMin, &ItemMax, &LabelIndex, &LabelGroup,
                            &PageStart, &PageEnd))
    {
      Refuse (Result, VTX_REFUSED_AMD_RECORD_SHAPE,
              "the gate's operand is not a 25-byte item record inside the image's own page table");
      return FALSE;
    }
    if (((Status & 0x0008u) != 0) || (Mask == 0)) {
      Refuse (Result, VTX_REFUSED_AMD_RECORD_SHAPE,
              "the selected item record is disabled or carries no CMOS mask");
      return FALSE;
    }
    if ((Mask & 0xFF00u) != 0) {
      Refuse (Result, VTX_REFUSED_AMD_RECORD_SHAPE,
              "the selected item record's mask spans two CMOS bytes, which this result shape cannot express");
      return FALSE;
    }
    if (!AwardFindItemGetter (Rom, Members, MemberCount, Work, &GetterPart,
                              &GetterSite, &MaskSite))
    {
      Refuse (Result, VTX_REFUSED_AMD_RECORD_SHAPE,
              "no decoded member carries the item getter that reads cmosIndex/cmosMask from the record");
      return FALSE;
    }
    Claims = AwardCountRecordClaims (Sys, SysSize, Writer->Token, RecordIndex,
                                     Mask, &Other, &Complete);
    if (!Complete) {
      Refuse (Result, VTX_REFUSED_AMD_RECORD_SHAPE,
              "the image's page table did not terminate, so the record's claim cannot be checked");
      return FALSE;
    }

    AddEvidence (Result, "amd.record", VTX_OFFSET_NONE,
                 SysPartRomOffset, Writer->Token, PageStart, PageEnd);
    AddEvidence (Result, "amd.record.fields", VTX_OFFSET_NONE,
                 SysPartRomOffset, Writer->Token,
                 ((UINT32)RecordIndex << 16) | Mask, Status);
    AddEvidence (Result, "amd.record.getter", VTX_OFFSET_NONE, GetterPart,
                 GetterSite, MaskSite, 0);

    //
    // The item's own label selector, resolved through the image's group
    // directory.  This is the identity proof that stands in for the linear
    // title scan: the record the gate reads says which menu item it is, and
    // that item's title must be a virtualization title.
    //
    RecordLabel = FALSE;
    if (AwardResolveRecordLabel (Rom, Members, MemberCount, Work, LabelGroup,
                                 LabelIndex, &LabelPart, &LabelOffset,
                                 &LabelLength, &LabelIsVtx))
    {
      AddEvidence (Result, "amd.record.label", VTX_OFFSET_NONE, LabelPart,
                   LabelOffset, ((UINT32)LabelGroup << 8) | LabelIndex,
                   LabelLength);
      RecordLabel = LabelIsVtx;
    }

    if (Claims != 0) {
      CHAR8  Detail[96];

      Detail[0] = 0;
      VtxAppendText (Detail, sizeof (Detail), "record ");
      VtxAppendHex (Detail, sizeof (Detail), Writer->Token, 4);
      VtxAppendText (Detail, sizeof (Detail), " shares CMOS ");
      VtxAppendHex (Detail, sizeof (Detail), RecordIndex, 2);
      VtxAppendText (Detail, sizeof (Detail), "/");
      VtxAppendHex (Detail, sizeof (Detail), VtxLowestBit (Mask), 1);
      VtxAppendText (Detail, sizeof (Detail), " with record ");
      VtxAppendHex (Detail, sizeof (Detail), Other, 4);
      Refuse (Result, VTX_REFUSED_AMD_MAP_COLLIDES, Detail);
      return FALSE;
    }

    Result->SetupToken    = Writer->Token;
    Result->AwardStatus   = Status;
    Result->AwardItemMin  = ItemMin;
    Result->AwardItemMax  = ItemMax;
    Result->AwardRecordFsegOffset = Writer->Token;
    Result->CmosIndex     = RecordIndex;
    Result->CmosMask      = Mask;
    Bit                   = VtxLowestBit (Mask);
    Width                 = VtxFieldWidth (Mask, Bit);
    Result->CmosBit       = Bit;
    Result->FieldWidth    = Width;
    Result->Bank          = (VTX_CMOS_BANK)(
      (RecordIndex >= 0x80) ? VTX_BANK_EXTENDED : VTX_BANK_STANDARD);
    if (Result->Bank == VTX_BANK_EXTENDED) {
      //
      // The getter indexes a flat 256-byte CMOS table, so a record byte in
      // 0x80..0xFF is the extended bank and the port index is the offset past
      // 0x80 - the same split the rest of this module uses.
      //
      Result->CmosIndex = (UINT8)(RecordIndex - 0x80u);
    }
    AddEvidence (Result, "amd.gate", Writer->GateSite, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Writer->Source,
                 ((UINT32)Result->CmosIndex << 16) | Result->CmosMask);
    AddEvidence (Result, "amd.gate.value", Writer->GateSite, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Writer->GateValue, Writer->ValueMax);
  } else {
    Bit = VtxLowestBit (Writer->Mask);
    Result->CmosIndex  = (Writer->Index >= 0x80) ?
                         (UINT8)(Writer->Index - 0x80u) : Writer->Index;
    Result->CmosMask   = Writer->Mask;
    Result->CmosBit    = Bit;
    Result->FieldWidth = VtxFieldWidth (Writer->Mask, Bit);
    Result->Bank       = (VTX_CMOS_BANK)(
      (Writer->Index >= 0x80) ? VTX_BANK_EXTENDED : VTX_BANK_STANDARD);
    AddEvidence (Result, "amd.gate", Writer->GateSite, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Writer->Source,
                 ((UINT32)Result->CmosIndex << 16) | Result->CmosMask);
    AddEvidence (Result, "amd.gate.value", Writer->GateSite, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Writer->GateValue, Writer->ValueMax);
  }

  //
  // Checksum coverage: the Award loops are the image's own.  A byte outside
  // every located window has no checksum to rewrite, which is the better
  // outcome (a checksum-free flip), exactly as on the Award Intel path.
  //
  Covered = FALSE;
  for (Index = 0; Index < Result->ChecksumCount; Index++) {
    Result->Checksums[Index].CoversTarget = FALSE;
    if ((Writer->Index >= Result->Checksums[Index].Start) &&
        (Writer->Index <= Result->Checksums[Index].End))
    {
      Result->Checksums[Index].CoversTarget = TRUE;
      Result->ChecksumKind                 = Result->Checksums[Index].Kind;
      Result->CoverageStart                = Result->Checksums[Index].Start;
      Result->CoverageEnd                  = Result->Checksums[Index].End;
      Result->CoverageCoversTarget         = TRUE;
      Result->ChecksumSites[0]             = Result->Checksums[Index].Site;
      Covered                              = TRUE;
      AddEvidence (Result, "amd.item.covered_by_checksum",
                   Result->Checksums[Index].Site, VTX_OFFSET_NONE,
                   Writer->Index, Result->Checksums[Index].Start,
                   Result->Checksums[Index].End);
      break;
    }
  }
  if (!Covered) {
    Result->ChecksumKind         = VTX_CHECKSUM_NONE;
    Result->CoverageCoversTarget = FALSE;
    Result->CoverageStart        = Result->Checksums[0].Start;
    Result->CoverageEnd          = Result->Checksums[0].End;
    Result->ChecksumSites[0]     = Result->Checksums[0].Site;
    AddEvidence (Result, "amd.item.outside_checksum", Result->Checksums[0].Site,
                 VTX_OFFSET_NONE, Writer->Index, Result->Checksums[0].Start,
                 Result->Checksums[0].End);
  }

  //
  // The AMD item title lives in _EN_CODE.BIN.  Without a title the item has no
  // menu entry to point at; the derived bit is still not handed back.
  //
  // The AMD spelling is preferred.  A generic (unprefixed) `Virtualization
  // Technology` is accepted as the AMD item's title only here, where a VM_CR
  // writer on MSR 0xC0010114 has already been proved and its setup gate read
  // out of the image: the writer is the evidence, the title only corroborates
  // that the item exists and is visible.  The strict grammar is unchanged for
  // every decision that does not already have a proved writer.
  //
  StringFound = FALSE;
  GenericPart = VTX_OFFSET_NONE;
  GenericSite = VTX_OFFSET_NONE;
  GenericSize = 0;
  for (Index = 0; Index < MemberCount; Index++) {
    if (Members[Index].TypeId != 0x4029) {
      continue;
    }
    if (!Members[Index].Lh5 ||
        (Members[Index].OriginalSize > Work->DecodeSize))
    {
      continue;
    }
    Lh5Status = Lh5Decode (Rom + Members[Index].DataOffset,
                           Members[Index].PackedSize, Work->DecodeBuffer,
                           Members[Index].OriginalSize, &Work->Lh5, &Consumed);
    if (Lh5Status != VTX_LH5_OK) {
      continue;
    }
    Data = Work->DecodeBuffer;
    if (VtxFindAmdTitleString (Data, Members[Index].OriginalSize, 0, &Consumed)) {
      AddEvidence (Result, "amd.item_string", VTX_OFFSET_NONE,
                   Members[Index].DataOffset, Consumed, 0,
                   Members[Index].OriginalSize);
      StringFound = TRUE;
      break;
    }
    if ((GenericSite == VTX_OFFSET_NONE) &&
        VtxFindGenericTitleString (Data, Members[Index].OriginalSize, 0,
                                   &Consumed))
    {
      GenericPart = Members[Index].DataOffset;
      GenericSite = Consumed;
      GenericSize = Members[Index].OriginalSize;
    }
  }
  if (!StringFound && (GenericSite != VTX_OFFSET_NONE)) {
    AddEvidence (Result, "amd.item_string.generic", VTX_OFFSET_NONE,
                 GenericPart, GenericSite, 0, GenericSize);
    StringFound = TRUE;
  }
  if (!StringFound && RecordLabel) {
    //
    // The item-record gate resolved the record's own label selector to a
    // virtualization title.  That is stronger evidence than a pool-wide scan,
    // not weaker: it names the item the gate actually reads.
    //
    StringFound = TRUE;
  }
  Result->MapVerdict  = VTX_MAP_UNKNOWN;
  Result->MapComplete = FALSE;
  AddEvidence (Result, "amd.bitmap.unavailable", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Writer->GateSite, 0);
  if (!StringFound) {
    Result->Presence = VTX_ITEM_UNKNOWN;
    Refuse (Result, VTX_REFUSED_AMD_NO_ITEM_STRING,
            "no decoded string table carries an AMD SVM item title");
    return FALSE;
  }
  Result->Presence = VTX_ITEM_VISIBLE;

  Result->Target  = VTX_TARGET_AMD_SVM;
  Result->Refused = FALSE;
  Result->Refusal = VTX_OK;
  Result->Reason  = VtxRefusalName (VTX_OK);
  return TRUE;
}

/**
  Is the 16-byte cell at physical 0xFFFF0 (the reset vector) a transfer out of
  itself and into the F-segment?

  The CPU starts at F000:FFF0, so this cell holds the first instruction the
  firmware executes.  It is a jump, not a fixed byte pattern:

    EA <off16> <seg16>  far jump; the target must stay in the F-segment and
                        leave the 16-byte cell.  The Dell/Phoenix images use
                        EA 5B E0 00 F0 (F000:E05B); this is one instance.
    E9 <rel16>          near jump; the target is (0xFFF3 + rel) & 0xFFFF, and
                        must leave the cell.  The Gigabyte Award images use
                        this form, e.g. E9 BA FA 00 (target 0xFAAD).

  Other real-mode transfers are plausible reset vectors (EB rel8, E8 rel16, an
  EA to another segment), but no image in the corpus exhibits them; they are
  refused rather than guessed.  The marker that follows is validated
  separately: `*MRB*` at EOF-11 and the "Award BootBlock" text.
**/
STATIC
BOOLEAN
AwardResetVectorOk (
  IN CONST UINT8  *Rom,
  IN UINT32       RomSize
  )
{
  CONST UINT8  *Vector;
  UINT32       Target;

  if (RomSize < 0x10000) {
    return FALSE;
  }
  Vector = Rom + RomSize - 16;
  if (Vector[0] == 0xEA) {
    //
    // Far jump: ptr16:16 stores offset first, then segment.  The reset context
    // is the F-segment; a jump elsewhere is not the Award boot-block transfer
    // this signature is about.
    //
    if ((Vector[3] != 0x00) || (Vector[4] != 0xF0)) {
      return FALSE;
    }
    Target = (UINT32)Vector[1] | ((UINT32)Vector[2] << 8);
    return (BOOLEAN)(Target < 0xFFF0);
  }
  if (Vector[0] == 0xE9) {
    Target = (0xFFF3u + (UINT32)Vector[1] + ((UINT32)Vector[2] << 8)) & 0xFFFFu;
    return (BOOLEAN)(Target < 0xFFF0);
  }
  return FALSE;
}

/**
  The Award end-marker signature: a reset-vector transfer at EOF-16 (either the
  `EA 5B E0 00 F0` far jump or an `E9 disp16` near jump), `*MRB*` 11 bytes from
  the end, and the boot-block banner in plain text.  These are structural: they
  are where an Award flash image keeps them, which is the point of a signature.
  Evidence: docs/VTX_ROM_CORPUS_VALIDATION.md section 4.3 shape 1 - seven
  Gigabyte images carry `E9 disp16` and `*MRB*`, and the old EA-only test
  classified all seven as not-Award.
**/
STATIC
BOOLEAN
AwardIsAward (
  IN CONST UINT8  *Rom,
  IN UINT32       RomSize
  )
{
  if (!AwardResetVectorOk (Rom, RomSize)) {
    return FALSE;
  }
  if (!VtxEqual (Rom + RomSize - 11, (CONST UINT8 *)"*MRB*", 5)) {
    return FALSE;
  }
  return VtxHasText (Rom, RomSize, "Award BootBlock");
}

/**
  Walk the Award LHA member table.

  A member header starts where bytes +2..+6 are "-lh5-" or "-lh0-", and the
  header's own 8-bit sum (over headerSize bytes from +2) validates the guess.
  Members are separated by one or two filler bytes; the gap is not assumed: the
  next member is whichever candidate offset in {end, end+1, end+2, end+3} first
  carries a valid header.  This is the rule of tools/bios/award_parts.py, minus
  its fixed gap constants.
**/
STATIC
BOOLEAN
AwardWalkMembers (
  IN  CONST UINT8       *Rom,
  IN  UINT32            RomSize,
  OUT VTX_AWARD_MEMBER  *Members,
  IN  UINT32            MemberCapacity,
  OUT UINT32            *MemberCount,
  OUT UINT32            *TableOffset
  )
{
  UINT32  At;
  UINT32  Header;
  UINT32  Index;
  UINT32  Cursor;
  UINT32  HSize;
  UINT32  HSum;
  UINT32  Calc;
  UINT32  Packed;
  UINT32  Original;
  UINT16  TypeId;
  UINT32  Gap;
  BOOLEAN Method;

  *MemberCount = 0;
  *TableOffset = VTX_OFFSET_NONE;

  //
  // Find the table: the first offset whose +2 is an LHA method, whose header
  // checksum validates, and whose name looks like a file name.
  //
  At = 0;
  for (;;) {
    At = VtxFind (Rom, RomSize, (CONST UINT8 *)"-lh", 3, At, RomSize);
    if (At == VTX_OFFSET_NONE) {
      return FALSE;
    }
    if ((At >= 2) && ((At + 8) < RomSize)) {
      Header = At - 2;
      HSize  = Rom[Header];
      HSum   = Rom[Header + 1];
      Method = VtxEqual (Rom + At, (CONST UINT8 *)"-lh5-", 5) ||
               VtxEqual (Rom + At, (CONST UINT8 *)"-lh0-", 5);
      if (Method && (HSize >= 24) && ((Header + 2 + HSize) <= RomSize)) {
        Calc = 0;
        for (Index = 0; Index < HSize; Index++) {
          Calc += Rom[Header + 2 + Index];
        }
        if ((Calc & 0xFFu) == HSum) {
          UINT32  NameLen;

          NameLen = Rom[Header + 21];
          if ((NameLen > 0) && (NameLen < 32) && ((Header + 22 + NameLen) <= RomSize)) {
            *TableOffset = Header;
            break;
          }
        }
      }
    }
    At++;
  }

  Cursor = *TableOffset;
  for (;;) {
    if ((Cursor + 24) > RomSize) {
      return TRUE;
    }
    HSize = Rom[Cursor];
    if (HSize == 0) {
      return TRUE;
    }
    HSum = Rom[Cursor + 1];
    if ((HSize < 24) || ((Cursor + 2 + HSize) > RomSize)) {
      return FALSE;
    }
    Calc = 0;
    for (Index = 0; Index < HSize; Index++) {
      Calc += Rom[Cursor + 2 + Index];
    }
    if ((Calc & 0xFFu) != HSum) {
      return FALSE;
    }
    Packed   = VtxLe32 (Rom + Cursor + 7);
    Original = VtxLe32 (Rom + Cursor + 11);
    TypeId   = VtxLe16 (Rom + Cursor + 17);
    if ((Cursor + 2 + HSize + Packed) > RomSize) {
      return FALSE;
    }
    if (*MemberCount < MemberCapacity) {
      Members[*MemberCount].HeaderOffset = Cursor;
      Members[*MemberCount].DataOffset   = Cursor + 2 + HSize;
      Members[*MemberCount].PackedSize   = Packed;
      Members[*MemberCount].OriginalSize = Original;
      Members[*MemberCount].TypeId       = TypeId;
      Members[*MemberCount].Lh5          = VtxEqual (Rom + Cursor + 2,
                                                     (CONST UINT8 *)"-lh5-", 5);
      (*MemberCount)++;
    }

    //
    // Next header: the first candidate after the payload whose marker and
    // header sum both validate.  A zero byte right after a payload is filler,
    // not necessarily the end of the table, so it is not treated as a
    // terminator here: the loop above stops when it reaches a header whose
    // headerSize is zero, and this walk stops when no candidate validates.
    //
    {
      UINT32  End;
      UINT32  Next;

      End  = Cursor + 2 + HSize + Packed;
      Next = VTX_OFFSET_NONE;
      for (Gap = 0; Gap <= 3; Gap++) {
        UINT32  Candidate;
        UINT32  Sum;

        Candidate = End + Gap;
        if ((Candidate + 24) > RomSize) {
          continue;
        }
        if (!VtxEqual (Rom + Candidate + 2, (CONST UINT8 *)"-lh5-", 5) &&
            !VtxEqual (Rom + Candidate + 2, (CONST UINT8 *)"-lh0-", 5))
        {
          continue;
        }
        Sum = 0;
        for (Index = 0; Index < Rom[Candidate]; Index++) {
          Sum += Rom[Candidate + 2 + Index];
        }
        if ((Sum & 0xFFu) == Rom[Candidate + 1]) {
          Next = Candidate;
          break;
        }
      }
      if (Next == VTX_OFFSET_NONE) {
        return TRUE;
      }
      Cursor = Next;
    }
  }
}

/**
  The Award CMOS checksum, recognised by the loop's shape.

  There is no single 21-byte Award checksum routine.  The corpus carries at
  least three spellings of the same structure:

    xor bx,bx ; xor ah,ah ; mov cl,<raw start>
    loop: mov al,cl ; <CMOS read> ; add bx,ax ; inc cl
          cmp cl,<raw stop> ; jcc loop
    mov al,<raw hi> ; <CMOS write/read> ; mov ah,al ; mov al,<raw lo>

  `jne` is not part of the structure: the Zotac nForce builds end the loop with
  `jbe`, and the two branches are equivalent because `cl` only increments.  The
  CMOS read is not always inline either: the Gigabyte 945-era builds reach the
  `out 0x70`/`in 0x71` pair through a `mov sp,imm16; jmp helper` thunk, and the
  helper is required to contain both port accesses and a `ret`.

  The window is whatever the image's own loop states, but the immediates carry
  the NMI-disable bit: `mov cl,0x90` means "read CMOS 0x10 with NMI disabled"
  (docs/CMOS_TOGGLE_DESIGN.md Ãƒâ€šÃ‚Â§3.1), and `mov al,0xAE` stores to CMOS 0x2E.
  The raw immediates are evidence; the coverage fields are logical CMOS bytes.
  Thus one nForce loop is logical 0x10..0x2C with storage 0x2E/0x2F and a
  second is 0x40..0x78 with storage 0x7B/0x7C - two standard-bank windows, not
  an extended bank (that would use ports 0x72/0x73, which these loops do not).

  Three outcomes are distinct, because two of them are honest refusals for
  different reasons:

    * no `mov cl,<imm8>` + `mov al,cl` anywhere -> the image has no such loop;
    * a loop start exists but no complete, self-consistent shape follows ->
      our shape gap, refused by name rather than reported as absent;
    * one or more complete loops -> the windows and storage bytes are derived
      from the image, and the one that covers the item's byte is selected.

  A branch is accepted only when its target is the first instruction of the
  loop body, so a `jne`/`jbe`/`jb` spelling is the same rule, not a list.
**/
typedef enum {
  VTX_AWARD_CHECKSUM_NONE = 0,
  VTX_AWARD_CHECKSUM_OK,
  VTX_AWARD_CHECKSUM_SHAPE
} VTX_AWARD_CHECKSUM_STATUS;

/**
  Is `Addr` the entry of a small CMOS-read helper?  A loop may reach the
  `out 0x70`/`in 0x71` pair through a call/thunk instead of inline code (the
  Gigabyte 945-era Award builds do; their `mov al,cl` is followed by a
  `mov sp,imm16; jmp helper` thunk whose helper ends `ret`).  The helper is
  accepted only when it contains both port accesses and a `ret` close by; a
  bare call target is not enough.
**/
STATIC
BOOLEAN
AwardCmosHelperAt (
  IN CONST UINT8  *Rom,
  IN UINT32       RomSize,
  IN UINT32       Addr
  )
{
  UINT32  Base;
  UINT32  At;
  UINT32  Out70;
  UINT32  In71;
  UINT32  Ret;

  for (Base = 0; Base <= 0xF0000u; Base += 0x10000u) {
    if ((Addr < Base) || ((Addr - Base) >= RomSize)) {
      continue;
    }
    At = Addr - Base;
    if ((At + 0x20) > RomSize) {
      continue;
    }
    Out70 = VtxFind (Rom, RomSize, (CONST UINT8 *)"\xE6\x70", 2, At,
                     ((At + 0x40u) < RomSize) ? (At + 0x40u) : RomSize);
    In71  = VtxFind (Rom, RomSize, (CONST UINT8 *)"\xE4\x71", 2, At,
                     ((At + 0x40u) < RomSize) ? (At + 0x40u) : RomSize);
    if ((Out70 == VTX_OFFSET_NONE) || (In71 == VTX_OFFSET_NONE)) {
      continue;
    }
    Ret = VtxFind (Rom, RomSize, (CONST UINT8 *)"\xC3", 1, In71,
                   ((In71 + 0x10u) < RomSize) ? (In71 + 0x10u) : RomSize);
    if (Ret != VTX_OFFSET_NONE) {
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Match one CMOS read access: an inline `out 0x70`/`in 0x71` pair, or a
  call/jump to AwardCmosHelperAt.  On success *Next is the byte after the
  access, so the caller can continue with the accumulator's `add`/`inc`.
**/
STATIC
BOOLEAN
AwardCmosAccessAt (
  IN  CONST UINT8  *Rom,
  IN  UINT32       RomSize,
  IN  UINT32       Pos,
  OUT UINT32       *Next
  )
{
  UINT32  Scan;
  UINT32  Limit;
  UINT32  Rel;
  UINT32  Target;

  if ((Pos + 4) <= RomSize) {
    if ((Rom[Pos] == 0xE6) && (Rom[Pos + 1] == 0x70) &&
        (Rom[Pos + 2] == 0xE4) && (Rom[Pos + 3] == 0x71))
    {
      *Next = Pos + 4;
      return TRUE;
    }
  }
  Limit = Pos + 0x18u;
  if (Limit > RomSize) {
    Limit = RomSize;
  }
  for (Scan = Pos; (Scan + 3) <= Limit; Scan++) {
    if ((Rom[Scan] == 0xE8) || (Rom[Scan] == 0xE9)) {
      Rel    = (UINT32)Rom[Scan + 1] | ((UINT32)Rom[Scan + 2] << 8);
      Target = Scan + 3 + Rel;
      if (AwardCmosHelperAt (Rom, RomSize, Target)) {
        *Next = Scan + 3;
        return TRUE;
      }
    }
    if ((Rom[Scan] == 0x9A) && ((Scan + 5) <= Limit)) {
      Target = (UINT32)Rom[Scan + 1] | ((UINT32)Rom[Scan + 2] << 8) |
               (((UINT32)Rom[Scan + 3] | ((UINT32)Rom[Scan + 4] << 8)) << 4);
      if (AwardCmosHelperAt (Rom, RomSize, Target)) {
        *Next = Scan + 5;
        return TRUE;
      }
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
AwardChecksumStore (
  IN  CONST UINT8  *Rom,
  IN  UINT32       RomSize,
  IN  UINT32       From,
  OUT UINT32       *StoreAt,
  OUT UINT8        *Hi,
  OUT UINT8        *Lo
  )
{
  UINT32  Index;
  UINT32  Limit;
  UINT32  Next;
  UINT32  Scan;
  UINT32  Tail;

  //
  // The store must follow the loop closely: it is the same routine's tail, not
  // another routine's.  64 bytes covers the measured gap (the store starts
  // immediately after the branch in every image seen).
  //
  Limit = From + 0x40u;
  if (Limit > RomSize) {
    Limit = RomSize;
  }
  for (Index = From; (Index + 3) < Limit; Index++) {
    if (Rom[Index] != 0xB0) {
      continue;
    }
    if (!AwardCmosAccessAt (Rom, RomSize, Index + 2, &Next)) {
      continue;
    }
    //
    // The thunk may leave two relocated bytes between the helper and
    // `mov ah,al`; the inline form has none.  Search a short tail, not the
    // whole image.
    //
    Tail = Next + 8u;
    if (Tail > RomSize) {
      Tail = RomSize;
    }
    for (Scan = Next; (Scan + 3) < Tail; Scan++) {
      if ((Rom[Scan] == 0x8A) && (Rom[Scan + 1] == 0xE0) &&
          (Rom[Scan + 2] == 0xB0))
      {
        if ((Rom[Index + 1] + 1u) != Rom[Scan + 3]) {
          return FALSE;
        }
        *StoreAt = Index;
        *Hi      = Rom[Index + 1];
        *Lo      = Rom[Scan + 3];
        return TRUE;
      }
    }
  }
  return FALSE;
}

STATIC
VTX_AWARD_CHECKSUM_STATUS
AwardFindChecksum (
  IN  CONST UINT8       *Rom,
  IN  UINT32            RomSize,
  OUT VTX_ROM_ANALYSIS  *Result
  )
{
  UINT32  At;
  UINT32  Body;
  UINT32  Cursor;
  UINT32  Scan;
  UINT32  Branch;
  UINT32  StoreAt;
  UINT32  Start;
  UINT32  Stop;
  UINT32  RawStart;
  UINT32  RawStop;
  UINT32  LoopCount;
  UINT8   Hi;
  UINT8   Lo;
  UINT8   RawHi;
  UINT8   RawLo;
  INT32   Relative;
  BOOLEAN SawLoopStart;

  LoopCount    = 0;
  SawLoopStart = FALSE;

  for (At = 4; (At + 0x16) < RomSize; At++) {
    //
    // The prologue is `xor bx,bx ; xor ah,ah` in either of the two encodings
    // a compiler/assembler emits for the same instruction.  It identifies the
    // accumulator pair and the byte being summed; the rest is shape.
    //
    if (Rom[At] != 0xB1) {
      continue;
    }
    if (!(((Rom[At - 4] == 0x33) || (Rom[At - 4] == 0x31)) &&
          ((Rom[At - 3] == 0xDB)) &&
          ((Rom[At - 2] == 0x32) || (Rom[At - 2] == 0x30)) &&
          ((Rom[At - 1] == 0xE4))))
    {
      continue;
    }

    Body = At + 2;
    if ((Body + 4) >= RomSize) {
      break;
    }
    //
    // mov al,cl, then the CMOS read: an inline out 0x70/in 0x71 pair, or a
    // call/thunk to a helper that contains that pair and returns (the 945-era
    // Award build).  The read slot is followed by the accumulator.
    //
    if ((Rom[Body + 0] != 0x8A) || (Rom[Body + 1] != 0xC1)) {
      continue;
    }
    SawLoopStart = TRUE;
    if (!AwardCmosAccessAt (Rom, RomSize, Body + 2, &Cursor)) {
      continue;
    }

    //
    // Accumulate into the 16-bit register (`add r16,r/m16`, either encoding),
    // then `inc cl`.  A thunk may leave a few bytes between the access and the
    // accumulator, so the pair is searched for in the same basic block.
    //
    for (Scan = Cursor; ((Scan + 4) < RomSize) && (Scan < (Body + 0x40u)); Scan++) {
      if (((Rom[Scan] == 0x03) || (Rom[Scan] == 0x01)) &&
          (Rom[Scan + 2] == 0xFE) && (Rom[Scan + 3] == 0xC1))
      {
        Cursor = Scan + 4;
        break;
      }
    }
    if (Scan >= (Body + 0x40u)) {
      continue;
    }

    //
    // cmp cl,<stop>.  The immediate is the exclusive end of the window.
    //
    if ((Cursor + 4) >= RomSize) {
      continue;
    }
    if ((Rom[Cursor] != 0x80) || (Rom[Cursor + 1] != 0xF9)) {
      continue;
    }
    RawStop = Rom[Cursor + 2];
    Branch  = Cursor + 3;

    //
    // Any conditional branch whose target is the loop body closes the loop.
    // The displacement is signed; the target must be exactly Body, which is
    // what makes jne and jbe interchangeable here.
    //
    if ((Rom[Branch] & 0xF0u) != 0x70u) {
      continue;
    }
    Relative = (Rom[Branch + 1] < 0x80u)
                 ? (INT32)Rom[Branch + 1]
                 : ((INT32)Rom[Branch + 1] - 0x100);
    if (((INT32)(Branch + 2) + Relative) != (INT32)Body) {
      continue;
    }

    if (!AwardChecksumStore (Rom, RomSize, Branch + 2, &StoreAt, &RawHi, &RawLo)) {
      continue;
    }
    RawStart = Rom[At + 1];
    if (RawStop <= RawStart) {
      continue;
    }
    //
    // Ports 0x70/0x71 take the NMI-disable bit (bit 7) as part of the index
    // byte, not as a bank selector: `mov cl,0x90` reads CMOS 0x10 with NMI
    // disabled, and `mov al,0xAE` stores to CMOS 0x2E.  docs/CMOS_TOGGLE_DESIGN.md
    // Ãƒâ€šÃ‚Â§3.1 decodes the reference routine exactly this way.  The raw immediates
    // are kept as evidence; the coverage and storage fields are logical CMOS
    // bytes.  This is also why the 0x90/0xAE spelling is not an extended-bank
    // claim: that bank is reached through 0x72/0x73, which these loops do not
    // use.
    //
    Start = RawStart & 0x7Fu;
    Stop  = RawStop & 0x7Fu;
    Hi    = RawHi & 0x7Fu;
    Lo    = RawLo & 0x7Fu;
    if ((Stop <= Start) || ((Hi + 1u) != Lo)) {
      continue;
    }

    //
    // Keep distinct loops.  Two is the useful bound: the corpus carries a
    // 0x10..0x2D window and a 0x40..0x7C window in the same image, and the
    // item's byte picks between them.
    //
    if (LoopCount < VTX_MAX_CHECKSUMS) {
      UINT32  Existing;

      for (Existing = 0; Existing < LoopCount; Existing++) {
        if ((Result->Checksums[Existing].Start == Start) &&
            (Result->Checksums[Existing].End == (UINT8)(Stop - 1)) &&
            (Result->Checksums[Existing].StorageHi == Hi) &&
            (Result->Checksums[Existing].StorageLo == Lo))
        {
          break;
        }
      }
      if (Existing == LoopCount) {
        VtxZero (&Result->Checksums[LoopCount], sizeof (Result->Checksums[LoopCount]));
        Result->Checksums[LoopCount].Kind        = VTX_CHECKSUM_AWARD_CMOS;
        Result->Checksums[LoopCount].StorageHi   = Hi;
        Result->Checksums[LoopCount].StorageLo   = Lo;
        Result->Checksums[LoopCount].Start       = (UINT8)Start;
        Result->Checksums[LoopCount].End         = (UINT8)(Stop - 1);
        Result->Checksums[LoopCount].Site        = At;
        Result->Checksums[LoopCount].LastSummed  = (UINT8)(Stop - 1);
        Result->Checksums[LoopCount].BytesSummed = (UINT16)(Stop - Start);
        AddEvidence (Result, "award.checksum.loop", At, VTX_OFFSET_NONE,
                     VTX_OFFSET_NONE, RawStart, RawStop - 1);
        AddEvidence (Result, "award.checksum.logical", At, VTX_OFFSET_NONE,
                     VTX_OFFSET_NONE, Start, Stop - 1);
        AddEvidence (Result, "award.checksum.store", StoreAt, VTX_OFFSET_NONE,
                     VTX_OFFSET_NONE, RawHi, RawLo);
        AddEvidence (Result, "award.checksum.storage", StoreAt, VTX_OFFSET_NONE,
                     VTX_OFFSET_NONE, Hi, Lo);
        LoopCount++;
      }
    }
    At += 0x12;                 // skip the body just parsed
  }

  if (LoopCount == 0) {
    return SawLoopStart ? VTX_AWARD_CHECKSUM_SHAPE : VTX_AWARD_CHECKSUM_NONE;
  }
  Result->ChecksumCount          = (UINT8)LoopCount;
  Result->AwardChecksumRomOffset = Result->Checksums[0].Site;
  return VTX_AWARD_CHECKSUM_OK;
}

/**
  Parse the caller's F-segment dump for the 25-byte ItemAward record whose label
  is the VT-x item.

  Record layout (docs/AWARD_PHOENIX_VTX_TRACE.md section 6.1, recovered from
  awdbedit's source; the layout is a fact, this parser is ours):

    +0x00 u16 status          +0x02 u16 pointerToHeader  +0x08 u8  cmosIndex
    +0x09 u16 cmosMask        +0x0D u16 itemMinIndex     +0x0F u16 itemMaxIndex
    +0x11 u8  x               +0x12 u8  y                 +0x13 u16 biosDefaultIdx
    +0x15 u16 setupDefaultIdx +0x17 u16 pointerToHelp     = 25 bytes, packed

  The two string pointers are offsets from the F-segment base, which is why
  they only resolve in an expanded image: the raw ROM stores the table
  relocated.
**/
STATIC
BOOLEAN
AwardFindItem (
  IN  CONST UINT8          *FSegment,
  IN  UINT32               FSegSize,
  OUT UINT32               *RecordOffset,
  OUT UINT32               *LabelOffset,
  OUT UINT16               *Status,
  OUT UINT8                *CmosIndex,
  OUT UINT16               *CmosMask,
  OUT UINT8                *BiosDefault,
  OUT UINT8                *SetupDefault,
  OUT BOOLEAN              *Ambiguous,
  IN  OUT VTX_ROM_ANALYSIS *Result
  )
{
  UINT32  HitCount;
  UINT32  HitRecord;
  UINT32  HitLabel;
  UINT32  SearchFrom;
  UINT32  At;

  *Ambiguous = FALSE;
  HitCount   = 0;
  HitRecord  = VTX_OFFSET_NONE;
  HitLabel   = VTX_OFFSET_NONE;

  //
  // Candidate labels are complete strings that satisfy the title grammar
  // (VtxFindTitleString).  That is what rejects the help text: the help string
  // is one long "When enabled, ..." sentence, not a title.  A record only
  // counts when its *Name* pointer is the label; a record whose Help pointer
  // happens to aim at the same word is not evidence for the item.
  //
  SearchFrom = 0;
  while (VtxFindTitleString (FSegment, FSegSize, SearchFrom, &At)) {
    UINT32  Phase;

    //
    // Every 25-byte phase is tried: the table start is not assumed, and the
    // record shape below is what rejects a random byte triple.
    //
    for (Phase = 0; Phase < 25; Phase++) {
      UINT32  Offset;

      for (Offset = Phase; (Offset + 25) <= FSegSize; Offset += 25) {
        UINT16  Name;
        UINT16  Help;
        UINT16  ItemMin;
        UINT16  ItemMax;
        UINT16  BiosDef;
        UINT16  SetupDef;
        UINT8   X;
        UINT8   Y;

        Name = VtxLe16 (FSegment + Offset + 0x02);
        if (Name != At) {
          continue;
        }
        if ((Name == 0) || (Name == 0xFFFF)) {
          continue;
        }
        Help     = VtxLe16 (FSegment + Offset + 0x17);
        ItemMin  = VtxLe16 (FSegment + Offset + 0x0D);
        ItemMax  = VtxLe16 (FSegment + Offset + 0x0F);
        BiosDef  = VtxLe16 (FSegment + Offset + 0x13);
        SetupDef = VtxLe16 (FSegment + Offset + 0x15);
        X        = FSegment[Offset + 0x11];
        Y        = FSegment[Offset + 0x12];
        if ((X >= 80) || (Y >= 25)) {
          continue;
        }
        if ((BiosDef > 0x100) || (SetupDef > 0x100)) {
          continue;
        }
        if ((ItemMax != 0xFFFF) && (ItemMin > ItemMax)) {
          continue;
        }
        if ((Help != 0xFFFF) && (Help >= FSegSize)) {
          continue;
        }
        if (HitCount == 0) {
          HitRecord = Offset;
          HitLabel  = At;
          HitCount  = 1;
        } else if (HitRecord != Offset) {
          AddEvidence (Result, "award.item.ambiguous", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                       Offset, HitRecord, 0);
          *Ambiguous = TRUE;
          return FALSE;
        }
      }
    }
    SearchFrom = At + 1;
  }

  if (HitCount == 0) {
    return FALSE;
  }
  *RecordOffset = HitRecord;
  *LabelOffset  = HitLabel;
  *Status       = VtxLe16 (FSegment + HitRecord + 0x00);
  *CmosIndex    = FSegment[HitRecord + 0x08];
  *CmosMask     = VtxLe16 (FSegment + HitRecord + 0x09);
  *BiosDefault  = (UINT8)VtxLe16 (FSegment + HitRecord + 0x13);
  *SetupDefault = (UINT8)VtxLe16 (FSegment + HitRecord + 0x15);
  AddEvidence (Result, "award.item.record", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               HitRecord, *Status, *CmosIndex);
  AddEvidence (Result, "award.item.label", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               HitLabel, 0, 0);
  return TRUE;
}

/**
  Find one LHA member by its type id.
**/
STATIC
BOOLEAN
AwardMemberByType (
  IN  CONST VTX_AWARD_MEMBER  *Members,
  IN  UINT32                  MemberCount,
  IN  UINT16                  TypeId,
  OUT UINT32                  *Index
  )
{
  UINT32  At;

  for (At = 0; At < MemberCount; At++) {
    if (Members[At].TypeId == TypeId) {
      *Index = At;
      return TRUE;
    }
  }
  return FALSE;
}

/**
  Parse the `_EN_CODE.BIN` group directory.

  `_EN_CODE.BIN` is a string pool split into groups; the directory is at the
  start of the decoded member (proved on both Dell builds, and on the guide's
  LZH module layout - the first bytes of a decoded Award string module are a
  count and a table, not text):

    +0x10 u16  group count            (0x11 = 17 in both Dell builds)
    +0x12 u16  groupCount table offsets, each relative to the member start

  Each group table is ``u16 string count`` followed by ``count`` u16 string
  offsets.  A string is NUL-terminated.

  This is the index space the item records use: a record's label selector is
  ``(index, group)``, a byte pair, not a relocated pointer.  That is why a
  25-byte scan for record-shaped bytes can find the table at all - and why the
  old "pointers do not resolve" test was the wrong test on this core.
**/
STATIC
BOOLEAN
AwardEnGroupDirectory (
  IN  CONST UINT8  *En,
  IN  UINT32       EnSize,
  OUT UINT32       *Tables,
  OUT UINT32       *GroupCount
  )
{
  UINT32  Count;
  UINT32  At;

  if (EnSize < 0x12) {
    return FALSE;
  }
  Count = VtxLe16 (En + 0x10);
  if ((Count == 0) || (Count > VTX_AWARD_MAX_GROUPS)) {
    return FALSE;
  }
  if ((0x12u + Count * 2u) > EnSize) {
    return FALSE;
  }
  for (At = 0; At < Count; At++) {
    UINT32  Table;

    Table = VtxLe16 (En + 0x12 + At * 2);
    if ((Table + 2) > EnSize) {
      return FALSE;
    }
    Tables[At] = Table;
  }
  *GroupCount = Count;
  return TRUE;
}

/**
  Return one string of one `_EN_CODE.BIN` group, as (offset, length).
**/
STATIC
BOOLEAN
AwardGroupString (
  IN  CONST UINT8  *En,
  IN  UINT32       EnSize,
  IN  UINT32       Table,
  IN  UINT32       Index,
  OUT UINT32       *Offset,
  OUT UINT32       *Length
  )
{
  UINT32  Count;
  UINT32  Start;
  UINT32  End;

  if ((Table + 2) > EnSize) {
    return FALSE;
  }
  Count = VtxLe16 (En + Table);
  if (Index >= Count) {
    return FALSE;
  }
  if ((Table + 2 + (Index + 1) * 2) > EnSize) {
    return FALSE;
  }
  Start = VtxLe16 (En + Table + 2 + Index * 2);
  if (Start >= EnSize) {
    return FALSE;
  }
  End = Start;
  while ((End < EnSize) && (En[End] != 0)) {
    End++;
  }
  if (End >= EnSize) {
    return FALSE;
  }
  *Offset = Start;
  *Length = End - Start;
  return TRUE;
}

/**
  Find the VT-x item's label selector in `_EN_CODE.BIN`.

  The label is the title, so it must satisfy the same title grammar the
  F-segment route uses (VtxTitleIsVtx) - that is what rejects the help
  sentence, which is the next string in the same group and contains
  "Vanderpool Technology".

  On success ``*Group``/``*Index`` is the selector a record must carry, and
  the help selector is the following string in the same group when it exists
  (``*HelpFound``).
**/
STATIC
BOOLEAN
AwardFindVtSelector (
  IN  CONST UINT8  *En,
  IN  UINT32       EnSize,
  OUT UINT8        *Group,
  OUT UINT8        *Index,
  OUT UINT32       *StringOffset,
  OUT UINT8        *HelpGroup,
  OUT UINT8        *HelpIndex,
  OUT UINT32       *HelpOffset,
  OUT BOOLEAN      *HelpFound,
  OUT BOOLEAN      *Ambiguous
  )
{
  UINT32   Tables[VTX_AWARD_MAX_GROUPS];
  UINT32   GroupCount;
  UINT32   At;
  UINT32   Item;
  UINT32   Offset;
  UINT32   Length;
  BOOLEAN  Found;

  *HelpFound = FALSE;
  *Ambiguous = FALSE;
  Found      = FALSE;

  if (!AwardEnGroupDirectory (En, EnSize, Tables, &GroupCount)) {
    return FALSE;
  }
  for (At = 0; At < GroupCount; At++) {
    UINT32  Count;

    Count = VtxLe16 (En + Tables[At]);
    for (Item = 0; Item < Count; Item++) {
      if (!AwardGroupString (En, EnSize, Tables[At], Item, &Offset, &Length)) {
        continue;
      }
      if (!VtxTitleIsVtx (En + Offset, Length)) {
        continue;
      }
      if (Found) {
        *Ambiguous = TRUE;
        return FALSE;
      }
      Found          = TRUE;
      *Group         = (UINT8)At;
      *Index         = (UINT8)Item;
      *StringOffset  = Offset;
      if (AwardGroupString (En, EnSize, Tables[At], Item + 1, &Offset, &Length)) {
        *HelpFound  = TRUE;
        *HelpGroup  = (UINT8)At;
        *HelpIndex  = (UINT8)(Item + 1);
        *HelpOffset = Offset;
      }
    }
  }
  return Found;
}

/**
  The ROM route: recover the VT-x item from the image alone.

  The 25-byte records live in `_ITEM.BIN` (type 0x40B5), which POST expands;
  the label and help strings live in `_EN_CODE.BIN` (type 0x4029).  Decoding
  both with the image's own LH5 codec and matching a record's byte-pair
  selector against the title found in the string pool needs no F-segment.

  Record layout (same 25 bytes the setup code walks with `add bx,0x19`):

    +0x00 u16 status            +0x02 u8 index  +0x03 u8 group  (label selector)
    +0x04 u16 chipRegIndex      +0x06 u16 chipRegMask
    +0x08 u8  cmosIndex         +0x09 u16 cmosMask (unaligned, as awdbedit has it)
    +0x0B u16 option selector   +0x0D u16 itemMinIndex  +0x0F u16 itemMaxIndex
    +0x13 u16 biosDefaultIdx    +0x15 u16 setupDefaultIdx
    +0x17 u16 help selector (index, group)

  Records are 16-byte aligned within a page, and pages are 16-byte aligned,
  so the phase is recovered by trying every 25-byte phase, not assumed.
**/
STATIC
BOOLEAN
AwardFindItemInRom (
  IN  CONST UINT8            *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                 MemberCount,
  IN  VTX_WORKSPACE          *Work,
  OUT UINT32                 *RecordOffset,
  OUT UINT32                 *LabelOffset,
  OUT UINT16                 *Status,
  OUT UINT8                  *CmosIndex,
  OUT UINT16                 *CmosMask,
  OUT UINT8                  *BiosDefault,
  OUT UINT8                  *SetupDefault,
  OUT UINT16                 *ItemMin,
  OUT UINT16                 *ItemMax,
  OUT BOOLEAN                *Ambiguous,
  IN  OUT VTX_ROM_ANALYSIS   *Result
  )
{
  UINT32         ItemMember;
  UINT32         EnMember;
  UINT32         ItemSize;
  UINT32         EnSize;
  UINT32         Consumed;
  UINT8          Group;
  UINT8          Index;
  UINT8          HelpGroup;
  UINT8          HelpIndex;
  UINT32         StringOffset;
  UINT32         HelpOffset;
  BOOLEAN        HelpFound;
  BOOLEAN        SelectorAmbiguous;
  UINT16         WantLabel;
  UINT16         WantHelp;
  UINT32         Phase;
  UINT32         At;
  UINT32         Hits;
  UINT32         HitOffset;
  BOOLEAN        DefaultsOutside;
  VTX_LH5_STATUS Lh5Status;
  CONST UINT8    *Item;

  *Ambiguous = FALSE;
  DefaultsOutside = FALSE;

  if (!AwardMemberByType (Members, MemberCount, 0x4029, &EnMember)) {
    return FALSE;
  }
  if (!AwardMemberByType (Members, MemberCount, 0x40B5, &ItemMember)) {
    return FALSE;
  }
  if ((!Members[EnMember].Lh5) || (!Members[ItemMember].Lh5)) {
    return FALSE;
  }
  EnSize   = Members[EnMember].OriginalSize;
  ItemSize = Members[ItemMember].OriginalSize;
  if ((EnSize > Work->DecodeSize) || (ItemSize > Work->DecodeSize)) {
    Refuse (Result, VTX_REFUSED_WORKSPACE_SMALL,
            "the Award string/item member does not fit the decode buffer");
    return FALSE;
  }

  //
  // The string pool first: it yields the selector, then the buffer is reused
  // for the item module.
  //
  Lh5Status = Lh5Decode (Rom + Members[EnMember].DataOffset,
                         Members[EnMember].PackedSize,
                         Work->DecodeBuffer, EnSize, &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    return FALSE;
  }
  if (!AwardFindVtSelector (Work->DecodeBuffer, EnSize, &Group, &Index,
                            &StringOffset, &HelpGroup, &HelpIndex, &HelpOffset,
                            &HelpFound, &SelectorAmbiguous))
  {
    *Ambiguous = SelectorAmbiguous;
    return FALSE;
  }
  WantLabel = (UINT16)(((UINT16)Group << 8) | Index);
  WantHelp  = (UINT16)(((UINT16)HelpGroup << 8) | HelpIndex);

  Lh5Status = Lh5Decode (Rom + Members[ItemMember].DataOffset,
                         Members[ItemMember].PackedSize,
                         Work->DecodeBuffer, ItemSize, &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    return FALSE;
  }
  Item = Work->DecodeBuffer;

  Hits      = 0;
  HitOffset = 0;
  for (Phase = 0; Phase < 25; Phase++) {
    for (At = Phase; (At + 25) <= ItemSize; At += 25) {
      UINT16  Mask;
      UINT16  Min;
      UINT16  Max;
      UINT16  BiosDef;
      UINT16  SetupDef;

      if (VtxLe16 (Item + At + 2) != WantLabel) {
        continue;
      }
      Mask = VtxLe16 (Item + At + 9);
      if (Mask == 0) {
        continue;
      }
      Min      = VtxLe16 (Item + At + 0x0D);
      Max      = VtxLe16 (Item + At + 0x0F);
      BiosDef  = VtxLe16 (Item + At + 0x13);
      SetupDef = VtxLe16 (Item + At + 0x15);
      if ((Max != 0xFFFF) && (Min > Max)) {
        continue;
      }
      //
      // The default fields are reported, not used as identity.  A record can
      // be the image's VT-x item and still carry default indices that are not
      // option indices (Zotac's G31MAT/G43 build writes 16/16 with a 0..1
      // option range); the label selector, help selector and non-zero
      // cmosMask are the identity.  Rejecting on the defaults hid a record
      // the image itself names.  The fact is recorded so the tolerance is
      // visible, and the negative controls still require all identity fields.
      //
      if ((Max != 0xFFFF) && ((BiosDef > Max) || (SetupDef > Max))) {
        DefaultsOutside = TRUE;
      }
      //
      // The help selector is the second half of the identity when the pool
      // gives us one; requiring it turns a 1-in-65536 selector match into a
      // two-field match.
      //
      if (HelpFound && (VtxLe16 (Item + At + 0x17) != WantHelp)) {
        continue;
      }
      Hits++;
      HitOffset = At;
    }
  }

  if (Hits == 0) {
    return FALSE;
  }
  if (Hits > 1) {
    *Ambiguous = TRUE;
    return FALSE;
  }

  Result->AwardDefaultsOutsideOptions = DefaultsOutside;
  if (DefaultsOutside) {
    AddEvidence (Result, "award.item.defaults_out_of_options", VTX_OFFSET_NONE,
                 Members[ItemMember].DataOffset, HitOffset,
                 VtxLe16 (Item + HitOffset + 0x13), VtxLe16 (Item + HitOffset + 0x15));
  }

  *RecordOffset = HitOffset;
  *LabelOffset  = StringOffset;
  *Status       = VtxLe16 (Item + HitOffset);
  *CmosIndex    = Item[HitOffset + 8];
  *CmosMask     = VtxLe16 (Item + HitOffset + 9);
  *BiosDefault  = (UINT8)VtxLe16 (Item + HitOffset + 0x13);
  *SetupDefault = (UINT8)VtxLe16 (Item + HitOffset + 0x15);
  *ItemMin      = VtxLe16 (Item + HitOffset + 0x0D);
  *ItemMax      = VtxLe16 (Item + HitOffset + 0x0F);
  Result->AwardItemModuleOffset  = HitOffset;
  Result->AwardLabelModuleOffset = StringOffset;
  AddEvidence (Result, "award.item.rom_record", Members[ItemMember].HeaderOffset,
               VTX_OFFSET_NONE, HitOffset, *Status, *CmosIndex);
  AddEvidence (Result, "award.item.rom_selector", Members[EnMember].HeaderOffset,
               VTX_OFFSET_NONE, StringOffset, WantLabel, WantHelp);
  return TRUE;
}

//
// Gigabyte's 6.00PG builds do not carry a 0x40B5 `_ITEM.BIN` member.  They
// embed the 25-byte records and their page table in the F-segment half of the
// 0x5000 System BIOS member: the 131072-byte component is E000:0000..E000:FFFF
// followed by F000:0000..F000:FFFF, the page-table pointer is the u16 at
// member offset 0x1F85D (F000:F85D), and the 6-byte page entries address
// records at F000:start.  The walker itself is the `add bx,0x19` loop at
// F000:0CF6/0F6B (or the equivalent in awardext.rom) - the record shape is
// unchanged.  The two constants live above, before the AMD gate section.
//

STATIC
CONST UINT8 *
AwardFindBanner (
  IN  CONST UINT8  *Data,
  IN  UINT32       DataSize,
  OUT UINT32       *PrefixLen
  );

/**
  The embedded-table ROM route: find the VT-x record in a member's F-segment
  half, following the image's own page table.

  The carrier is not assumed to be the 0x5000 System BIOS member: any member
  large enough to hold the table and carrying the Award banner is accepted.
  That is how the same rule reaches a build whose records sit in another
  module, without a vendor or member-name test.

  This is not a heuristic on record shape.  The selector in `_EN_CODE.BIN`
  (the same byte pair the `_ITEM.BIN` route uses) must match at +2 and the help
  selector at +0x17, and the record must sit inside a page the table names.
**/
STATIC
BOOLEAN
AwardFindItemInEmbeddedTable (
  IN  CONST UINT8            *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                 MemberCount,
  IN  UINT32                 Carrier,
  IN  VTX_WORKSPACE          *Work,
  OUT UINT32                 *RecordOffset,
  OUT UINT32                 *LabelOffset,
  OUT UINT16                 *Status,
  OUT UINT8                  *CmosIndex,
  OUT UINT16                 *CmosMask,
  OUT UINT8                  *BiosDefault,
  OUT UINT8                  *SetupDefault,
  OUT UINT16                 *ItemMin,
  OUT UINT16                 *ItemMax,
  OUT UINT32                 *CarrierUsed,
  OUT UINT32                 *RangeCount,
  OUT UINT32                 *RangeStart,
  OUT UINT32                 *RangeEnd,
  OUT BOOLEAN                *RangesTruncated,
  OUT BOOLEAN                *Ambiguous,
  IN  OUT VTX_ROM_ANALYSIS   *Result
  )
{
  UINT32         EnMember;
  UINT32         EnSize;
  UINT32         SysSize;
  UINT32         Consumed;
  UINT32         Ptr;
  UINT32         At;
  UINT32         Row;
  UINT32         Hit;
  UINT32         Hits;
  UINT32         HitOffset;
  UINT32         Start;
  UINT32         End;
  UINT32         PrefixLen;
  UINT8          Group;
  UINT8          Index;
  UINT8          HelpGroup;
  UINT8          HelpIndex;
  UINT32         StringOffset;
  UINT32         HelpOffset;
  BOOLEAN        HelpFound;
  BOOLEAN        SelectorAmbiguous;
  BOOLEAN        DefaultsOutside;
  UINT16         WantLabel;
  UINT16         WantHelp;
  VTX_LH5_STATUS Lh5Status;
  CONST UINT8    *Sys;
  CONST UINT8    *Banner;

  *Ambiguous      = FALSE;
  DefaultsOutside = FALSE;
  *CarrierUsed    = VTX_OFFSET_NONE;
  *RangeCount     = 0;
  *RangesTruncated = FALSE;

  if (Carrier >= MemberCount) {
    return FALSE;
  }
  if (!AwardMemberByType (Members, MemberCount, 0x4029, &EnMember)) {
    return FALSE;
  }
  if (!Members[EnMember].Lh5) {
    return FALSE;
  }
  EnSize = Members[EnMember].OriginalSize;
  if (EnSize > Work->DecodeSize) {
    Refuse (Result, VTX_REFUSED_WORKSPACE_SMALL,
            "the Award string member does not fit the decode buffer");
    return FALSE;
  }

  Lh5Status = Lh5Decode (Rom + Members[EnMember].DataOffset,
                         Members[EnMember].PackedSize,
                         Work->DecodeBuffer, EnSize, &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    return FALSE;
  }
  if (!AwardFindVtSelector (Work->DecodeBuffer, EnSize, &Group, &Index,
                            &StringOffset, &HelpGroup, &HelpIndex, &HelpOffset,
                            &HelpFound, &SelectorAmbiguous))
  {
    *Ambiguous = SelectorAmbiguous;
    return FALSE;
  }
  WantLabel = (UINT16)(((UINT16)Group << 8) | Index);
  WantHelp  = (UINT16)(((UINT16)HelpGroup << 8) | HelpIndex);

  SysSize = Members[Carrier].OriginalSize;
  if ((SysSize < (VTX_AWARD_FSEG_PAGE_PTR + 2)) ||
      (SysSize > Work->DecodeSize)) {
    return FALSE;
  }
  if (!Members[Carrier].Lh5) {
    return FALSE;
  }
  Lh5Status = Lh5Decode (Rom + Members[Carrier].DataOffset,
                         Members[Carrier].PackedSize,
                         Work->DecodeBuffer, SysSize, &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    return FALSE;
  }
  Sys = Work->DecodeBuffer;

  //
  // A page table alone is not enough: this member must also look like the
  // Award core whose records it carries.  That keeps a large bitmap or font
  // module from being walked as if it were firmware.
  //
  Banner = AwardFindBanner (Sys, SysSize, &PrefixLen);
  if (Banner == NULL) {
    return FALSE;
  }

  Ptr = VtxLe16 (Sys + VTX_AWARD_FSEG_PAGE_PTR);
  if ((Ptr == 0) || (Ptr >= 0xFFF0u)) {
    return FALSE;
  }
  At = VTX_AWARD_FSEG_BASE + Ptr;
  if ((At + 6) > SysSize) {
    return FALSE;
  }

  Hits      = 0;
  HitOffset = 0;
  for (Row = 0; Row < 64; Row++) {
    if ((At + 6) > SysSize) {
      return FALSE;
    }
    Start = VtxLe16 (Sys + At);
    End   = VtxLe16 (Sys + At + 2);
    if (Start == 0xFFFF) {
      break;
    }
    //
    // A page range is [start, end) in F-segment offsets, and the ROM's own
    // walker steps it with `add bx,0x19`; anything else is not this table.
    //
    if ((End < Start) || (((End - Start) % 25u) != 0) || (End > 0x10000u)) {
      return FALSE;
    }
    if ((End != Start) && ((VTX_AWARD_FSEG_BASE + End) > SysSize)) {
      return FALSE;
    }
    if (End != Start) {
      //
      // Remember the page itself: this range *is* the module that carries the
      // record table, and the bit map must enumerate every record in it, not
      // only the one whose label selector matched.
      //
      if (*RangeCount < VTX_MAX_AWARD_RANGES) {
        RangeStart[*RangeCount] = VTX_AWARD_FSEG_BASE + Start;
        RangeEnd[*RangeCount]   = VTX_AWARD_FSEG_BASE + End;
        (*RangeCount)++;
      } else {
        *RangesTruncated = TRUE;
      }
      for (Hit = (VTX_AWARD_FSEG_BASE + Start);
           (Hit + 25) <= (VTX_AWARD_FSEG_BASE + End);
           Hit += 25) {
        UINT16  Mask;
        UINT16  Min;
        UINT16  Max;
        UINT16  BiosDef;
        UINT16  SetupDef;

        if (VtxLe16 (Sys + Hit + 2) != WantLabel) {
          continue;
        }
        Mask = VtxLe16 (Sys + Hit + 9);
        if (Mask == 0) {
          continue;
        }
        Min      = VtxLe16 (Sys + Hit + 0x0D);
        Max      = VtxLe16 (Sys + Hit + 0x0F);
        BiosDef  = VtxLe16 (Sys + Hit + 0x13);
        SetupDef = VtxLe16 (Sys + Hit + 0x15);
        if ((Max != 0xFFFF) && (Min > Max)) {
          continue;
        }
        if ((Max != 0xFFFF) && ((BiosDef > Max) || (SetupDef > Max))) {
          DefaultsOutside = TRUE;
        }
        if (HelpFound && (VtxLe16 (Sys + Hit + 0x17) != WantHelp)) {
          continue;
        }
        Hits++;
        HitOffset = Hit;
      }
    }
    At += 6;
  }

  if (Hits == 0) {
    return FALSE;
  }
  if (Hits > 1) {
    *Ambiguous = TRUE;
    return FALSE;
  }

  Result->AwardDefaultsOutsideOptions = DefaultsOutside;
  if (DefaultsOutside) {
    AddEvidence (Result, "award.item.defaults_out_of_options", VTX_OFFSET_NONE,
                 Members[Carrier].DataOffset, HitOffset,
                 VtxLe16 (Sys + HitOffset + 0x13), VtxLe16 (Sys + HitOffset + 0x15));
  }
  *RecordOffset = HitOffset;
  *LabelOffset  = StringOffset;
  *Status       = VtxLe16 (Sys + HitOffset);
  *CmosIndex    = Sys[HitOffset + 8];
  *CmosMask     = VtxLe16 (Sys + HitOffset + 9);
  *BiosDefault  = (UINT8)VtxLe16 (Sys + HitOffset + 0x13);
  *SetupDefault = (UINT8)VtxLe16 (Sys + HitOffset + 0x15);
  *ItemMin      = VtxLe16 (Sys + HitOffset + 0x0D);
  *ItemMax      = VtxLe16 (Sys + HitOffset + 0x0F);
  *CarrierUsed  = Carrier;
  Result->AwardItemModuleOffset  = HitOffset;
  Result->AwardLabelModuleOffset = StringOffset;
  AddEvidence (Result, "award.item.embedded_record", Members[Carrier].HeaderOffset,
               Members[Carrier].DataOffset, HitOffset, *Status, *CmosIndex);
  AddEvidence (Result, "award.item.rom_selector", Members[EnMember].HeaderOffset,
               VTX_OFFSET_NONE, StringOffset, WantLabel, WantHelp);
  return TRUE;
}

/**
  Try every eligible carrier of an embedded page table, not only `_ITEM.BIN`.

  The `0x40B5` member is not mutually exclusive with an embedded table: the
  Zotac G31MAT/G43 builds carry both.  A module is eligible when it is large
  enough to hold the F-segment table, is LH5, and passes the banner check
  inside AwardFindItemInEmbeddedTable.  The known System BIOS member is tried
  first; the rest in member order.  This is the "always try both routes" rule:
  the first route's failure is not evidence that the second has nothing.
**/
STATIC
BOOLEAN
AwardFindItemInAnyEmbeddedTable (
  IN  CONST UINT8            *Rom,
  IN  CONST VTX_AWARD_MEMBER *Members,
  IN  UINT32                 MemberCount,
  IN  UINT32                 SystemBios,
  IN  VTX_WORKSPACE          *Work,
  OUT UINT32                 *RecordOffset,
  OUT UINT32                 *LabelOffset,
  OUT UINT16                 *Status,
  OUT UINT8                  *CmosIndex,
  OUT UINT16                 *CmosMask,
  OUT UINT8                  *BiosDefault,
  OUT UINT8                  *SetupDefault,
  OUT UINT16                 *ItemMin,
  OUT UINT16                 *ItemMax,
  OUT UINT32                 *CarrierUsed,
  OUT UINT32                 *RangeCount,
  OUT UINT32                 *RangeStart,
  OUT UINT32                 *RangeEnd,
  OUT BOOLEAN                *RangesTruncated,
  OUT BOOLEAN                *Ambiguous,
  IN  OUT VTX_ROM_ANALYSIS   *Result
  )
{
  UINT32  Order[64];
  UINT32  Count;
  UINT32  Index;

  *CarrierUsed     = VTX_OFFSET_NONE;
  *RangeCount      = 0;
  *RangesTruncated = FALSE;
  Count = 0;
  if ((SystemBios < MemberCount) &&
      (Members[SystemBios].OriginalSize >= (VTX_AWARD_FSEG_PAGE_PTR + 2)) &&
      Members[SystemBios].Lh5)
  {
    Order[Count++] = SystemBios;
  }
  for (Index = 0; (Index < MemberCount) && (Count < 64); Index++) {
    if (Index == SystemBios) {
      continue;
    }
    if ((Members[Index].OriginalSize < (VTX_AWARD_FSEG_PAGE_PTR + 2)) ||
        (!Members[Index].Lh5))
    {
      continue;
    }
    Order[Count++] = Index;
  }

  for (Index = 0; Index < Count; Index++) {
    if (AwardFindItemInEmbeddedTable (Rom, Members, MemberCount, Order[Index], Work,
                                      RecordOffset, LabelOffset, Status, CmosIndex,
                                      CmosMask, BiosDefault, SetupDefault, ItemMin,
                                      ItemMax, CarrierUsed, RangeCount, RangeStart,
                                      RangeEnd, RangesTruncated, Ambiguous, Result))
    {
      return TRUE;
    }
    if (*Ambiguous) {
      return FALSE;
    }
  }
  return FALSE;
}

/**
  Locate the core banner and its optional version suffix.

  The banner is a prefix plus an optional suffix, not one exact string: the
  Phoenix-Award builds print `Phoenix - AwardBIOS v6.00PG`, while Gigabyte's
  945-era Award build prints `Award Modular BIOS v6.00PG`.  Both prefixes
  identify the same Award 6.00PG family, and whatever suffix follows the
  prefix is reported verbatim in BiosVersion.

  The suffix is optional.  A build that carries the prefix and no version is
  still Award - its container, end marker and 0x2E/0x2F checksum are the
  structural evidence - so the version string is left empty rather than
  invented, and the analysis continues to the same refusal gates as any other
  Award image.

  Returns NULL when neither prefix is present, or the prefix length when one is.
**/
STATIC
CONST UINT8 *
AwardFindBanner (
  IN  CONST UINT8  *Data,
  IN  UINT32       DataSize,
  OUT UINT32       *PrefixLen
  )
{
  static CONST CHAR8 *Prefixes[2] = {
    "Phoenix - AwardBIOS",
    "Award Modular BIOS"
  };
  UINT32       Index;
  CONST UINT8  *Banner;

  *PrefixLen = 0;
  for (Index = 0; Index < 2; Index++) {
    Banner = VtxFindText (Data, DataSize, Prefixes[Index]);
    if (Banner != NULL) {
      *PrefixLen = VtxTextLen (Prefixes[Index]);
      return Banner;
    }
  }
  return NULL;
}

/**
  Is At a 25-byte ItemAward record this module can attribute a CMOS bit to?

  The test is deliberately narrow, because the caller only asks it about
  windows inside a table the image itself names (a page of the F-segment page
  table, or the whole decoded `_ITEM.BIN`): there, every 25-byte window at the
  table's phase is a record, so the only questions are whether it carries a
  CMOS field and whether that field fits the packed logical CMOS space.

  The screen-position and default-index gates that a *whole-blob* scan needs
  (award_item.is_item) are not applied here.  The measured corpus has VT records
  whose x/y are not 80x25 coordinates and whose defaults are not option indices
  (Zotac G31MAT/G43 writes 16/16), and the item finder accepts them; the map must
  not reject the very record the derivation answered with.
**/
STATIC
BOOLEAN
AwardMapRecordOk (
  IN CONST UINT8  *Table,
  IN UINT32       TableSize,
  IN UINT32       At,
  OUT UINT8       *CmosIndex,
  OUT UINT16      *CmosMask
  )
{
  UINT16  Mask;
  UINT16  Min;
  UINT16  Max;
  UINT8   Bit;
  UINT8   Width;

  if ((At + 25u) > TableSize) {
    return FALSE;
  }
  Mask = VtxLe16 (Table + At + 9);
  if (Mask == 0) {
    return FALSE;
  }
  Min = VtxLe16 (Table + At + 0x0D);
  Max = VtxLe16 (Table + At + 0x0F);
  if ((Max != 0xFFFF) && (Min > Max)) {
    return FALSE;
  }
  //
  // The field must fit the packed 256-byte logical CMOS space; a mask that
  // starts past the last byte is not a field this core can describe, which is
  // how a non-record 25-byte window is rejected rather than mapped.
  //
  Bit   = VtxLowestBit (Mask);
  Width = VtxFieldWidth (Mask, Bit);
  if ((Width == 0) ||
      (((UINT32)Table[At + 8] * 8u + Bit + Width) > 0x800u))
  {
    return FALSE;
  }
  *CmosIndex = Table[At + 8];
  *CmosMask  = Mask;
  return TRUE;
}

/**
  Build the Award map: every 25-byte record in the module that carries the
  table, reduced to the CMOS bits it claims.

  The record table's phase inside the module is not assumed: the VT record the
  selector found fixes it (Anchor % 25), and every record at that phase inside
  the table's own page range(s) is enumerated.  A record outside the ranges the
  image names is not part of the table and is not enumerated; ranges the caller
  could not capture mark the map truncated, so FREE is never claimed from a
  partly-read table.
**/
STATIC
VOID
AwardBuildMap (
  IN  CONST UINT8          *Table,
  IN  UINT32               TableSize,
  IN  UINT32               Anchor,
  IN  CONST UINT32         *RangeStart,
  IN  CONST UINT32         *RangeEnd,
  IN  UINT32               RangeCount,
  IN  BOOLEAN              RangesAligned,
  IN  BOOLEAN              Truncated,
  IN  OUT VTX_ROM_ANALYSIS *Result
  )
{
  UINT32  Range;
  UINT32  At;
  UINT32  Phase;
  UINT32  Hits;
  UINT8   CmosIndex;
  UINT16  CmosMask;

  MapReset (Result, Truncated);

  if ((Table == NULL) || (TableSize == 0) || (RangeCount == 0)) {
    AddEvidence (Result, "award.bitmap.no_table", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                 RangeCount, TableSize, 0);
    return;
  }
  Phase = Anchor % 25u;
  Hits  = 0;
  for (Range = 0; Range < RangeCount; Range++) {
    UINT32  Start;
    UINT32  End;
    UINT32  First;

    Start = RangeStart[Range];
    End   = RangeEnd[Range];
    AddEvidence (Result, "award.bitmap.range", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                 Start, End, Anchor);
    if ((End > TableSize) || (Start > End)) {
      Result->MapTruncated = TRUE;
      AddEvidence (Result, "award.bitmap.range_invalid", VTX_OFFSET_NONE,
                   VTX_OFFSET_NONE, Start, End, TableSize);
      continue;
    }
    //
    // Two kinds of range.  A page range the image's own page table names starts
    // on a record boundary and is walked from its start (that is exactly what
    // the item finder did to reach the record).  A whole-module range (the
    // decoded `_ITEM.BIN`, or an F-segment run) may carry a header, so its
    // records start on the anchor's phase.
    //
    if (RangesAligned) {
      First = Start;
    } else {
      First = Start + ((Phase + 25u - (Start % 25u)) % 25u);
    }
    for (At = First; (At + 25u) <= End; At += 25u) {
      if (!AwardMapRecordOk (Table, TableSize, At, &CmosIndex, &CmosMask)) {
        continue;
      }
      MapAddClaim (Result, 0, (UINT8)VTX_CLAIM_AWARD_RECORD, At,
                   (UINT16)((UINT16)CmosIndex * 8u + VtxLowestBit (CmosMask)),
                   VtxFieldWidth (CmosMask, VtxLowestBit (CmosMask)),
                   (BOOLEAN)(At == Anchor));
      Hits++;
    }
  }

  //
  // The anchor record is one of the claims (the item being derived).  If it is
  // not a record the map does not describe this table, so it must not answer
  // FREE.
  //
  if (!AwardMapRecordOk (Table, TableSize, Anchor, &CmosIndex, &CmosMask)) {
    Result->MapTruncated = TRUE;
    AddEvidence (Result, "award.bitmap.anchor_not_a_record", VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, Anchor, TableSize, 0);
  } else {
    MapAddClaim (Result, 0, (UINT8)VTX_CLAIM_AWARD_RECORD, Anchor,
                 (UINT16)((UINT16)CmosIndex * 8u + VtxLowestBit (CmosMask)),
                 VtxFieldWidth (CmosMask, VtxLowestBit (CmosMask)), TRUE);
  }
  if (Hits == 0) {
    Result->MapTruncated = TRUE;
    AddEvidence (Result, "award.bitmap.no_records", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                 Phase, RangeCount, TableSize);
  }

  MapResolve (Result);
}

STATIC
BOOLEAN
AwardAnalyse (
  IN  CONST UINT8       *Rom,
  IN  UINT32            RomSize,
  IN  CONST UINT8       *FSegment,
  IN  UINTN             FSegmentSize,
  IN  VTX_WORKSPACE     *Work,
  OUT VTX_ROM_ANALYSIS  *Result
  )
{
  VTX_AWARD_MEMBER  Members[64];
  UINT32            MemberCount;
  UINT32            TableOffset;
  UINT32            Index;
  UINT32            SystemBios;
  CONST UINT8       *Banner;
  UINT32            PrefixLen;
  UINT32            Suffix;
  UINT32            VersionLen;
  CONST UINT8       *Data;
  UINT32            DataSize;
  UINT32            Consumed;
  VTX_LH5_STATUS    Lh5Status;
  UINT32            RecOffset;
  UINT32            LabelOffset;
  UINT16            Status;
  UINT8             CmosIndex;
  UINT16            CmosMask;
  UINT8             BiosDefault;
  UINT8             SetupDefault;
  UINT16            ItemMin;
  UINT16            ItemMax;
  UINT32            TargetByte;
  UINT8             Bit;
  UINT8             Width;
  BOOLEAN           Ambiguous;
  UINT32            MapCarrier;
  UINT32            MapRangeCount;
  UINT32            MapRangeStart[VTX_MAX_AWARD_RANGES];
  UINT32            MapRangeEnd[VTX_MAX_AWARD_RANGES];
  BOOLEAN           MapRangesTruncated;
  CONST UINT8       *MapTable;
  BOOLEAN           MapBuilt;
  VTX_AWARD_CHECKSUM_STATUS ChecksumStatus;

  Result->Core = VTX_CORE_PHOENIX_AWARD_600PG;
  VtxSetText (Result->Vendor, sizeof (Result->Vendor), (CONST UINT8 *)"Phoenix-Award", 14);
  ItemMin = 0;
  ItemMax = 0;
  MapCarrier         = VTX_OFFSET_NONE;
  MapRangeCount      = 0;
  MapRangesTruncated = FALSE;
  MapTable           = NULL;
  MapBuilt           = FALSE;

  //
  // The end markers were already checked by the caller's classification, but
  // re-check here so this routine is safe on its own.
  //
  if (!AwardIsAward (Rom, RomSize)) {
    Refuse (Result, VTX_REFUSED_AWARD_NOT_AWARD,
            "the image does not carry the Award end-marker signature");
    return FALSE;
  }
  AddEvidence (Result, "award.end_marker", RomSize - 16, VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               RomSize, 0);

  if (!AwardWalkMembers (Rom, RomSize, Members, 64, &MemberCount, &TableOffset)) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
            "the LHA member table does not walk");
    return FALSE;
  }
  Result->AwardMemberCount = MemberCount;
  AddEvidence (Result, "award.member_table", TableOffset, VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               MemberCount, 0);

  //
  // The System BIOS component (type 0x5000) carries the core banner.  The core
  // is identified from the decoded banner, never from a file name.
  //
  SystemBios = VTX_OFFSET_NONE;
  for (Index = 0; Index < MemberCount; Index++) {
    if (Members[Index].TypeId == 0x5000) {
      SystemBios = Index;
      break;
    }
  }
  if (SystemBios == VTX_OFFSET_NONE) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
            "no 0x5000 System BIOS component in the member table");
    return FALSE;
  }
  if (!Members[SystemBios].Lh5) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
            "the 0x5000 component is not an -lh5- member");
    return FALSE;
  }
  if (Members[SystemBios].OriginalSize > Work->DecodeSize) {
    Refuse (Result, VTX_REFUSED_WORKSPACE_SMALL,
            "the 0x5000 component does not fit the decode buffer");
    return FALSE;
  }
  Lh5Status = Lh5Decode (Rom + Members[SystemBios].DataOffset,
                         Members[SystemBios].PackedSize,
                         Work->DecodeBuffer, Members[SystemBios].OriginalSize,
                         &Work->Lh5, &Consumed);
  if (Lh5Status != VTX_LH5_OK) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
            "the 0x5000 component failed to decode (LH5)");
    return FALSE;
  }
  Result->AwardSystemBiosRomOffset = Members[SystemBios].DataOffset;
  Result->AwardSystemBiosSize      = Members[SystemBios].OriginalSize;
  AddEvidence (Result, "award.system_bios_member", Members[SystemBios].HeaderOffset,
               Members[SystemBios].DataOffset, VTX_OFFSET_NONE,
               Members[SystemBios].OriginalSize, Consumed);
  Data     = Work->DecodeBuffer;
  DataSize = Members[SystemBios].OriginalSize;

  Banner = AwardFindBanner (Data, DataSize, &PrefixLen);
  if (Banner == NULL) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_SYSTEM_BIOS,
            "the decoded 0x5000 component has no Phoenix/Award banner");
    return FALSE;
  }
  AddEvidence (Result, "award.core_banner", VTX_OFFSET_NONE,
               Members[SystemBios].DataOffset,
               (UINT32)(Banner - Data), PrefixLen, 0);

  //
  // The suffix runs from the byte after the prefix to the NUL the record
  // carries.  Skip the separating spaces, trim trailing spaces, and report what
  // is actually there.  A missing suffix is not an error; an explicit
  // different version is, because the item record layout this module knows is
  // the 6.00PG one.
  //
  Suffix = PrefixLen;
  while (((Banner + Suffix) < (Data + DataSize)) &&
         ((Banner[Suffix] == ' ') || (Banner[Suffix] == '\t')))
  {
    Suffix++;
  }
  VersionLen = 0;
  while (((Banner + Suffix + VersionLen) < (Data + DataSize)) &&
         (VersionLen < (sizeof (Result->BiosVersion) - 1)) &&
         (Banner[Suffix + VersionLen] != 0) && (Banner[Suffix + VersionLen] != 0xFF))
  {
    VersionLen++;
  }
  while ((VersionLen != 0) &&
         ((Banner[Suffix + VersionLen - 1] == ' ') ||
          (Banner[Suffix + VersionLen - 1] == '\t')))
  {
    VersionLen--;
  }
  if (VersionLen != 0) {
    VtxSetText (Result->BiosVersion, sizeof (Result->BiosVersion),
                Banner + Suffix, VersionLen);
    AddEvidence (Result, "award.banner.version", VTX_OFFSET_NONE,
                 Members[SystemBios].DataOffset, Suffix, VersionLen, 0);
    if (!VtxHasText (Banner + Suffix, VersionLen, "6.00PG")) {
      Refuse (Result, VTX_REFUSED_UNKNOWN_CORE,
              "the banner names an Award version this module does not know "
              "(only 6.00PG item records are parsed)");
      return FALSE;
    }
  } else {
    AddEvidence (Result, "award.banner.version_absent", VTX_OFFSET_NONE,
                 Members[SystemBios].DataOffset, Suffix, 0, 0);
  }

  ChecksumStatus = AwardFindChecksum (Rom, RomSize, Result);
  if (ChecksumStatus != VTX_AWARD_CHECKSUM_OK) {
    if (ChecksumStatus == VTX_AWARD_CHECKSUM_SHAPE) {
      Refuse (Result, VTX_REFUSED_AWARD_CHECKSUM_SHAPE,
              "a CMOS-indexed sum loop exists but its window/store shape is not recognised");
    } else {
      Refuse (Result, VTX_REFUSED_AWARD_NO_CHECKSUM,
              "no CMOS-indexed checksum loop exists in this image");
    }
    return FALSE;
  }

  //
  // AMD SVM: before the Award item route (which needs _ITEM.BIN or a page
  // table these ASUS builds do not carry), try the VM_CR gate.  The measured
  // shape is a direct call: `mov ax,(mask << 8) | index; call <CMOS helper>`,
  // then `or al,al; je skip`, then set SVMDIS and LOCK.  That derives the
  // setup byte and mask from the image's own code, not from a vendor table.
  //
  {
    VTX_AMD_WRITER  AmdWriters[VTX_MAX_WRITERS];
    UINT32          AmdCount;
    UINT32          AmdReadSites;
    UINT32          AmdIndex;
    BOOLEAN         AmdSawVmCr;
    BOOLEAN         AmdShape;
    BOOLEAN         MemberSawVmCr;
    UINT32          NoGateSite;
    UINT32          NoGateOther;

    VtxZero (AmdWriters, sizeof (AmdWriters));
    AmdCount = 0;
    (VOID)AmdScanWriters (Rom, RomSize, VTX_OFFSET_NONE, Result, AmdWriters,
                          VTX_MAX_WRITERS, &AmdCount, &AmdReadSites,
                          &AmdSawVmCr, &AmdShape);
    if (AmdCount == 0) {
      //
      // The ASUS AMD builds keep the writer in the clear, but the Gigabyte
      // K8/K10 builds keep it inside the decoded 0x5000 System BIOS member
      // (the raw image has zero VM_CR sites).  Scan exactly that member - the
      // one the banner and the embedded item table already come from - not
      // every member: the scan stays bounded and a hit is attributable to one
      // part, which the evidence's PartRomOffset/DecodedOffset pair records.
      //
      MemberSawVmCr = FALSE;
      (VOID)AmdScanWriters (Data, DataSize, Members[SystemBios].DataOffset,
                            Result, AmdWriters, VTX_MAX_WRITERS, &AmdCount,
                            &AmdReadSites, &MemberSawVmCr, &AmdShape);
      if (MemberSawVmCr) {
        AmdSawVmCr = TRUE;
      }
    }
    if (AmdCount != 0) {
      for (AmdIndex = 1; AmdIndex < AmdCount; AmdIndex++) {
        if ((AmdWriters[AmdIndex].Index != AmdWriters[0].Index) ||
            (AmdWriters[AmdIndex].Mask != AmdWriters[0].Mask) ||
            (AmdWriters[AmdIndex].Token != AmdWriters[0].Token) ||
            (AmdWriters[AmdIndex].Source != AmdWriters[0].Source) ||
            (AmdWriters[AmdIndex].GateValue != AmdWriters[0].GateValue))
        {
          Refuse (Result, VTX_REFUSED_AMD_AMBIGUOUS_WRITER,
                  "two VM_CR writers disagree on the setup gate");
          return FALSE;
        }
      }
      Result->SvmWriterCount     = AmdCount;
      Result->SvmCrValueExpected = AmdWriters[0].ValueMax;
      Result->SvmCrValueOther    = AmdWriters[0].ValueMin;
      Result->SvmCrValueHasOther = AmdWriters[0].HasOther;
      for (AmdIndex = 0; (AmdIndex < AmdCount) && (AmdIndex < VTX_MAX_WRITERS);
           AmdIndex++)
      {
        Result->SvmWriterSites[AmdIndex] = AmdWriters[AmdIndex].Site;
        Result->SvmWrmsrSites[AmdIndex]  = AmdWriters[AmdIndex].Wrmsr;
      }
      if (AmdWriters[0].Source == (UINT8)VTX_AMD_GATE_NONE) {
        Result->SvmGateSource = VTX_AMD_GATE_NONE;
        Refuse (Result, VTX_REFUSED_AMD_GATE_SHAPE,
                "a VM_CR writer sets LOCK/SVMDIS but no setup-item gate is in its shape");
        return FALSE;
      }
      return AmdApplyAward (Rom, Members, MemberCount, Data, DataSize,
                            Members[SystemBios].DataOffset, Work, Result,
                            &AmdWriters[0], AmdWriters, AmdCount);
    }
    NoGateSite  = VTX_OFFSET_NONE;
    NoGateOther = VTX_OFFSET_NONE;
    AmdFindCpuid (Rom, RomSize, 0, RomSize, &NoGateSite, &NoGateOther);
    {
      UINT32  AmdLabel;

      if (AwardHasOnlyAmdTitle (Rom, Members, MemberCount, Work, &AmdLabel)) {
        if (NoGateSite != VTX_OFFSET_NONE) {
          Result->SvmCpuidCheck = TRUE;
          Result->SvmCpuidSite  = NoGateSite;
          return AmdNoGate (Result, NoGateSite);
        }
        AddEvidence (Result, "amd.item_string", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                     AmdLabel, 0, 0);
        Result->Presence = VTX_ITEM_VISIBLE;
        Refuse (Result, VTX_REFUSED_AMD_NO_SVM_CPUID,
                "the image carries an AMD SVM item title but no CPUID.80000001H:ECX[2] test and no VM_CR writer in the clear");
        return FALSE;
      }
    }
    if (AmdSawVmCr) {
      Refuse (Result, VTX_REFUSED_AMD_NO_VM_CR_WRITER,
              "VM_CR is read but never written, and no CPUID SVM test proves the CPU capability");
      return FALSE;
    }
  }

  //
  // The item records live in `_ITEM.BIN`, which POST expands into a RAM copy
  // that the setup engine walks.  Two routes reach them:
  //
  //   * a live F-segment dump is the runtime truth and is preferred;
  //   * failing that, the records are recoverable from the ROM alone, because
  //     `_ITEM.BIN` and `_EN_CODE.BIN` are ordinary `-lh5-` members and the
  //     record's label reference is a byte-pair selector into the string
  //     pool, not a relocated pointer.  This is the route that lets the
  //     analyser answer with only the image.
  //
  Result->AwardItemSource = VTX_AWARD_ITEM_NONE;

  if ((FSegment != NULL) && (FSegmentSize != 0)) {
    if (FSegmentSize > 0x10000u) {
      FSegmentSize = 0x10000u;
    }

    if (!AwardFindItem (FSegment, (UINT32)FSegmentSize, &RecOffset, &LabelOffset, &Status,
                        &CmosIndex, &CmosMask, &BiosDefault, &SetupDefault, &Ambiguous, Result))
    {
      if (Ambiguous) {
        Refuse (Result, VTX_REFUSED_AWARD_AMBIGUOUS_ITEM,
                "more than one ItemAward record points at the VT-x label");
      } else {
        //
        // The string pool names the item and no record uses it: absent, and
        // this is the one Award classification that is a true negative.
        //
        Result->Presence = VTX_ITEM_ABSENT;
        Refuse (Result, VTX_REFUSED_AWARD_NO_ITEM,
                "no ItemAward record points at the VT-x label in this F-segment");
      }
      return FALSE;
    }
    Result->AwardItemSource = VTX_AWARD_ITEM_FSEG;
    ItemMin = VtxLe16 (FSegment + RecOffset + 0x0D);
    ItemMax = VtxLe16 (FSegment + RecOffset + 0x0F);
  } else {
    BOOLEAN  HaveEn;
    BOOLEAN  HaveItem;
    UINT32   Unused;

    HaveEn   = AwardMemberByType (Members, MemberCount, 0x4029, &Unused);
    HaveItem = AwardMemberByType (Members, MemberCount, 0x40B5, &Unused);
    if (!AwardFindItemInRom (Rom, Members, MemberCount, Work, &RecOffset, &LabelOffset,
                             &Status, &CmosIndex, &CmosMask, &BiosDefault, &SetupDefault,
                             &ItemMin, &ItemMax, &Ambiguous, Result))
    {
      //
      // The 0x40B5 member and an embedded page table are not alternatives: a
      // build can carry both, and the first route's miss says nothing about
      // the second.  Always try the embedded table (in every eligible member)
      // whenever the string pool is present and the _ITEM.BIN search was not
      // ambiguous.  This is the round-7 fix: the old `HaveEn && !HaveItem`
      // guard skipped the embedded route exactly when both modules existed.
      //
      if (!Ambiguous && HaveEn &&
          AwardFindItemInAnyEmbeddedTable (Rom, Members, MemberCount, SystemBios, Work,
                                           &RecOffset, &LabelOffset, &Status, &CmosIndex,
                                           &CmosMask, &BiosDefault, &SetupDefault,
                                           &ItemMin, &ItemMax, &MapCarrier, &MapRangeCount,
                                           MapRangeStart, MapRangeEnd, &MapRangesTruncated,
                                           &Ambiguous, Result))
      {
        Result->AwardItemSource = VTX_AWARD_ITEM_ROM_EMBEDDED;
      } else {
        if (Ambiguous) {
          Refuse (Result, VTX_REFUSED_AWARD_AMBIGUOUS_ITEM,
                  "more than one 25-byte record carries the VT-x label selector");
        } else if (!HaveEn) {
          Refuse (Result, VTX_REFUSED_AWARD_NEEDS_FSEG,
                  "the image has no _EN_CODE.BIN string member; supply a live "
                  "F-segment dump (0xF0000..0xFFFFF)");
        } else if (HaveItem) {
          Result->Presence = VTX_ITEM_ABSENT;
          Refuse (Result, VTX_REFUSED_AWARD_NO_ITEM,
                  "no 25-byte record carries the VT-x label selector in _ITEM.BIN "
                  "or in any eligible embedded page table");
        } else {
          Refuse (Result, VTX_REFUSED_AWARD_NEEDS_FSEG,
                  "no _ITEM.BIN member and no embedded page-table record carries "
                  "the VT-x label selector; supply a live F-segment dump");
        }
        return FALSE;
      }
    } else {
      Result->AwardItemSource = VTX_AWARD_ITEM_ROM;
    }
  }
  if (CmosMask == 0) {
    Refuse (Result, VTX_REFUSED_AWARD_NO_ITEM, "the item record has an empty cmosMask");
    return FALSE;
  }
  Bit   = VtxLowestBit (CmosMask);
  Width = VtxFieldWidth (CmosMask, Bit);

  Result->AwardStatus           = Status;
  Result->AwardBiosDefault      = BiosDefault;
  Result->AwardSetupDefault     = SetupDefault;
  Result->AwardRecordFsegOffset = RecOffset;
  Result->AwardLabelFsegOffset  = LabelOffset;
  Result->AwardItemMin          = ItemMin;
  Result->AwardItemMax          = ItemMax;
  Result->CmosIndex             = CmosIndex;
  Result->CmosMask              = CmosMask;
  Result->CmosBit               = Bit;
  Result->FieldWidth            = Width;
  Result->Bank                  = (CmosIndex >= 0x80) ? VTX_BANK_EXTENDED : VTX_BANK_STANDARD;
  AddEvidence (Result, "award.item.cmos", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               RecOffset, CmosIndex, CmosMask);

  //
  // The Award map: every 25-byte record in the module that carries the table.
  // The module is whichever one answered: the caller's F-segment, the decoded
  // `_ITEM.BIN`, or the member whose page table named the record's range.  The
  // decode buffer is free to reuse here - the banner and the record have
  // already been read out of it.
  //
  MapTable = NULL;
  if (Result->AwardItemSource == VTX_AWARD_ITEM_FSEG) {
    //
    // The F-segment is a whole code segment, not a table header.  The table is
    // the contiguous run of well-formed records around the item: walk back and
    // forward while each 25-byte window is a record, and map that run.  The run
    // is record-aligned by construction.
    //
    UINT32  RunStart;
    UINT32  RunEnd;
    UINT8   ProbeIndex;
    UINT16  ProbeMask;

    RunStart = RecOffset;
    RunEnd   = RecOffset + 25u;
    while ((RunStart >= 25u) &&
           AwardMapRecordOk (FSegment, (UINT32)FSegmentSize, RunStart - 25u,
                             &ProbeIndex, &ProbeMask))
    {
      RunStart -= 25u;
    }
    while ((RunEnd + 25u) <= (UINT32)FSegmentSize) {
      if (!AwardMapRecordOk (FSegment, (UINT32)FSegmentSize, RunEnd,
                             &ProbeIndex, &ProbeMask))
      {
        break;
      }
      RunEnd += 25u;
    }
    MapTable = FSegment;
    MapBuilt = TRUE;
    AwardBuildMap (FSegment, (UINT32)FSegmentSize, RecOffset, &RunStart, &RunEnd,
                   1, TRUE, FALSE, Result);
  } else if (Result->AwardItemSource == VTX_AWARD_ITEM_ROM) {
    UINT32  ItemMember;
    UINT32  OneStart;
    UINT32  OneEnd;

    if (AwardMemberByType (Members, MemberCount, 0x40B5, &ItemMember) &&
        Members[ItemMember].Lh5 &&
        (Members[ItemMember].OriginalSize <= Work->DecodeSize))
    {
      Lh5Status = Lh5Decode (Rom + Members[ItemMember].DataOffset,
                             Members[ItemMember].PackedSize, Work->DecodeBuffer,
                             Members[ItemMember].OriginalSize, &Work->Lh5, &Consumed);
      if (Lh5Status == VTX_LH5_OK) {
        OneStart = 0;
        OneEnd   = Members[ItemMember].OriginalSize;
        MapTable = Work->DecodeBuffer;
        MapBuilt = TRUE;
        AwardBuildMap (Work->DecodeBuffer, OneEnd, RecOffset, &OneStart, &OneEnd,
                       1, FALSE, FALSE, Result);
      }
    }
  } else if (Result->AwardItemSource == VTX_AWARD_ITEM_ROM_EMBEDDED) {
    if ((MapCarrier < MemberCount) && Members[MapCarrier].Lh5 &&
        (Members[MapCarrier].OriginalSize <= Work->DecodeSize))
    {
      Lh5Status = Lh5Decode (Rom + Members[MapCarrier].DataOffset,
                             Members[MapCarrier].PackedSize, Work->DecodeBuffer,
                             Members[MapCarrier].OriginalSize, &Work->Lh5, &Consumed);
      if (Lh5Status == VTX_LH5_OK) {
        MapTable = Work->DecodeBuffer;
        MapBuilt = TRUE;
        AwardBuildMap (Work->DecodeBuffer, Members[MapCarrier].OriginalSize, RecOffset,
                       MapRangeStart, MapRangeEnd, MapRangeCount, TRUE,
                       MapRangesTruncated, Result);
      }
    }
  }
  if (!MapBuilt || (MapTable == NULL)) {
    Result->MapVerdict  = VTX_MAP_UNKNOWN;
    Result->MapComplete = FALSE;
    AddEvidence (Result, "award.bitmap.unavailable", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
                 RecOffset, 0, 0);
  }

  //
  // Does a derived Award sum cover the item's byte?  The window is the one
  // this image's own loop states, not the 0x10..0x2D convention: a Zotac
  // nForce loop can sum 0x90..0xAC or 0xC0..0xF8.  A byte outside every
  // located window has no checksum to rewrite, which is the better outcome,
  // not a reason to withhold the answer; a covered byte names the loop that
  // must be recomputed.
  //
  TargetByte = CmosIndex;
  Result->ChecksumKind         = VTX_CHECKSUM_NONE;
  Result->CoverageCoversTarget = FALSE;
  Result->ChecksumSites[0]     = VTX_OFFSET_NONE;
  Result->ChecksumSites[1]     = VTX_OFFSET_NONE;
  for (Index = 0; Index < Result->ChecksumCount; Index++) {
    Result->Checksums[Index].CoversTarget = FALSE;
    if ((TargetByte >= Result->Checksums[Index].Start) &&
        (TargetByte <= Result->Checksums[Index].End))
    {
      Result->Checksums[Index].CoversTarget = TRUE;
      Result->ChecksumKind                 = Result->Checksums[Index].Kind;
      Result->CoverageStart                = Result->Checksums[Index].Start;
      Result->CoverageEnd                  = Result->Checksums[Index].End;
      Result->CoverageCoversTarget         = TRUE;
      Result->ChecksumSites[0]             = Result->Checksums[Index].Site;
      if ((Index + 1) < Result->ChecksumCount) {
        Result->ChecksumSites[1] = Result->Checksums[Index + 1].Site;
      } else if (Index > 0) {
        Result->ChecksumSites[1] = Result->Checksums[0].Site;
      }
      AddEvidence (Result, "award.item.covered_by_checksum",
                   Result->Checksums[Index].Site, VTX_OFFSET_NONE, TargetByte,
                   Result->Checksums[Index].Start, Result->Checksums[Index].End);
      break;
    }
  }
  if (!Result->CoverageCoversTarget) {
    Result->CoverageStart = Result->Checksums[0].Start;
    Result->CoverageEnd   = Result->Checksums[0].End;
    AddEvidence (Result, "award.item.outside_checksum", Result->Checksums[0].Site,
                 VTX_OFFSET_NONE, TargetByte, Result->Checksums[0].Start,
                 Result->Checksums[0].End);
  }

  //
  // The fifth check, applied last, exactly as on the AMI core: the item record
  // is real and the checksum story is known, and the map now says another
  // setup record claims the same CMOS bits.  Refuse naming both records.
  //
  if (Result->MapVerdict == VTX_MAP_COLLIDES) {
    CHAR8  Detail[96];

    Detail[0] = 0;
    VtxAppendText (Detail, sizeof (Detail), "record ");
    VtxAppendHex (Detail, sizeof (Detail), RecOffset, 4);
    VtxAppendText (Detail, sizeof (Detail), " at CMOS ");
    VtxAppendHex (Detail, sizeof (Detail), CmosIndex, 2);
    VtxAppendText (Detail, sizeof (Detail), "/");
    VtxAppendHex (Detail, sizeof (Detail), Bit, 1);
    VtxAppendText (Detail, sizeof (Detail), " is also claimed by record ");
    VtxAppendHex (Detail, sizeof (Detail), Result->MapCollisionSite, 4);
    Refuse (Result, VTX_REFUSED_AMI_MAP_COLLIDES, Detail);
    return FALSE;
  }

  Result->Presence = VTX_ITEM_VISIBLE;
  Result->Target   = VTX_TARGET_AWARD_CMOS;
  return TRUE;
}

//
// ---------------------------------------------------------------------------
// 9. Phoenix/TrustedCore: the BCP module chain, LZINT and the TEMPLAT item
// ---------------------------------------------------------------------------
//
// A TrustedCore image is a PhoenixBIOS 4.0 / FirstBIOS flash image.  Three
// facts are structural and are read from the bytes:
//
//   * the BCPSEGMENT table names a BCPSYS block; BCPSYS+0x77 is the first
//     module's 0xFFF00000-based address, and each module header's Prev field
//     links to the previous one (a backwards chain that ends at Prev == 0);
//   * a module is `[Prev dword][00 '1' '1'][ID_HI][ID_LO][HeadLen][isPacked]
//     [Offset word][Segment word][ExpLen dword][PackedLen dword][Packed2
//     dword]` followed by a payload at HeadLen.  A packed module (isPacked=5)
//     repeats ExpLen as a dword and then carries an LHA -lh5- stream whose
//     dictionary is pre-filled with 0x20 (the Phoenix decompressor's memset);
//   * the setup item is a TEMPLAT "code chain", not an AMI token and not an
//     Award record: `[mode][len][item-string call][description call][jump
//     table (4 words)][token][option calls]`, with the item string resolved
//     through the STRINGS module's 2-byte pointer table (the module's first
//     0x1C bytes are a header; a call is a trimmed offset into that table).
//
// The gate is the code that reads the item's token.  On the measured HP
// dv6000/dv9000 images it is `mov ax,<token>; lcall <setup reader>` followed
// by a writer of MSR 0xC0011000, not VM_CR (0xC0010114).  That is reported
// with the structure that was decoded, never guessed.
//

#define VTX_TC_MAX_MODULES      64u
#define VTX_TC_HEADER_MIN       0x1Bu
#define VTX_TC_HEADER_MAX       0x40u
#define VTX_TC_MAX_MODULE       0x80000u
#define VTX_TC_TABLE_LIMIT      0x4000u
#define VTX_TC_CONSUMER_WINDOW  0x60u
#define VTX_TC_MSR_VM_CR        0xC0010114u

//
// One decoded BCP module header.  Header is a ROM offset; ExpLen/PackedLen are
// the image's own fields.  LoadOffset/LoadSegment are carried as evidence only.
//
typedef struct {
  UINT32  Header;
  UINT32  Prev;
  UINT8   IdHi;
  UINT8   IdLo;
  UINT8   HeadLen;
  UINT8   IsPacked;
  UINT16  LoadOffset;
  UINT16  LoadSegment;
  UINT32  ExpLen;
  UINT32  PackedLen;
} VTX_TC_MODULE;

STATIC
UINT16
TcRead16 (
  IN CONST UINT8  *P
  )
{
  return (UINT16)((UINT16)P[0] | ((UINT16)P[1] << 8));
}

STATIC
UINT32
TcRead32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] | ((UINT32)P[1] << 8) | ((UINT32)P[2] << 16) |
         ((UINT32)P[3] << 24);
}

//
// Is Header a plausible BCP module header inside Rom[0..Size)?  The fields are
// the image's own; nothing here is a magic signature, because the module type
// letters are the vendor's, not a fixed tag.
//
STATIC
BOOLEAN
TcModuleAt (
  IN  CONST UINT8   *Rom,
  IN  UINT32        Size,
  IN  UINT32        Header,
  OUT VTX_TC_MODULE *Module
  )
{
  UINT32  Prev;

  if ((Header > Size) || ((Size - Header) < VTX_TC_HEADER_MIN)) {
    return FALSE;
  }
  Prev = TcRead32 (Rom + Header);
  if ((Prev != 0) && ((Prev & 0xFFF00000u) != 0xFFF00000u)) {
    return FALSE;
  }
  Module->Header      = Header;
  Module->Prev        = Prev;
  Module->IdHi        = Rom[Header + 7];
  Module->IdLo        = Rom[Header + 8];
  Module->HeadLen     = Rom[Header + 9];
  Module->IsPacked    = Rom[Header + 10];
  Module->LoadOffset  = TcRead16 (Rom + Header + 11);
  Module->LoadSegment = TcRead16 (Rom + Header + 13);
  Module->ExpLen      = TcRead32 (Rom + Header + 15);
  Module->PackedLen   = TcRead32 (Rom + Header + 19);

  if ((Module->HeadLen < VTX_TC_HEADER_MIN) ||
      (Module->HeadLen > VTX_TC_HEADER_MAX))
  {
    return FALSE;
  }
  if (Module->IdLo < 0x20) {
    return FALSE;
  }
  if ((Module->ExpLen == 0) || (Module->ExpLen > VTX_TC_MAX_MODULE)) {
    return FALSE;
  }
  if ((Module->PackedLen == 0) ||
      (Module->PackedLen > (Size - Header - Module->HeadLen)))
  {
    return FALSE;
  }
  return TRUE;
}

//
// Walk the backwards Prev chain from the address BCPSYS names.  A chain that
// does not decrease, leaves the image, or does not end at Prev == 0 is not a
// chain this module will analyse half-way.
//
STATIC
BOOLEAN
TcWalkChain (
  IN  CONST UINT8    *Rom,
  IN  UINT32         Size,
  IN  UINT32         First,
  OUT VTX_TC_MODULE  *Modules,
  IN  UINT32         Capacity,
  OUT UINT32         *Count
  )
{
  UINT32         Header;
  UINT32         Index;
  VTX_TC_MODULE  Module;

  *Count = 0;
  if ((First & 0xFFF00000u) != 0xFFF00000u) {
    return FALSE;
  }
  Header = First - 0xFFF00000u;
  for (Index = 0; Index < Capacity; Index++) {
    if (!TcModuleAt (Rom, Size, Header, &Module)) {
      return FALSE;
    }
    Modules[Index] = Module;
    (*Count)++;
    if (Module.Prev == 0) {
      return (BOOLEAN)(*Count >= 2);
    }
    if ((Module.Prev & 0xFFF00000u) != 0xFFF00000u) {
      return FALSE;
    }
    if ((Module.Prev - 0xFFF00000u) >= Header) {
      return FALSE;
    }
    Header = Module.Prev - 0xFFF00000u;
  }
  return FALSE;
}

//
// Locate the flash image and its BCPSYS block.  The image is the largest
// power-of-two prefix of the file: a WinPhlash .WPH is that image followed by
// the flasher's own PE payload, so the flash half is stated by the file's
// size class, not by a file name.
//
STATIC
BOOLEAN
TcLocate (
  IN  CONST UINT8  *Rom,
  IN  UINT32       Size,
  OUT UINT32       *ImageSize,
  OUT UINT32       *Bcpsys
  )
{
  UINT32  Image;
  UINT32  At;
  UINT32  Top;

  if ((Rom == NULL) || (Size < 0x10000u)) {
    return FALSE;
  }
  Image = 0x10000u;
  while ((Image <= (Size / 2)) && (Image < 0x1000000u)) {
    Image <<= 1;
  }
  At = VtxFind (Rom, Image, (CONST UINT8 *)"BCPSYS", 6, 0, Image);
  if (At == VTX_OFFSET_NONE) {
    return FALSE;
  }
  Top = Image - 0x10000u;
  if (At < Top) {
    return FALSE;
  }
  if (VtxFind (Rom, Image, (CONST UINT8 *)"BCPSEGMENT", 10, 0, Image) ==
      VTX_OFFSET_NONE)
  {
    return FALSE;
  }
  if ((VtxFind (Rom, Image, (CONST UINT8 *)"PhoenixBIOS 4.0", 15, Top, Image) ==
       VTX_OFFSET_NONE) &&
      (VtxFind (Rom, Image, (CONST UINT8 *)"Phoenix FirstBIOS", 17, Top, Image) ==
       VTX_OFFSET_NONE))
  {
    return FALSE;
  }
  *ImageSize = Image;
  *Bcpsys    = At;
  return TRUE;
}

//
// The cheap predicate the container scan uses.  It never decodes a payload.
//
STATIC
BOOLEAN
TcDetect (
  IN CONST UINT8  *Rom,
  IN UINT32       Size
  )
{
  UINT32         Image;
  UINT32         Bcpsys;
  UINT32         First;
  VTX_TC_MODULE  Module;

  if (!TcLocate (Rom, Size, &Image, &Bcpsys)) {
    return FALSE;
  }
  First = TcRead32 (Rom + Bcpsys + 0x77);
  if ((First & 0xFFF00000u) != 0xFFF00000u) {
    return FALSE;
  }
  //
  // Detection stops at the first module.  A broken Prev link is a TrustedCore
  // image with a named refusal, not an unknown core; TcAnalyse walks the whole
  // chain and says so.
  //
  return TcModuleAt (Rom, Image, First - 0xFFF00000u, &Module);
}

//
// Decode one module into Work->DecodeBuffer.  Raw modules copy; packed ones
// are LZINT (LHA -lh5-) with the Phoenix decoder's 0x20-filled dictionary.
//
STATIC
BOOLEAN
TcDecodeModule (
  IN  CONST UINT8       *Rom,
  IN  UINT32            ImageSize,
  IN  CONST VTX_TC_MODULE *Module,
  IN  VTX_WORKSPACE     *Work,
  OUT VTX_REFUSAL       *Refusal
  )
{
  UINT32          Payload;
  UINT32          Index;
  VTX_LH5_STATUS  Status;

  *Refusal = VTX_OK;
  Payload  = Module->Header + Module->HeadLen;
  if (Module->ExpLen > Work->DecodeSize) {
    *Refusal = VTX_REFUSED_WORKSPACE_SMALL;
    return FALSE;
  }
  if (Module->IsPacked == 0) {
    if ((Module->ExpLen > Module->PackedLen) ||
        ((Payload + Module->ExpLen) > ImageSize))
    {
      *Refusal = VTX_REFUSED_TC_BAD_MODULE;
      return FALSE;
    }
    for (Index = 0; Index < Module->ExpLen; Index++) {
      Work->DecodeBuffer[Index] = Rom[Payload + Index];
    }
    return TRUE;
  }
  if (Module->IsPacked == 5) {
    if ((Module->PackedLen < 4) || ((Payload + Module->PackedLen) > ImageSize)) {
      *Refusal = VTX_REFUSED_TC_BAD_MODULE;
      return FALSE;
    }
    //
    // The packed payload repeats ExpLen as a dword, then the stream.
    //
    Status = Lh5DecodeFill (Rom + Payload + 4, Module->PackedLen - 4,
                            Work->DecodeBuffer, Module->ExpLen, 0x20,
                            &Work->Lh5, NULL);
    if (Status != VTX_LH5_OK) {
      *Refusal = VTX_REFUSED_TC_LZINT_FAILED;
      return FALSE;
    }
    return TRUE;
  }
  *Refusal = VTX_REFUSED_TC_COMPRESSION;
  return FALSE;
}

//
// A literal `mov ecx,0xC0010114` in decoded module data (both encodings).
//
STATIC
BOOLEAN
TcHasVmCrLiteral (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  OUT UINT32       *At
  )
{
  UINT32  Index;

  for (Index = 0; (Index + 6) <= Size; Index++) {
    UINT32  MsrAt;
    UINT32  MsrLen;
    UINT32  Probe;
    UINT32  End;

    if ((Data[Index] == 0x66) && (Data[Index + 1] == 0xB9) &&
        (TcRead32 (Data + Index + 2) == VTX_TC_MSR_VM_CR))
    {
      MsrAt  = Index + 6;
      MsrLen = 5;
    } else if ((Data[Index] == 0xB9) && ((Index + 5) <= Size) &&
               (TcRead32 (Data + Index + 1) == VTX_TC_MSR_VM_CR))
    {
      MsrAt  = Index + 5;
      MsrLen = 4;
    } else {
      continue;
    }
    (VOID)MsrLen;
    End = MsrAt + 0x20;
    if (End > Size) {
      End = Size;
    }
    for (Probe = MsrAt; (Probe + 2) <= End; Probe++) {
      if ((Data[Probe] == 0x0F) &&
          ((Data[Probe + 1] == 0x30) || (Data[Probe + 1] == 0x32)))
      {
        *At = Index;
        return TRUE;
      }
    }
  }
  return FALSE;
}

//
// Find the title in a decoded STRINGS module.  The module starts with a 0x1C
// header; a string call is a 2-byte pointer-table offset (the table starts at
// trimmed 0, i.e. module+0x1C) whose value is the trimmed offset of the text.
//
STATIC
BOOLEAN
TcFindTitle (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  OUT UINT32       *TitleOffset,
  OUT UINT32       *StringCall
  )
{
  CONST CHAR8  *Needles[2] = { "Virtualization", "Virtualisation" };
  UINT32       Needle;
  UINT32       Index;
  UINT32       Trim;
  UINT32       Table;
  UINT32       Limit;

  if (Size <= 0x1Cu) {
    return FALSE;
  }
  Limit = ((Size < VTX_TC_TABLE_LIMIT) ? Size : VTX_TC_TABLE_LIMIT);
  for (Needle = 0; Needle < 2; Needle++) {
    for (Index = 0; (Index + 14) <= Size; Index++) {
      UINT32  P;
      UINT32  Q;

      if (Data[Index] != (UINT8)Needles[Needle][0]) {
        continue;
      }
      for (P = 1; (P < 13) && (Index + P < Size); P++) {
        if (Data[Index + P] != (UINT8)Needles[Needle][P]) {
          break;
        }
      }
      if (P != 13) {
        continue;
      }
      if (Index < 0x1Cu) {
        continue;
      }
      Trim = Index - 0x1Cu;
      //
      // The pointer table is 2-byte aligned and every string call is even.
      //
      for (Table = 0; (Table + 2) <= Limit; Table += 2) {
        Q = 0x1Cu + Table;
        if ((Q + 2) > Size) {
          break;
        }
        if (TcRead16 (Data + Q) == Trim) {
          *TitleOffset = Index;
          *StringCall  = Table;
          return TRUE;
        }
      }
    }
  }
  return FALSE;
}

//
// Find the TEMPLAT record whose item-string call is StringCall.  The record is
// the image's own code chain; the token is at +14 and the first two options at
// +16 and +18.
//
STATIC
BOOLEAN
TcFindItem (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  IN  UINT32       StringCall,
  OUT UINT32       *RecordAt,
  OUT UINT16       *Token,
  OUT UINT16       *Option0,
  OUT UINT16       *Option1
  )
{
  UINT32  Index;

  for (Index = 0; (Index + 0x14) <= Size; Index++) {
    UINT8  Mode;
    UINT8  Len;

    Mode = Data[Index];
    Len  = Data[Index + 1];
    if ((Mode != 0x00) && (Mode != 0x01)) {
      continue;
    }
    if ((Len < 0x14) || ((Index + Len) > Size)) {
      continue;
    }
    if (TcRead16 (Data + Index + 2) != (UINT16)StringCall) {
      continue;
    }
    *RecordAt = Index;
    *Token    = TcRead16 (Data + Index + 14);
    *Option0  = TcRead16 (Data + Index + 16);
    *Option1  = TcRead16 (Data + Index + 18);
    return (BOOLEAN)(*Token != 0);
  }
  return FALSE;
}

//
// Find the code that reads Token: `mov ax,<token>` immediately followed by an
// lcall, then a `mov ecx,<msr>` and a wrmsr in the same window.  That is the
// measured TrustedCore gate shape; the MSR is the answer to "what does this
// item actually control?".
//
STATIC
BOOLEAN
TcFindConsumer (
  IN  CONST UINT8  *Data,
  IN  UINT32       Size,
  IN  UINT16       Token,
  OUT UINT32       *Site,
  OUT UINT32       *Msr
  )
{
  UINT32  Index;
  UINT32  Probe;
  UINT32  End;

  for (Index = 0; (Index + 4) <= Size; Index++) {
    if (Data[Index] != 0xB8) {
      continue;
    }
    if (TcRead16 (Data + Index + 1) != Token) {
      continue;
    }
    if (Data[Index + 3] != 0x9A) {
      continue;
    }
    End = Index + 4 + VTX_TC_CONSUMER_WINDOW;
    if (End > Size) {
      End = Size;
    }
    for (Probe = Index + 4; (Probe + 6) <= End; Probe++) {
      UINT32  MsrValue;
      UINT32  Scan;

      if (Data[Probe] != 0xB9) {
        continue;
      }
      MsrValue = TcRead32 (Data + Probe + 1);
      for (Scan = Probe + 5; (Scan + 2) <= End; Scan++) {
        if ((Data[Scan] == 0x0F) && (Data[Scan + 1] == 0x30)) {
          *Site = Index;
          *Msr  = MsrValue;
          return TRUE;
        }
      }
    }
  }
  return FALSE;
}

//
// The analysis proper.
//
STATIC
BOOLEAN
TcAnalyse (
  IN  CONST UINT8       *Rom,
  IN  UINT32            RomSize,
  IN  VTX_WORKSPACE     *Work,
  OUT VTX_ROM_ANALYSIS  *Result
  )
{
  VTX_TC_MODULE  Modules[VTX_TC_MAX_MODULES];
  UINT32         Count;
  UINT32         ImageSize;
  UINT32         Bcpsys;
  UINT32         First;
  UINT32         Index;
  UINT32         At;
  UINT32         TitleOffset;
  UINT32         StringCall;
  UINT32         RecordAt;
  UINT32         Site;
  UINT32         Msr;
  UINT16         Token;
  UINT16         Option0;
  UINT16         Option1;
  BOOLEAN        TitleFound;
  BOOLEAN        ItemFound;
  BOOLEAN        ConsumerFound;
  VTX_REFUSAL    Refusal;

  Result->Core       = VTX_CORE_PHOENIX_TRUSTEDCORE;
  Result->TcImageSize = 0;
  if (!TcLocate (Rom, RomSize, &ImageSize, &Bcpsys)) {
    Refuse (Result, VTX_REFUSED_TC_NOT_PHOENIX,
            "no BCPSYS/BCPSEGMENT block in the top 64 KiB of the image");
    return FALSE;
  }

  VtxSetText (Result->Vendor, sizeof (Result->Vendor),
              (CONST UINT8 *)"Phoenix", 7);
  At = VtxFind (Rom, ImageSize, (CONST UINT8 *)"PhoenixBIOS 4.0", 15,
                ImageSize - 0x10000u, ImageSize);
  if (At != VTX_OFFSET_NONE) {
    UINT32  Length;
    UINT32  Out;

    At    += 12;
    Length = 0;
    while (((At + Length) < ImageSize) && (Length < 39) &&
           (Rom[At + Length] != 0) && (Rom[At + Length] != 0x0D) &&
           (Rom[At + Length] >= 0x20) && (Rom[At + Length] <= 0x7E))
    {
      Length++;
    }
    Out = 0;
    while ((Out < Length) && (Out < (sizeof (Result->BiosVersion) - 1))) {
      Result->BiosVersion[Out] = (CHAR8)Rom[At + Out];
      Out++;
    }
    while ((Out > 0) && (Result->BiosVersion[Out - 1] == ' ')) {
      Out--;
    }
    Result->BiosVersion[Out] = 0;
  }

  First = TcRead32 (Rom + Bcpsys + 0x77);
  Count = 0;
  if (!TcWalkChain (Rom, ImageSize, First, Modules, VTX_TC_MAX_MODULES, &Count)) {
    Refuse (Result, VTX_REFUSED_TC_NO_CHAIN,
            "BCPSYS+0x77 does not name a walkable, strictly decreasing module chain");
    return FALSE;
  }
  Result->TcImageSize  = ImageSize;
  Result->TcBcpsysOffset = Bcpsys;
  Result->TcModuleCount  = Count;
  AddEvidence (Result, "tc.container.image", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, ImageSize, Count);
  AddEvidence (Result, "tc.container.bcpsys", Bcpsys, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Bcpsys, 0);

  //
  // Pass 1: decode every module once.  This is where a bad module or a failed
  // LZINT stream is named, and where the STRINGS title is found.
  //
  TitleFound    = FALSE;
  TitleOffset   = 0;
  StringCall    = 0;
  Result->TcStringModuleOffset   = VTX_OFFSET_NONE;
  Result->TcTemplateModuleOffset = VTX_OFFSET_NONE;
  Result->TcVmCrWriterSite       = VTX_OFFSET_NONE;
  Result->TcVmCrWriterModule     = VTX_OFFSET_NONE;

  for (Index = 0; Index < Count; Index++) {
    Refusal = VTX_OK;
    if (!TcDecodeModule (Rom, ImageSize, &Modules[Index], Work, &Refusal)) {
      if (Refusal == VTX_REFUSED_TC_BAD_MODULE) {
        Refuse (Result, Refusal, "a module header or payload is outside the image");
      } else if (Refusal == VTX_REFUSED_TC_LZINT_FAILED) {
        Refuse (Result, Refusal, "an isPacked=5 module is not a decodable LZINT stream");
      } else if (Refusal == VTX_REFUSED_WORKSPACE_SMALL) {
        Refuse (Result, Refusal, "the decode workspace is smaller than a module's ExpLen");
      } else {
        Refuse (Result, VTX_REFUSED_TC_COMPRESSION,
                "a module declares a compression method this analyser does not decode");
      }
      return FALSE;
    }
    Result->TcModulesDecoded++;
    if (Modules[Index].IsPacked == 5) {
      Result->TcLzintModules++;
    }
    if (!Result->TcVmCrWriterFound &&
        TcHasVmCrLiteral (Work->DecodeBuffer, Modules[Index].ExpLen, &At))
    {
      Result->TcVmCrWriterFound  = TRUE;
      Result->TcVmCrWriterSite   = At;
      Result->TcVmCrWriterModule = Modules[Index].Header;
      AddEvidence (Result, "tc.vmcr.writer", VTX_OFFSET_NONE,
                   Modules[Index].Header, At, VTX_TC_MSR_VM_CR, 0);
    }
    if (!TitleFound && (Modules[Index].IdLo == 'S')) {
      if (TcFindTitle (Work->DecodeBuffer, Modules[Index].ExpLen,
                       &TitleOffset, &StringCall))
      {
        TitleFound                      = TRUE;
        Result->TcItemTitleOffset       = TitleOffset;
        Result->TcItemStringCall        = StringCall;
        Result->TcStringModuleOffset    = Modules[Index].Header;
        AddEvidence (Result, "tc.strings.title", VTX_OFFSET_NONE,
                     Modules[Index].Header, TitleOffset, StringCall, 0);
      }
    }
  }

  //
  // A writer may live in a raw (isPacked=0) module that the image does not
  // put in the BCP chain; scan the flash image too, and name that offset.
  //
  if (!Result->TcVmCrWriterFound &&
      TcHasVmCrLiteral (Rom, ImageSize, &At))
  {
    Result->TcVmCrWriterFound = TRUE;
    Result->TcVmCrWriterSite  = At;
    AddEvidence (Result, "tc.vmcr.writer.raw", At, VTX_OFFSET_NONE,
                 VTX_OFFSET_NONE, VTX_TC_MSR_VM_CR, 0);
  }

  AddEvidence (Result, "tc.chain.modules", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Count, Result->TcModulesDecoded);
  AddEvidence (Result, "tc.chain.lzint", VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, Result->TcLzintModules, 0);

  //
  // The item: TEMPLAT record -> token.  The TEMPLAT module can be decoded on
  // its own; the title's call is the language-independent selector.
  //
  ItemFound = FALSE;
  Token     = 0;
  Option0   = 0;
  Option1   = 0;
  RecordAt  = 0;
  if (TitleFound) {
    for (Index = 0; Index < Count; Index++) {
      if (Modules[Index].IdLo != 'T') {
        continue;
      }
      Refusal = VTX_OK;
      if (!TcDecodeModule (Rom, ImageSize, &Modules[Index], Work, &Refusal)) {
        continue;
      }
      if (TcFindItem (Work->DecodeBuffer, Modules[Index].ExpLen,
                      StringCall, &RecordAt, &Token, &Option0, &Option1))
      {
        ItemFound                        = TRUE;
        Result->TcTemplateModuleOffset  = Modules[Index].Header;
        Result->TcItemTemplateOffset    = RecordAt;
        Result->TcItemToken             = Token;
        Result->TcItemOptionEnabled     = Option1;
        AddEvidence (Result, "tc.templat.item", VTX_OFFSET_NONE,
                     Modules[Index].Header, RecordAt, StringCall, Token);
        break;
      }
    }
  }
  (VOID)Option0;
  Result->TcItemFound = ItemFound;

  //
  // The consumer: the code that reads this token and writes an MSR.  Pass 2
  // only runs when a token is known, so a title without a consumer is its own
  // named refusal rather than a fabricated gate.
  //
  ConsumerFound = FALSE;
  Site          = 0;
  Msr           = 0;
  Result->TcConsumerModuleOffset = VTX_OFFSET_NONE;
  Result->TcConsumerSite         = VTX_OFFSET_NONE;
  if (ItemFound) {
    for (Index = 0; Index < Count; Index++) {
      Refusal = VTX_OK;
      if (!TcDecodeModule (Rom, ImageSize, &Modules[Index], Work, &Refusal)) {
        continue;
      }
      if (TcFindConsumer (Work->DecodeBuffer, Modules[Index].ExpLen, Token,
                          &Site, &Msr))
      {
        ConsumerFound                 = TRUE;
        Result->TcConsumerModuleOffset = Modules[Index].Header;
        Result->TcConsumerSite         = Site;
        Result->TcGateMsr              = Msr;
        AddEvidence (Result, "tc.consumer.token", VTX_OFFSET_NONE,
                     Modules[Index].Header, Site, Token, Msr);
        break;
      }
    }
  }

  //
  // The verdict.
  //
  if (Result->TcVmCrWriterFound) {
    if (ConsumerFound && (Msr == VTX_TC_MSR_VM_CR)) {
      CHAR8  Detail[96];

      Detail[0] = 0;
      VtxAppendText (Detail, sizeof (Detail), "token ");
      VtxAppendHex (Detail, sizeof (Detail), Token, 4);
      VtxAppendText (Detail, sizeof (Detail),
                     " gates a VM_CR writer, but the image states no token-to-CMOS map");
      Refuse (Result, VTX_REFUSED_TC_TOKEN_UNRESOLVED, Detail);
    } else {
      Refuse (Result, VTX_REFUSED_TC_GATE_SHAPE,
              "a literal VM_CR access exists but no setup-token consumer writes it");
    }
    return FALSE;
  }

  if (!ItemFound) {
    Refuse (Result, VTX_REFUSED_TC_NO_ITEM,
            "no TEMPLAT item title resolves to a virtualization string");
    return FALSE;
  }
  if (!ConsumerFound) {
    Refuse (Result, VTX_REFUSED_TC_ITEM_NO_CONSUMER,
            "the item's token is never read by a mov ax,<token>; lcall site");
    return FALSE;
  }

  {
    CHAR8  Detail[96];

    Detail[0] = 0;
    VtxAppendText (Detail, sizeof (Detail), "token ");
    VtxAppendHex (Detail, sizeof (Detail), Token, 4);
    VtxAppendText (Detail, sizeof (Detail), " -> MSR ");
    VtxAppendHex (Detail, sizeof (Detail), Msr, 8);
    VtxAppendText (Detail, sizeof (Detail), ", not VM_CR 0xC0010114");
    Refuse (Result, VTX_REFUSED_TC_GATE_NOT_VM_CR, Detail);
  }
  return FALSE;
}

//
// ---------------------------------------------------------------------------
// 9. Entry point and name tables
// ---------------------------------------------------------------------------
//

CONST CHAR8 *
VtxRefusalName (
  IN VTX_REFUSAL Refusal
  )
{
  switch (Refusal) {
    case VTX_OK:
      return "OK";
    case VTX_REFUSED_ROM_TOO_SMALL:
      return "REFUSED_ROM_TOO_SMALL";
    case VTX_REFUSED_UNKNOWN_CORE:
      return "REFUSED_UNKNOWN_CORE";
    case VTX_REFUSED_WORKSPACE_SMALL:
      return "REFUSED_WORKSPACE_SMALL";
    case VTX_REFUSED_AMI_NO_ABC:
      return "REFUSED_AMI_NO_ABC";
    case VTX_REFUSED_AMI_BAD_CHAIN:
      return "REFUSED_AMI_BAD_CHAIN";
    case VTX_REFUSED_AMI_LH5_FAILED:
      return "REFUSED_AMI_LH5_FAILED";
    case VTX_REFUSED_AMI_NO_SLAB:
      return "REFUSED_AMI_NO_SLAB";
    case VTX_REFUSED_AMI_NO_POST_CSEG:
      return "REFUSED_AMI_NO_POST_CSEG";
    case VTX_REFUSED_AMI_NO_WRITER:
      return "REFUSED_AMI_NO_WRITER";
    case VTX_REFUSED_AMI_AMBIGUOUS_WRITER:
      return "REFUSED_AMI_AMBIGUOUS_WRITER";
    case VTX_REFUSED_AMI_WRITER_SHAPE:
      return "REFUSED_AMI_WRITER_SHAPE";
    case VTX_REFUSED_AMI_NO_CROSS_CHECK:
      return "REFUSED_AMI_NO_CROSS_CHECK";
    case VTX_REFUSED_AMI_NO_DECODER:
      return "REFUSED_AMI_NO_DECODER";
    case VTX_REFUSED_AMI_NO_BANK_ROUTE:
      return "REFUSED_AMI_NO_BANK_ROUTE";
    case VTX_REFUSED_AMI_NO_CHECKSUM:
      return "REFUSED_AMI_NO_CHECKSUM";
    case VTX_REFUSED_AMI_CHECKSUM_NOT_COVER:
      return "REFUSED_AMI_CHECKSUM_NOT_COVER";
    case VTX_REFUSED_AMI_NO_ITEM_STRING:
      return "REFUSED_AMI_NO_ITEM_STRING";
    case VTX_REFUSED_AWARD_NOT_AWARD:
      return "REFUSED_AWARD_NOT_AWARD";
    case VTX_REFUSED_AWARD_NO_SYSTEM_BIOS:
      return "REFUSED_AWARD_NO_SYSTEM_BIOS";
    case VTX_REFUSED_AWARD_NO_CHECKSUM:
      return "REFUSED_AWARD_NO_CHECKSUM";
    case VTX_REFUSED_AWARD_CHECKSUM_SHAPE:
      return "REFUSED_AWARD_CHECKSUM_SHAPE";
    case VTX_REFUSED_AWARD_NEEDS_FSEG:
      return "REFUSED_AWARD_NEEDS_FSEG";
    case VTX_REFUSED_AWARD_NO_ITEM:
      return "REFUSED_AWARD_NO_ITEM";
    case VTX_REFUSED_AWARD_AMBIGUOUS_ITEM:
      return "REFUSED_AWARD_AMBIGUOUS_ITEM";
    case VTX_REFUSED_AWARD_ITEM_OUTSIDE:
      return "REFUSED_AWARD_ITEM_OUTSIDE";
    case VTX_REFUSED_AMI_MAP_COLLIDES:
      return "REFUSED_AMI_MAP_COLLIDES";
    case VTX_REFUSED_AMD_NO_VM_CR_WRITER:
      return "REFUSED_AMD_NO_VM_CR_WRITER";
    case VTX_REFUSED_AMD_NO_SVM_CPUID:
      return "REFUSED_AMD_NO_SVM_CPUID";
    case VTX_REFUSED_AMD_GATE_SHAPE:
      return "REFUSED_AMD_GATE_SHAPE";
    case VTX_REFUSED_AMD_AMBIGUOUS_WRITER:
      return "REFUSED_AMD_AMBIGUOUS_WRITER";
    case VTX_REFUSED_AMD_NO_ITEM_STRING:
      return "REFUSED_AMD_NO_ITEM_STRING";
    case VTX_REFUSED_AMD_CHECKSUM_NOT_COVER:
      return "REFUSED_AMD_CHECKSUM_NOT_COVER";
    case VTX_REFUSED_AMD_MAP_COLLIDES:
      return "REFUSED_AMD_MAP_COLLIDES";
    case VTX_REFUSED_AMD_RECORD_SHAPE:
      return "REFUSED_AMD_RECORD_SHAPE";
    case VTX_REFUSED_TC_NOT_PHOENIX:
      return "REFUSED_TC_NOT_PHOENIX";
    case VTX_REFUSED_TC_NO_CHAIN:
      return "REFUSED_TC_NO_CHAIN";
    case VTX_REFUSED_TC_BAD_MODULE:
      return "REFUSED_TC_BAD_MODULE";
    case VTX_REFUSED_TC_COMPRESSION:
      return "REFUSED_TC_COMPRESSION";
    case VTX_REFUSED_TC_LZINT_FAILED:
      return "REFUSED_TC_LZINT_FAILED";
    case VTX_REFUSED_TC_NO_ITEM:
      return "REFUSED_TC_NO_ITEM";
    case VTX_REFUSED_TC_ITEM_NO_CONSUMER:
      return "REFUSED_TC_ITEM_NO_CONSUMER";
    case VTX_REFUSED_TC_GATE_NOT_VM_CR:
      return "REFUSED_TC_GATE_NOT_VM_CR";
    case VTX_REFUSED_TC_GATE_SHAPE:
      return "REFUSED_TC_GATE_SHAPE";
    case VTX_REFUSED_TC_TOKEN_UNRESOLVED:
      return "REFUSED_TC_TOKEN_UNRESOLVED";
    default:
      return "REFUSED_UNKNOWN";
  }
}

CONST CHAR8 *
VtxCoreName (
  IN VTX_CORE Core
  )
{
  switch (Core) {
    case VTX_CORE_AMI95:
      return "AMI95";
    case VTX_CORE_PHOENIX_AWARD_600PG:
      return "Phoenix-Award 6.00PG";
    case VTX_CORE_PHOENIX_TRUSTEDCORE:
      return "Phoenix-TrustedCore";
    default:
      return "unknown";
  }
}

CONST CHAR8 *
VtxChecksumName (
  IN VTX_CHECKSUM_KIND Kind
  )
{
  switch (Kind) {
    case VTX_CHECKSUM_AMI_3E3F:
      return "AMI 0x3E/0x3F";
    case VTX_CHECKSUM_AMI_2E2F:
      return "AMI 0x2E/0x2F";
    case VTX_CHECKSUM_AWARD_CMOS:
      return "Award CMOS loop";
    default:
      return "none";
  }
}

CONST CHAR8 *
VtxBankName (
  IN VTX_CMOS_BANK Bank
  )
{
  switch (Bank) {
    case VTX_BANK_STANDARD:
      return "standard";
    case VTX_BANK_EXTENDED:
      return "extended";
    default:
      return "none";
  }
}

CONST CHAR8 *
VtxMapVerdictName (
  IN VTX_MAP_VERDICT Verdict
  )
{
  switch (Verdict) {
    case VTX_MAP_FREE:
      return "free";
    case VTX_MAP_COLLIDES:
      return "collides";
    default:
      return "unknown";
  }
}

CONST CHAR8 *
VtxPresenceName (
  IN VTX_ITEM_PRESENCE Presence
  )
{
  switch (Presence) {
    case VTX_ITEM_VISIBLE:
      return "visible";
    case VTX_ITEM_HIDDEN:
      return "hidden";
    case VTX_ITEM_ABSENT:
      return "absent";
    default:
      return "unknown";
  }
}

CONST CHAR8 *
VtxProvenanceName (
  IN VTX_PROVENANCE Provenance
  )
{
  switch (Provenance) {
    case VTX_PROVENANCE_INFERRED_FROM_REVISION:
      return "inferred_from_revision";
    default:
      return "derived";
  }
}

CONST CHAR8 *
VtxAmdGateName (
  IN VTX_AMD_GATE_SOURCE Source
  )
{
  switch (Source) {
    case VTX_AMD_GATE_TOKEN:
      return "token";
    case VTX_AMD_GATE_CMOS_IMM:
      return "cmos-imm";
    case VTX_AMD_GATE_CMOS_INLINE:
      return "cmos-inline";
    case VTX_AMD_GATE_AWARD_RECORD:
      return "award-record";
    default:
      return "none";
  }
}

/**
  The one owner of the offer/menu wording for an answer's provenance.

  An inferred bit must never read like a derived one, so the sentences are
  structurally different and the inferred one repeats "NOT derived" and names
  the image it came from.  When the bit is not known at all (no target, no
  inference) the sentence says that instead of inventing one.
**/
VOID
VtxProvenanceWording (
  IN  CONST VTX_ROM_ANALYSIS  *Result,
  OUT CHAR8                   *Buffer,
  IN  UINTN                   Size
  )
{
  if ((Result == NULL) || (Buffer == NULL) || (Size == 0)) {
    return;
  }
  Buffer[0] = 0;
  if ((Result->Provenance == VTX_PROVENANCE_INFERRED_FROM_REVISION) && Result->Inferred) {
    UINT32  Index;

    //
    // The warning comes first, so a line truncated to fit a menu still says
    // the one thing that matters: this is not a derivation.
    //
    VtxAppendText (Buffer, Size, "INFERRED, NOT DERIVED FROM THIS IMAGE: CMOS ");
    VtxAppendHex (Buffer, Size, Result->InferredIndex, 2);
    VtxAppendText (Buffer, Size, " bit ");
    VtxAppendDec (Buffer, Size, Result->InferredBit);
    VtxAppendText (Buffer, Size, " (mask ");
    VtxAppendHex (Buffer, Size, Result->InferredMask, 4);
    VtxAppendText (Buffer, Size, ") transferred from BIOS ");
    if (Result->InferredSourceVersion[0] != 0) {
      VtxAppendText (Buffer, Size, Result->InferredSourceVersion);
    } else {
      VtxAppendText (Buffer, Size, "(version unknown)");
    }
    VtxAppendText (Buffer, Size, " sha256 ");
    for (Index = 0; Index < 32; Index++) {
      VtxAppendHexRaw (Buffer, Size, Result->InferredSourceSha256[Index], 2);
    }
    VtxAppendText (Buffer, Size, " - confirm the bit on the machine before relying on it");
    return;
  }
  if ((Result->Target != VTX_TARGET_NONE) && (!Result->Refused)) {
    if (Result->Target == VTX_TARGET_AMD_SVM) {
      if (Result->SvmNoGate) {
        VtxAppendText (Buffer, Size,
                       "NO GATE: this BIOS never writes VM_CR (MSR 0xC0010114), so software can enable SVM with no CMOS change");
        return;
      }
      VtxAppendText (Buffer, Size, "DERIVED FROM THIS IMAGE: CMOS ");
      VtxAppendHex (Buffer, Size, Result->CmosIndex, 2);
      VtxAppendText (Buffer, Size, " bit ");
      VtxAppendDec (Buffer, Size, Result->CmosBit);
      VtxAppendText (Buffer, Size, " (mask ");
      VtxAppendHex (Buffer, Size, Result->CmosMask, 4);
      VtxAppendText (Buffer, Size, ") gates VM_CR (MSR 0xC0010114)");
      return;
    }
    VtxAppendText (Buffer, Size, "DERIVED FROM THIS IMAGE: CMOS ");
    VtxAppendHex (Buffer, Size, Result->CmosIndex, 2);
    VtxAppendText (Buffer, Size, " bit ");
    VtxAppendDec (Buffer, Size, Result->CmosBit);
    VtxAppendText (Buffer, Size, " (mask ");
    VtxAppendHex (Buffer, Size, Result->CmosMask, 4);
    VtxAppendText (Buffer, Size, ")");
    return;
  }
  VtxAppendText (Buffer, Size, "no bit to offer: this image was refused and no revision transfer was applied");
}

/**
  Label a refused result as a revision-transfer inference.

  See the header: this is the only door an inferred bit can come through, and it
  is deliberately narrow enough that an inferred bit cannot displace a derived
  one - it needs a refused result with no target, and it writes only the
  Inferred* fields.
**/
BOOLEAN
VtxResultMarkInferred (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN CONST CHAR8           *SourceVersion,
  IN CONST UINT8           *SourceSha256,
  IN VTX_CMOS_BANK         Bank,
  IN UINT8                 Index,
  IN UINT16                Mask
  )
{
  UINT32  Byte;
  UINT8   Bit;

  if ((Result == NULL) || (SourceSha256 == NULL) || (Mask == 0)) {
    return FALSE;
  }
  //
  // The safety property, in one condition: an answer is never overwritten and a
  // second inference is never stacked.
  //
  if ((!Result->Refused) || (Result->Target != VTX_TARGET_NONE) || Result->Inferred) {
    return FALSE;
  }
  if ((Bank != VTX_BANK_STANDARD) && (Bank != VTX_BANK_EXTENDED)) {
    return FALSE;
  }
  if ((Index >= 0x80) || (((UINT32)Index * 8u + 16u) > 0x800u)) {
    return FALSE;
  }

  Bit  = VtxLowestBit (Mask);
  Byte = 0;

  Result->Inferred                  = TRUE;
  Result->Provenance                = VTX_PROVENANCE_INFERRED_FROM_REVISION;
  Result->InferredBank              = Bank;
  Result->InferredIndex             = Index;
  Result->InferredMask              = Mask;
  Result->InferredBit               = Bit;
  Result->InferredFieldWidth        = VtxFieldWidth (Mask, Bit);
  Result->InferredAgreesWithOwnToken = (BOOLEAN)(
    (Result->CmosIndex == Index) && (Result->CmosMask == Mask) &&
    (Result->Bank == Bank));
  VtxSetText (Result->InferredSourceVersion, sizeof (Result->InferredSourceVersion),
              (CONST UINT8 *)((SourceVersion == NULL) ? "" : SourceVersion),
              (SourceVersion == NULL) ? 0 : VtxTextLen (SourceVersion));
  for (Byte = 0; Byte < 32; Byte++) {
    Result->InferredSourceSha256[Byte] = SourceSha256[Byte];
  }
  AddEvidence (Result, "ami.bitmap.inferred_from_revision", VTX_OFFSET_NONE,
               VTX_OFFSET_NONE, VTX_OFFSET_NONE,
               ((UINT32)Result->InferredIndex << 16) | Result->InferredMask,
               (UINT32)(Result->InferredAgreesWithOwnToken ? 1u : 0u));
  return TRUE;
}

BOOLEAN
VtxRomAnalyse (
  IN  CONST UINT8       *Rom,
  IN  UINTN             RomSize,
  IN  CONST UINT8       *FSegment OPTIONAL,
  IN  UINTN             FSegmentSize,
  IN  VTX_WORKSPACE     *Work,
  OUT VTX_ROM_ANALYSIS  *Result
  )
{
  UINT32  AbcAt;

  if (Result == NULL) {
    return FALSE;
  }
  VtxZero (Result, sizeof (*Result));
  Result->Version = VTX_ROM_ANALYSIS_VERSION;
  Result->Refusal = VTX_OK;
  Result->Reason  = VtxRefusalName (VTX_OK);

  if ((Rom == NULL) || (RomSize < 0x4000) || (RomSize > 0xFFFFFFFFu)) {
    Refuse (Result, VTX_REFUSED_ROM_TOO_SMALL, "the image is missing or smaller than 16 KiB");
    return FALSE;
  }
  if ((Work == NULL) || (Work->DecodeBuffer == NULL) || (Work->DecodeSize < 0x1000)) {
    Refuse (Result, VTX_REFUSED_WORKSPACE_SMALL, "no decode workspace");
    return FALSE;
  }

  //
  // Classification: an AMIBIOSC part chain first, then the Award end-marker
  // signature.  Nothing else is analysed; an unknown image is refused rather
  // than parsed hopefully.
  //
  AbcAt = VtxFind (Rom, (UINT32)RomSize, (CONST UINT8 *)"AMIBIOSC", 8, 0, (UINT32)RomSize);
  if (AbcAt != VTX_OFFSET_NONE) {
    if (AmiAnalyse (Rom, (UINT32)RomSize, Work, Result) && !Result->Refused) {
      Result->Reason = VtxRefusalName (VTX_OK);
      return TRUE;
    }
    if (!Result->Refused) {
      Refuse (Result, VTX_REFUSED_UNKNOWN_CORE, "the AMI analysis produced no verdict");
    }
    return FALSE;
  }

  if (AwardIsAward (Rom, (UINT32)RomSize)) {
    if (AwardAnalyse (Rom, (UINT32)RomSize, FSegment, FSegmentSize, Work, Result) &&
        !Result->Refused)
    {
      Result->Reason = VtxRefusalName (VTX_OK);
      return TRUE;
    }
    if (!Result->Refused) {
      Refuse (Result, VTX_REFUSED_UNKNOWN_CORE, "the Award analysis produced no verdict");
    }
    return FALSE;
  }

  //
  // Phoenix/TrustedCore last: its BCPSEGMENT/BCPSYS structure is a strong
  // signature, but the earlier cores are cheaper to rule out and their
  // signatures cannot occur inside a valid BCP chain.
  //
  if (TcDetect (Rom, (UINT32)RomSize)) {
    if (TcAnalyse (Rom, (UINT32)RomSize, Work, Result) && !Result->Refused) {
      Result->Reason = VtxRefusalName (VTX_OK);
      return TRUE;
    }
    if (!Result->Refused) {
      Refuse (Result, VTX_REFUSED_UNKNOWN_CORE,
              "the TrustedCore analysis produced no verdict");
    }
    return FALSE;
  }

  Refuse (Result, VTX_REFUSED_UNKNOWN_CORE,
          "neither an AMIBIOSC part chain, an Award end marker, nor a TrustedCore BCP chain");
  return FALSE;
}

//
// ---------------------------------------------------------------------------
// 10. Container scan: a file is not a core
// ---------------------------------------------------------------------------
//

typedef struct {
  UINT32       Start;
  UINT32       Size;
  UINT32       End;
  UINT32       Signature;
  VTX_CORE     Core;
  CONST CHAR8  *Route;
} VTX_SCAN_CANDIDATE;

#define VTX_SCAN_CANDIDATES  128u

STATIC
BOOLEAN
VtxScanAdd (
  IN OUT VTX_SCAN_CANDIDATE  *Candidates,
  IN OUT UINT32              *Count,
  IN UINT32                  Capacity,
  IN UINT32                  Start,
  IN UINT32                  Size,
  IN UINT32                  Signature,
  IN VTX_CORE                Core,
  IN CONST CHAR8             *Route
  )
{
  UINT32  Index;
  UINT32  End;

  if ((Size < 0x10000u) || (Start > 0xFFFFFFFFu - Size)) {
    return FALSE;
  }
  End = Start + Size;
  for (Index = 0; Index < *Count; Index++) {
    if ((Candidates[Index].Start == Start) && (Candidates[Index].Size == Size)) {
      return FALSE;
    }
  }
  if (*Count >= Capacity) {
    return FALSE;
  }
  Candidates[*Count].Start     = Start;
  Candidates[*Count].Size      = Size;
  Candidates[*Count].End       = End;
  Candidates[*Count].Signature = Signature;
  Candidates[*Count].Core      = Core;
  Candidates[*Count].Route     = Route;
  (*Count)++;
  return TRUE;
}

STATIC
BOOLEAN
VtxScanValid (
  IN CONST UINT8             *File,
  IN CONST VTX_SCAN_CANDIDATE *Candidate
  )
{
  UINT32  Index;

  if (Candidate->Core == VTX_CORE_AMI95) {
    VTX_AMI_PART  Parts[VTX_MAX_PARTS];
    UINT32        PartCount;

    if (!VtxAmiPartWalk (File + Candidate->Start, Candidate->Size,
                         Parts, VTX_MAX_PARTS, &PartCount))
    {
      return FALSE;
    }
    return (BOOLEAN)(PartCount != 0);
  }

  if (Candidate->Core == VTX_CORE_PHOENIX_AWARD_600PG) {
    VTX_AWARD_MEMBER  Members[64];
    UINT32            MemberCount;
    UINT32            TableOffset;
    BOOLEAN           HaveSystemBios;

    if (!AwardIsAward (File + Candidate->Start, Candidate->Size)) {
      return FALSE;
    }
    if (!AwardWalkMembers (File + Candidate->Start, Candidate->Size, Members, 64,
                           &MemberCount, &TableOffset))
    {
      return FALSE;
    }
    if (MemberCount == 0) {
      return FALSE;
    }
    HaveSystemBios = FALSE;
    for (Index = 0; Index < MemberCount; Index++) {
      if (Members[Index].TypeId == 0x5000) {
        HaveSystemBios = TRUE;
        break;
      }
    }
    return HaveSystemBios;
  }

  if (Candidate->Core == VTX_CORE_PHOENIX_TRUSTEDCORE) {
    return TcDetect (File + Candidate->Start, Candidate->Size);
  }
  return FALSE;
}

STATIC
VOID
VtxScanSort (
  IN OUT VTX_SCAN_CANDIDATE  *Candidates,
  IN UINT32                  Count
  )
{
  UINT32             Index;
  UINT32             Other;
  VTX_SCAN_CANDIDATE Swap;

  for (Index = 1; Index < Count; Index++) {
    Swap = Candidates[Index];
    Other = Index;
    while (Other != 0) {
      //
      // Earliest end first; on the same end, the larger region wins, so a
      // real 1 MiB image is not replaced by a 512 KiB suffix that happens to
      // carry the same end marker.
      //
      if ((Candidates[Other - 1].End < Swap.End) ||
          ((Candidates[Other - 1].End == Swap.End) &&
           (Candidates[Other - 1].Size >= Swap.Size)))
      {
        break;
      }
      Candidates[Other] = Candidates[Other - 1];
      Other--;
    }
    Candidates[Other] = Swap;
  }
}

UINT32
VtxRomScan (
  IN  CONST UINT8     *File,
  IN  UINT32          FileSize,
  OUT VTX_ROM_REGION  *Regions,
  IN  UINT32          Capacity
  )
{
  VTX_SCAN_CANDIDATE  Candidates[VTX_SCAN_CANDIDATES];
  VTX_SCAN_CANDIDATE  Valid[VTX_SCAN_CANDIDATES];
  UINT32              CandidateCount;
  UINT32              ValidCount;
  UINT32              RegionCount;
  UINT32              At;
  UINT32              Header;
  UINT32              Size;
  UINT32              Start;
  UINT32              End;
  UINT32              Index;
  UINT32              Sum;
  UINT32              LastEnd;

  if ((File == NULL) || (Regions == NULL) || (Capacity == 0) ||
      (FileSize < 0x10000u))
  {
    return 0;
  }
  CandidateCount = 0;
  ValidCount     = 0;
  RegionCount    = 0;

  //
  // AMIBIOSC headers.  The image occupies a flash size class and the header
  // sits inside it, so the candidate start is the size-class boundary at or
  // below the header.  Trying every class is what keeps a 4 MiB image whole:
  // its ABC header at 0x3CFFEA belongs to [0, 4 MiB), and the 1 MiB window
  // that also contains it is rejected by the part-chain walk.
  //
  At = 0;
  for (;;) {
    UINT32  VersionByte;

    At = VtxFind (File, FileSize, (CONST UINT8 *)"AMIBIOSC", 8, At, FileSize);
    if (At == VTX_OFFSET_NONE) {
      break;
    }
    if ((At + 0x18) <= FileSize) {
      for (VersionByte = 0; VersionByte < 4; VersionByte++) {
        if (!VtxIsPrint (File[At + 8 + VersionByte])) {
          break;
        }
      }
      if ((VersionByte == 4) ||
          ((File[At + 8] == 'A') && (File[At + 9] == 'M') && (File[At + 10] == 'I')))
      {
        for (Size = 0x10000u; Size <= 0x1000000u; Size <<= 1) {
          Start = At & ~(Size - 1u);
          if ((Start + Size) <= FileSize) {
            VtxScanAdd (Candidates, &CandidateCount, VTX_SCAN_CANDIDATES,
                        Start, Size, At, VTX_CORE_AMI95, "AMIBIOSC header");
          }
        }
      }
    }
    At++;
  }

  //
  // Award end markers.  The marker is at end-11, so it states the end of the
  // image; the size class then gives the start.  This is how an Award image
  // embedded in a multi-core file is bounded without a file name.
  //
  At = 0;
  for (;;) {
    At = VtxFind (File, FileSize, (CONST UINT8 *)"*MRB*", 5, At, FileSize);
    if (At == VTX_OFFSET_NONE) {
      break;
    }
    if ((At + 11) <= FileSize) {
      End = At + 11;
      for (Size = 0x10000u; Size <= 0x1000000u; Size <<= 1) {
        if ((End >= Size) && ((End % Size) == 0)) {
          Start = End - Size;
          VtxScanAdd (Candidates, &CandidateCount, VTX_SCAN_CANDIDATES,
                      Start, Size, At, VTX_CORE_PHOENIX_AWARD_600PG,
                      "Award *MRB* marker");
        }
      }
    }
    At++;
  }

  //
  // Award member tables.  A valid LHA header is a second signature for the
  // same core; it is used to bound the region when several end markers exist.
  // Every table candidate is still validated by AwardIsAward, so a stray
  // `-lh5-` stream can never become a verdict.
  //
  At = 0;
  for (;;) {
    At = VtxFind (File, FileSize, (CONST UINT8 *)"-lh5-", 5, At, FileSize);
    if (At == VTX_OFFSET_NONE) {
      break;
    }
    if (At >= 2) {
      Header = At - 2;
      if (((Header + 24) <= FileSize) && (File[Header] >= 24)) {
        UINT32  HSize;

        HSize = File[Header];
        if ((Header + 2 + HSize) <= FileSize) {
          Sum = 0;
          for (Index = 0; Index < HSize; Index++) {
            Sum += File[Header + 2 + Index];
          }
          if ((Sum & 0xFFu) == File[Header + 1]) {
            for (Size = 0x10000u; Size <= 0x1000000u; Size <<= 1) {
              Start = Header & ~(Size - 1u);
              if ((Start + Size) <= FileSize) {
                VtxScanAdd (Candidates, &CandidateCount, VTX_SCAN_CANDIDATES,
                            Start, Size, Header, VTX_CORE_PHOENIX_AWARD_600PG,
                            "Award -lh5- member table");
              }
            }
          }
        }
      }
    }
    At++;
  }

  //
  // TrustedCore BCPSEGMENT/BCPSYS.  The BCPSYS block is in the image's top
  // 64 KiB, so only a size class whose top 64 KiB contains it can be the
  // flash image; the module chain is then walked by TcDetect and rejects the
  // smaller classes whose relative module offsets do not fit.
  //
  At = 0;
  for (;;) {
    At = VtxFind (File, FileSize, (CONST UINT8 *)"BCPSYS", 6, At, FileSize);
    if (At == VTX_OFFSET_NONE) {
      break;
    }
    for (Size = 0x10000u; Size <= 0x1000000u; Size <<= 1) {
      Start = At & ~(Size - 1u);
      if (((Start + Size) <= FileSize) && ((At - Start) >= (Size - 0x10000u))) {
        VtxScanAdd (Candidates, &CandidateCount, VTX_SCAN_CANDIDATES,
                    Start, Size, At, VTX_CORE_PHOENIX_TRUSTEDCORE,
                    "BCPSYS structure");
      }
    }
    At++;
  }

  for (Index = 0; Index < CandidateCount; Index++) {
    if (VtxScanValid (File, &Candidates[Index])) {
      Valid[ValidCount++] = Candidates[Index];
    }
  }
  if (ValidCount == 0) {
    return 0;
  }

  //
  // Pick the largest number of non-overlapping cores (classic interval
  // scheduling: earliest end first).  A 2 MiB file carrying two 1 MiB images
  // therefore yields two regions, not one region with a stale first half.
  //
  VtxScanSort (Valid, ValidCount);
  LastEnd = 0;
  for (Index = 0; (Index < ValidCount) && (RegionCount < Capacity); Index++) {
    if ((RegionCount != 0) && (Valid[Index].Start < LastEnd)) {
      continue;
    }
    Regions[RegionCount].Offset    = Valid[Index].Start;
    Regions[RegionCount].Size      = Valid[Index].Size;
    Regions[RegionCount].Core      = Valid[Index].Core;
    Regions[RegionCount].Signature = Valid[Index].Signature;
    Regions[RegionCount].Route     = Valid[Index].Route;
    RegionCount++;
    LastEnd = Valid[Index].End;
  }

  //
  // Return them in file order, which is what a caller prints.
  //
  for (Index = 1; Index < RegionCount; Index++) {
    VTX_ROM_REGION  Swap;

    Start = Index;
    while ((Start != 0) && (Regions[Start - 1].Offset > Regions[Start].Offset)) {
      Swap = Regions[Start];
      Regions[Start] = Regions[Start - 1];
      Regions[Start - 1] = Swap;
      Start--;
    }
  }
  return RegionCount;
}
