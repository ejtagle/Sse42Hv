/** @file
  Decoder for the GfxPack compressed bitmap/font format.

  This is the freestanding C port of the decompressor in the author's
  bmp_import tool - renamed gfxpack in this tree because it imports, compresses
  and packs (see hw/fonts/gfxpack and docs/FORMAT_gfxpack.md).

  ONE decoder: this file is compiled into the boot manager's graphics path and
  into the host reference decoder of hw/fonts/gfxunpack-demo.  The round-trip
  test therefore exercises the firmware's own code, not a second
  implementation of the format written to agree with it.

  Design rules:
    * no libc, no allocation, no floating point, no 64-bit division: every
      read is bounds-checked against the blob size and every write against the
      caller's glyph buffer, so a corrupt or truncated blob fails closed;
    * the blob is CONST data: nothing is decompressed into a RAM font image
      (the firmware has no room for 224 glyph bitmaps per face);
    * only the 1-bit ("monochrome") container is supported.  The antialiased
      container (header bit 7, RLGR-coded pixels) is a different format and is
      rejected, not misparsed.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef GFX_DECODE_H_
#define GFX_DECODE_H_

#if defined (GFX_HOST_BUILD)
#include "Sse42HvHostTypes.h"
#else
#include <Uefi.h>
#endif

//
// Bound of one decoded glyph.  The container can describe up to 271x271; a
// caller that wants to detect "too big for this build" gets FALSE from
// GfxFontGlyph rather than a truncated bitmap, so the bound is the largest
// glyph of the faces this build actually ships.
//
// The boot menu's title face is helvB24 (cell 35: ascent 28, descent 7); its
// widest printable glyph is '@' (29 px) and its tallest is 'j' (32 px).  The
// previous value (32x24) was sized for the 6x10/6x9 ISO and Marlin faces and
// silently rejected every helvB24 glyph taller than 24 px - which is nearly all
// of them - so the runtime KAT and the decoder both need this bound.
//
#define GFX_FONT_MAX_WIDTH   32u
#define GFX_FONT_MAX_HEIGHT  40u
#define GFX_FONT_MAX_BYTES   (((GFX_FONT_MAX_WIDTH + 7u) / 8u) * GFX_FONT_MAX_HEIGHT)

//
// A parsed font header.  Filled in by GfxFontParse(); never mutated
// afterwards, so one instance can be shared by every caller.
//
typedef struct {
  CONST UINT8  *Blob;
  UINT32       Size;
  UINT8        FirstChar;      ///< first character code in the glyph stream
  UINT8        LastChar;       ///< last character code (inclusive)
  UINT8        Height;         ///< line height the face was designed for
  UINT8        Ascent;         ///< baseline, in pixels below the top of the cell
  UINT8        FixedAdvance;   ///< cell advance when the face is fixed pitch
  BOOLEAN      Proportional;   ///< TRUE: every glyph carries its own advance
  BOOLEAN      NominalAdvance; ///< proportional, but all stored advances are
                               ///< the same value: the source was a
                               ///< fixed-pitch face and that value is the
                               ///< nominal cell, not a per-glyph advance
  UINT32       GlyphTable;     ///< blob offset of the first glyph record
} GFX_FONT;

//
// One decoded glyph: its bounding box, where that box sits relative to the pen
// (OffsetX) and to the baseline (OffsetY, counted from the top of the cell),
// its advance, and the 1-bit coverage bitmap (row major, MSB first, one row
// padded to a whole byte).
//
typedef struct {
  UINT8  Advance;
  UINT8  Width;
  UINT8  Height;
  UINT8  OffsetX;
  UINT8  OffsetY;
  UINT8  Bits[GFX_FONT_MAX_BYTES];
} GFX_GLYPH;

/**
  Parse and validate a font container.

  @param[out] Font  Receives the parsed header.  Zeroed when the call fails.
  @param[in]  Blob  The compressed font, as committed in hw/fonts/data.
  @param[in]  Size  Its size in bytes.

  @retval TRUE   The container is well formed and decodable by this module.
  @retval FALSE  Truncated, inconsistent, or the antialiased container this
                 build does not implement.
**/
BOOLEAN
GfxFontParse (
  OUT GFX_FONT     *Font,
  IN  CONST UINT8  *Blob,
  IN  UINT32        Size
  );

/**
  Decode one character.

  @param[in]  Font   A font parsed by GfxFontParse().
  @param[in]  Ch     Character code (0x20..0xFF for the supplied faces).
  @param[out] Glyph  Receives the glyph; unchanged on failure.

  @retval TRUE   Glyph decoded; Glyph is valid.
  @retval FALSE  Ch outside the face, or a glyph record that runs past the
                 blob, or a bounding box larger than GFX_FONT_MAX_*.
**/
BOOLEAN
GfxFontGlyph (
  IN  CONST GFX_FONT  *Font,
  IN  UINT8            Ch,
  OUT GFX_GLYPH       *Glyph
  );

/**
  Test one pixel of a decoded glyph.

  @retval TRUE when the pixel is part of the glyph.
**/
BOOLEAN
GfxFontPixel (
  IN CONST GFX_GLYPH  *Glyph,
  IN UINT32            X,
  IN UINT32            Y
  );

/**
  The face's pitch rule: how far the pen moves after drawing Glyph.

  This is the format's advance semantics, in one place so the boot menu and the
  host tests cannot disagree:

    * a fixed-pitch face advances by Font->FixedAdvance and ignores the
      per-glyph byte (the Marlin fixed face stores 1..6 there, and must not use
      it);
    * a proportional face with real per-glyph advances (Font->NominalAdvance
      FALSE) advances by Glyph->Advance, the byte the container carries;
    * a proportional face whose stored advances are all the same
      (Font->NominalAdvance TRUE) came from a fixed-pitch source whose advance
      byte is the nominal cell width - the ISO .FON stores 6 for all 224
      glyphs.  A *visible* glyph on such a face advances by Glyph->Width + 1,
      the only per-glyph proportional metric the container carries (without
      this, "iiii" and "WWWW" get the same pen advance and the screen is
      monospaced again); a *blank* glyph keeps the stored cell width, because
      that byte is exactly the space width;
    * a proportional blank glyph with no stored advance (the u8glib Marlin
      space stores 0) advances by half the cell height - a word space - rather
      than Width + 1, which would collapse the spaces between words.

  The result is in font pixels; the caller applies its own 16.16 scale.  This
  is a layout rule, not a format rule: GfxFontGlyph() still reports the stored
  advance verbatim, and GfxFontHash() covers that stored value, so this
  function cannot change a font's KAT hash.

  @return The pen advance in font pixels (0 for a NULL Font/Glyph).
**/
UINT32
GfxFontAdvancePixels (
  IN CONST GFX_FONT   *Font,
  IN CONST GFX_GLYPH  *Glyph
  );

/**
  Order-independent 32-bit hash of every decoded glyph of a face.

  Covers the advance, the bounding box, the offsets and every bitmap byte, so
  any change to the committed blob - or a decoder regression - changes the
  value.  The boot manager compares it against the constant the host reference
  decoder printed (hw/fonts/gfxunpack-demo), which is the runtime KAT.

  @return FNV-1a hash over the canonical glyph serialisation, seeded with
          Seed (pass 2166136261 for a plain hash).
**/
UINT32
GfxFontHash (
  IN CONST GFX_FONT  *Font,
  IN UINT32           Seed
  );

#endif // GFX_DECODE_H_
