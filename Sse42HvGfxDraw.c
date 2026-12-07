/** @file
  Shared linear-framebuffer drawing primitives.  See Sse42HvGfxDraw.h.

  The rectangle/glyph/colour code here is the original panic-screen blitter,
  moved out of Sse42HvGfxPanic.c unchanged so the boot manager can paint the
  same way without a second copy.  The panic screen's own layout (80x25
  centred, red border) stays in Sse42HvGfxPanic.c.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include "Sse42HvGfxDraw.h"
#include "Sse42HvGfxFont.h"

//
// Validation bands shared by the GOP and VBE discovery code.  Base must be an
// aligned linear framebuffer above 1 MiB: a text-mode 0xB8000 base is not a
// linear pixel buffer, and neither is the low RAM a stale descriptor can name.
//
#define SSE42HV_GFX_MIN_WIDTH   320u
#define SSE42HV_GFX_MAX_WIDTH   8192u
#define SSE42HV_GFX_MIN_HEIGHT  200u
#define SSE42HV_GFX_MAX_HEIGHT  8192u
#define SSE42HV_GFX_MAX_STRIDE  16384u
#define SSE42HV_GFX_MIN_LFB     0x100000u

UINT32
Sse42HvGfxMin32 (
  IN UINT32  A,
  IN UINT32  B
  )
{
  return (A < B) ? A : B;
}

UINT32
Sse42HvGfxAlignUp (
  IN UINT32  Value,
  IN UINT32  Alignment
  )
{
  return (Value + Alignment - 1) & ~(Alignment - 1);
}

UINTN
Sse42HvGfxCharIndex (
  IN CHAR8  Ch
  )
{
  UINT8  C;

  C = (UINT8)Ch;
  if ((C < SSE42HV_FONT_FIRST_CHAR) || (C > SSE42HV_FONT_LAST_CHAR)) {
    return 0;
  }
  return (UINTN)(C - SSE42HV_FONT_FIRST_CHAR);
}

UINT32
Sse42HvGfxVgaColor (
  IN UINT8  Vga
  )
{
  STATIC CONST UINT8  Palette[16][3] = {
    {   0,   0,   0 }, // 0 black
    {   0,   0, 128 }, // 1 blue
    {   0, 128,   0 }, // 2 green
    {   0, 128, 128 }, // 3 cyan
    { 128,   0,   0 }, // 4 red
    { 128,   0, 128 }, // 5 magenta
    { 128, 128,   0 }, // 6 brown
    { 192, 192, 192 }, // 7 light grey
    { 128, 128, 128 }, // 8 dark grey
    {   0,   0, 255 }, // 9 light blue
    {   0, 255,   0 }, // A light green
    {   0, 255, 255 }, // B light cyan
    { 255,   0,   0 }, // C light red
    { 255,   0, 255 }, // D light magenta
    { 255, 255,   0 }, // E yellow
    { 255, 255, 255 }, // F white
  };

  return ((UINT32)Palette[Vga & 0xF][0] << 16) |
         ((UINT32)Palette[Vga & 0xF][1] << 8) |
         (UINT32)Palette[Vga & 0xF][2];
}

VOID
Sse42HvGfxSetMask (
  OUT UINT32  *Field,
  IN  UINT8    Size,
  IN  UINT8    Position
  )
{
  *Field = ((UINT32)Size << 24) | (UINT32)Position;
}

STATIC
UINT32
GfxMaskField (
  IN UINT32  Component,
  IN UINT32  Field
  )
{
  UINT32  Size;
  UINT32  Position;

  Size     = Field >> 24;
  Position = Field & 0xFF;
  if ((Size == 0) || (Size > 8) || (Position > 31)) {
    return 0;
  }
  return ((Component >> (8 - Size)) & ((1u << Size) - 1)) << Position;
}

UINT32
Sse42HvGfxPackColor (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  Rgb
  )
{
  UINT32  R;
  UINT32  G;
  UINT32  B;

  R = (Rgb >> 16) & 0xFF;
  G = (Rgb >> 8) & 0xFF;
  B = Rgb & 0xFF;

  switch (Mode->Format) {
    case SSE42HV_GFX_FMT_BGRX32:
      return (R << 16) | (G << 8) | B;
    case SSE42HV_GFX_FMT_RGBX32:
      return (B << 16) | (G << 8) | R;
    case SSE42HV_GFX_FMT_BGR24:
    case SSE42HV_GFX_FMT_RGB24:
      return (R << 16) | (G << 8) | B;
    case SSE42HV_GFX_FMT_RGB565:
      return ((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3);
    case SSE42HV_GFX_FMT_MASK16:
    case SSE42HV_GFX_FMT_MASK32:
      return GfxMaskField (R, Mode->RedMask) |
             GfxMaskField (G, Mode->GreenMask) |
             GfxMaskField (B, Mode->BlueMask);
    default:
      return 0;
  }
}

UINT32
Sse42HvGfxUnpackColor (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  Pixel
  )
{
  UINT32  R;
  UINT32  G;
  UINT32  B;

  if (Mode == NULL) {
    return 0;
  }

  switch (Mode->Format) {
    case SSE42HV_GFX_FMT_BGRX32:
      return Pixel & 0x00FFFFFFu;
    case SSE42HV_GFX_FMT_RGBX32:
      return ((Pixel & 0xFFu) << 16) | (Pixel & 0xFF00u) | ((Pixel >> 16) & 0xFFu);
    case SSE42HV_GFX_FMT_BGR24:
    case SSE42HV_GFX_FMT_RGB24:
      return Pixel & 0x00FFFFFFu;
    case SSE42HV_GFX_FMT_RGB565:
      R = (Pixel >> 11) & 0x1Fu;
      G = (Pixel >> 5) & 0x3Fu;
      B = Pixel & 0x1Fu;
      return (((R << 3) | (R >> 2)) << 16) |
             (((G << 2) | (G >> 4)) << 8) |
             ((B << 3) | (B >> 2));
    case SSE42HV_GFX_FMT_MASK16:
    case SSE42HV_GFX_FMT_MASK32:
      R = (((Pixel & (((1u << (Mode->RedMask >> 24)) - 1u) << (Mode->RedMask & 0xFF)))
            >> (Mode->RedMask & 0xFF)) << (8 - (Mode->RedMask >> 24))) & 0xFFu;
      G = (((Pixel & (((1u << (Mode->GreenMask >> 24)) - 1u) << (Mode->GreenMask & 0xFF)))
            >> (Mode->GreenMask & 0xFF)) << (8 - (Mode->GreenMask >> 24))) & 0xFFu;
      B = (((Pixel & (((1u << (Mode->BlueMask >> 24)) - 1u) << (Mode->BlueMask & 0xFF)))
            >> (Mode->BlueMask & 0xFF)) << (8 - (Mode->BlueMask >> 24))) & 0xFFu;
      return (R << 16) | (G << 8) | B;
    default:
      return 0;
  }
}

VOID
Sse42HvGfxBlendPixel (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Rgb,
  IN UINT32                  Alpha
  )
{
  UINT64  Offset;
  UINT8   *Pixel;
  UINT32  Stored;
  UINT32  Back;
  UINT32  Out;
  UINT32  Fore;

  if ((Mode == NULL) || (Mode->Base == 0) || (Alpha == 0) ||
      (X >= Mode->Width) || (Y >= Mode->Height)) {
    return;
  }

  if (Alpha >= 255) {
    Sse42HvGfxFillRect (Mode, X, Y, 1, 1, Sse42HvGfxPackColor (Mode, Rgb));
    return;
  }

  Offset = (UINT64)Y * Mode->Stride * Mode->BytesPerPixel +
           (UINT64)X * Mode->BytesPerPixel;
  Pixel  = (UINT8 *)(UINTN)(Mode->Base + Offset);

  switch (Mode->BytesPerPixel) {
    case 4:
      Stored = *(volatile UINT32 *)Pixel;
      break;
    case 3:
      if (Mode->Format == SSE42HV_GFX_FMT_RGB24) {
        Stored = ((UINT32)Pixel[0] << 16) | ((UINT32)Pixel[1] << 8) | Pixel[2];
      } else {
        Stored = ((UINT32)Pixel[2] << 16) | ((UINT32)Pixel[1] << 8) | Pixel[0];
      }

      break;
    case 2:
      Stored = *(volatile UINT16 *)Pixel;
      break;
    default:
      return;
  }

  Back = Sse42HvGfxUnpackColor (Mode, Stored);

  Out = 0;
  {
    UINT32  Shift;

    for (Shift = 16; Shift != 0; Shift -= 8) {
      Fore  = (Rgb >> Shift) & 0xFFu;
      Back  = (Back & ~(0xFFu << Shift)) |
              ((((Back >> Shift) & 0xFFu) * (255u - Alpha) +
                Fore * Alpha + 127u) / 255u) << Shift;
    }

    Fore  = Rgb & 0xFFu;
    Back  = (Back & ~0xFFu) |
            ((((Back & 0xFFu) * (255u - Alpha) + Fore * Alpha + 127u) / 255u));
  }

  Out = Sse42HvGfxPackColor (Mode, Back);
  if (Mode->BytesPerPixel == 2) {
    *(volatile UINT16 *)Pixel = (UINT16)Out;
  } else if (Mode->BytesPerPixel == 3) {
    if (Mode->Format == SSE42HV_GFX_FMT_RGB24) {
      Pixel[0] = (UINT8)((Out >> 16) & 0xFFu);
      Pixel[1] = (UINT8)((Out >> 8) & 0xFFu);
      Pixel[2] = (UINT8)(Out & 0xFFu);
    } else {
      Pixel[0] = (UINT8)(Out & 0xFFu);
      Pixel[1] = (UINT8)((Out >> 8) & 0xFFu);
      Pixel[2] = (UINT8)((Out >> 16) & 0xFFu);
    }
  } else {
    *(volatile UINT32 *)Pixel = Out;
  }
}

VOID
Sse42HvGfxFillRect (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Width,
  IN UINT32                  Height,
  IN UINT32                  Color
  )
{
  UINT32  Row;
  UINT32  Col;
  UINT32  X1;
  UINT32  Y1;
  UINT64  Offset;
  UINT8   *Base;
  UINT32  BytesPerPixel;

  if ((Mode == NULL) || (Width == 0) || (Height == 0) || (Mode->Base == 0)) {
    return;
  }
  X1 = Sse42HvGfxMin32 (X + Width, Mode->Width);
  Y1 = Sse42HvGfxMin32 (Y + Height, Mode->Height);
  if ((X >= X1) || (Y >= Y1)) {
    return;
  }
  BytesPerPixel = Mode->BytesPerPixel;

  for (Row = Y; Row < Y1; Row++) {
    Offset = (UINT64)Row * Mode->Stride * BytesPerPixel + (UINT64)X * BytesPerPixel;
    Base   = (UINT8 *)(UINTN)(Mode->Base + Offset);
    switch (BytesPerPixel) {
      case 4:
        for (Col = 0; Col < X1 - X; Col++) {
          ((volatile UINT32 *)Base)[Col] = Color;
        }
        break;
      case 3:
        for (Col = 0; Col < X1 - X; Col++) {
          if (Mode->Format == SSE42HV_GFX_FMT_RGB24) {
            Base[Col * 3 + 0] = (UINT8)(Color >> 16);
            Base[Col * 3 + 1] = (UINT8)(Color >> 8);
            Base[Col * 3 + 2] = (UINT8)Color;
          } else {
            Base[Col * 3 + 0] = (UINT8)Color;
            Base[Col * 3 + 1] = (UINT8)(Color >> 8);
            Base[Col * 3 + 2] = (UINT8)(Color >> 16);
          }
        }
        break;
      case 2:
        for (Col = 0; Col < X1 - X; Col++) {
          ((volatile UINT16 *)Base)[Col] = (UINT16)Color;
        }
        break;
      default:
        return;
    }
  }
}

VOID
Sse42HvGfxDrawGlyph (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Scale,
  IN UINTN                   Index,
  IN UINT32                  Foreground,
  IN UINT32                  Background
  )
{
  UINTN   Row;
  UINTN   Bit;
  UINT8   Bits;
  UINT32  Dx;
  UINT32  Dy;

  if ((Mode == NULL) || (Scale == 0) || (Index >= SSE42HV_FONT_CHAR_COUNT)) {
    return;
  }

  Sse42HvGfxFillRect (Mode, X, Y, 8 * Scale, 16 * Scale, Background);

  for (Row = 0; Row < SSE42HV_FONT_HEIGHT; Row++) {
    Bits = mSse42HvFont8x16[Index][Row];
    if (Bits == 0) {
      continue;
    }
    for (Bit = 0; Bit < SSE42HV_FONT_WIDTH; Bit++) {
      if ((Bits & (UINT8)(0x80u >> Bit)) == 0) {
        continue;
      }
      Dx = X + (UINT32)Bit * Scale;
      Dy = Y + (UINT32)Row * Scale;
      Sse42HvGfxFillRect (Mode, Dx, Dy, Scale, Scale, Foreground);
    }
  }
}

UINT32
Sse42HvGfxTextWidth (
  IN CONST CHAR8  *Text,
  IN UINT32        Scale
  )
{
  UINTN  Length;

  if (Text == NULL) {
    return 0;
  }
  for (Length = 0; Text[Length] != '\0'; Length++) {
  }
  return (UINT32)Length * SSE42HV_FONT_WIDTH * Scale;
}

UINT32
Sse42HvGfxDrawText (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Scale,
  IN CONST CHAR8             *Text,
  IN UINT32                  Foreground,
  IN UINT32                  Background
  )
{
  UINTN   Index;
  UINT32  Dx;

  if ((Mode == NULL) || (Text == NULL) || (Scale == 0)) {
    return 0;
  }

  for (Index = 0; Text[Index] != '\0'; Index++) {
    Dx = X + (UINT32)Index * SSE42HV_FONT_WIDTH * Scale;
    Sse42HvGfxDrawGlyph (Mode, Dx, Y, Scale,
                         Sse42HvGfxCharIndex (Text[Index]),
                         Foreground, Background);
  }
  return Sse42HvGfxTextWidth (Text, Scale);
}

BOOLEAN
Sse42HvGfxComputeLayout (
  IN  UINT32                Width,
  IN  UINT32                Height,
  OUT SSE42HV_GFX_LAYOUT    *Layout
  )
{
  UINT32  ScaleX;
  UINT32  ScaleY;

  if (Layout == NULL) {
    return FALSE;
  }
  if ((Width < SSE42HV_GFX_TEXT_COLS * SSE42HV_FONT_WIDTH) ||
      (Height < SSE42HV_GFX_TEXT_ROWS * SSE42HV_FONT_HEIGHT)) {
    return FALSE;
  }
  ScaleX = Width / (SSE42HV_GFX_TEXT_COLS * SSE42HV_FONT_WIDTH);
  ScaleY = Height / (SSE42HV_GFX_TEXT_ROWS * SSE42HV_FONT_HEIGHT);
  Layout->Scale = Sse42HvGfxMin32 (Sse42HvGfxMin32 (ScaleX, ScaleY), 3);
  if (Layout->Scale == 0) {
    Layout->Scale = 1;
  }
  Layout->TextWidth  = SSE42HV_GFX_TEXT_COLS * SSE42HV_FONT_WIDTH * Layout->Scale;
  Layout->TextHeight = SSE42HV_GFX_TEXT_ROWS * SSE42HV_FONT_HEIGHT * Layout->Scale;
  Layout->X0         = (Width - Layout->TextWidth) / 2;
  Layout->Y0         = (Height - Layout->TextHeight) / 2;
  return TRUE;
}

BOOLEAN
Sse42HvGfxModeValidate (
  IN CONST SSE42HV_GFX_MODE  *Mode
  )
{
  UINT32  ExpectedBpp;
  UINT32  BytesPerLine;

  if (Mode == NULL) {
    return FALSE;
  }
  if (Mode->Base == 0) {
    return FALSE;
  }
  if ((Mode->Base & 0xFFF) != 0) {
    return FALSE;
  }
  if (Mode->Base < SSE42HV_GFX_MIN_LFB) {
    return FALSE;
  }
  if ((Mode->Width < SSE42HV_GFX_MIN_WIDTH) || (Mode->Width > SSE42HV_GFX_MAX_WIDTH)) {
    return FALSE;
  }
  if ((Mode->Height < SSE42HV_GFX_MIN_HEIGHT) || (Mode->Height > SSE42HV_GFX_MAX_HEIGHT)) {
    return FALSE;
  }
  if ((Mode->Stride < Mode->Width) || (Mode->Stride > SSE42HV_GFX_MAX_STRIDE)) {
    return FALSE;
  }
  if ((Mode->BytesPerPixel < 2) || (Mode->BytesPerPixel > 4)) {
    return FALSE;
  }

  switch (Mode->Format) {
    case SSE42HV_GFX_FMT_BGRX32:
    case SSE42HV_GFX_FMT_RGBX32:
      ExpectedBpp = 4;
      break;
    case SSE42HV_GFX_FMT_BGR24:
    case SSE42HV_GFX_FMT_RGB24:
      ExpectedBpp = 3;
      break;
    case SSE42HV_GFX_FMT_RGB565:
    case SSE42HV_GFX_FMT_MASK16:
      ExpectedBpp = 2;
      break;
    case SSE42HV_GFX_FMT_MASK32:
      ExpectedBpp = 4;
      break;
    default:
      return FALSE;
  }
  if (Mode->BytesPerPixel != ExpectedBpp) {
    return FALSE;
  }

  if ((Mode->Format == SSE42HV_GFX_FMT_MASK16) || (Mode->Format == SSE42HV_GFX_FMT_MASK32)) {
    if ((Mode->RedMask == 0) || (Mode->GreenMask == 0) || (Mode->BlueMask == 0)) {
      return FALSE;
    }
    if (((Mode->RedMask >> 24) > 8) || ((Mode->GreenMask >> 24) > 8) ||
        ((Mode->BlueMask >> 24) > 8)) {
      return FALSE;
    }
    if (((Mode->RedMask & 0xFF) > 31) || ((Mode->GreenMask & 0xFF) > 31) ||
        ((Mode->BlueMask & 0xFF) > 31)) {
      return FALSE;
    }
  }

  //
  // A known size must cover every scan line.  UINT32 multiplication is enough:
  // 16384 * 4 * 8192 < 2^32, and no 64-bit division helper is linked.
  //
  if (Mode->Size != 0) {
    BytesPerLine = Mode->Stride * Mode->BytesPerPixel;
    if ((UINT64)BytesPerLine * Mode->Height > Mode->Size) {
      return FALSE;
    }
  }
  if (Mode->Base > 0x0000FFFFFFFFF000ULL) {
    return FALSE;
  }
  return TRUE;
}
