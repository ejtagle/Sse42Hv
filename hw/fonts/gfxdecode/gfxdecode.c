/** @file
  Decoder for the GfxPack compressed bitmap/font format.  See gfxdecode.h.

  The container and the run encoding are specified in docs/FORMAT_gfxpack.md;
  the encoder is hw/fonts/src/gfxpack (originally the author's "bmp_import").
  This file is the only decoder in the tree: the boot manager links it for its
  graphics mode and the host reference decoder of hw/fonts/demo links the same
  source, so the round-trip test exercises the firmware's own code.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "gfxdecode.h"

/**
  Zero a block.  Spelled here instead of calling BaseMemoryLib's SetMem so the
  file stays freestanding: the host reference decoder of hw/fonts/demo links
  this exact source with no firmware library behind it.
**/
STATIC
VOID
FontZero (
  OUT VOID   *Buffer,
  IN  UINT32  Size
  )
{
  UINT8  *Bytes;
  UINT32  Index;

  Bytes = (UINT8 *)Buffer;
  for (Index = 0; Index < Size; Index++) {
    Bytes[Index] = 0;
  }
}

//
// Container layout (all multi-byte fields little endian, no alignment):
//
//   [0]      flags:  b7 antialiased (unsupported here), b6 proportional,
//                    b5..b0 fixed cell width (0 when proportional)
//   [1]      height      [2] ascent
//   [3]      first char  [4] last char
//   [5..]    group offsets: 2 bytes each, ((last-first)>>4) of them; entry g
//            is the glyph-stream offset of character first+16*(g+1)
//   [...]    glyph stream: per glyph [advance][len][bitmap]
//   bitmap:  [w-1|h-1 packed][offx|offy packed][column RLE stream]
//
#define GFX_FONT_HEADER_BYTES  5u
#define GFX_FONT_AA_FLAG       0x80u
#define GFX_FONT_PROP_FLAG     0x40u
#define GFX_FONT_REAL_LEN      0xFFu
#define GFX_FONT_LEN_BIAS      255u

/**
  Read one glyph record header: the per-glyph advance and the bitmap length.

  @param[in]  Font     Parsed font.
  @param[in]  Pos      Offset of the glyph record.
  @param[out] Advance  Per-glyph advance in font pixels.
  @param[out] DataPos  Offset of the packed bitmap.
  @param[out] Length   Length of the packed bitmap in bytes.
  @param[out] Next     Offset of the following glyph record.

  @retval TRUE  The record header is inside the blob.
  @retval FALSE Truncated or a bitmap that runs past the end.
**/
STATIC
BOOLEAN
FontGlyphRecord (
  IN  CONST GFX_FONT  *Font,
  IN  UINT32               Pos,
  OUT UINT8                *Advance,
  OUT UINT32               *DataPos,
  OUT UINT32               *Length,
  OUT UINT32               *Next
  )
{
  CONST UINT8  *Blob;
  UINT32       Length32;

  Blob = Font->Blob;

  if (Pos >= Font->Size) {
    return FALSE;
  }

  *Advance = Blob[Pos++];

  if (Pos >= Font->Size) {
    return FALSE;
  }

  Length32 = Blob[Pos++];
  if (Length32 == GFX_FONT_REAL_LEN) {
    if ((Pos + 2) > Font->Size) {
      return FALSE;
    }

    Length32 = GFX_FONT_LEN_BIAS +
               (UINT32)Blob[Pos] +
               ((UINT32)Blob[Pos + 1] << 8);
    Pos += 2;
  }

  if ((Length32 > (Font->Size - Pos))) {
    return FALSE;
  }

  *DataPos = Pos;
  *Length  = Length32;
  *Next    = Pos + Length32;
  return TRUE;
}

