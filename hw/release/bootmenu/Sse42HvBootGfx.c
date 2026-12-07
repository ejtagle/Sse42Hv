/** @file
  Graphical splash and support page.  See Sse42HvBootGfx.h.

  Layout is computed from the real mode dimensions and centred; all type is
  integer-scaled from the shared 8x16 font (5x for the project name, 2x for the
  body).  The heart below the text is drawn procedurally from two filled
  circles and a triangle - no binary asset, nothing to license, and the shape is
  auditable arithmetic in this file.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "Sse42HvBootGfx.h"
#include "Sse42HvBootText.h"
#include "Sse42HvGfxDraw.h"
#include "Sse42HvGfxVideo.h"
#include "Sse42HvGfxProtocol.h"
#include "Sse42HvLogo.h"
#include "Sse42HvVersion.h"

#define BOOTGFX_BG            0x0B1220u
#define BOOTGFX_TITLE         0xFFFFFFu
#define BOOTGFX_TEXT          0xC8D0E0u
#define BOOTGFX_VERSION       0x7FA8D0u
#define BOOTGFX_COPYRIGHT     0x9098A8u
#define BOOTGFX_URL           0x5BD1E6u
#define BOOTGFX_HINT          0x707888u
#define BOOTGFX_ACCENT        0xE23A5Au
#define BOOTGFX_BULLET        0xE8C060u

#define BOOTGFX_MARGIN        32u
#define BOOTGFX_BODY_SCALE    2u
#define BOOTGFX_TITLE_SCALE   3u
#define BOOTGFX_BODY_Y        100u
#define BOOTGFX_FOOTER_H      40u

//
// The logo holds the project's own "SSE42Hv" wordmark and its fine print, so
// it needs a real screen to stay legible.  Below 800x600 the splash keeps the
// scaled text and omits the logo rather than shrinking it into noise; the
// 80x25 fallback never draws it at all.
//
#define BOOTGFX_LOGO_MIN_WIDTH   800u
#define BOOTGFX_LOGO_MIN_HEIGHT  600u
#define BOOTGFX_LOGO_MIN_SIZE    128u

//
// The largest VBE mode the splash will use.  The shipped build is 1024x768; the
// 800x600 evidence build overrides both on the compiler command line.  The
// scan itself is done here (through the driver's protocol) rather than asking
// the driver to pick, so these caps describe the boot manager's layout even
// though the driver was built with its own default.
//
#ifndef SSE42HV_BOOTMENU_MAX_WIDTH
#define SSE42HV_BOOTMENU_MAX_WIDTH   1024u
#endif
#ifndef SSE42HV_BOOTMENU_MAX_HEIGHT
#define SSE42HV_BOOTMENU_MAX_HEIGHT  768u
#endif

//
// TEST ONLY (build with -DSSE42HV_BOOTMENU_SCREENSHOT=1): copy the finished
// framebuffer into RAM at a fixed physical address so the Bochs BX_MEMDUMP
// hook can read it.  BX_VGA_RGB cannot read the pre-PCI Bochs VBE LFB in this
// configuration (measured: 0xFF for every byte), while a RAM copy is readable.
// This is evidence plumbing for the capture tool, never a shipped behaviour.
//
#ifdef SSE42HV_BOOTMENU_SCREENSHOT
#define BOOTGFX_SHOT_ADDRESS  0x20000000u
STATIC UINT8  *mShotBuffer;
STATIC UINTN   mShotPages;
#endif

STATIC BOOLEAN            mGfxActive;
STATIC BOOLEAN            mGfxInited;
STATIC BOOLEAN            mGfxChangedMode;
STATIC UINT16             mGfxSavedMode;
STATIC SSE42HV_GFX_MODE   mGfxMode;
STATIC CHAR8              mGfxModeName[64];
STATIC SSE42HV_GFX_PROTOCOL  *mGfxProtocol;

//
// Route every mode call through the driver's protocol when it is present
// (the normal release-image case: the driver has already reserved the low
// pages), and through this module's own copy only when a driver without the
// protocol is in the chain.
//
STATIC
BOOLEAN
BootGfxProtoReady (
  VOID
  )
{
  return (BOOLEAN)((mGfxProtocol != NULL) &&
                   (mGfxProtocol->Version == SSE42HV_GFX_PROTOCOL_VERSION));
}

STATIC
BOOLEAN
BootGfxSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  )
{
  if (BootGfxProtoReady ()) {
    return mGfxProtocol->SelectMode (Mode);
  }
  return Sse42HvGfxVideoSelectMode (Mode);
}

STATIC
BOOLEAN
BootGfxThunkReady (
  VOID
  )
{
  if (BootGfxProtoReady ()) {
    return mGfxProtocol->ThunkReady ();
  }
  return Sse42HvGfxVideoThunkReady ();
}

STATIC
BOOLEAN
BootGfxGetVbeCurrentMode (
  OUT UINT16  *Mode
  )
{
  if (BootGfxProtoReady ()) {
    return mGfxProtocol->GetVbeCurrentMode (Mode);
  }
  return Sse42HvGfxVideoGetVbeCurrentMode (Mode);
}

STATIC
BOOLEAN
BootGfxGetVbeModeInfo (
  IN  UINT16              Mode,
  OUT SSE42HV_GFX_MODE    *ModeOut
  )
{
  if (BootGfxProtoReady ()) {
    return mGfxProtocol->GetVbeModeInfo (Mode, ModeOut);
  }
  return Sse42HvGfxVideoGetVbeModeInfo (Mode, ModeOut);
}

STATIC
BOOLEAN
BootGfxSetVbeMode (
  IN UINT16  Mode
  )
{
  if (BootGfxProtoReady ()) {
    return mGfxProtocol->SetVbeMode (Mode);
  }
  return Sse42HvGfxVideoSetVbeMode (Mode);
}

STATIC
VOID
BootGfxSetTextMode (
  VOID
  )
{
  if (BootGfxProtoReady ()) {
    mGfxProtocol->SetTextMode ();
    return;
  }
  Sse42HvGfxVideoSetTextMode ();
}

STATIC
VOID
BootGfxClear (
  IN UINT32  Color
  )
{
  Sse42HvGfxFillRect (&mGfxMode, 0, 0, mGfxMode.Width, mGfxMode.Height, Color);
}

STATIC
VOID
BootGfxCentered (
  IN UINT32      Y,
  IN UINT32      Scale,
  IN CONST CHAR8 *Text,
  IN UINT32      Foreground
  )
{
  UINT32  Width;

  if (Text == NULL) {
    return;
  }
  Width = Sse42HvGfxTextWidth (Text, Scale);
  if (Width >= mGfxMode.Width) {
    Width = mGfxMode.Width;
  }
  Sse42HvGfxDrawText (
    &mGfxMode,
    (mGfxMode.Width - Width) / 2,
    Y,
    Scale,
    Text,
    Foreground,
    BOOTGFX_BG
    );
}

//
// Draw the project's real logo, sourced from docs/logo/sse42hv-logo-dark.jpg
// and reduced to a 256x256 RGB565 C array by tools/mk_logo.py.  Nearest-
// neighbour is deliberate: the emblem is drawn at 160-256 px, the sample step
// is integral or near-integral, and bilinear interpolation would cost far more
// emulated cycles for no visible gain on a dark glossy circle.
//
STATIC
VOID
BootGfxDrawLogo (
  IN UINT32  CenterX,
  IN UINT32  TopY,
  IN UINT32  Size
  )
{
  UINT32  Dx;
  UINT32  Dy;
  UINT32  Sx;
  UINT32  Sy;
  UINT32  X0;
  UINT32  Y0;
  UINT16  Rgb565;
  UINT32  R;
  UINT32  G;
  UINT32  B;
  UINT32  Rgb888;

  if ((Size < BOOTGFX_LOGO_MIN_SIZE) ||
      (Size > SSE42HV_LOGO_WIDTH) ||
      (mGfxMode.Width < BOOTGFX_LOGO_MIN_WIDTH) ||
      (mGfxMode.Height < BOOTGFX_LOGO_MIN_HEIGHT)) {
    return;
  }

  X0 = CenterX - Size / 2;
  Y0 = TopY;

  //
  // Write the destination directly, row by row, instead of calling the
  // rectangle blitter once per pixel: 65,536 calls are measurable under Bochs,
  // and this runs on the boot path.  The three whole-pixel formats the splash
  // can be in (32/24/16 bpp) get a tight loop; anything masked falls back to the
  // general blitter.
  //
  for (Dy = 0; Dy < Size; Dy++) {
    UINT8   *RowBase;
    UINT64   Offset;

    Sy = Dy * SSE42HV_LOGO_HEIGHT / Size;
    Offset = (UINT64)(Y0 + Dy) * mGfxMode.Stride * mGfxMode.BytesPerPixel +
             (UINT64)X0 * mGfxMode.BytesPerPixel;
    RowBase = (UINT8 *)(UINTN)(mGfxMode.Base + Offset);

    for (Dx = 0; Dx < Size; Dx++) {
      Sx = Dx * SSE42HV_LOGO_WIDTH / Size;
      Rgb565 = mSse42HvLogo565[Sy * SSE42HV_LOGO_WIDTH + Sx];
      R = (Rgb565 >> 11) & 0x1F;
      G = (Rgb565 >> 5) & 0x3F;
      B = Rgb565 & 0x1F;
      Rgb888 = (((R << 3) | (R >> 2)) << 16) |
               (((G << 2) | (G >> 4)) << 8) |
               ((B << 3) | (B >> 2));
      switch (mGfxMode.Format) {
        case SSE42HV_GFX_FMT_BGRX32:
        case SSE42HV_GFX_FMT_RGBX32:
          ((volatile UINT32 *)RowBase)[Dx] =
            Sse42HvGfxPackColor (&mGfxMode, Rgb888);
          break;
        case SSE42HV_GFX_FMT_MASK32:
          ((volatile UINT32 *)RowBase)[Dx] =
            Sse42HvGfxPackColor (&mGfxMode, Rgb888);
          break;
        case SSE42HV_GFX_FMT_BGR24:
        case SSE42HV_GFX_FMT_RGB24:
          {
            UINT32  Packed;

            Packed = Sse42HvGfxPackColor (&mGfxMode, Rgb888);
            if (mGfxMode.Format == SSE42HV_GFX_FMT_RGB24) {
              RowBase[Dx * 3 + 0] = (UINT8)(Packed >> 16);
              RowBase[Dx * 3 + 1] = (UINT8)(Packed >> 8);
              RowBase[Dx * 3 + 2] = (UINT8)Packed;
            } else {
              RowBase[Dx * 3 + 0] = (UINT8)Packed;
              RowBase[Dx * 3 + 1] = (UINT8)(Packed >> 8);
              RowBase[Dx * 3 + 2] = (UINT8)(Packed >> 16);
            }
          }
          break;
        case SSE42HV_GFX_FMT_MASK16:
        case SSE42HV_GFX_FMT_RGB565:
          ((volatile UINT16 *)RowBase)[Dx] =
            (UINT16)Sse42HvGfxPackColor (&mGfxMode, Rgb888);
          break;
        default:
          Sse42HvGfxFillRect (&mGfxMode, X0 + Dx, Y0 + Dy, 1, 1,
                              Sse42HvGfxPackColor (&mGfxMode, Rgb888));
          break;
      }
    }
  }
}

#ifdef SSE42HV_BOOTMENU_SCREENSHOT
STATIC
VOID
BootGfxScreenshotCopy (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  Address;
  UINTN                 Bytes;
  UINTN                 Pages;

  if (!mGfxActive) {
    return;
  }
  Bytes = (UINTN)mGfxMode.Height * mGfxMode.Stride * mGfxMode.BytesPerPixel;
  if (Bytes == 0) {
    return;
  }
  Pages = (Bytes + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE;
  if (mShotBuffer == NULL) {
    Address = BOOTGFX_SHOT_ADDRESS;
    if (EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiLoaderData, Pages,
                                       &Address))) {
      return;
    }
    mShotBuffer = (UINT8 *)(UINTN)Address;
    mShotPages  = Pages;
  }
  if (Pages > mShotPages) {
    return;
  }
  CopyMem (mShotBuffer, (VOID *)(UINTN)mGfxMode.Base, Bytes);
}
#else
STATIC
VOID
BootGfxScreenshotCopy (
  VOID
  )
{
}
#endif

STATIC
BOOLEAN
BootGfxPickMode (
  OUT UINT16  *Chosen
  )
{
  UINT32             Number;
  UINT32             BestScore;
  UINT16             BestMode;
  BOOLEAN            Found;
  SSE42HV_GFX_MODE   Mode;

  if (Chosen == NULL) {
    return FALSE;
  }
  BestScore = 0;
  BestMode  = 0;
  Found     = FALSE;

  for (Number = 0x100; Number <= 0x14F; Number++) {
    if (!BootGfxGetVbeModeInfo ((UINT16)Number, &Mode)) {
      continue;
    }
    if ((Mode.Width > SSE42HV_BOOTMENU_MAX_WIDTH) ||
        (Mode.Height > SSE42HV_BOOTMENU_MAX_HEIGHT) ||
        (Mode.Width < 640) || (Mode.Height < 480) ||
        !Sse42HvGfxModeValidate (&Mode)) {
      continue;
    }
    {
      UINT32  Score;

      Score = Mode.Width * Mode.Height * 4;
      if (Mode.BytesPerPixel == 4) {
        Score += 2;
      } else if (Mode.BytesPerPixel == 3) {
        Score += 1;
      }
      if (!Found || (Score > BestScore)) {
        Found     = TRUE;
        BestScore = Score;
        BestMode  = (UINT16)Number;
      }
    }
  }

  if (!Found) {
    return FALSE;
  }
  *Chosen = BestMode;
  return TRUE;
}

VOID
Sse42HvBootGfxDrawSplash (
  VOID
  )
{
  UINT32  TitleY;
  UINT32  SummaryY;
  UINT32  VersionY;
  UINT32  CopyrightY;
  UINT32  UrlY;
  UINT32  HintY;
  UINT32  IconSize;
  UINT32  IconY;
  UINT32  RuleWidth;
  CHAR8   VersionLine[64];

  if (!mGfxActive) {
    return;
  }

  BootGfxClear (BOOTGFX_BG);

  TitleY     = mGfxMode.Height / 12;
  SummaryY   = TitleY + 16 * 5 + 20;
  VersionY   = SummaryY + 16 * 2 * 2 + 18;
  CopyrightY = VersionY + 16 * 2 + 8;
  UrlY       = CopyrightY + 16 * 2 + 8;
  HintY      = mGfxMode.Height - 24;

  BootGfxCentered (TitleY, 5, SSE42HV_BOOT_SPLASH_TITLE, BOOTGFX_TITLE);

  RuleWidth = mGfxMode.Width / 3;
  Sse42HvGfxFillRect (
    &mGfxMode,
    (mGfxMode.Width - RuleWidth) / 2,
    TitleY + 16 * 5 + 8,
    RuleWidth,
    4,
    BOOTGFX_ACCENT
    );

  BootGfxCentered (SummaryY, 2, SSE42HV_BOOT_SPLASH_SUMMARY1, BOOTGFX_TEXT);
  BootGfxCentered (SummaryY + 16 * 2 + 4, 2, SSE42HV_BOOT_SPLASH_SUMMARY2, BOOTGFX_TEXT);

  AsciiSPrint (VersionLine, sizeof (VersionLine), "Version %a", SSE42HV_VERSION_STRING);
  BootGfxCentered (VersionY, 2, VersionLine, BOOTGFX_VERSION);

  BootGfxCentered (CopyrightY, 2, SSE42HV_COPYRIGHT_LINE, BOOTGFX_COPYRIGHT);
  BootGfxCentered (UrlY, 2, SSE42HV_BOOT_SUPPORT_URL, BOOTGFX_URL);

  //
  // The project logo sits below the text.  It is the real asset (cropped,
  // circular-masked, 256x256 RGB565) drawn at up to 256 px; on an 800x600
  // screen that is 200 px, and below 800x600 the text stays and the logo is
  // omitted so its own fine print does not turn into noise.
  //
  IconSize = mGfxMode.Width / 3;
  if (IconSize > mGfxMode.Height / 3) {
    IconSize = mGfxMode.Height / 3;
  }
  if (IconSize > SSE42HV_LOGO_WIDTH) {
    IconSize = SSE42HV_LOGO_WIDTH;
  }
  IconY = UrlY + 16 * 2 + mGfxMode.Height / 16;
  if (IconY + IconSize + 8 > HintY) {
    IconY = HintY - IconSize - 8;
  }
  BootGfxDrawLogo (mGfxMode.Width / 2, IconY, IconSize);

  BootGfxCentered (HintY, 1, SSE42HV_BOOT_SPLASH_HINT, BOOTGFX_HINT);
  BootGfxScreenshotCopy ();
}

UINTN
Sse42HvBootGfxSupportColumns (
  VOID
  )
{
  UINTN  Columns;

  if (!mGfxActive) {
    return 78;
  }
  if (mGfxMode.Width <= 2 * BOOTGFX_MARGIN + 16 * BOOTGFX_BODY_SCALE) {
    return 12;
  }
  Columns = (mGfxMode.Width - 2 * BOOTGFX_MARGIN) / (8 * BOOTGFX_BODY_SCALE);
  if (Columns > SSE42HV_BOOT_TEXT_LINE_MAX - 1) {
    Columns = SSE42HV_BOOT_TEXT_LINE_MAX - 1;
  }
  if (Columns < 24) {
    Columns = 24;
  }
  return Columns;
}

UINTN
Sse42HvBootGfxSupportRows (
  VOID
  )
{
  UINTN  Rows;

  if (!mGfxActive) {
    return 18;
  }
  if (mGfxMode.Height <= BOOTGFX_BODY_Y + BOOTGFX_FOOTER_H + 16 * BOOTGFX_BODY_SCALE) {
    return 1;
  }
  Rows = (mGfxMode.Height - BOOTGFX_BODY_Y - BOOTGFX_FOOTER_H) / (16 * BOOTGFX_BODY_SCALE);
  if (Rows == 0) {
    Rows = 1;
  }
  return Rows;
}

UINTN
Sse42HvBootGfxSupportPages (
  IN CONST SSE42HV_BOOT_TEXT  *Text
  )
{
  UINTN  Rows;
  UINTN  Pages;

  if ((Text == NULL) || (Text->Count == 0)) {
    return 1;
  }
  Rows  = Sse42HvBootGfxSupportRows ();
  Pages = (Text->Count + Rows - 1) / Rows;
  return (Pages == 0) ? 1 : Pages;
}

VOID
Sse42HvBootGfxDrawSupport (
  IN CONST SSE42HV_BOOT_TEXT  *Text,
  IN UINTN                    Page,
  IN UINTN                    Pages
  )
{
  UINTN   Row;
  UINTN   Index;
  UINTN   Rows;
  UINT32  Y;
  UINT32  Width;
  CHAR8   Footer[80];

  if (!mGfxActive || (Text == NULL) || (Pages == 0)) {
    return;
  }

  BootGfxClear (BOOTGFX_BG);

  BootGfxCentered (28, BOOTGFX_TITLE_SCALE, SSE42HV_BOOT_SUPPORT_TITLE, BOOTGFX_TITLE);
  Width = mGfxMode.Width / 2;
  Sse42HvGfxFillRect (&mGfxMode, (mGfxMode.Width - Width) / 2, 28 + 16 * BOOTGFX_TITLE_SCALE + 8,
                      Width, 3, BOOTGFX_ACCENT);

  Rows  = Sse42HvBootGfxSupportRows ();
  Index = Page * Rows;

  for (Row = 0; (Row < Rows) && (Index < Text->Count); Row++, Index++) {
    UINT32  Foreground;
    CONST CHAR8  *Line;

    Line = Text->Lines[Index];
    Y    = BOOTGFX_BODY_Y + (UINT32)Row * 16 * BOOTGFX_BODY_SCALE;

    Foreground = BOOTGFX_TEXT;
    if ((Line[0] == 'h') && (Line[1] == 't') && (Line[2] == 't') && (Line[3] == 'p')) {
      Foreground = BOOTGFX_URL;
    } else if ((Line[0] == ' ') && (Line[1] == ' ') && (Line[2] == '*')) {
      Foreground = BOOTGFX_BULLET;
    }
    Sse42HvGfxDrawText (
      &mGfxMode,
      BOOTGFX_MARGIN,
      Y,
      BOOTGFX_BODY_SCALE,
      Line,
      Foreground,
      BOOTGFX_BG
      );
  }

  if (Page + 1 < Pages) {
    AsciiSPrint (Footer, sizeof (Footer), "Page %d of %d  -  any key: next page  -  Esc: back to menu",
                 (UINT32)(Page + 1), (UINT32)Pages);
  } else {
    AsciiSPrint (Footer, sizeof (Footer), "Page %d of %d  -  any key: back to menu",
                 (UINT32)(Page + 1), (UINT32)Pages);
  }
  BootGfxCentered (mGfxMode.Height - 24, 1, Footer, BOOTGFX_HINT);
  BootGfxScreenshotCopy ();
}

STATIC
BOOLEAN
BootGfxFail (
  IN CONST CHAR8  *Reason
  )
{
  AsciiSPrint (mGfxModeName, sizeof (mGfxModeName), "%a", Reason);
  return FALSE;
}

BOOLEAN
Sse42HvBootGfxBegin (
  VOID
  )
{
  SSE42HV_GFX_MODE  Mode;
  UINT16            Current;
  UINT16            Chosen;

  if (mGfxActive) {
    return TRUE;
  }

  if (!mGfxInited) {
    //
    // The driver is loaded first and, on the legacy-BIOS path, its panic
    // screen has already reserved the last free sub-1-MiB pages for the INT 10h
    // thunk.  Use the driver's published services when they are there; only a
    // chain with an older/absent driver falls back to this module's own thunk
    // (which then asks for a lower ceiling so it cannot take the driver's).
    //
    if ((gBS != NULL) && (gBS->LocateProtocol != NULL)) {
      if (EFI_ERROR (gBS->LocateProtocol (&gSse42HvGfxProtocolGuid, NULL, (VOID **)&mGfxProtocol))) {
        mGfxProtocol = NULL;
      }
    }
    if ((mGfxProtocol != NULL) &&
        ((mGfxProtocol->Version != SSE42HV_GFX_PROTOCOL_VERSION) ||
         (mGfxProtocol->SelectMode == NULL) ||
         (mGfxProtocol->GetVbeCurrentMode == NULL) ||
         (mGfxProtocol->GetVbeModeInfo == NULL) ||
         (mGfxProtocol->PickVbeMode == NULL) ||
         (mGfxProtocol->SetVbeMode == NULL) ||
         (mGfxProtocol->SetTextMode == NULL) ||
         (mGfxProtocol->ThunkReady == NULL))) {
      mGfxProtocol = NULL;
    }
    if (mGfxProtocol == NULL) {
      Sse42HvGfxVideoInit (TRUE, 0x60000);
    }
    mGfxInited = TRUE;
  }

  //
  // 1. A mode that is already graphics: GOP under OVMF, or a VBE graphics mode
  //    a previous boot stage left up.  Do not change it, so End() has nothing
  //    to restore.
  //
  if (BootGfxSelectMode (&Mode) &&
      (Mode.Width >= 640) && (Mode.Height >= 480) &&
      (Mode.Width <= 1024) && (Mode.Height <= 768)) {
    CopyMem (&mGfxMode, &Mode, sizeof (mGfxMode));
    mGfxChangedMode = FALSE;
    mGfxActive      = TRUE;
    AsciiSPrint (mGfxModeName, sizeof (mGfxModeName), "%dx%dx%d %a base=0x%lx",
                 (UINT32)mGfxMode.Width, (UINT32)mGfxMode.Height,
                 (UINT32)(mGfxMode.BytesPerPixel * 8),
                 (mGfxMode.Source == SSE42HV_GFX_SRC_GOP) ? "gop" : "vbe",
                 (UINT64)mGfxMode.Base);
    return TRUE;
  }

  //
  // 2. Text mode (or no GOP).  Only the legacy VBE BIOS can create a graphics
  //    mode from here.
  //
  if (!BootGfxThunkReady ()) {
    return BootGfxFail ("skipped:no-vbe-thunk");
  }
  if (!BootGfxGetVbeCurrentMode (&Current)) {
    //
    // A BIOS can answer INT 10h AH=0F (so the thunk works) and still refuse
    // 4F03 because no VBE mode is current.  The menu is in VGA text mode at
    // this point, so restore mode 3 if we end up setting a graphics mode.
    //
    Current = 0x0003;
  }
  if (!BootGfxPickMode (&Chosen)) {
    return BootGfxFail ("skipped:no-vbe-graphics-mode");
  }

  if (Chosen == 0xFFFF) {
    //
    // The current mode already is the chosen one; describe it rather than
    // re-setting it.
    //
    if (!BootGfxGetVbeModeInfo (Current, &mGfxMode)) {
      return BootGfxFail ("skipped:mode-info-failed");
    }
    mGfxChangedMode = FALSE;
  } else {
    if (!BootGfxSetVbeMode (Chosen)) {
      return BootGfxFail ("skipped:set-mode-failed");
    }
    if (!BootGfxGetVbeModeInfo (Chosen, &mGfxMode)) {
      return BootGfxFail ("skipped:mode-info-failed");
    }
    mGfxSavedMode   = Current;
    mGfxChangedMode = TRUE;
  }

  if (!Sse42HvGfxModeValidate (&mGfxMode)) {
    return BootGfxFail ("skipped:mode-invalid");
  }

  mGfxActive = TRUE;
  AsciiSPrint (mGfxModeName, sizeof (mGfxModeName), "%dx%dx%d vbe=0x%x base=0x%lx",
               (UINT32)mGfxMode.Width, (UINT32)mGfxMode.Height,
               (UINT32)(mGfxMode.BytesPerPixel * 8), (UINT32)mGfxMode.VbeMode,
               (UINT64)mGfxMode.Base);
  return TRUE;
}

VOID
Sse42HvBootGfxEnd (
  VOID
  )
{
  if (!mGfxActive) {
    return;
  }

  if (mGfxChangedMode) {
    if ((mGfxSavedMode >= 0x0100) && (mGfxSavedMode != 0xFFFF)) {
      (VOID)BootGfxSetVbeMode (mGfxSavedMode);
    } else {
      BootGfxSetTextMode ();
    }
  }

  mGfxActive      = FALSE;
  mGfxChangedMode = FALSE;
  mGfxModeName[0] = '\0';
}

CONST CHAR8 *
Sse42HvBootGfxModeName (
  VOID
  )
{
  return mGfxModeName;
}
