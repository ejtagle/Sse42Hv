/** @file
  Graphics-mode panic renderer.  See Sse42HvGfxPanic.h for the design and the
  fallback order.

  This file now holds only the panic screen itself: the 80x25 centred blit with
  the red border and the self-test.  The reusable parts - the INT 10h thunk,
  GOP/VBE mode discovery, colour packing, rectangles, glyphs and text - live in
  Sse42HvGfxVideo.c / Sse42HvGfxDraw.c so the boot manager can paint its splash
  and support page with the same code (see those files' headers for why they are
  BSD-2-Clause-Patent and this file is not).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "Sse42HvGfxPanic.h"
#include "Sse42HvGfxVideo.h"
#include "Sse42HvGfxProtocol.h"
#include "Sse42HvGfxFont.h"

//
// The driver keeps its historical low-page ceiling: this is the value every
// panic-screen and VBE measurement in docs/V59_AUDIT_AND_GFX_PANIC.md was taken
// with.  Do not reuse the boot manager's lower ceiling here.
//
#define SSE42HV_GFX_PANIC_THUNK_MAX  0x80000u

//
// The boot manager cannot reserve its own sub-1-MiB thunk after the driver has
// run (measured: the first attempt fails and the driver's own fallback already
// occupies the only free block).  Publish the driver's thunk/mode services
// instead; the boot manager locates this protocol and paints its splash
// through it.  The struct and GUID are in Sse42HvGfxProtocol.h.
//
STATIC EFI_HANDLE               mGfxProtocolHandle;
STATIC BOOLEAN                  mGfxProtocolInstalled;
STATIC SSE42HV_GFX_PROTOCOL     mGfxProtocol;

STATIC
BOOLEAN
EFIAPI
GfxProtoSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  )
{
  return Sse42HvGfxVideoSelectMode (Mode);
}

STATIC
BOOLEAN
EFIAPI
GfxProtoGetVbeCurrentMode (
  OUT UINT16  *Mode
  )
{
  return Sse42HvGfxVideoGetVbeCurrentMode (Mode);
}

STATIC
BOOLEAN
EFIAPI
GfxProtoGetVbeModeInfo (
  IN  UINT16              Mode,
  OUT SSE42HV_GFX_MODE    *ModeOut
  )
{
  return Sse42HvGfxVideoGetVbeModeInfo (Mode, ModeOut);
}

STATIC
BOOLEAN
EFIAPI
GfxProtoPickVbeMode (
  OUT UINT16  *Mode
  )
{
  return Sse42HvGfxVideoPickVbeMode (Mode);
}

STATIC
BOOLEAN
EFIAPI
GfxProtoSetVbeMode (
  IN UINT16  Mode
  )
{
  return Sse42HvGfxVideoSetVbeMode (Mode);
}

STATIC
VOID
EFIAPI
GfxProtoSetTextMode (
  VOID
  )
{
  Sse42HvGfxVideoSetTextMode ();
}

STATIC
BOOLEAN
EFIAPI
GfxProtoThunkReady (
  VOID
  )
{
  return Sse42HvGfxVideoThunkReady ();
}

VOID
Sse42HvGfxInit (
  VOID
  )
{
  EFI_STATUS  Status;

  Sse42HvGfxVideoInit (FeaturePcdGet (PcdSse42HvPanicGfx),
                       SSE42HV_GFX_PANIC_THUNK_MAX);

  if (mGfxProtocolInstalled || (gBS == NULL) || (gBS->InstallProtocolInterface == NULL)) {
    return;
  }

  mGfxProtocol.Version            = SSE42HV_GFX_PROTOCOL_VERSION;
  mGfxProtocol.SelectMode         = GfxProtoSelectMode;
  mGfxProtocol.GetVbeCurrentMode  = GfxProtoGetVbeCurrentMode;
  mGfxProtocol.GetVbeModeInfo     = GfxProtoGetVbeModeInfo;
  mGfxProtocol.PickVbeMode        = GfxProtoPickVbeMode;
  mGfxProtocol.SetVbeMode         = GfxProtoSetVbeMode;
  mGfxProtocol.SetTextMode        = GfxProtoSetTextMode;
  mGfxProtocol.ThunkReady         = GfxProtoThunkReady;

  mGfxProtocolHandle = NULL;
  Status = gBS->InstallProtocolInterface (
                  &mGfxProtocolHandle,
                  &gSse42HvGfxProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mGfxProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Gfx] gfx protocol install failed: %r\n", Status));
  } else {
    mGfxProtocolInstalled = TRUE;
  }
}

VOID
Sse42HvGfxRefresh (
  VOID
  )
{
  Sse42HvGfxVideoRefresh ();
}

BOOLEAN
Sse42HvGfxSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  )
{
  return Sse42HvGfxVideoSelectMode (Mode);
}

BOOLEAN
Sse42HvGfxRender (
  IN CONST CHAR8              *Text,
  IN CONST UINT8              *Attr,
  IN UINTN                    Rows,
  IN UINTN                    Cols,
  IN CONST SSE42HV_GFX_MODE   *Mode
  )
{
  SSE42HV_GFX_LAYOUT  Layout;
  UINT32              Black;
  UINT32              Red;
  UINTN               Row;
  UINTN               Col;
  UINT32              CellX;
  UINT32              CellY;
  UINT8               Attribute;
  UINT32              Border;

  if ((Text == NULL) || (Mode == NULL) || !Sse42HvGfxModeValidate (Mode)) {
    return FALSE;
  }
  if ((Rows == 0) || (Cols == 0)) {
    return FALSE;
  }
  if (Rows > SSE42HV_GFX_TEXT_ROWS) {
    Rows = SSE42HV_GFX_TEXT_ROWS;
  }
  if (Cols > SSE42HV_GFX_TEXT_COLS) {
    Cols = SSE42HV_GFX_TEXT_COLS;
  }
  if (!Sse42HvGfxComputeLayout (Mode->Width, Mode->Height, &Layout)) {
    return FALSE;
  }

  Black  = Sse42HvGfxPackColor (Mode, 0x000000);
  Red    = Sse42HvGfxPackColor (Mode, 0xC00000);
  Border = 4 * Layout.Scale;

  //
  // Erase whatever the guest drew.  This is the panic screen: covering the
  // whole framebuffer is intentional and bounded by the validated mode.
  //
  Sse42HvGfxFillRect (Mode, 0, 0, Mode->Width, Mode->Height, Black);
  if (Layout.X0 >= Border) {
    Sse42HvGfxFillRect (Mode, Layout.X0 - Border, Layout.Y0 - Sse42HvGfxMin32 (Border, Layout.Y0),
                        Layout.TextWidth + 2 * Border, Border, Red);
    Sse42HvGfxFillRect (Mode, Layout.X0 - Border, Layout.Y0 + Layout.TextHeight,
                        Layout.TextWidth + 2 * Border, Border, Red);
    Sse42HvGfxFillRect (Mode, Layout.X0 - Border, Layout.Y0,
                        Border, Layout.TextHeight, Red);
  }
  if (Layout.X0 + Layout.TextWidth + Border <= Mode->Width) {
    Sse42HvGfxFillRect (Mode, Layout.X0 + Layout.TextWidth, Layout.Y0,
                        Border, Layout.TextHeight, Red);
  }

  for (Row = 0; Row < Rows; Row++) {
    CellY = Layout.Y0 + (UINT32)Row * SSE42HV_FONT_HEIGHT * Layout.Scale;
    for (Col = 0; Col < Cols; Col++) {
      UINT32  Foreground;
      UINT32  Background;

      CellX      = Layout.X0 + (UINT32)Col * SSE42HV_FONT_WIDTH * Layout.Scale;
      Attribute  = (Attr != NULL) ? Attr[Row * Cols + Col] : 0x0F;
      Foreground = Sse42HvGfxPackColor (Mode, Sse42HvGfxVgaColor (Attribute & 0x0F));
      Background = Sse42HvGfxPackColor (Mode, Sse42HvGfxVgaColor ((Attribute >> 4) & 0x0F));
      Sse42HvGfxDrawGlyph (Mode, CellX, CellY, Layout.Scale,
                           Sse42HvGfxCharIndex (Text[Row * Cols + Col]),
                           Foreground, Background);
    }
  }

  DEBUG ((
    DEBUG_ERROR,
    "[Gfx] panic painted in graphics: %ux%ux%u stride=%u base=0x%lx scale=%u source=%u\n",
    Mode->Width, Mode->Height, Mode->BytesPerPixel * 8, Mode->Stride,
    Mode->Base, Layout.Scale, Mode->Source
    ));
  return TRUE;
}

BOOLEAN
Sse42HvGfxTestSetVbeMode (
  IN UINT16  Mode
  )
{
  if (!FeaturePcdGet (PcdSse42HvPanicGfx)) {
    return FALSE;
  }
  return Sse42HvGfxVideoSetVbeMode (Mode);
}

// ---------------------------------------------------------------------------
// Self-test (free of VMCS/device state; safe before GfxInit)
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
GfxValidateCase (
  IN UINT64  Base,
  IN UINT64  Size,
  IN UINT32  Width,
  IN UINT32  Height,
  IN UINT32  Stride,
  IN UINT32  Bpp,
  IN UINT32  Format,
  IN BOOLEAN Expected
  )
{
  SSE42HV_GFX_MODE  Mode;

  ZeroMem (&Mode, sizeof (Mode));
  Mode.Base          = Base;
  Mode.Size          = Size;
  Mode.Width         = Width;
  Mode.Height        = Height;
  Mode.Stride        = Stride;
  Mode.BytesPerPixel = Bpp;
  Mode.Format        = Format;
  if ((Format == SSE42HV_GFX_FMT_MASK16) || (Format == SSE42HV_GFX_FMT_MASK32)) {
    Sse42HvGfxSetMask (&Mode.RedMask, 5, 11);
    Sse42HvGfxSetMask (&Mode.GreenMask, 6, 5);
    Sse42HvGfxSetMask (&Mode.BlueMask, 5, 0);
  }
  return (Sse42HvGfxModeValidate (&Mode) == Expected);
}

BOOLEAN
Sse42HvGfxSelfTest (
  VOID
  )
{
  SSE42HV_GFX_LAYOUT  Layout;
  UINTN               Index;
  BOOLEAN             Ok;
  BOOLEAN             FoundInk;
  UINTN               Row;

  Ok = TRUE;

  // A normal 1024x768x32 BGRX mode.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0x400000, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, TRUE));
  // Absurd base: zero, low RAM, misaligned, out of range.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0, 0, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0x8000, 0, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000004ULL, 0, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0x0000FFFFFFFFFFF0ULL, 0, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  // Absurd dimensions.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 0, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 1024, 0, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 20000, 768, 20000, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 1024, 768, 1023, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 1024, 768, 100000, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  // Format / bytes-per-pixel consistency.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 1024, 768, 1024, 3,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGR24, FALSE));
  // Size too small for the geometry, and a correct one.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, (UINT64)1024 * 768 * 4 - 4,
                                        1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, FALSE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, (UINT64)1024 * 768 * 4,
                                        1024, 768, 1024, 4,
                                        SSE42HV_GFX_FMT_BGRX32, TRUE));
  // 16-bit masked and 24-bit packed.
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 800, 600, 800, 2,
                                        SSE42HV_GFX_FMT_MASK16, TRUE));
  Ok = (BOOLEAN)(Ok && GfxValidateCase (0xE0000000ULL, 0, 800, 600, 800, 3,
                                        SSE42HV_GFX_FMT_BGR24, TRUE));

  // Layout: 1024x768 -> scale 1 centred; 1280x800 -> scale 2 exactly.
  Ok = (BOOLEAN)(Ok && Sse42HvGfxComputeLayout (1024, 768, &Layout) &&
                 (Layout.Scale == 1) && (Layout.X0 == 192) && (Layout.Y0 == 184));
  Ok = (BOOLEAN)(Ok && Sse42HvGfxComputeLayout (1280, 800, &Layout) &&
                 (Layout.Scale == 2) && (Layout.X0 == 0) && (Layout.Y0 == 0));
  Ok = (BOOLEAN)(Ok && Sse42HvGfxComputeLayout (800, 600, &Layout) &&
                 (Layout.Scale == 1) && (Layout.X0 == 80) && (Layout.Y0 == 100));
  Ok = (BOOLEAN)(Ok && !Sse42HvGfxComputeLayout (320, 200, &Layout));

  // Font: 95 glyphs, space blank, 'A' has ink, no glyph is all-ones.
  Ok = (BOOLEAN)(Ok && (SSE42HV_FONT_CHAR_COUNT == 95));
  Ok = (BOOLEAN)(Ok && (Sse42HvGfxCharIndex (' ') == 0) && (Sse42HvGfxCharIndex ('A') == 33) &&
                 (Sse42HvGfxCharIndex ('~') == 94) && (Sse42HvGfxCharIndex (0x1F) == 0) &&
                 (Sse42HvGfxCharIndex (0x7F) == 0));
  FoundInk = FALSE;
  for (Row = 0; Row < SSE42HV_FONT_HEIGHT; Row++) {
    if (mSse42HvFont8x16[0][Row] != 0) {
      Ok = FALSE;
    }
    if (mSse42HvFont8x16[Sse42HvGfxCharIndex ('A')][Row] != 0) {
      FoundInk = TRUE;
    }
  }
  Ok = (BOOLEAN)(Ok && FoundInk);
  for (Index = 0; Index < SSE42HV_FONT_CHAR_COUNT; Index++) {
    UINTN  Ones;
    UINT8  Bits;

    Ones = 0;
    for (Row = 0; Row < SSE42HV_FONT_HEIGHT; Row++) {
      Bits = mSse42HvFont8x16[Index][Row];
      while (Bits != 0) {
        Ones += Bits & 1;
        Bits >>= 1;
      }
    }
    if (Ones >= SSE42HV_FONT_WIDTH * SSE42HV_FONT_HEIGHT) {
      Ok = FALSE;
    }
  }
  Ok = (BOOLEAN)(Ok && (Sse42HvGfxMin32 (3, 4) == 3) &&
                 (Sse42HvGfxAlignUp (0x301, 16) == 0x310));

  DEBUG ((DEBUG_ERROR, "[Gfx] self-test %a (mode validation, font, layout)\n",
          Ok ? "PASS" : "FAIL"));
  return Ok;
}
