/** @file
  The driver's graphical-mode services, published as an EFI protocol so the
  boot manager can paint its splash/support page through the driver's already
  reserved INT 10h thunk instead of allocating a competing set of low pages.

  Why this exists: the boot manager starts the driver first (fail-closed), and
  on the legacy-BIOS path the driver's panic screen reserves the last free
  sub-1-MiB pages for its VBE thunk.  A second thunk in the boot manager then
  has nowhere to live.  The driver therefore publishes what it already has:
  current-mode selection, the VBE mode scan/set/restore calls, and the GOP/VBE
  mode parser.  The interface is deliberately read/write-mode-only and touches
  no VMX, MSR, ACPI or memory-map state; a failed call returns FALSE and the
  boot manager falls back to its 80x25 text page.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_GFX_PROTOCOL_H_
#define SSE42HV_GFX_PROTOCOL_H_

#include <Uefi.h>
#include "Sse42HvGfxDraw.h"

#define SSE42HV_GFX_PROTOCOL_VERSION  1u

typedef struct _SSE42HV_GFX_PROTOCOL SSE42HV_GFX_PROTOCOL;

/**
  Pick the mode to paint into: current VBE mode, then GOP cache, then VBE entry
  cache.  FALSE when no mode is usable.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_SELECT_MODE) (
  OUT SSE42HV_GFX_MODE  *Mode
  );

/**
  Current VBE mode number; FALSE when the thunk is absent or the BIOS refuses.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_GET_VBE_MODE) (
  OUT UINT16  *Mode
  );

/**
  Describe one VBE mode number.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_GET_VBE_MODE_INFO) (
  IN  UINT16              Mode,
  OUT SSE42HV_GFX_MODE    *ModeOut
  );

/**
  Choose the largest validated VBE graphics mode up to 1024x768.  Returns TRUE
  with *Mode == 0xFFFF when the current mode already is the choice.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_PICK_VBE_MODE) (
  OUT UINT16  *Mode
  );

/**
  Set a VBE graphics mode (linear framebuffer requested) and settle.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_SET_VBE_MODE) (
  IN UINT16  Mode
  );

/**
  Restore the VGA 80x25 text mode.
**/
typedef
VOID
(EFIAPI *SSE42HV_GFX_SET_TEXT_MODE) (
  VOID
  );

/**
  TRUE when the driver's legacy INT 10h thunk is usable.
**/
typedef
BOOLEAN
(EFIAPI *SSE42HV_GFX_THUNK_READY) (
  VOID
  );

struct _SSE42HV_GFX_PROTOCOL {
  UINT32                            Version;
  SSE42HV_GFX_SELECT_MODE           SelectMode;
  SSE42HV_GFX_GET_VBE_MODE          GetVbeCurrentMode;
  SSE42HV_GFX_GET_VBE_MODE_INFO     GetVbeModeInfo;
  SSE42HV_GFX_PICK_VBE_MODE         PickVbeMode;
  SSE42HV_GFX_SET_VBE_MODE          SetVbeMode;
  SSE42HV_GFX_SET_TEXT_MODE         SetTextMode;
  SSE42HV_GFX_THUNK_READY           ThunkReady;
};

extern EFI_GUID  gSse42HvGfxProtocolGuid;

#endif // SSE42HV_GFX_PROTOCOL_H_
