/** @file
  Graphics mode, proportional antialiased text and the JPEG logo.  See
  Sse42HvBootGfx.h.

  Layout is computed from the real mode dimensions; all type is proportional
  and antialiased, at fractional scales (so 800x600 and 1024x768 both get a
  legible body and a large title).  The faces are the two Helvetica Bold BDF
  imports: both carry real per-glyph DWIDTH advances (body 'i' 5 px, 'W' 17 px
  at 1.0x), so the pen follows GfxFontAdvancePixels() literally - there is no
  nominal-cell fallback for either face.  The logo is a 256x256 JPEG decoded at
  boot by picojpeg - ~25 KB in the image instead of the old 131 KB RGB565
  array - generated from a square crop of the circular emblem, so it is drawn
  1:1 in aspect.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include "Sse42HvBootGfx.h"
#include "Sse42HvBootText.h"
#include "Sse42HvGfxDraw.h"
#include "Sse42HvGfxVideo.h"
#include "Sse42HvGfxProtocol.h"
#include "Sse42HvLogoJpeg.h"
#include "Sse42HvVersion.h"

#include "gfxdecode.h"

#include "Sse42HvFontHelvB14.h"
#include "Sse42HvFontHelvB24.h"

#include "picojpeg.h"

//
// Palette (0x00RRGGBB).  Black background, as the user's reference screen; the
// accent colours are chosen to survive RGB565 quantisation (the framebuffer
// path expands 565 back to 888, see docs/screenshots/README.md): #FFE87C ->
// #FFEB7B, #FFA64D -> #FFA64A, #A0A0A0 -> #A2A2A2, #0000A0 -> #0000A2.
//
#define BOOTGFX_BG            0x000000u
#define BOOTGFX_TITLE         0xFFFFFFu
#define BOOTGFX_TEXT          0xC8D0E0u
#define BOOTGFX_VERSION       0x7FA8D0u
#define BOOTGFX_COPYRIGHT     0xFFE87Cu
#define BOOTGFX_SUPPORT       0xFFA64Du
#define BOOTGFX_URL           0x5BD1E6u
#define BOOTGFX_HINT          0xA0A0A0u
#define BOOTGFX_ACCENT        0xE23A5Au
#define BOOTGFX_BULLET        0xE8C060u
#define BOOTGFX_PANEL         0x111C30u
#define BOOTGFX_SELECTED      0x1E3A5Fu
//
// Key hints: white text on a blue band.  The pair is passed per run to
// Sse42HvBootGfxDrawTextRuns, so the page owns the look; the text-mode fallback
// uses the same effect through VGA attribute 0x1F.
//
#define BOOTGFX_KEY_FG        0xFFFFFFu
#define BOOTGFX_KEY_BG        0x0000A0u

#define BOOTGFX_MARGIN        32u

//
// The largest VBE mode the menu will use.  The shipped build is 1024x768; the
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
STATIC UINTN   mShotLastBytes;
STATIC UINTN   mShotLastBuffer;
STATIC UINTN   mShotLastPages;
STATIC UINTN   mShotLastHeight;
STATIC UINTN   mShotLastStride;
STATIC UINTN   mShotLastBpp;
STATIC UINTN   mShotLastBase;
#endif

STATIC BOOLEAN            mGfxActive;
STATIC BOOLEAN            mGfxInited;
STATIC BOOLEAN            mGfxChangedMode;
STATIC UINT16             mGfxSavedMode;
STATIC SSE42HV_GFX_MODE   mGfxMode;
STATIC CHAR8              mGfxModeName[64];
STATIC SSE42HV_GFX_PROTOCOL  *mGfxProtocol;

//
// The faces this executable links and the runtime KAT covers: exactly the two
// Helvetica faces the menu draws with.  The four legacy ISO/Marlin blobs stay
// committed in hw/fonts/data and stay in the host round trip (the format's
// regression set), but they are no longer linked here: linking them bought the
// binary nothing, and they were linked only because this KAT used to cover
// them.  Host round trip = format coverage (six faces); runtime KAT = what
// ships (two faces).
//
typedef struct {
  CONST UINT8  *Blob;
  UINT32       Size;
  UINT32       ExpectedHash;
} BOOT_FACE_BLOB;

STATIC CONST BOOT_FACE_BLOB  mFaceBlobs[2] = {
  { mSse42HvFontHelvB14, SSE42HV_FONT_HELVB14_BYTES, SSE42HV_FONT_HELVB14_HASH },
  { mSse42HvFontHelvB24, SSE42HV_FONT_HELVB24_BYTES, SSE42HV_FONT_HELVB24_HASH },
};

STATIC GFX_FONT  mTitleFace;
STATIC GFX_FONT  mBodyFace;
STATIC BOOLEAN   mFacesReady;
STATIC UINT32    mFontKatMask;

//
// The logo: a JPEG in the image, decoded once per graphics session into a
// pool buffer.  256x256 RGB is 196,608 bytes, which is why this is allocated
// on demand and freed by Sse42HvBootGfxEnd().
//
#define BOOTGFX_LOGO_STATE_UNTRIED  0u
#define BOOTGFX_LOGO_STATE_READY    1u
#define BOOTGFX_LOGO_STATE_FAILED   2u

STATIC UINT8   *mLogoImage;
STATIC UINT32   mLogoState;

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
  mShotLastHeight = mGfxMode.Height;
  mShotLastStride = mGfxMode.Stride;
  mShotLastBpp    = mGfxMode.BytesPerPixel;
  mShotLastBase   = (UINTN)mGfxMode.Base;
  Bytes = (UINTN)mGfxMode.Height * mGfxMode.Stride * mGfxMode.BytesPerPixel;
  mShotLastBytes  = Bytes;
  if (Bytes == 0) {
    return;
  }
  Pages = (Bytes + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE;
  if (mShotBuffer == NULL) {
    //
    // TEST ONLY: reserve the copy buffer.  The first candidate is the address
    // every previous capture used.  It can be taken on a given revision (the
    // hypervisor's own allocations move), and AllocatePages at a fixed
    // address has to be *successful*: a bare write through an unmapped
    // virtual address is not the physical page the host reads.  Try a short
    // list and report which one succeeded; the capture tool reads that from
    // COM1 and points BX_VGA_GEOM at it.
    //
    STATIC CONST UINTN  Candidates[] = {
      0x20000000u, 0x10000000u, 0x30000000u, 0x08000000u, 0x18000000u
    };
    UINTN  Index;

    for (Index = 0; Index < ARRAY_SIZE (Candidates); Index++) {
      Address = Candidates[Index];
      if (!EFI_ERROR (gBS->AllocatePages (AllocateAddress, EfiLoaderData, Pages,
                                          &Address))) {
        mShotBuffer = (UINT8 *)(UINTN)Address;
        mShotPages  = Pages;
        break;
      }
    }
    if (mShotBuffer == NULL) {
      // No candidate was free: do not write through a possibly unmapped
      // virtual address; leave the camera empty and say so.
      mShotLastBytes = 0;
      return;
    }
  }
  if (Pages > mShotPages) {
    return;
  }
  mShotLastBuffer = (UINTN)mShotBuffer;
  mShotLastPages  = Pages;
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

/**
  Copy the finished framebuffer to the dump buffer.  Called by every page
  painter, so a capture always sees the complete screen.
**/
VOID
Sse42HvBootGfxPresent (
  VOID
  )
{
  BootGfxScreenshotCopy ();
}