/**
  Decode the packed bitmap of one glyph: bounding box, offsets, then a column
  RLE stream.  The encoder stores the box as a 4-bit (w-1) and (h-1); a value
  of 15 means "larger", followed by the excess, so the decoder must read the
  same escape the writer emits rather than recomputing a size.
**/
STATIC
BOOLEAN
FontDecodeBitmap (
  IN  CONST UINT8     *Data,
  IN  UINT32           Length,
  OUT GFX_GLYPH   *Glyph
  )
{
  UINT32  Pos;
  UINT32  W;
  UINT32  H;
  UINT32  OffsetX;
  UINT32  OffsetY;
  UINT32  Columns;
  UINT32  Column;
  UINT32  Stride;
  UINT8   Byte;
  UINT8   Rows[GFX_FONT_MAX_HEIGHT];

  Pos = 0;

  //
  // Bounding box.
  //
  if (Pos >= Length) {
    return FALSE;
  }

  Byte = Data[Pos++];
  W    = (Byte >> 4) + 1u;
  H    = (Byte & 0x0Fu) + 1u;

  if (W == 16u) {
    if (Pos >= Length) {
      return FALSE;
    }

    W += Data[Pos++];
    if (W == 271u) {
      if (Pos >= Length) {
        return FALSE;
      }

      W += Data[Pos++];
    }
  }

  if (H == 16u) {
    if (Pos >= Length) {
      return FALSE;
    }

    H += Data[Pos++];
  }

  //
  // Placement of the box: X from the pen, Y from the top of the cell.
  //
  if (Pos >= Length) {
    return FALSE;
  }

  Byte = Data[Pos++];
  OffsetX = (Byte >> 4);
  OffsetY = (Byte & 0x0Fu);

  if (OffsetX == 15u) {
    if (Pos >= Length) {
      return FALSE;
    }

    OffsetX += Data[Pos++];
    if (OffsetX == 270u) {
      if (Pos >= Length) {
        return FALSE;
      }

      OffsetX += Data[Pos++];
    }
  }

  if (OffsetY == 15u) {
    if (Pos >= Length) {
      return FALSE;
    }

    OffsetY += Data[Pos++];
  }

  if ((W == 0) || (H == 0) ||
      (W > GFX_FONT_MAX_WIDTH) || (H > GFX_FONT_MAX_HEIGHT) ||
      (OffsetX > 255u) || (OffsetY > 255u)) {
    return FALSE;
  }

  Stride = (W + 7u) / 8u;
  FontZero (Glyph->Bits, sizeof (Glyph->Bits));

  Columns = (W + 7u) / 8u;
  for (Column = 0; Column < Columns; Column++) {
    UINT32  RowsLeft;
    UINT32  Y;
    UINT32  Count;
    UINT8   Value;

    RowsLeft = H;
    Y        = 0;

    while (RowsLeft != 0) {
      //
      // Command byte: 0vvvvvvv verbatim, 10vvvvvv repeat next byte,
      // 110vvvvv repeat 0x00, 111vvvvv repeat 0xFF.
      //
      if (Pos >= Length) {
        return FALSE;
      }

      Byte = Data[Pos++];

      if ((Byte & 0x80u) == 0) {
        Count = 1u + (Byte & 0x7Fu);
        if ((Count > RowsLeft) || (Count > (Length - Pos))) {
          return FALSE;
        }

        for (; Count != 0; Count--) {
          Rows[Y++] = Data[Pos++];
          RowsLeft--;
        }
      } else if ((Byte & 0x40u) == 0) {
        Count = 1u + (Byte & 0x3Fu);
        if ((Count > RowsLeft) || (Pos >= Length)) {
          return FALSE;
        }

        Value = Data[Pos++];
        for (; Count != 0; Count--) {
          Rows[Y++] = Value;
          RowsLeft--;
        }
      } else {
        Count = 1u + (Byte & 0x1Fu);
        if (Count > RowsLeft) {
          return FALSE;
        }

        Value = ((Byte & 0x20u) != 0) ? 0xFFu : 0x00u;
        for (; Count != 0; Count--) {
          Rows[Y++] = Value;
          RowsLeft--;
        }
      }
    }

    for (Y = 0; Y < H; Y++) {
      UINT32  X;

      if (Rows[Y] == 0) {
        continue;
      }

      for (X = 0; X < 8u; X++) {
        if ((Column * 8u + X) >= W) {
          break;
        }

        if ((Rows[Y] & (UINT8)(0x80u >> X)) != 0) {
          Glyph->Bits[Y * Stride + (Column * 8u + X) / 8u] |=
            (UINT8)(0x80u >> ((Column * 8u + X) & 7u));
        }
      }
    }
  }

  Glyph->Width   = (UINT8)W;
  Glyph->Height  = (UINT8)H;
  Glyph->OffsetX = (UINT8)OffsetX;
  Glyph->OffsetY = (UINT8)OffsetY;
  return TRUE;
}

/**
  Does every glyph record carry the same advance?

  A proportional face packed from a fixed-pitch source keeps one advance byte
  per glyph, but the source only had a cell width to give: every byte is the
  same (the ISO .FON stores 6 for all 224 glyphs).  That is detected here and
  reported as GFX_FONT.NominalAdvance so GfxFontAdvancePixels() can fall back
  to the glyph's own bitmap width instead of advancing by the nominal cell.

  @param[in]  Font     Parsed font.
  @param[out] Same     TRUE when every glyph record has the same advance.

  @retval TRUE   The whole glyph stream was walkable.
  @retval FALSE  A record ran past the blob.
**/
STATIC
BOOLEAN
FontAdvancesAreNominal (
  IN  CONST GFX_FONT  *Font,
  OUT BOOLEAN         *Same
  )
{
  UINT8    Advance;
  UINT8    Reference;
  UINT32   Pos;
  UINT32   DataPos;
  UINT32   Length;
  UINT32   Next;
  UINT32   Ch;
  BOOLEAN  Have;

  Pos       = Font->GlyphTable;
  Reference = 0;
  Have      = FALSE;

  for (Ch = Font->FirstChar; Ch <= Font->LastChar; Ch++) {
    if (!FontGlyphRecord (Font, Pos, &Advance, &DataPos, &Length, &Next)) {
      return FALSE;
    }

    if (!Have) {
      Reference = Advance;
      Have      = TRUE;
    } else if (Advance != Reference) {
      *Same = FALSE;
      return TRUE;
    }

    Pos = Next;
  }

  *Same = Have;
  return TRUE;
}

