/** @file
  Hardware-profile panic path: a frozen, photographable VGA-text panic screen
  instead of a platform reset.

  Why this exists: on a real legacy-BIOS board a guest triple fault used to be
  "handled" by pulsing the 8042 reset line (IoWrite8 (0x64, 0xFE)).  Bochs
  ignores that write, so the rigs stayed green; real hardware honours it, and
  the machine reboots with every trace gone.  A frozen screen that names the
  fatal path, the POST code, the VMCS guest state, the exit reason and the last
  exits is strictly more useful than a reboot.

  The same module also carries the driver-entry banner and the milestone
  progress tick used by the hardware profile (DxeMain.c), plus a small
  previous-run record in reserved low/high RAM: a warm reset usually preserves
  DRAM, so the next boot can say which stage the previous run stopped at
  before overwriting it.  The record is best-effort (a cold boot or a BIOS
  memory-init pass loses it); the panic screen is the primary evidence.

  Nothing here uses boot services on a fatal path.  The screen is painted
  straight into the 80x25 text buffer at 0xB8000, the same mechanism the
  hardware-profile milestone block uses and the one measured to render on the
  legacy-Clover path before Clover's own console exists.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_PANIC_H_
#define SSE42HV_PANIC_H_

#include <Uefi.h>

//
// Number of exit reasons kept for the "last exits" line.  Cheap (one byte per
// exit in VmxExitAccount) and enough to see the shape leading to a fault.
//
#define SSE42HV_PANIC_LAST_EXITS  8

//
// Fatal-path class.  The names are printed on the panic screen, so a photograph
// answers "which path fired" without reading the serial log.
//
typedef enum {
  Sse42HvPanicPathUnknown = 0,
  Sse42HvPanicPathTripleFault,        ///< guest triple fault (exit reason 2)
  Sse42HvPanicPathVmEntryGuestState,  ///< VM-entry failure: invalid guest state
  Sse42HvPanicPathVmEntryMsrLoading,  ///< VM-entry failure: MSR load
  Sse42HvPanicPathVmResumeFailure,    ///< VMRESUME returned (entry failed)
  Sse42HvPanicPathRootGp,             ///< unexpected #GP in VMX root
  Sse42HvPanicPathRootPf,             ///< #PF in VMX root
  Sse42HvPanicPathRootException,      ///< any other unexpected root exception
  Sse42HvPanicPathUnhandledExit,      ///< unhandled VM-exit reason
  Sse42HvPanicPathMachineCheck,       ///< guest machine check (exit reason 41)
  Sse42HvPanicPathFailClosed,         ///< split-brain / AP-teardown fail-close
  Sse42HvPanicPathS3ParkRefusal,      ///< S3 refused because an AP did not park
  Sse42HvPanicPathS3WakeFailure,      ///< S3 wake/re-arm stopped fail-closed
  Sse42HvPanicPathS3SleepFailure,     ///< SLP_EN returned (platform did not sleep)
  Sse42HvPanicPathAcpiFailClose,      ///< ACPI sleep state untrusted
  Sse42HvPanicPathMadtFailClose,      ///< MADT/x2APIC fail-close
  Sse42HvPanicPathNoGuestState,       ///< dispatcher had a NULL/bad guest state
  Sse42HvPanicPathBadCpuState,        ///< exit on an unmapped/bad vCPU slot
  Sse42HvPanicPathTest                ///< forced by PcdSse42HvPanicTest
} SSE42HV_PANIC_PATH;

//
// Everything the panic screen prints.  Filled by VmxExit.c from the VMCS when
// a VMCS is current, or by DxeMain.c/S3Resume.c with HaveVmcs = FALSE, so the
// painter itself never touches VMX state.
//
typedef struct {
  UINT32  Path;
  UINT32  PostCode;
  UINT32  Field;
  UINT32  Reason;
  UINT32  Qualification;
  UINT32  CpuIndex;
  UINT32  ApicId;
  UINT32  Activity;
  UINT32  InstrError;
  UINT32  ExitCount;

  UINT64  VmcsRip;        ///< architectural guest RIP in the VMCS
  UINT64  ShadowRip;      ///< gGuestCurrent->OrigRip (software shadow)
  UINT64  GuestRsp;
  UINT64  GuestCr0;
  UINT64  GuestCr3;
  UINT64  GuestCr4;
  UINT64  GuestEfer;
  UINT64  RootRip;        ///< interrupted root RIP for #GP/#PF
  UINT64  Cr2;            ///< #PF address, 0 otherwise
  UINT64  VmxonRegion;    ///< debug aid; not printed by default

  UINT16  CsSel;
  UINT16  CsAr;

  UINT8   HaveVmcs;
  UINT8   IsBsp;
  UINT8   VmxOn;
  UINT8   LastExitCount;
  UINT8   LastExitReasons[SSE42HV_PANIC_LAST_EXITS];
} SSE42HV_PANIC_INFO;

//
// 1 = painting in progress.  The root-mode exception stubs read this before
// calling back into the painter: a fault inside the painter must end in a halt,
// not in a recursive panic loop.
//
extern volatile UINT8  gSse42HvPanicInProgress;

/**
  Driver-entry banner: "Sse42Hv: driver entry" on row 0, stage line on row 1,
  progress tick '0' in the top-right corner, POST 0x50.  Called as the FIRST
  statement of the DXE entry point, before the CPU gate and before any VMX
  work, so a photograph answers "did our code execute at all?".

  No-op unless PcdSse42HvHwConsole is TRUE (hardware profile).
**/
VOID
Sse42HvPanicBanner (
  VOID
  );