#ifdef SSE42HV_BOOTMENU_SCREENSHOT
VOID
Sse42HvBootGfxScreenshotInfo (
  OUT UINTN  *Bytes,
  OUT UINTN  *Pages,
  OUT UINTN  *Buffer,
  OUT UINTN  *Height,
  OUT UINTN  *Stride,
  OUT UINTN  *BytesPerPixel,
  OUT UINTN  *Base
  )
{
  *Bytes         = mShotLastBytes;
  *Pages         = mShotLastPages;
  *Buffer        = mShotLastBuffer;
  *Height        = mShotLastHeight;
  *Stride        = mShotLastStride;
  *BytesPerPixel = mShotLastBpp;
  *Base          = mShotLastBase;
}
#endif

//
// ---------------------------------------------------------------------------
// Fonts
// ---------------------------------------------------------------------------
//

STATIC
BOOLEAN
BootGfxParseFaces (
  VOID
  )
{
  if (mFacesReady) {
    return TRUE;
  }

  if (!GfxFontParse (&mTitleFace, mSse42HvFontHelvB24,
                     SSE42HV_FONT_HELVB24_BYTES)) {
    return FALSE;
  }

  //
  // The body face is the HelvB14 BDF import.  A BDF carries a real per-glyph
  // DWIDTH, so every stored advance differs where the design does: 5 px for
  // 'i', 17 px for 'W' at 1.0x.  The decoder's NominalAdvance fallback
  // therefore never engages for this face, and the pen advances by the stored
  // byte.  The old nominal-cell ISO face stays committed for the host round
  // trip only; it is not linked here.
  //
  if (!GfxFontParse (&mBodyFace, mSse42HvFontHelvB14,
                     SSE42HV_FONT_HELVB14_BYTES)) {
    return FALSE;
  }

  mFacesReady = TRUE;
  return TRUE;
}

