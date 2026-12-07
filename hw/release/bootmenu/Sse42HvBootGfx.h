/** @file
  Graphics mode, proportional antialiased text and the JPEG logo for the
  Sse42Hv boot manager.

  Uses the primitives shared with the driver's graphics panic screen
  (Sse42HvGfxDraw.c) and the same GOP/VBE discovery (Sse42HvGfxVideo.c).  The
  text content and wrapping live in Sse42HvBootText.c so the 80x25 fallback in
  Sse42HvBootMenu.c shows the same words.

  Type: the two committed GfxPack proportional faces (hw/fonts/data) are
  decoded by hw/fonts/gfxdecode - the same decoder the host round-trip test
  links - and rendered with area-coverage antialiasing: each destination pixel
  takes 16 sub-samples of the scaled glyph and the coverage becomes the alpha
  of a blended pixel.  That is what lets a 6x9 face render legibly at 1.5x on
  800x600 and at 3.4x as a title, instead of the old integer-only 8x16 blits.
  The pen advances by the face's pitch rule (GfxFontAdvancePixels): Marlin's
  real per-glyph advances for the title, and the glyph's own width + 1 for the
  ISO body, whose source .FON stores one nominal 6-px cell for every glyph.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_BOOT_GFX_H_
#define SSE42HV_BOOT_GFX_H_

#include <Uefi.h>

#include "Sse42HvBootText.h"

//
// The faces the graphics mode can draw.  Marlin 6x9 proportional is the title
// (real per-glyph advances: 3 px for 'i', 5 px for 'W', 4 px for most
// letters); ISO 6x10 proportional is the body.  The ISO blob's advances are
// all the nominal 6-px cell of a fixed-pitch .FON, so GfxFontAdvancePixels()
// lays it out by the glyph's own bitmap width + 1.
//
#define SSE42HV_BOOT_FACE_TITLE  0u   ///< Marlin 6x9 proportional, title scale
#define SSE42HV_BOOT_FACE_BODY   1u   ///< ISO 6x10 proportional, body scale
#define SSE42HV_BOOT_FACE_COUNT  2u

//
// Scales are 16.16 fixed point: 0x00020000 is 2.0.  Integer scales are not
// required - the antialiasing is what makes fractional scales usable.
//
#define SSE42HV_BOOT_SCALE_ONE   0x00010000u

/**
  Enter a graphics mode usable for the one-screen menu.

  First tries the mode that is already current (GOP under OVMF, or a VBE
  graphics mode a previous stage left up), then - only with a legacy BIOS - asks
  the VBE BIOS for the largest validated mode up to 1024x768, 32bpp preferred.
  Returns FALSE when no graphics mode exists; the caller then keeps the 80x25
  text console and the menu still runs.
**/
BOOLEAN
Sse42HvBootGfxBegin (
  VOID
  );

/**
  Leave the graphics mode entered by Sse42HvBootGfxBegin(): restore the mode
  that was current before it, or VGA text mode 3 when the previous mode was
  text.  A no-op if Begin failed.  Also releases the decoded logo.
**/
VOID
Sse42HvBootGfxEnd (
  VOID
  );

/**
  TRUE while a graphics mode is active and the faces are parsed.
**/
BOOLEAN
Sse42HvBootGfxActive (
  VOID
  );

/**
  A one-line description of the active mode for the COM1 marker stream, e.g.
  "1024x768x32 vbe=0x144 base=0xE0000000".  Empty when no mode is active.
**/
CONST CHAR8 *
Sse42HvBootGfxModeName (
  VOID
  );

/**
  Pixel geometry of the active mode (0 when no mode is active).
**/
UINT32
Sse42HvBootGfxWidth (
  VOID
  );

UINT32
Sse42HvBootGfxHeight (
  VOID
  );

/**
  Cell height in font pixels of a parsed face (0 when the faces are not parsed
  yet).  The menu derives its 16.16 body/title scales from the real cell height
  instead of a hard-coded 6x10 / 6x9, so swapping a face cannot silently shrink
  the type.
**/
UINT32
Sse42HvBootGfxFaceHeight (
  IN UINTN  Face
  );

