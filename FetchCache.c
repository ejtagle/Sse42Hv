/** @file
  Instruction-fetch translation cache.  See FetchCache.h for the design and,
  more importantly, for the invalidation contract this implementation relies on.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include "Internal.h"

typedef struct {
  UINT64  LinearPage;       // page-aligned linear address of the fetch
  UINT64  PhysicalPage;     // page-aligned physical address the walk produced
  UINT64  Cr3;              // guest CR3 (MAXPHYADDR-masked) the walk used
  UINT64  Cr4;              // guest CR4 the walk used
  UINT64  Epoch;            // this CPU's flush epoch when the entry was filled
  UINT8   Cpl;              // privilege the translation was validated for
  UINT8   Valid;
} VMX_FETCH_CACHE_ENTRY;

STATIC VMX_FETCH_CACHE_ENTRY  mFetchCache[SSE42HV_MAX_VCPU][VMX_FETCH_CACHE_ENTRIES];
STATIC UINT64                 mFetchEpoch[SSE42HV_MAX_VCPU];
STATIC BOOLEAN                mFetchUsable;
STATIC UINT64                 mFetchHits;
STATIC UINT64                 mFetchMisses;
STATIC UINT64                 mFetchFlushes;

STATIC
VOID
VmxFetchCacheInvalidateCpu (
  IN UINTN  CpuIndex
  )
{
  //
  // Fill-time epochs are compared against this counter, so bumping it makes
  // every entry of this CPU stale without touching memory.  A 64-bit counter
  // cannot wrap in any plausible boot.
  //
  if (CpuIndex < SSE42HV_MAX_VCPU) {
    mFetchEpoch[CpuIndex]++;
  }
}

BOOLEAN
EFIAPI
VmxFetchCacheUsable (
  VOID
  )
{
  return mFetchUsable;
}

VOID
EFIAPI
VmxFetchCacheSetUsable (
  IN BOOLEAN  Usable
  )
{
  mFetchUsable = Usable;
  //
  // PUBLISH IN BOTH COPIES.  The exit handler runs from the driver's relocated
  // image copy in reserved memory (HOST_RIP points into it), so the flag it
  // reads on every fetch is the COPY's.  VmxSetupVmcsControls runs in the
  // original image (driver entry), so without this write the copy would keep
  // FALSE and the cache would never engage in root mode - measured on the first
  // v37 storm: "fetch cache: ENABLED" printed, yet every fetch still walked
  // (`paging=20000` for 20000 exits).  Same two-copy trap the host-stack pool
  // documents; same fix.
  //
  *(volatile BOOLEAN *)VmxHostGetRelocatedSymbol ((UINTN)&mFetchUsable) = Usable;
  if (!Usable) {
    VmxFetchCacheFlushAll ();
  }
}

VOID
EFIAPI
VmxFetchCacheFlushCpu (
  IN UINTN  CpuIndex
  )
{
  VmxFetchCacheInvalidateCpu (CpuIndex);
  mFetchFlushes++;
}

VOID
EFIAPI
VmxFetchCacheFlushAll (
  VOID
  )
{
  UINTN  Cpu;

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    VmxFetchCacheInvalidateCpu (Cpu);
  }
  mFetchFlushes++;
}

VOID
EFIAPI
VmxFetchCacheInit (
  VOID
  )
{
  ZeroMem (mFetchCache, sizeof (mFetchCache));
  ZeroMem (mFetchEpoch, sizeof (mFetchEpoch));
  mFetchUsable  = FALSE;
  mFetchHits    = 0;
  mFetchMisses  = 0;
  mFetchFlushes = 0;
}

BOOLEAN
EFIAPI
VmxFetchCacheLookup (
  IN  UINTN   CpuIndex,
  IN  UINT64  Cr3,
  IN  UINT64  Cr4,
  IN  UINT8   Cpl,
  IN  UINT64  LinearAddress,
  OUT UINT64  *PhysicalAddress
  )
{
  VMX_FETCH_CACHE_ENTRY  *Entry;
  UINT64                 LinearPage;
  UINTN                  Index;

  if (!mFetchUsable || (CpuIndex >= SSE42HV_MAX_VCPU) ||
      (PhysicalAddress == NULL)) {
    return FALSE;
  }

  LinearPage = LinearAddress & ~(UINT64)0xFFF;
  Index      = (UINTN)((LinearAddress >> 12) & (VMX_FETCH_CACHE_ENTRIES - 1));
  Entry      = &mFetchCache[CpuIndex][Index];

  if ((Entry->Valid == 0) ||
      (Entry->Epoch != mFetchEpoch[CpuIndex]) ||
      (Entry->Cr3 != (Cr3 & VMX_FETCH_PHYS_MASK)) ||
      (Entry->Cr4 != Cr4) ||
      (Entry->Cpl != Cpl) ||
      (Entry->LinearPage != LinearPage)) {
    mFetchMisses++;
    return FALSE;
  }

  mFetchHits++;
  *PhysicalAddress = Entry->PhysicalPage | (LinearAddress & 0xFFF);
  return TRUE;
}

VOID
EFIAPI
VmxFetchCacheFill (
  IN UINTN   CpuIndex,
  IN UINT64  Cr3,
  IN UINT64  Cr4,
  IN UINT8   Cpl,
  IN UINT64  LinearAddress,
  IN UINT64  PhysicalAddress
  )
{
  VMX_FETCH_CACHE_ENTRY  *Entry;
  UINTN                  Index;

  if (!mFetchUsable || (CpuIndex >= SSE42HV_MAX_VCPU)) {
    return;
  }

  Index = (UINTN)((LinearAddress >> 12) & (VMX_FETCH_CACHE_ENTRIES - 1));
  Entry = &mFetchCache[CpuIndex][Index];

  Entry->LinearPage   = LinearAddress & ~(UINT64)0xFFF;
  Entry->PhysicalPage = PhysicalAddress & ~(UINT64)0xFFF;
  Entry->Cr3          = Cr3 & VMX_FETCH_PHYS_MASK;
  Entry->Cr4          = Cr4;
  Entry->Cpl          = Cpl;
  Entry->Epoch        = mFetchEpoch[CpuIndex];
  Entry->Valid        = 1;
}

VOID
EFIAPI
VmxFetchCacheStats (
  OUT UINT64  *Hits,
  OUT UINT64  *Misses,
  OUT UINT64  *Flushes,
  OUT BOOLEAN *Usable
  )
{
  //
  // The counters live in the driver's RELOCATED image copy while VMX root is
  // running (the exit handler runs there); VmxExitSummary is called from
  // guest-mode firmware context, i.e. the original copy.  Resolve through the
  // relocation map so the line reports real work, not zeros - the same
  // two-copy trap that made the first exit-summary print total=0.
  //
  if (Hits != NULL) {
    *Hits = *(volatile UINT64 *)VmxHostGetRelocatedSymbol ((UINTN)&mFetchHits);
  }
  if (Misses != NULL) {
    *Misses = *(volatile UINT64 *)VmxHostGetRelocatedSymbol ((UINTN)&mFetchMisses);
  }
  if (Flushes != NULL) {
    *Flushes = *(volatile UINT64 *)VmxHostGetRelocatedSymbol ((UINTN)&mFetchFlushes);
  }
  if (Usable != NULL) {
    *Usable = (BOOLEAN)(*(volatile BOOLEAN *)
               VmxHostGetRelocatedSymbol ((UINTN)&mFetchUsable));
  }
}