BOOLEAN
Sse42HvBootGfxFontKat (
  VOID
  )
{
  UINTN   Index;
  UINT32  Hash;

  mFontKatMask = 0;
  for (Index = 0; Index < ARRAY_SIZE (mFaceBlobs); Index++) {
    GFX_FONT  Font;

    if (!GfxFontParse (&Font, mFaceBlobs[Index].Blob, mFaceBlobs[Index].Size)) {
      mFontKatMask |= (1u << Index);
      continue;
    }

    Hash = GfxFontHash (&Font, 2166136261u);
    if (Hash != mFaceBlobs[Index].ExpectedHash) {
      mFontKatMask |= (1u << Index);
    }
  }

  return (BOOLEAN)(mFontKatMask == 0);
}

UINT32
Sse42HvBootGfxFontKatFailures (
  VOID
  )
{
  return mFontKatMask;
}

/**
  Layout self-test: the body face must really be proportional.

  The measured widths come from the same Sse42HvBootGfxTextWidth() the menu
  centres with, which sums GfxFontAdvancePixels() per glyph - the decoder's
  pitch rule, not a per-character constant.  "WWWW" must be at least 25% wider
  than "iiii"; on the HelvB14 body face that is 68 vs 20 font pixels at 1.0x
  (the stored DWIDTHs are 5 px for 'i' and 17 px for 'W', so the rule uses the
  real advances directly).  The old store-a-nominal-cell behaviour on the
  legacy ISO face gave 24 vs 24 and would fail here, before the menu paints a
  monospaced screen.
**/
BOOLEAN
Sse42HvBootGfxLayoutKat (
  OUT UINT32  *IiiiWidth,
  OUT UINT32  *WwwwWidth
  )
{
  UINT32  Narrow;
  UINT32  Wide;

  if ((IiiiWidth == NULL) || (WwwwWidth == NULL)) {
    return FALSE;
  }

  *IiiiWidth = 0;
  *WwwwWidth = 0;

  if (!BootGfxParseFaces ()) {
    return FALSE;
  }

  Narrow = Sse42HvBootGfxTextWidth (
             SSE42HV_BOOT_FACE_BODY,
             SSE42HV_BOOT_SCALE_ONE,
             "iiii"
             );
  Wide   = Sse42HvBootGfxTextWidth (
             SSE42HV_BOOT_FACE_BODY,
             SSE42HV_BOOT_SCALE_ONE,
             "WWWW"
             );

  *IiiiWidth = Narrow;
  *WwwwWidth = Wide;

  //
  // Require a meaningful margin (25%): a face that advances every glyph by the
  // same cell width returns equal widths here, and must stop the boot rather
  // than paint fixed spacing again.
  //
  return (BOOLEAN)((Narrow != 0) &&
                   (((UINT64)Narrow * 5u) <= ((UINT64)Wide * 4u)));
}

STATIC
CONST GFX_FONT *
BootGfxFace (
  IN UINTN  Face
  )
{
  if (!mFacesReady) {
    return NULL;
  }

  return (Face == SSE42HV_BOOT_FACE_TITLE) ? &mTitleFace : &mBodyFace;
}

UINT32
Sse42HvBootGfxLineHeight (
  IN UINTN   Face,
  IN UINT32  Scale16
  )
{
  CONST GFX_FONT  *Font;

  Font = BootGfxFace (Face);
  if ((Font == NULL) || (Scale16 == 0)) {
    return 0;
  }

  return (UINT32)(((UINT64)Font->Height * Scale16 + 0xFFFFu) >> 16);
}

UINT32
Sse42HvBootGfxAscent (
  IN UINTN   Face,
  IN UINT32  Scale16
  )
{
  CONST GFX_FONT  *Font;

  Font = BootGfxFace (Face);
  if ((Font == NULL) || (Scale16 == 0)) {
    return 0;
  }

  return (UINT32)(((UINT64)Font->Ascent * Scale16 + 0xFFFFu) >> 16);
}

UINT32
Sse42HvBootGfxTextWidth (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN CONST CHAR8  *Text
  )
{
  CONST GFX_FONT  *Font;
  GFX_GLYPH       Glyph;
  UINT32          Width;
  UINTN           Index;

  Font = BootGfxFace (Face);
  if ((Font == NULL) || (Text == NULL) || (Scale16 == 0)) {
    return 0;
  }

  Width = 0;
  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (!GfxFontGlyph (Font, (UINT8)Text[Index], &Glyph)) {
      Width += (UINT32)(((UINT64)Font->FixedAdvance * Scale16 + 0x8000u) >> 16);
      continue;
    }

    Width += (UINT32)(((UINT64)GfxFontAdvancePixels (Font, &Glyph) * Scale16 + 0x8000u) >> 16);
  }

  return Width;
}

