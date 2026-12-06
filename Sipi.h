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

//
// The SipiRun software interpreter (and these self-tests, its only
// remaining callers) is compiled only when the VM86 launch path is
// disabled; see the guard in Sipi.c.  SSE42HV_SIPI_VM86 comes from
// Internal.h via VmxExit.h.
//
#if !SSE42HV_SIPI_VM86

//
// v0.24.1 self-test: builds a synthetic AP trampoline in low memory,
// runs the SipiRun interpreter over the new opcode groups (0x66 prefix,
// or/xor/and, shl, mov-moffs, 0x66-lgdt, mov cr3, PE|PG transition)
// and verifies the resulting register state.  Called from the DXE
// entry's self-test list alongside POPCNT / CRC32 / AESENC.
//
EFI_STATUS
SipiRunSelfTest (
  VOID
  );

//
// v0.24.1 Win11-actual-bytes self-test: runs the interpreter over the
// real Win11 25H2 HalpRMStub byte sequence (extracted from
// ntoskrnl.exe via dumpbin /rawdata), exercising the two opcodes the
// synthetic test does not - 0x83 /1 ib (or r/m, imm8) and 0xFF /5
// (jmp far [m]) - and the Win11-specific exit condition (PE set, PG
// deferred to the 32-bit HalpPMStub continuation).  See CHANGES
// v0.24.1.md -9.4.1.
//
EFI_STATUS
SipiRunSelfTestWin11 (
  VOID
  );

//
// v0.25.7 paging-aware SIPI interpreter self-test: exercises the
// SipiTranslate page-table walker (32-bit paging) with a trampoline
// that enables CR0.PG before the far protected-mode jump.  The test
// plants an identity-mapped 4 MiB page directory + page table and
// verifies the interpreter fetches the post-PG far-jump instruction
// through the guest page tables and reaches the transition boundary
// with CR0.PE|PG set and CR3 preserved.
//
EFI_STATUS
SipiRunSelfTestPaging (
  VOID
  );

#endif // !SSE42HV_SIPI_VM86

#endif // __SIPI_H__
