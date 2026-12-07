/** @file
  Shared linear-framebuffer drawing primitives: colour packing, filled
  rectangles, scaled 8x16 ASCII glyphs and text, and mode validation.

  This module is compiled into BOTH the DXE driver (the graphics-mode panic
  screen, Sse42HvGfxPanic.c) and the boot manager application
  (hw/release/bootmenu/Sse42HvBootMenu.c).  It exists so the boot manager's
  graphical splash / support page do not re-implement the panic screen's
  blitter, and so there is exactly one copy of the 8x16 font (Sse42HvGfxFont.h)
  and of the pixel-format rules in the tree.

  It contains no boot services, no allocation, no floating point and no
  64-bit division: every caller may use it from a boot-services context (the
  boot menu) or from the no-boot-services panic path (the driver).  The only
  global state is the generated font table.

  Licence: BSD-2-Clause-Patent.  The boot manager is BSD-2-Clause-Patent, and
  the driver's Emulation Disclosure Licence is BSD-2-Clause-Patent plus the
  disclosure condition, so this shared file can be built into both without
  changing the terms of either.  See LICENSE.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_GFX_DRAW_H_
#define SSE42HV_GFX_DRAW_H_

#include <Uefi.h>

//
// The 80x25 geometry the panic screen emulates and the boot menu lays out.
//
#define SSE42HV_GFX_TEXT_COLS  80u
#define SSE42HV_GFX_TEXT_ROWS  25u

//
// Pixel layouts the blitter understands.  The first four are whole-pixel
// formats a GOP PixelFormat / VBE mode can map onto without masks; the MASK
// forms use RedMask/GreenMask/BlueMask.
//
#define SSE42HV_GFX_FMT_BGRX32  0u   ///< memory bytes B,G,R,X (GOP BlueGreenRed)
#define SSE42HV_GFX_FMT_RGBX32  1u   ///< memory bytes R,G,B,X (GOP RedGreenBlue)
#define SSE42HV_GFX_FMT_BGR24   2u
#define SSE42HV_GFX_FMT_RGB24   3u
#define SSE42HV_GFX_FMT_RGB565  4u
#define SSE42HV_GFX_FMT_MASK16  5u
#define SSE42HV_GFX_FMT_MASK32  6u

//
// Where the selected mode came from (also shown on the panic screen and in the
// serial log, so a photograph/log says which layer produced the picture).
//
#define SSE42HV_GFX_SRC_NONE   0u
#define SSE42HV_GFX_SRC_VBE        1u   ///< INT 10h 4F03/4F01, the current mode
#define SSE42HV_GFX_SRC_GOP        2u   ///< cached/located through GOP
#define SSE42HV_GFX_SRC_PROBE      3u   ///< cached base confirmed by the probe
#define SSE42HV_GFX_SRC_VBE_ENTRY  4u   ///< VBE mode recorded at driver entry

/**
  A mode the blitter can paint.  RedMask/GreenMask/BlueMask carry the field
  size in bits 31..24 and the field position in bits 7..0 (see
  Sse42HvGfxSetMask); they are only meaningful for the MASK formats.
**/
typedef struct {
  UINT64  Base;                     ///< physical linear-framebuffer address
  UINT64  Size;                     ///< bytes, 0 if unknown
  UINT32  Width;                    ///< pixels
  UINT32  Height;                   ///< pixels
  UINT32  Stride;                   ///< pixels per scan line (>= Width)
  UINT32  BytesPerPixel;
  UINT32  Format;                   ///< SSE42HV_GFX_FMT_*
  UINT32  Source;                   ///< SSE42HV_GFX_SRC_*
  UINT32  VbeMode;                  ///< VBE mode number when Source == VBE
  UINT32  RedMask;
  UINT32  GreenMask;
  UINT32  BlueMask;
} SSE42HV_GFX_MODE;

/**
  Centred 80x25 layout: the integer scale and the top-left pixel of the
  scaled text block.
**/
typedef struct {
  UINT32  Scale;
  UINT32  X0;
  UINT32  Y0;
  UINT32  TextWidth;
  UINT32  TextHeight;
} SSE42HV_GFX_LAYOUT;