/**
  Blend one glyph into the framebuffer with area-coverage antialiasing.

  For every destination pixel, sixteen sub-samples (4x4) are mapped back into
  glyph space; the number that land inside a set glyph pixel becomes the alpha
  of the blend.  The mapping is exact integer arithmetic (1/8 pixel units), so
  a fractional scale produces genuinely grey edge pixels instead of a hard
  duplicated/dropped row.
**/
STATIC
VOID
BootGfxBlitGlyph (
  IN CONST GFX_GLYPH  *Glyph,
  IN UINT32            X,
  IN UINT32            Y,
  IN UINT32            Scale16,
  IN UINT32            Rgb
  )
{
  UINT32  DestWidth;
  UINT32  DestHeight;
  UINT32  Dx;
  UINT32  Dy;
  UINT32  Stride;

  if ((Glyph->Width == 0) || (Glyph->Height == 0) || (Scale16 == 0)) {
    return;
  }

  DestWidth  = (UINT32)(((UINT64)Glyph->Width * Scale16 + 0xFFFFu) >> 16);
  DestHeight = (UINT32)(((UINT64)Glyph->Height * Scale16 + 0xFFFFu) >> 16);
  Stride     = (Glyph->Width + 7u) / 8u;

  for (Dy = 0; Dy < DestHeight; Dy++) {
    UINT32  RowY[4];
    UINT32  RowBits[4];
    UINTN   Sub;
    BOOLEAN AnyRow;

    //
    // The four source rows this destination row samples.  A row outside the
    // glyph is blank, so the pixel stays untouched there.
    //
    AnyRow = FALSE;
    for (Sub = 0; Sub < 4; Sub++) {
      UINT32  Pos8;
      UINT32  Row;

      Pos8   = (UINT32)((((UINT64)(Dy * 8u + 2u * Sub + 1u)) << 16) / Scale16);
      Row    = Pos8 >> 3;
      RowY[Sub] = Row;
      RowBits[Sub] = (Row < Glyph->Height) ? 1u : 0u;
      if (RowBits[Sub] != 0) {
        AnyRow = TRUE;
      }
    }

    if (!AnyRow) {
      continue;
    }

    for (Dx = 0; Dx < DestWidth; Dx++) {
      UINT32  Col[4];
      UINT32  Coverage;
      UINT32  Alpha;

      for (Sub = 0; Sub < 4; Sub++) {
        UINT32  Pos8;

        Pos8    = (UINT32)((((UINT64)(Dx * 8u + 2u * Sub + 1u)) << 16) / Scale16);
        Col[Sub] = Pos8 >> 3;
      }

      Coverage = 0;
      for (Sub = 0; Sub < 4; Sub++) {
        UINT32  Row;
        UINT32  Bits;
        UINTN   Index;

        Row = RowY[Sub];
        if (Row >= Glyph->Height) {
          continue;
        }

        Bits = 0;
        for (Index = 0; Index < 4; Index++) {
          UINT32  Column;

          Column = Col[Index];
          if (Column >= Glyph->Width) {
            continue;
          }

          if ((Glyph->Bits[Row * Stride + (Column >> 3)] &
               (UINT8)(0x80u >> (Column & 7u))) != 0) {
            Bits++;
          }
        }

        Coverage += Bits;
      }

      if (Coverage == 0) {
        continue;
      }

      Alpha = (Coverage * 255u + 8u) / 16u;
      Sse42HvGfxBlendPixel (&mGfxMode, X + Dx, Y + Dy, Rgb, Alpha);
    }
  }
}

UINT32
Sse42HvBootGfxDrawText (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN UINT32       X,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Rgb
  )
{
  CONST GFX_FONT  *Font;
  GFX_GLYPH       Glyph;
  UINT32          PenX;
  UINTN           Index;

  Font = BootGfxFace (Face);
  if ((Font == NULL) || (Text == NULL) || (Scale16 == 0)) {
    return 0;
  }

  PenX = X;
  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (!GfxFontGlyph (Font, (UINT8)Text[Index], &Glyph)) {
      PenX += (UINT32)(((UINT64)Font->FixedAdvance * Scale16 + 0x8000u) >> 16);
      continue;
    }

    BootGfxBlitGlyph (
      &Glyph,
      PenX + (UINT32)(((UINT64)Glyph.OffsetX * Scale16 + 0x8000u) >> 16),
      Y    + (UINT32)(((UINT64)Glyph.OffsetY * Scale16 + 0x8000u) >> 16),
      Scale16,
      Rgb
      );

    PenX += (UINT32)(((UINT64)GfxFontAdvancePixels (Font, &Glyph) * Scale16 + 0x8000u) >> 16);
  }

  return PenX - X;
}

VOID
Sse42HvBootGfxDrawTextCentered (
  IN UINTN        Face,
  IN UINT32       Scale16,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Rgb
  )
{
  UINT32  Width;

  if (!mGfxActive || (Text == NULL)) {
    return;
  }

  Width = Sse42HvBootGfxTextWidth (Face, Scale16, Text);
  if (Width >= mGfxMode.Width) {
    Width = mGfxMode.Width;
  }

  (VOID)Sse42HvBootGfxDrawText (Face, Scale16, (mGfxMode.Width - Width) / 2,
                                Y, Text, Rgb);
}

