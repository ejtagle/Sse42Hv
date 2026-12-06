/** @file
  MSR VM-exit handler prototypes and constants for the SSE4.2 hypervisor.

  The MSR bitmap (4 KiB, allocated by Vmx.c) is initialised to all-0xFF
  by VmxSetupMsrBitmap(); MsrBitmapSetup() then walks a per-CPU
  whitelist of MSRs that exist on the Wolfdale Core 2 host and clears
  their bits so they pass through.  Everything else stays 0xFF (traps)
  and reaches HandleMsrRead / HandleMsrWrite here.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __MSR_H__
#define __MSR_H__

#include <Uefi.h>
#include "VmxExit.h"

//
// Initialise the per-CPU MSR bitmap: clear bits for MSRs that exist on
// the Wolfdale host (so they pass through), keep bits set for MSRs
// that the kernel will probe but that don't exist (so they reach the
// emulated handlers below).  Must be called AFTER the bitmap has been
// SetMem'd to 0xFF.
//
//   Bitmap   pointer to the 4 KiB MSR bitmap page for this CPU
//
VOID
MsrBitmapSetup (
  IN OUT UINT8  *Bitmap
  );

//
// TRUE when a WRMSR to Msr traps: consults the WRITE half of the 4 KiB MSR
// bitmap (SDM Vol. 3C 25.6.4), never the read half.  HandleMsrWrite uses it
// to decide between host pass-through and discard; exported so the KAT can
// pin the table selection, including the case where the halves differ.
//
BOOLEAN
MsrBitmapTrapsOnWrite (
  IN CONST UINT8  *Bitmap,
  IN UINT32        Msr
  );

//
// TRUE when this MSR is an intentional deviation from "absent means #GP":
// the read is answered 0 and/or a write is accepted and discarded.  Reads the
// production allowlist.  Exported so the boot KAT can pin it: the list must
// keep exactly the two measured deviations (IA32_PLATFORM_ID for the UEFI boot
// path, 0x19A..0x19D for the KD-enabled HAL) and must NOT grow silently - an
// absent MSR answered with 0 makes kernel feature probes believe it exists.
//
// @param[in]  Msr    MSR index.
// @param[in]  Write  TRUE for WRMSR, FALSE for RDMSR.
// @param[out] Why    Optional; the documented reason when allowed.
//
BOOLEAN
MsrDeviationAllows (
  IN  UINT32        Msr,
  IN  BOOLEAN       Write,
  OUT CONST CHAR8   **Why
  );

//
// VM-exit reason 31 (RDMSR).  Read guest RCX for the MSR address,
// return the synthesised or pass-through value in guest RDX:RAX,
// advance guest RIP by 2.
//
EXIT_ACTION
HandleMsrRead (
  VOID
  );

//
// VM-exit reason 32 (WRMSR).  Read guest RCX for the MSR address and
// RDX:RAX for the value; either discard (emulated), propagate to the
// host (pass-through), or accept-and-discard (unknown).  Advance
// guest RIP by 2.
//
EXIT_ACTION
HandleMsrWrite (
  VOID
  );

#endif // __MSR_H__