/**
  Identity banner: project name, one-line description, version/build, copyright
  holder and the Ko-fi URL, as five ASCII lines on rows 2..6.  Written to
  gST->ConOut AND straight into the 0xB8000 text buffer, on every profile and
  independent of PcdSse42HvHwConsole and of the serial switch, plus one
  DEBUG_ERROR mirror for a COM2 capture.  Rows 2..6 leave the hardware milestone
  block (rows 8..15) alone, and the panic screen clears the whole screen when a
  fatal path fires, so the banner can never mask a failure.

  Called as the second statement of the DXE entry point (after
  Sse42HvPanicBanner), before the CPU gate and before any VMX work.
**/
VOID
Sse42HvBanner (
  VOID
  );

/**
  Allocate the previous-run record page (fixed candidate addresses, best
  effort), display what the previous boot recorded, then start this boot's
  record.  Called after the CPU gate passes and before any VMX work.

  No-op unless PcdSse42HvHwConsole is TRUE.
**/
VOID
Sse42HvPanicRecordInit (
  VOID
  );

/**
  Update the stage line (row 1), the one-character progress tick (row 0,
  column 79), POST 0x50 + Tick, and the previous-run record.

  @param[in] Tick      Progress number (0..35).  The caller keeps the count.
  @param[in] Stage16   The milestone text (CHAR16, CR/LF stripped).
**/
VOID
Sse42HvPanicStage (
  IN UINT8         Tick,
  IN CONST CHAR16  *Stage16
  );

/**
  Paint the panic screen.  Idempotent: only the first call paints, so a caller
  that has already shown the detailed state (e.g. HandleTripleFault) is not
  overwritten by the generic halt sink.  Also records the panic in the
  previous-run page.

  Gated by PcdSse42HvPanicScreen (default TRUE).

  @param[in] Info  Filled fatal state; never NULL.
**/
VOID
Sse42HvPanicShow (
  IN CONST SSE42HV_PANIC_INFO  *Info
  );

/**
  Boot-mode fatal path (split-brain fail-close, S3 park refusal, ACPI/MADT
  fail-close).  Paints a panic screen with no VMCS state and never returns.
**/
VOID
Sse42HvPanicFatalBoot (
  IN UINT32  Path,
  IN UINT8   PostCode,
  IN UINT32  Reason
  );

/**
  Halt forever.  If no panic screen was painted yet, paints the generic one
  first.  The platform reset is issued ONLY when PcdSse42HvPanicReset is TRUE
  (default FALSE) and this is the BSP; otherwise the CPU stops with the screen
  frozen.  On the hardware profile the halt loop also toggles POST 0xE0/0xE1 at
  roughly 1 Hz, so a POST card remains an observable even if the screen is in
  a graphics mode and the text write is invisible.

  Never returns.

  @param[in] PostCode  Failure class to latch on port 0x80 before halting.
**/
VOID
EFIAPI
Sse42HvPanicHalt (
  IN UINT8  PostCode
  );

#endif // SSE42HV_PANIC_H_