UINT32
Sse42HvBootGfxTextRunsWidth (
  IN UINTN                        Face,
  IN UINT32                       Scale16,
  IN CONST SSE42HV_BOOT_TEXT_RUN  *Runs,
  IN UINTN                        RunCount
  )
{
  UINT32  Width;
  UINTN   Index;

  if ((Runs == NULL) || (RunCount == 0)) {
    return 0;
  }

  Width = 0;
  for (Index = 0; Index < RunCount; Index++) {
    Width += Sse42HvBootGfxTextWidth (Face, Scale16, Runs[Index].Text);
  }
  return Width;
}

UINT32
Sse42HvBootGfxDrawTextRuns (
  IN UINTN                        Face,
  IN UINT32                       Scale16,
  IN UINT32                       X,
  IN UINT32                       Y,
  IN CONST SSE42HV_BOOT_TEXT_RUN  *Runs,
  IN UINTN                        RunCount
  )
{
  UINT32  PenX;
  UINT32  LineHeight;
  UINTN   Index;

  if ((Runs == NULL) || (RunCount == 0)) {
    return 0;
  }

  PenX       = X;
  LineHeight = Sse42HvBootGfxLineHeight (Face, Scale16);
  for (Index = 0; Index < RunCount; Index++) {
    UINT32  Width;

    if ((Runs[Index].Text == NULL) || (Scale16 == 0)) {
      continue;
    }

    Width = Sse42HvBootGfxTextWidth (Face, Scale16, Runs[Index].Text);

    //
    // The background is the run's own text box: its measured advance by one
    // line cell.  Filling only when the page is live also keeps this callable
    // before a mode exists (the measuring path above still returns widths).
    //
    if (mGfxActive && (Width != 0)) {
      Sse42HvBootGfxFill (PenX, Y, Width, LineHeight, Runs[Index].BackgroundRgb);
    }

    (VOID)Sse42HvBootGfxDrawText (Face, Scale16, PenX, Y, Runs[Index].Text,
                                  Runs[Index].ForegroundRgb);
    PenX += Width;
  }

  return PenX - X;
}

VOID
Sse42HvBootGfxFill (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  Width,
  IN UINT32  Height,
  IN UINT32  Rgb
  )
{
  if (!mGfxActive) {
    return;
  }

  Sse42HvGfxFillRect (&mGfxMode, X, Y, Width, Height,
                      Sse42HvGfxPackColor (&mGfxMode, Rgb));
}

VOID
Sse42HvBootGfxClear (
  IN UINT32  Rgb
  )
{
  if (!mGfxActive) {
    return;
  }

  Sse42HvGfxFillRect (&mGfxMode, 0, 0, mGfxMode.Width, mGfxMode.Height,
                      Sse42HvGfxPackColor (&mGfxMode, Rgb));
}

UINT32
Sse42HvBootGfxWidth (
  VOID
  )
{
  return mGfxActive ? mGfxMode.Width : 0;
}

UINT32
Sse42HvBootGfxHeight (
  VOID
  )
{
  return mGfxActive ? mGfxMode.Height : 0;
}

UINT32
Sse42HvBootGfxFaceHeight (
  IN UINTN  Face
  )
{
  CONST GFX_FONT  *Font;

  Font = BootGfxFace (Face);
  return (Font == NULL) ? 0u : (UINT32)Font->Height;
}

//
// ---------------------------------------------------------------------------
// Logo: a JPEG decoded by picojpeg
// ---------------------------------------------------------------------------
//

STATIC UINT32          mJpegPos;
STATIC CONST UINT8    *mJpegData;
STATIC UINT32          mJpegSize;

STATIC
UINT8
BootGfxJpegRead (
  UINT8  *Buffer,
  UINT8   BufferSize,
  UINT8  *Read,
  VOID   *Context
  )
{
  UINT32  Remaining;
  UINT32  Count;

  (VOID)Context;

  Remaining = mJpegSize - mJpegPos;
  Count     = (Remaining < BufferSize) ? Remaining : BufferSize;
  if (Count != 0) {
    CopyMem (Buffer, mJpegData + mJpegPos, Count);
  }

  *Read    = (UINT8)Count;
  mJpegPos += Count;
  return 0;
}

