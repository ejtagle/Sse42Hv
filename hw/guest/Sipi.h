/** @file
  AP real-mode SIPI emulation prototypes for the SSE4.2 hypervisor.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SIPI_H__
#define __SIPI_H__

#include <Uefi.h>
#include "VmxExit.h"

//
// Top-level entry: emulate the SIPI real-mode blob for an AP, then
// load the resulting protected-mode state into the AP's VMCS and
// VMRESUME.
//
//   SipiVector  the 8-bit vector from EXIT_QUALIFICATION
//   CpuIndex    logical-CPU index of the AP being woken
//
// Returns ExitActionResume on success (the AP is now in VMX non-root
// running protected-mode code), or ExitActionHalt on failure.
//
EXIT_ACTION
SipiEmulateAndLaunch (
  IN UINT8   SipiVector,
  IN UINTN   CpuIndex
  );

//
// v56 (audit H-3): TRUE when the exception bitmap arms #GP interception, the
// state every VM86 SIPI launch depends on.  The launch refuses when the
// VMWRITE (or its readback) cannot prove it; pure, pinned by the boot KAT.
//
BOOLEAN
EFIAPI
SipiVm86GpInterceptArmed (
  IN UINTN  ExceptionBitmap
  );

#endif // __SIPI_H__
