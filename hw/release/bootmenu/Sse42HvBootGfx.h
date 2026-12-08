/** @file
  Graphics mode, proportional antialiased text and the JPEG logo for the
  Sse42Hv Boot Manager.

  Uses the primitives shared with the driver's graphics panic screen
  (Sse42HvGfxDraw.c) and the same GOP/VBE discovery (Sse42HvGfxVideo.c).  The
  text content and wrapping live in Sse42HvBootText.c so the 80x25 fallback in
  Sse42HvBootMenu.c shows the same words.

  Type: the two committed GfxPack proportional faces (hw/fonts/data) are
  decoded by hw/fonts/gfxdecode - the same decoder the host round-trip test
  links - and rendered with area-coverage antialiasing: each destination pixel
  takes 16 sub-samples of the scaled glyph and the coverage becomes the alpha
  of a blended pixel.  That is what lets a 21-px body face render legibly at
  0.65x on 800x600 and a 35-px title face at 0.84x, instead of the old
  integer-only 8x16 blits.
  The faces are Helvetica Bold BDF imports (helvB14 body, helvB24 title); both
  carry real per-glyph DWIDTH advances, so the pen follows
  GfxFontAdvancePixels() literally - 'i' is 5 px and 'W' 17 px at 1.0x in the
  body face.  The older ISO/Marlin blobs stay committed and in the host round
  trip (the format's six-face regression set) but are no longer linked into
  this application: the split is host round trip = format coverage (6 faces),
  runtime KAT = what ships (2 faces).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_BOOT_GFX_H_
#define SSE42HV_BOOT_GFX_H_

#include <Uefi.h>

#include "Sse42HvBootText.h"

//
// The faces the graphics mode can draw.  HelvB24 (Adobe Helvetica Bold 24 BDF,
// cell 35 px) is the title; HelvB14 (Helvetica Bold 14 BDF, cell 21 px) is the
// body.  Both are proportional with real per-glyph DWIDTH advances, so the
// nominal-cell fallback never engages for them.
//
#define SSE42HV_BOOT_FACE_TITLE  0u   ///< HelvB24, title scale
#define SSE42HV_BOOT_FACE_BODY   1u   ///< HelvB14, body scale
#define SSE42HV_BOOT_FACE_COUNT  2u

//
// Scales are 16.16 fixed point: 0x00020000 is 2.0.  Integer scales are not
// required - the antialiasing is what makes fractional scales usable.
//
#define SSE42HV_BOOT_SCALE_ONE   0x00010000u

//
// Lowest body/title scale the menu will use.  The menu derives its scale from
// the real mode height and the parsed cell height (Height/44 for the body,
// Height/26 for the title); with the 21-px and 35-px Helvetica cells that is
// 0.65 at 800x600 and 0.83 at 1024x768.  The old floor of 1.0 was sized for
// the 10-px ISO cell and would blow the new body up to its native 21 px, which
// is what pushed the table past the panel at 800x600.  0.6 keeps the type
// legible on a 640x480 panel while letting the formula do its job.
//
#define SSE42HV_BOOT_SCALE_MIN   0x00009999u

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
  Decodes every glyph of the two committed GfxPack faces this application
  ships (HelvB14 body, HelvB24 title), hashes them with the decoder's own hash
  and compares against the constants the host reference decoder printed
  (hw/fonts/gfxunpack-demo).  The four legacy ISO/Marlin faces are covered by
  the host round trip only, not here.  Fails closed: the caller must refuse to
  start anything when this returns FALSE.  Independent of the graphics mode -
  it can run before a mode exists.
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
  One styled run: a piece of text with its own foreground and background.

  The run primitive exists so a line can change colour mid-text without the
  renderer hard-coding one global colour: the key hints are bracketed runs in
  white on blue with the surrounding words in grey on black, all on one line.
  The background is a filled rectangle behind the run's own text box (its
  measured advance width by one line height), drawn with the same clipped fill
  the page uses; the glyphs are blended over it by the same antialiased
  blitter.
**/
typedef struct {
  CONST CHAR8  *Text;            ///< NUL-terminated ASCII (may be empty)
  UINT32       ForegroundRgb;    ///< 0x00RRGGBB glyph colour
  UINT32       BackgroundRgb;    ///< 0x00RRGGBB fill behind this run
} SSE42HV_BOOT_TEXT_RUN;

/**
  Width in pixels of a list of styled runs, as Sse42HvBootGfxDrawTextRuns()
  will draw it.  Use it to centre a multi-colour line on the mode width.
**/
UINT32
Sse42HvBootGfxTextRunsWidth (
  IN UINTN                        Face,
  IN UINT32                       Scale16,
  IN CONST SSE42HV_BOOT_TEXT_RUN  *Runs,
  IN UINTN                        RunCount
  );

/**
  Draw a list of styled runs left to right, starting at (X, Y).  Returns the
  total advance width.

  Every run fills its own background band and then draws its text, so adjacent
  runs can have different colours and the blue "key" bands of the hints are
  exactly the runs' text boxes.  Runs are drawn back to back with no implicit
  gap: put the separating spaces in the run text (as the page does), so the
  spacing is measured by the same renderer that draws it.

  This is the general primitive: a selected row or a warning line can pass the
  same array with different colours, and nothing in it knows about "keys".
**/
UINT32
Sse42HvBootGfxDrawTextRuns (
  IN UINTN                        Face,
  IN UINT32                       Scale16,
  IN UINT32                       X,
  IN UINT32                       Y,
  IN CONST SSE42HV_BOOT_TEXT_RUN  *Runs,
  IN UINTN                        RunCount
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

#ifdef SSE42HV_BOOTMENU_SCREENSHOT
/**
  TEST ONLY: what the last screenshot copy saw and where it went.  Used by the
  capture build's COM1 diagnostics; a shipped build has no such function.
**/
VOID
Sse42HvBootGfxScreenshotInfo (
  OUT UINTN  *Bytes,
  OUT UINTN  *Pages,
  OUT UINTN  *Buffer,
  OUT UINTN  *Height,
  OUT UINTN  *Stride,
  OUT UINTN  *BytesPerPixel,
  OUT UINTN  *Base
  );
#endif

/**
  Which faces the last Sse42HvBootGfxFontKat() found bad, as a bit mask
  (bit 0 HelvB14 body, 1 HelvB24 title).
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