/**
  Decode the embedded JPEG once.  Any failure is non-fatal: the menu then
  draws without a logo, and the caller logs it.
**/
STATIC
BOOLEAN
BootGfxLogoDecode (
  VOID
  )
{
  pjpeg_image_info_t  Info;
  UINT8               Status;
  UINT8              *Image;
  UINT32              Bytes;
  UINT32              Mx;
  UINT32              My;

  if (mLogoState == BOOTGFX_LOGO_STATE_READY) {
    return TRUE;
  }

  if (mLogoState == BOOTGFX_LOGO_STATE_FAILED) {
    return FALSE;
  }

  mJpegData = mSse42HvLogoJpeg;
  mJpegSize = SSE42HV_LOGO_JPEG_BYTES;
  mJpegPos  = 0;

  Status = pjpeg_decode_init (&Info, BootGfxJpegRead, NULL, 0);
  if (Status != 0) {
    mLogoState = BOOTGFX_LOGO_STATE_FAILED;
    return FALSE;
  }

  if ((Info.m_width != SSE42HV_LOGO_JPEG_WIDTH) ||
      (Info.m_height != SSE42HV_LOGO_JPEG_HEIGHT)) {
    mLogoState = BOOTGFX_LOGO_STATE_FAILED;
    return FALSE;
  }

  Bytes = (UINT32)Info.m_width * (UINT32)Info.m_height * 3u;
  Image = AllocatePool (Bytes);
  if (Image == NULL) {
    mLogoState = BOOTGFX_LOGO_STATE_FAILED;
    return FALSE;
  }

  for (My = 0; My < Info.m_MCUSPerCol; My++) {
    for (Mx = 0; Mx < Info.m_MCUSPerRow; Mx++) {
      UINT32  X0;
      UINT32  Y0;
      UINT32  Y;
      UINT32  X;

      Status = pjpeg_decode_mcu ();
      if (Status != 0) {
        FreePool (Image);
        mLogoState = BOOTGFX_LOGO_STATE_FAILED;
        return FALSE;
      }

      X0 = Mx * Info.m_MCUWidth;
      Y0 = My * Info.m_MCUHeight;

      for (Y = 0; Y < Info.m_MCUHeight; Y += 8) {
        UINT32  BlockY;

        for (X = 0; X < Info.m_MCUWidth; X += 8) {
          UINT32        Src;
          UINT32        BlockX;
          CONST UINT8  *SrcR;
          CONST UINT8  *SrcG;
          CONST UINT8  *SrcB;

          Src    = X * 8u + Y * 16u;
          SrcR   = Info.m_pMCUBufR + Src;
          SrcG   = Info.m_pMCUBufG + Src;
          SrcB   = Info.m_pMCUBufB + Src;

          for (BlockY = 0; (BlockY < 8) && ((Y0 + Y + BlockY) < Info.m_height); BlockY++) {
            UINT32  Ry;
            UINT8  *Dst;

            Ry  = (Y0 + Y + BlockY) * Info.m_width;
            for (BlockX = 0; (BlockX < 8) && ((X0 + X + BlockX) < Info.m_width); BlockX++) {
              Dst = Image + (Ry + X0 + X + BlockX) * 3u;
              Dst[0] = SrcR[BlockX];
              Dst[1] = SrcG[BlockX];
              Dst[2] = SrcB[BlockX];
            }

            SrcR += 8;
            SrcG += 8;
            SrcB += 8;
          }
        }
      }
    }
  }

  mLogoImage  = Image;
  mLogoState  = BOOTGFX_LOGO_STATE_READY;
  return TRUE;
}

BOOLEAN
Sse42HvBootGfxLogoReady (
  VOID
  )
{
  return (BOOLEAN)(mLogoState == BOOTGFX_LOGO_STATE_READY);
}

VOID
Sse42HvBootGfxDrawLogo (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  Size
  )
{
  UINT32  Dx;
  UINT32  Dy;

  if (!mGfxActive || (Size == 0) || !BootGfxLogoDecode ()) {
    return;
  }

  //
  // Both axes map a square source (SSE42HV_LOGO_JPEG_WIDTH ==
  // SSE42HV_LOGO_JPEG_HEIGHT, enforced in Sse42HvLogoJpeg.h) onto a Size x Size
  // destination through the same Size denominator: one scale, no independent
  // X/Y stretch.  The asset itself is a square crop of the circular emblem
  // (tools/mk_logo.py), so the circle stays a circle here.
  //
  for (Dy = 0; Dy < Size; Dy++) {
    UINT32  Sy;

    Sy = (UINT32)(((UINT64)Dy * SSE42HV_LOGO_JPEG_HEIGHT) / Size);
    if (Sy >= SSE42HV_LOGO_JPEG_HEIGHT) {
      Sy = SSE42HV_LOGO_JPEG_HEIGHT - 1u;
    }

    for (Dx = 0; Dx < Size; Dx++) {
      UINT32        Sx;
      CONST UINT8  *Src;

      Sx = (UINT32)(((UINT64)Dx * SSE42HV_LOGO_JPEG_WIDTH) / Size);
      if (Sx >= SSE42HV_LOGO_JPEG_WIDTH) {
        Sx = SSE42HV_LOGO_JPEG_WIDTH - 1u;
      }

      Src = mLogoImage + (Sy * SSE42HV_LOGO_JPEG_WIDTH + Sx) * 3u;
      Sse42HvGfxBlendPixel (
        &mGfxMode,
        X + Dx,
        Y + Dy,
        ((UINT32)Src[0] << 16) | ((UINT32)Src[1] << 8) | Src[2],
        255
        );
    }
  }
}