/**
  Decode-time self-test of the committed font blobs.

  Decodes every glyph of all four committed faces, hashes them with the
  decoder's own hash and compares against the constants the host reference
  decoder printed (hw/fonts/gfxunpack-demo).  Fails closed: the caller must
  refuse to start anything when this returns FALSE.  Independent of the
  graphics mode - it can run before a mode exists.
**/
BOOLEAN
Sse42HvBootGfxFontKat (
  VOID
  );

/**
  Height in pixels of one line of Face at Scale16, and the distance from the
  top of the cell to the baseline.
**/
UINT32
Sse42HvBootGfxLineHeight (
  IN UINTN   Face,
  IN UINT32  Scale16
  );

UINT32
Sse42HvBootGfxAscent (
  IN UINTN   Face,
  IN UINT32  Scale16
  );

/**
  Width in pixels of Text in Face at Scale16 (0 for a NULL/empty string).
**/
UINT32
Sse42HvBootGfxTextWidth (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN CONST CHAR8  *Text
  );

/**
  Draw Text with its top-left at (X, Y).  Returns the advance width.

  Characters the face does not contain are skipped (a blank advance), and the
  integer size of a glyph is never assumed: every pixel's coverage is sampled.
**/
UINT32
Sse42HvBootGfxDrawText (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN UINT32       X,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Rgb
  );

/**
  Draw Text centred on the active mode's width, starting at Y.
**/
VOID
Sse42HvBootGfxDrawTextCentered (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Rgb
  );

/**
  Fill a rectangle and clear the whole screen, in 0x00RRGGBB.
**/
VOID
Sse42HvBootGfxFill (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  Width,
  IN UINT32  Height,
  IN UINT32  Rgb
  );

VOID
Sse42HvBootGfxClear (
  IN UINT32  Rgb
  );

/**
  TRUE when the logo JPEG was decoded and is available for drawing.
**/
BOOLEAN
Sse42HvBootGfxLogoReady (
  VOID
  );

/**
  Draw the logo at (X, Y) scaled to Size x Size pixels (nearest neighbour from
  the 256x256 decoded image).  No-op when the JPEG could not be decoded, so a
  logo problem costs the logo, never the menu.
**/
VOID
Sse42HvBootGfxDrawLogo (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  Size
  );

/**
  Number of text columns the support page uses at the active mode and body size.
**/
UINTN
Sse42HvBootGfxSupportColumns (
  VOID
  );

/**
  Number of body rows that fit on one support page.
**/
UINTN
Sse42HvBootGfxSupportRows (
  VOID
  );

/**
  Number of pages needed for Text at the active mode (at least 1).
**/
UINTN
Sse42HvBootGfxSupportPages (
  IN CONST SSE42HV_BOOT_TEXT  *Text
  );

/**
  Paint one page of the support panel (proportional antialiased text).
**/
VOID
Sse42HvBootGfxDrawSupport (
  IN CONST SSE42HV_BOOT_TEXT  *Text,
  IN UINTN                    Page,
  IN UINTN                    Pages
  );

/**
  Make the finished framebuffer visible to the test-only capture hook.  A
  no-op in a shipped build (-DSSE42HV_BOOTMENU_SCREENSHOT is not defined).
**/
VOID
Sse42HvBootGfxPresent (
  VOID
  );

/**
  Which faces the last Sse42HvBootGfxFontKat() found bad, as a bit mask
  (bit 0 ISO fixed, 1 ISO proportional, 2 Marlin fixed, 3 Marlin proportional).
**/
UINT32
Sse42HvBootGfxFontKatFailures (
  VOID
  );

/**
  Layout self-test: the body face must lay text out proportionally.

  Parses the faces (idempotent) and measures "iiii" and "WWWW" at 1.0x with the
  same Sse42HvBootGfxTextWidth() the menu uses.  Returns FALSE when the two
  widths are not separated by at least 25% - i.e. when the selected face
  advances by a constant instead of its decoded per-glyph advance.  The two
  measured widths are also returned so the caller can log them.

  @param[out] IiiiWidth  Width of "iiii" in pixels at scale 1.0.
  @param[out] WwwwWidth  Width of "WWWW" in pixels at scale 1.0.
**/
BOOLEAN
Sse42HvBootGfxLayoutKat (
  OUT UINT32  *IiiiWidth,
  OUT UINT32  *WwwwWidth
  );

#endif // SSE42HV_BOOT_GFX_H_