BOOLEAN
GfxFontParse (
  OUT GFX_FONT     *Font,
  IN  CONST UINT8      *Blob,
  IN  UINT32            Size
  )
{
  UINT32   Groups;
  UINT32   HeaderBytes;
  BOOLEAN  AllSame;

  if (Font == NULL) {
    return FALSE;
  }

  FontZero (Font, sizeof (*Font));

  if ((Blob == NULL) || (Size < GFX_FONT_HEADER_BYTES)) {
    return FALSE;
  }

  if ((Blob[0] & GFX_FONT_AA_FLAG) != 0) {
    //
    // The antialiased container (RLGR-coded pixels, per-row predictors) is a
    // different format; refuse it instead of decoding nonsense.
    //
    return FALSE;
  }

  if (Blob[4] < Blob[3]) {
    return FALSE;
  }

  Groups      = (UINT32)(Blob[4] - Blob[3]) >> 4;
  HeaderBytes = GFX_FONT_HEADER_BYTES + 2u * Groups;
  if (HeaderBytes > Size) {
    return FALSE;
  }

  Font->Blob         = Blob;
  Font->Size         = Size;
  Font->FirstChar    = Blob[3];
  Font->LastChar     = Blob[4];
  Font->Height       = Blob[1];
  Font->Ascent       = Blob[2];
  Font->FixedAdvance = (UINT8)(Blob[0] & 0x3Fu);
  Font->Proportional = (BOOLEAN)(((Blob[0] & GFX_FONT_PROP_FLAG) != 0) ||
                                 (Font->FixedAdvance == 0));
  Font->GlyphTable   = HeaderBytes;

  if ((Font->Height == 0) || (Font->Ascent > Font->Height) ||
      (Font->GlyphTable >= Size)) {
    FontZero (Font, sizeof (*Font));
    return FALSE;
  }

  //
  // Walk the whole glyph stream once.  This both validates it (every record
  // must be inside the blob) and classifies a "proportional" face whose
  // advances are all the same as a nominal-cell face; see the function's
  // comment and GfxFontAdvancePixels().
  //
  if (!FontAdvancesAreNominal (Font, &AllSame)) {
    FontZero (Font, sizeof (*Font));
    return FALSE;
  }

  Font->NominalAdvance = (BOOLEAN)(Font->Proportional && AllSame);

  return TRUE;
}

BOOLEAN
GfxFontGlyph (
  IN  CONST GFX_FONT   *Font,
  IN  UINT8                 Ch,
  OUT GFX_GLYPH        *Glyph
  )
{
  UINT32       Rel;
  UINT32       Group;
  UINT32       Pos;
  UINT32       Skip;
  UINT8        Advance;
  UINT32       DataPos;
  UINT32       Length;
  UINT32       Next;

  if ((Font == NULL) || (Font->Blob == NULL) || (Glyph == NULL)) {
    return FALSE;
  }

  if ((Ch < Font->FirstChar) || (Ch > Font->LastChar)) {
    return FALSE;
  }

  Rel   = (UINT32)(Ch - Font->FirstChar);
  Group = Rel >> 4;
  Pos   = Font->GlyphTable;

  if (Group != 0) {
    UINT32  Entry;

    Entry = GFX_FONT_HEADER_BYTES + 2u * (Group - 1u);
    if ((Entry + 2u) > Font->Size) {
      return FALSE;
    }

    Pos += (UINT32)Font->Blob[Entry] + ((UINT32)Font->Blob[Entry + 1u] << 8);
  }

  //
  // Skip the glyphs of the group before the one asked for.  The per-glyph
  // length byte makes this O(1) per glyph instead of a re-parse of every
  // bitmap; that is why the container carries it.
  //
  for (Skip = 0; Skip < (Rel & 0x0Fu); Skip++) {
    if (!FontGlyphRecord (Font, Pos, &Advance, &DataPos, &Length, &Next)) {
      return FALSE;
    }

    Pos = Next;
  }

  if (!FontGlyphRecord (Font, Pos, &Advance, &DataPos, &Length, &Next)) {
    return FALSE;
  }

  Glyph->Advance = Advance;
  if (!FontDecodeBitmap (Font->Blob + DataPos, Length, Glyph)) {
    return FALSE;
  }

  //
  // Advance is reported exactly as the blob stores it: this is a format
  // reader, not a layout engine.  A fixed-pitch face advances by
  // Font->FixedAdvance and a proportional face by Glyph->Advance (a blank
  // glyph whose stored advance is 0 gets one pixel from the renderer); the
  // rules live in the renderer, where a change cannot silently alter the
  // round-trip result.
  //
  return TRUE;
}