//
// ---------------------------------------------------------------------------
// Support page
// ---------------------------------------------------------------------------
//

STATIC
UINT32
BootGfxBodyScale (
  VOID
  )
{
  //
  // One body line takes about 1/38 of the screen height: 20 px at 768,
  // 15.8 px at 600.  Fractional on purpose - the antialiasing makes it clean.
  //
  if (!mGfxActive || (mGfxMode.Height == 0)) {
    return SSE42HV_BOOT_SCALE_ONE;
  }

  return (UINT32)(((UINT64)mGfxMode.Height << 16) / 38u / mBodyFace.Height);
}

STATIC
UINT32
BootGfxTitleScale (
  VOID
  )
{
  if (!mGfxActive || (mGfxMode.Height == 0)) {
    return SSE42HV_BOOT_SCALE_ONE;
  }

  return (UINT32)(((UINT64)mGfxMode.Height << 16) / 22u / mTitleFace.Height);
}

/**
  Average advance of the body face, in font pixels, over the printable range.
  Used to size the wrapping column count; one pass over 95 glyphs at boot.
**/
STATIC
UINT32
BootGfxAverageAdvance (
  IN CONST GFX_FONT  *Font
  )
{
  GFX_GLYPH  Glyph;
  UINT32     Total;
  UINT32     Count;
  UINTN      Code;

  Total = 0;
  Count = 0;
  for (Code = 0x20; Code < 0x7F; Code++) {
    if (!GfxFontGlyph (Font, (UINT8)Code, &Glyph)) {
      continue;
    }

    Total += GfxFontAdvancePixels (Font, &Glyph);
    Count++;
  }

  if (Count == 0) {
    return Font->Height;
  }

  return (Total + Count - 1u) / Count;
}

