/** @file
  Instruction-fetch translation cache for the emulator's guest page walker.

  Why this exists (docs/V37_LEVERS.md, measured on the storm benchmark):
  every emulated instruction re-fetches its bytes through
  EmulatorFetchGuestInstruction(), which reads the guest's CR0/CR3/CR4/EFER,
  derives the paging mode, and walks 3-4 page-table levels before copying up to
  15 bytes.  On the rigs that isolated fetch costs 30.5 us of host time per
  exit, ~15% of the whole emulated-PCMPISTRI exit (204.1 us), and it is the
  single largest item in the profile.

  A CPU caches exactly this translation in its TLB, and so may we - provided the
  invalidation set is the architectural one.  That is the whole safety argument,
  and it is enforced rather than assumed:

    * the cache is enabled only when the processor accepted INVLPG exiting
      (VmxFetchCacheSetUsable, called from VmxSetupVmcsControls with the VMCS
      control readback).  If the part refuses the control, a guest INVLPG would
      be invisible and a stale fetch translation would execute wrong bytes - so
      the cache stays off and every fetch walks.  No exceptions;
    * every guest write that can change a translation is intercepted and
      flushes: CR0 (PE/PG host-owned), CR3 (load/store exiting), CR4 (keyed, and
      OSXSAVE writes exit), INVLPG (exiting, above) and WRMSR to EFER (MSR
      bitmap).  Mode transitions the driver performs itself (VM86 enter/leave,
      SIPI/INIT, S3 wake) flush explicitly;
    * the key is the full translation context - guest CR3, guest CR4 and the
      privilege the fetch will run at - so even a change that was not
      intercepted cannot produce a hit;
    * only translations are cached, never bytes, so self-modifying code still
      executes what is in guest memory at the time of the fetch;
    * A/D bits are set by the walk that fills an entry, exactly once, which is
      what hardware does for a TLB-resident translation; clearing A in the page
      tables requires the guest to flush (INVLPG/CR3), which drops our entry too.

  Per CPU and direct-mapped, so a flush is O(1) and there is no cross-CPU state
  to keep coherent: an x86 TLB is per CPU, and a guest that changes a shared PTE
  must invalidate on each CPU that maps it.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_FETCH_CACHE_H
#define SSE42HV_FETCH_CACHE_H

#include <Uefi.h>

//
// Entries per CPU.  Direct-mapped on the linear page number.  16 is far more
// than a tight emulated loop needs (one page) and enough for the handful of
// pages an instruction stream touches between flushes.
//
#define VMX_FETCH_CACHE_ENTRIES  16

//
// The walker masks CR3 with the guest's MAXPHYADDR (36 bits on this CPU class).
//
#define VMX_FETCH_PHYS_MASK  0xFFFFFFFFFULL

//
// TRUE when the cache may be used: the processor accepted INVLPG exiting at
// VMCS setup, so the invalidation set is complete.  FALSE before the first
// VMCS is set up, on a part that refuses the control, and in guest mode (the
// callers check VmxOn as well).
//
BOOLEAN
EFIAPI
VmxFetchCacheUsable (
  VOID
  );

VOID
EFIAPI
VmxFetchCacheSetUsable (
  IN BOOLEAN  Usable
  );

//
// Drop every translation of one CPU (O(1): bumps that CPU's epoch) or of all
// CPUs.  Called from the exits that invalidate a TLB.
//
VOID
EFIAPI
VmxFetchCacheFlushCpu (
  IN UINTN  CpuIndex
  );

VOID
EFIAPI
VmxFetchCacheFlushAll (
  VOID
  );

//
// Reset every CPU's cache and the statistics; called once at driver entry.
//
VOID
EFIAPI
VmxFetchCacheInit (
  VOID
  );

//
// Look up the translation of the 4 KiB page containing LinearAddress for the
// given translation context.  On TRUE, *PhysicalAddress is the full physical
// address (page base | offset).
//
BOOLEAN
EFIAPI
VmxFetchCacheLookup (
  IN  UINTN   CpuIndex,
  IN  UINT64  Cr3,
  IN  UINT64  Cr4,
  IN  UINT8   Cpl,
  IN  UINT64  LinearAddress,
  OUT UINT64  *PhysicalAddress
  );

//
// Record a successful walk.  PhysicalAddress is the translated address the
// walker returned for LinearAddress (page-granular part is what is stored).
//
VOID
EFIAPI
VmxFetchCacheFill (
  IN UINTN   CpuIndex,
  IN UINT64  Cr3,
  IN UINT64  Cr4,
  IN UINT8   Cpl,
  IN UINT64  LinearAddress,
  IN UINT64  PhysicalAddress
  );

//
// Counters for the boot evidence line (VmxExitSummary): hits, misses, flushes
// and whether the cache is enabled.  Every value is read from the driver's
// RELOCATED image copy, because the exit handler (which owns these counters)
// runs there while VmxExitSummary is called from guest-mode firmware context.
//
VOID
EFIAPI
VmxFetchCacheStats (
  OUT UINT64  *Hits,
  OUT UINT64  *Misses,
  OUT UINT64  *Flushes,
  OUT BOOLEAN *Usable
  );

#endif   // SSE42HV_FETCH_CACHE_H