BOOLEAN
GfxFontPixel (
  IN CONST GFX_GLYPH  *Glyph,
  IN UINT32                X,
  IN UINT32                Y
  )
{
  UINT32  Stride;

  if ((Glyph == NULL) || (X >= Glyph->Width) || (Y >= Glyph->Height)) {
    return FALSE;
  }

  Stride = (Glyph->Width + 7u) / 8u;
  return (BOOLEAN)((Glyph->Bits[Y * Stride + (X >> 3)] &
                    (UINT8)(0x80u >> (X & 7u))) != 0);
}

/**
  Is the decoded bitmap empty?

  The container's canonical blank is a 1x1 zero box (space), but a face may
  also contain other all-zero glyphs; the pitch rule cares about "no ink", not
  about the box size.
**/
STATIC
BOOLEAN
FontGlyphIsBlank (
  IN CONST GFX_GLYPH  *Glyph
  )
{
  UINT32  Stride;
  UINT32  Index;

  Stride = (Glyph->Width + 7u) / 8u;
  for (Index = 0; Index < Stride * Glyph->Height; Index++) {
    if (Glyph->Bits[Index] != 0) {
      return FALSE;
    }
  }

  return TRUE;
}

UINT32
GfxFontAdvancePixels (
  IN CONST GFX_FONT   *Font,
  IN CONST GFX_GLYPH  *Glyph
  )
{
  if ((Font == NULL) || (Glyph == NULL)) {
    return 0;
  }

  if (!Font->Proportional) {
    return Font->FixedAdvance;
  }

  if (Glyph->Advance == 0) {
    if (FontGlyphIsBlank (Glyph)) {
      //
      // A blank glyph with no stored pitch (the u8glib Marlin space): a word
      // space is about half a cell.  Returning Width + 1 here (2 px) is what
      // collapsed the spaces between words in the captured screen.
      //
      return ((UINT32)Font->Height + 1u) / 2u;
    }

    return (UINT32)Glyph->Width + 1u;
  }

  if (Font->NominalAdvance) {
    //
    // The stored byte is the same nominal cell for every glyph (a fixed-pitch
    // source packed with the proportional flag).  A blank glyph - the ISO
    // space - keeps that cell width: the byte is exactly the space width.  A
    // visible glyph advances by its own bitmap width + 1, the per-glyph metric
    // that makes "iiii" narrower than "WWWW".
    //
    if (FontGlyphIsBlank (Glyph)) {
      return Glyph->Advance;
    }

    return (UINT32)Glyph->Width + 1u;
  }

  return Glyph->Advance;
}

UINT32
GfxFontHash (
  IN CONST GFX_FONT  *Font,
  IN UINT32               Seed
  )
{
  GFX_GLYPH  Glyph;
  UINT32         Hash;
  UINT32         Ch;
  UINT32         Index;
  UINT32         Stride;

  if ((Font == NULL) || (Font->Blob == NULL)) {
    return Seed;
  }

  Hash = Seed;

#define GFX_FONT_HASH_BYTE(b) \
  do { Hash ^= (UINT32)(b); Hash *= 16777619u; } while (0)

  for (Ch = Font->FirstChar; Ch <= Font->LastChar; Ch++) {
    if (!GfxFontGlyph (Font, (UINT8)Ch, &Glyph)) {
      GFX_FONT_HASH_BYTE (0xFFu);
      continue;
    }

    GFX_FONT_HASH_BYTE (Glyph.Advance);
    GFX_FONT_HASH_BYTE (Glyph.Width);
    GFX_FONT_HASH_BYTE (Glyph.Height);
    GFX_FONT_HASH_BYTE (Glyph.OffsetX);
    GFX_FONT_HASH_BYTE (Glyph.OffsetY);

    Stride = (Glyph.Width + 7u) / 8u;
    for (Index = 0; Index < Stride * Glyph.Height; Index++) {
      GFX_FONT_HASH_BYTE (Glyph.Bits[Index]);
    }
  }

#undef GFX_FONT_HASH_BYTE

  return Hash;
}