UINT32
Sse42HvGfxMin32 (
  IN UINT32  A,
  IN UINT32  B
  );

UINT32
Sse42HvGfxAlignUp (
  IN UINT32  Value,
  IN UINT32  Alignment
  );

/**
  Index of a printable ASCII character in the generated 8x16 font; anything
  outside 0x20..0x7E maps to the blank glyph (index 0).
**/
UINTN
Sse42HvGfxCharIndex (
  IN CHAR8  Ch
  );

/**
  The 16-colour VGA palette entry as 0x00RRGGBB.
**/
UINT32
Sse42HvGfxVgaColor (
  IN UINT8  Vga
  );

/**
  Pack a (size, position) colour-field pair into a RedMask/GreenMask/BlueMask
  field: size in bits 31..24, position in bits 7..0.
**/
VOID
Sse42HvGfxSetMask (
  OUT UINT32  *Field,
  IN  UINT8    Size,
  IN  UINT8    Position
  );

/**
  Pack 0x00RRGGBB into the mode's pixel layout.
**/
UINT32
Sse42HvGfxPackColor (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  Rgb
  );

/**
  Unpack one stored pixel back to 0x00RRGGBB.  The exact inverse of
  Sse42HvGfxPackColor() for every format, so a blended pixel round-trips.
**/
UINT32
Sse42HvGfxUnpackColor (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  Pixel
  );

/**
  Alpha-blend one pixel: result = Rgb * Alpha/255 + screen * (255-Alpha)/255.

  Alpha 0 leaves the screen untouched, 255 writes Rgb.  Used by the boot
  manager's antialiased proportional text (coverage is computed per pixel) and
  by the JPEG logo.  The panic screen does not call it, so its behaviour is
  unchanged; the pixel-format rules stay in this one file.

  No-op outside the mode or for Alpha == 0.
**/
VOID
Sse42HvGfxBlendPixel (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Rgb,
  IN UINT32                  Alpha
  );

/**
  Fill a rectangle clipped to the mode.  No-op for an invalid mode or an empty
  rectangle.
**/
VOID
Sse42HvGfxFillRect (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Width,
  IN UINT32                  Height,
  IN UINT32                  Color
  );

/**
  Draw one 8x16 glyph scaled by Scale, with its cell background filled.
**/
VOID
Sse42HvGfxDrawGlyph (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Scale,
  IN UINTN                   Index,
  IN UINT32                  Foreground,
  IN UINT32                  Background
  );

/**
  Width in pixels of Text at Scale (8 pixels per character).
**/
UINT32
Sse42HvGfxTextWidth (
  IN CONST CHAR8  *Text,
  IN UINT32        Scale
  );

/**
  Draw a NUL-terminated ASCII string with the 8x16 font, scaled by Scale and
  with every glyph cell background filled.  Characters outside 0x20..0x7E are
  drawn as blanks.  Returns the width in pixels.
**/
UINT32
Sse42HvGfxDrawText (
  IN CONST SSE42HV_GFX_MODE  *Mode,
  IN UINT32                  X,
  IN UINT32                  Y,
  IN UINT32                  Scale,
  IN CONST CHAR8             *Text,
  IN UINT32                  Foreground,
  IN UINT32                  Background
  );

/**
  The panic screen's 80x25 centred layout.  Exposed for the self-test.
**/
BOOLEAN
Sse42HvGfxComputeLayout (
  IN  UINT32                Width,
  IN  UINT32                Height,
  OUT SSE42HV_GFX_LAYOUT    *Layout
  );

/**
  Validate a mode descriptor.  Exposed for the self-test and for the video
  discovery code that builds one from GOP/VBE.
**/
BOOLEAN
Sse42HvGfxModeValidate (
  IN CONST SSE42HV_GFX_MODE  *Mode
  );

#endif // SSE42HV_GFX_DRAW_H_
