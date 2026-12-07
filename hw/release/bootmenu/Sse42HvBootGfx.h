/** @file
  Graphical splash and support page for the Sse42Hv boot manager.

  Uses the primitives shared with the driver's graphics panic screen
  (Sse42HvGfxDraw.c) and the same GOP/VBE discovery (Sse42HvGfxVideo.c).  The
  text content and wrapping live in Sse42HvBootText.c so the 80x25 fallback in
  Sse42HvBootMenu.c shows the same words.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_BOOT_GFX_H_
#define SSE42HV_BOOT_GFX_H_

#include <Uefi.h>
#include "Sse42HvBootText.h"

/**
  Enter a graphics mode usable for the splash/support page.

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
  text.  A no-op if Begin failed.  The caller repaints the menu afterwards.
**/
VOID
Sse42HvBootGfxEnd (
  VOID
  );

/**
  A one-line description of the active mode for the COM1 marker stream, e.g.
  "1024x768x32 vbe=0x14b scale=2".  Empty when no mode is active.
**/
CONST CHAR8 *
Sse42HvBootGfxModeName (
  VOID
  );

/**
  Paint the full-screen identity splash: project name at 5x, the one-line
  description at 2x, version/build, copyright, Ko-fi URL, and a large
  procedurally drawn heart below the text.  No effect without an active mode.
**/
VOID
Sse42HvBootGfxDrawSplash (
  VOID
  );

/**
  Number of text columns the support page uses at the active mode and 2x font.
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
  Paint one page of the support panel: title at 3x, body at 2x, page footer.
**/
VOID
Sse42HvBootGfxDrawSupport (
  IN CONST SSE42HV_BOOT_TEXT  *Text,
  IN UINTN                    Page,
  IN UINTN                    Pages
  );

#endif // SSE42HV_BOOT_GFX_H_
