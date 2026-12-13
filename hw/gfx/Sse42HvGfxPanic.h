/** @file
  Graphics-mode panic renderer: cached-at-entry mode discovery, VBE query at
  panic time, and an 8x16 text blit into the linear framebuffer.

  The problem this solves (audit N-2): the panic screen is an 80x25 text write
  to 0xB8000.  A guest OS that called ExitBootServices has usually put the
  display in a graphics mode, so those writes land in memory nobody scans out.
  This module paints the same 80x25 screen into the real framebuffer when one
  can be identified, and fails through to the text screen when it cannot.

  Layering (each step bounded, each failure falls through):
    1. VBE INT 10h AX=4F03 (current mode) + AX=4F01 (mode info) through the
       EDK2 BaseLib 16-bit real-mode thunk copied below 1 MiB at driver entry.
       This is the only source that describes the mode the OS actually set.
    2. The GOP mode cached at driver entry (framebuffer base, width, height,
       PixelsPerScanLine, pixel format), validated against absurd values.
    3. Nothing here works: the caller keeps the VGA text screen and the POST
       code toggle.

  There is no write/read/restore probe of the cached base.  This header used to
  describe one behind `PcdSse42HvPanicGfxProbe`, but no translation unit ever
  read that switch: it was declared, listed in the INF and documented, and the
  probe was never implemented.  The PCD was deleted on 2026-12-12 (token
  0x0000002D retired), so a stale cached base is never written to.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_GFX_PANIC_H_
#define SSE42HV_GFX_PANIC_H_

//
// The pixel-format constants, SSE42HV_GFX_MODE and the shared blitter are in
// Sse42HvGfxDraw.h; the mode discovery (GOP cache + INT 10h thunk) is in
// Sse42HvGfxVideo.h.  Both are also built into the boot manager, so they are
// BSD-2-Clause-Patent and this driver-only header just re-exports them.
//
#include "Sse42HvGfxDraw.h"

/**
  Record the current GOP mode and, when a legacy BIOS is present, the VBE
  controller/mode.  Boot services are live.  Must run before the relocated
  image is made: the thunk context and cached mode are read by the panic path
  from whichever copy is current, and all of it points at reserved memory below
  1 MiB.
**/
VOID
Sse42HvGfxInit (
  VOID
  );

/**
  Re-read the GOP mode (boot services must still be live).  The driver can load
  before the firmware's video driver (measured on legacy Clover), and the OS
  loader may have changed the mode by ReadyToBoot/ExitBootServices; call this at
  those points so the cached mode describes the display as late as possible.
  Only the panic path reads the cache.
**/
VOID
Sse42HvGfxRefresh (
  VOID
  );

/**
  Pure self-test for the pieces that can be tested without a framebuffer:
  mode validation (reject absurd base/width/height/stride/bpp/size), glyph
  lookup bounds, font-table sanity and cell geometry.  Returns TRUE on pass.
  Safe to call before Sse42HvGfxInit().
**/
BOOLEAN
Sse42HvGfxSelfTest (
  VOID
  );

/**
  Pick the mode to paint into.  VBE current mode first, then the cached GOP
  mode, then (PCD-gated) the probe.  Returns FALSE when no mode is usable;
  the caller then leaves the VGA text screen as the only display.
**/
BOOLEAN
Sse42HvGfxSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  );

/**
  Blit an 80x25 character/attribute screen into Mode, centred, with a filled
  background and an integer scale factor.  No boot services, no allocation, no
  floating point, no 64-bit division.  Returns FALSE if the geometry cannot be
  rendered (the caller has already painted the text screen).
**/
BOOLEAN
Sse42HvGfxRender (
  IN CONST CHAR8              *Text,      ///< Rows x 80 characters
  IN CONST UINT8              *Attr,      ///< Rows x 80 VGA attributes
  IN UINTN                    Rows,
  IN UINTN                    Cols,
  IN CONST SSE42HV_GFX_MODE   *Mode
  );

/**
  TEST ONLY (PcdSse42HvPanicTest == 3): set a VBE mode through the same thunk
  so a graphics panic can be produced deterministically on legacy firmware.
  Returns TRUE if the mode was accepted.
**/
BOOLEAN
Sse42HvGfxTestSetVbeMode (
  IN UINT16  Mode
  );

#endif
