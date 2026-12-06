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
    3. PcdSse42HvPanicGfxProbe (default FALSE): a bounded write/read/restore
       probe of the cached base.  Off by default because a stale base can point
       into RAM; the probe is a last resort, not part of the shipped posture.
    4. Nothing here works: the caller keeps the VGA text screen and the POST
       code toggle.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_GFX_PANIC_H_
#define SSE42HV_GFX_PANIC_H_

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
#define SSE42HV_GFX_SRC_VBE        1u   ///< INT 10h 4F03/4F01, the OS's current mode
#define SSE42HV_GFX_SRC_GOP        2u   ///< cached at driver entry
#define SSE42HV_GFX_SRC_PROBE      3u   ///< cached base confirmed by the probe
#define SSE42HV_GFX_SRC_VBE_ENTRY  4u   ///< VBE mode recorded at driver entry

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

/**
  Validate a mode descriptor.  Exposed for the self-test.
**/
BOOLEAN
Sse42HvGfxModeValidate (
  IN CONST SSE42HV_GFX_MODE  *Mode
  );

#endif