UINTN
Sse42HvBootGfxSupportColumns (
  VOID
  )
{
  UINTN   Columns;
  UINT32  Advance;
  UINT32  Scale;

  if (!mGfxActive || !mFacesReady) {
    return 78;
  }

  Scale = BootGfxBodyScale ();
  Advance = BootGfxAverageAdvance (&mBodyFace);
  if (Advance == 0) {
    Advance = 6;
  }

  Advance = (UINT32)(((UINT64)Advance * Scale + 0x8000u) >> 16);
  if ((Advance == 0) || (mGfxMode.Width <= 2u * BOOTGFX_MARGIN + Advance)) {
    return 24;
  }

  Columns = (mGfxMode.Width - 2u * BOOTGFX_MARGIN) / Advance;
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
  UINTN   Rows;
  UINT32  Top;
  UINT32  Line;
  UINT32  Footer;

  if (!mGfxActive || !mFacesReady) {
    return 18;
  }

  Top    = 24u + Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_TITLE, BootGfxTitleScale ()) + 24u;
  Footer = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, BootGfxBodyScale ()) * 2u;
  Line   = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, BootGfxBodyScale ());
  if ((Line == 0) || (mGfxMode.Height <= Top + Footer + Line)) {
    return 1;
  }

  Rows = (mGfxMode.Height - Top - Footer) / Line;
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
  UINT32  Scale;
  UINT32  TitleScale;
  UINT32  Y;
  UINT32  Line;
  UINT32  RuleWidth;

  if (!mGfxActive || !mFacesReady || (Text == NULL) || (Pages == 0)) {
    return;
  }

  Sse42HvBootGfxClear (BOOTGFX_BG);

  Scale      = BootGfxBodyScale ();
  TitleScale = BootGfxTitleScale ();

  (VOID)Sse42HvBootGfxDrawText (
           SSE42HV_BOOT_FACE_TITLE, TitleScale,
           (mGfxMode.Width - Sse42HvBootGfxTextWidth (SSE42HV_BOOT_FACE_TITLE,
                                                      TitleScale,
                                                      SSE42HV_BOOT_SUPPORT_TITLE)) / 2,
           24,
           SSE42HV_BOOT_SUPPORT_TITLE,
           BOOTGFX_TITLE
           );

  RuleWidth = mGfxMode.Width / 2u;
  Sse42HvBootGfxFill ((mGfxMode.Width - RuleWidth) / 2u,
                      24u + Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_TITLE, TitleScale) + 8u,
                      RuleWidth, 3u, BOOTGFX_ACCENT);

  Rows  = Sse42HvBootGfxSupportRows ();
  Index = Page * Rows;
  Line  = Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_BODY, Scale);
  Y     = 24u + Sse42HvBootGfxLineHeight (SSE42HV_BOOT_FACE_TITLE, TitleScale) + 24u;

  for (Row = 0; (Row < Rows) && (Index < Text->Count); Row++, Index++) {
    UINT32       Foreground;
    CONST CHAR8  *Content;

    Content    = Text->Lines[Index];
    Foreground = BOOTGFX_TEXT;
    if ((Content[0] == 'h') && (Content[1] == 't') && (Content[2] == 't') && (Content[3] == 'p')) {
      Foreground = BOOTGFX_URL;
    } else if ((Content[0] == ' ') && (Content[1] == ' ') && (Content[2] == '*')) {
      Foreground = BOOTGFX_BULLET;
    }

    (VOID)Sse42HvBootGfxDrawText (SSE42HV_BOOT_FACE_BODY, Scale,
                                  BOOTGFX_MARGIN, Y, Content, Foreground);
    Y += Line;
  }

  //
  // The footer is a key hint too (any key / Esc), so it is drawn with the same
  // styled-run primitive: the bracketed key tokens in white on blue, the
  // sentence around them in the hint grey on the page's black.  The line is
  // centred by measuring the runs with the same renderer that draws them.
  //
  {
    CHAR8                    Prefix[48];
    SSE42HV_BOOT_TEXT_RUN    Runs[5];
    UINTN                    RunCount;
    UINT32                   FooterWidth;

    if (Page + 1 < Pages) {
      AsciiSPrint (Prefix, sizeof (Prefix), "Page %d of %d  -  ",
                   (UINT32)(Page + 1), (UINT32)Pages);
      Runs[0].Text          = Prefix;
      Runs[0].ForegroundRgb = BOOTGFX_HINT;
      Runs[0].BackgroundRgb = BOOTGFX_BG;
      Runs[1].Text          = "[Any key]";
      Runs[1].ForegroundRgb = BOOTGFX_KEY_FG;
      Runs[1].BackgroundRgb = BOOTGFX_KEY_BG;
      Runs[2].Text          = " Next page  -  ";
      Runs[2].ForegroundRgb = BOOTGFX_HINT;
      Runs[2].BackgroundRgb = BOOTGFX_BG;
      Runs[3].Text          = "[Esc]";
      Runs[3].ForegroundRgb = BOOTGFX_KEY_FG;
      Runs[3].BackgroundRgb = BOOTGFX_KEY_BG;
      Runs[4].Text          = " Back to menu";
      Runs[4].ForegroundRgb = BOOTGFX_HINT;
      Runs[4].BackgroundRgb = BOOTGFX_BG;
      RunCount              = ARRAY_SIZE (Runs);
    } else {
      AsciiSPrint (Prefix, sizeof (Prefix), "Page %d of %d  -  ",
                   (UINT32)(Page + 1), (UINT32)Pages);
      Runs[0].Text          = Prefix;
      Runs[0].ForegroundRgb = BOOTGFX_HINT;
      Runs[0].BackgroundRgb = BOOTGFX_BG;
      Runs[1].Text          = "[Any key]";
      Runs[1].ForegroundRgb = BOOTGFX_KEY_FG;
      Runs[1].BackgroundRgb = BOOTGFX_KEY_BG;
      Runs[2].Text          = " Back to menu";
      Runs[2].ForegroundRgb = BOOTGFX_HINT;
      Runs[2].BackgroundRgb = BOOTGFX_BG;
      RunCount              = 3;
    }

    FooterWidth = Sse42HvBootGfxTextRunsWidth (SSE42HV_BOOT_FACE_BODY, Scale,
                                               Runs, RunCount);
    if (FooterWidth >= mGfxMode.Width) {
      FooterWidth = mGfxMode.Width;
    }

    (VOID)Sse42HvBootGfxDrawTextRuns (
             SSE42HV_BOOT_FACE_BODY, Scale,
             (mGfxMode.Width - FooterWidth) / 2u,
             mGfxMode.Height - Line - 8u,
             Runs, RunCount
             );
  }

  Sse42HvBootGfxPresent ();
}

//
// ---------------------------------------------------------------------------
// Mode management
// ---------------------------------------------------------------------------
//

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

  if (!BootGfxParseFaces ()) {
    return BootGfxFail ("skipped:font-table-invalid");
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

BOOLEAN
Sse42HvBootGfxActive (
  VOID
  )
{
  return mGfxActive;
}

VOID
Sse42HvBootGfxEnd (
  VOID
  )
{
  if (mLogoImage != NULL) {
    FreePool (mLogoImage);
    mLogoImage  = NULL;
    mLogoState  = BOOTGFX_LOGO_STATE_UNTRIED;
  }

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
