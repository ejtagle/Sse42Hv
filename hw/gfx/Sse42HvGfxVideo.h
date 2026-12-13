/** @file
  Graphics-mode discovery shared by the DXE driver's panic screen and the boot
  manager's splash/support page.  See Sse42HvGfxVideo.c.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_GFX_VIDEO_H_
#define SSE42HV_GFX_VIDEO_H_

#include <Uefi.h>
#include "Sse42HvGfxDraw.h"

/**
  Initialise the graphics discovery layer.  Call once per image, with boot
  services live.

  @param[in] Enable          FALSE disables the layer entirely (the driver
                             passes FeaturePcdGet (PcdSse42HvPanicGfx), which is
                             its historical gate).
  @param[in] MaxLowAddress   Ceiling for the three reserved pages the real-mode
                             INT 10h thunk needs below 1 MiB.  The driver keeps
                             its historical 0x80000; the boot manager asks for
                             0x60000 because the driver has already reserved
                             0x80000 by the time the splash runs.
**/
VOID
Sse42HvGfxVideoInit (
  IN BOOLEAN                Enable,
  IN EFI_PHYSICAL_ADDRESS   MaxLowAddress
  );

/**
  Re-read the GOP mode and the current VBE mode (boot services must be live).
  The driver calls this at ReadyToBoot and before the deferred launch.
**/
VOID
Sse42HvGfxVideoRefresh (
  VOID
  );

/**
  Pick the mode to paint into: the current VBE mode first, then the GOP mode
  cached at entry, then the VBE mode cached at entry.  Returns FALSE when no
  mode is usable.
**/
BOOLEAN
Sse42HvGfxVideoSelectMode (
  OUT SSE42HV_GFX_MODE  *Mode
  );

/**
  Current VBE mode number (INT 10h AX=4F03).  FALSE if the thunk is not ready
  or the BIOS refuses.  A text mode (below 0x100) is still reported: the caller
  decides whether it is usable.
**/
BOOLEAN
Sse42HvGfxVideoGetVbeCurrentMode (
  OUT UINT16  *Mode
  );

/**
  Describe one VBE mode number through INT 10h AX=4F01.
**/
BOOLEAN
Sse42HvGfxVideoGetVbeModeInfo (
  IN  UINT16              Mode,
  OUT SSE42HV_GFX_MODE    *ModeOut
  );

/**
  Pick a graphics mode for a full-screen page: the largest validated mode up to
  1024x768, 32bpp preferred.  The scan walks 0x100..0x14F through the real-mode
  BIOS (Bochs' numbering differs from VESA's, so a hard-coded table would be
  wrong on one of them).

  @param[out] Mode  The mode to set.  Returns TRUE with *Mode == 0xFFFF when the
                    current mode already is the chosen one, so the caller knows
                    not to restore over it.
**/
BOOLEAN
Sse42HvGfxVideoPickVbeMode (
  OUT UINT16  *Mode
  );

/**
  Set one VBE graphics mode, linear framebuffer requested.  Includes a bounded
  settling pause so the next 4F03/4F01 describes the mode that is on screen.
**/
BOOLEAN
Sse42HvGfxVideoSetVbeMode (
  IN UINT16  Mode
  );

/**
  Restore the VGA 80x25 text mode (INT 10h AX=0003).  No-op when the thunk is
  not ready.
**/
VOID
Sse42HvGfxVideoSetTextMode (
  VOID
  );

/**
  TRUE when the legacy INT 10h thunk is usable (a real-mode BIOS was present).
**/
BOOLEAN
Sse42HvGfxVideoThunkReady (
  VOID
  );

#endif // SSE42HV_GFX_VIDEO_H_
