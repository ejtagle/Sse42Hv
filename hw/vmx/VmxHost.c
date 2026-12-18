/** @file
  VmxHost.c - host-block relocation subsystem for the SSE4.2 hypervisor.

  WHY THIS MODULE EXISTS
  ----------------------

  UEFI loads DXE drivers as PE/COFF images in EfiBootServicesCode /
  EfiBootServicesData memory.  After the OS loader calls ExitBootServices,
  every EfiBootServices* page becomes reclaimable: a real OS (Windows,
  Linux, anything that takes the memory map) overwrites those pages with
  its own data structures on its first allocation pass.

  Our VM-exit trampoline (VmxAsmHostEntry in VmxExitAsm.S) is a function
  inside this driver's image.  The VMCS HOST_RIP field points at it.
  When the OS issues the first SSE4.2/POPCNT instruction after
  ExitBootServices - and Windows 11 does this within the first few
  hundred instructions of ntoskrnl init - the CPU VM-exits, loads
  HOST_RIP, and jumps there.  If HOST_RIP still points at the original
  EfiBootServicesCode address, the OS has already overwritten that page
  and the CPU jumps into garbage -> triple fault.

  THE FIX
  -------

  VmxHostPrepare() does three things at driver entry:

    1. Allocates a runtime-surviving block as EfiReservedMemoryType for the
       relocated image copy, and a second EfiReservedMemoryType block for the
       per-CPU VMX state arena.  Reserved memory survives ExitBootServices and
       is reported to the OS as reserved, so it is never handed out: runtime
       memory is reported as usable RAM by a loader's e820 conversion and
       would be recycled (see the allocation comment in VmxHostPrepare).

    2. memcpy's the entire loaded PE/COFF image (code + data + BSS)
       into the EfiReservedMemoryType region.

    3. Walks the PE/COFF base-relocation directory and applies
       delta = (new base - original base) to every absolute address
       embedded in the image.  After this step every `movabs $sym`
       in the copied trampoline resolves to the copied image's
       addresses, not the original's.  PC-relative `call`/`jmp`
       instructions need no fixup (their offset is preserved by the
       byte copy).

  VmxHostGetRelocatedSymbol(OriginalAddr) maps any address in the
  original image to its corresponding address in the relocated copy.
  VmxSetupVmcsHost() uses it to write the relocated VmxAsmHostEntry
  address into VMCS HOST_RIP - so VM-exits after ExitBootServices land
  in the surviving copy, not the freed original.

  HONEST CAVEAT
  -------------

  PE relocation adjusts addresses embedded in the image, but it does
  not synchronize data initialized after the image copy.  The public
  host block and each per-CPU VMX context are therefore explicitly
  copied into the relocated image after initialization.  This remains
  a snapshot-based design and every newly added mutable global must be
  audited; the authoritative runtime-state architecture is not yet a
  shared reserved-memory block.

  END-TO-END VERIFICATION
  -----------------------

  PE/COFF relocation is a well-specified, deterministic transform.  The
  transition has been exercised end to end on the Bochs rigs since the
  deferred launch landed: the OS loader calls ExitBootServices, the deferred
  launch runs from the gBS wrapper, the guest continues with HOST_RIP in the
  relocated copy, and the driver logs
  `VmxHost: ExitBootServices seen - exit path runs from relocated image at ...`.
  The WinPE 25H2 rig reaches the shell prompt in that configuration and its
  COM2 summary says `why=ebs` (docs/V56_AUDIT_FIXES.md §6; the deferred-launch
  probe log is hw/docs/out/Sse42Hv_DUET_csm_ebs_probe.txt).  What is still
  unverified is real hardware: no result here is from real silicon
  (README §8).

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Protocol/LoadedImage.h>
#include <IndustryStandard/PeImage.h>
#include <Register/Intel/Msr.h>
#include <Library/SynchronizationLib.h>
#include "Internal.h"
#include "Vmx.h"
#include "VmxExit.h"

//
// Implemented in SvmHost.c (stubbed there when the AMD-V back-end is not
// built).  The image copy is vendor-neutral: VmxHostRelocateSelfEarly()
// makes it once, at the very start of the driver entry, and tells the SVM
// back-end the bases so both back-ends use the same copy.
//
extern VOID
SvmHostAdoptImageCopy (
  IN EFI_PHYSICAL_ADDRESS  OriginalBase,
  IN UINTN                 OriginalSize,
  IN EFI_PHYSICAL_ADDRESS  CopyBase,
  IN UINTN                 CopySize
  );

//
// BaseSynchronizationLib in this EDK II version exports only the six
// InterlockedCompareExchange{16,32,64,Pointer} / Increment / Decrement
// intrinsics.  InterlockedExchange32 (used below for the host-arena lock)
// is not in the library; build it as a CAS loop on the primitive that does
// exist.  The CAS loop is the correct race-free expression of "set", not a
// workaround that costs correctness.
//
STATIC
__attribute__((always_inline)) inline
UINT32
Sse42HvInterlockedExchange32 (
  volatile UINT32  *Value,
  UINT32            New
  )
{
  UINT32  Old;
  do {
    Old = *Value;
  } while (InterlockedCompareExchange32 (Value, Old, New) != Old);
  return Old;
}

#define InterlockedExchange32  Sse42HvInterlockedExchange32

// -------------------------------------------------------------------
// Module state.  All zero-initialised; populated by VmxHostPrepare().
// -------------------------------------------------------------------
STATIC EFI_PHYSICAL_ADDRESS  mOriginalImageBase    = 0;
STATIC UINTN                 mOriginalImageSize    = 0;
STATIC EFI_PHYSICAL_ADDRESS  mRelocatedImageBase   = 0;
STATIC UINTN                 mRelocatedImageSize   = 0;
//
// M-3: exported so code that runs from the RELOCATED copy (the VM-exit
// emulator, e.g. the DRBG seed fallback) can tell that boot services are no
// longer callable.  The original image sets it in the ExitBootServices
// notification; VmxHostSyncScalar publishes the same value into the copy.
//
BOOLEAN                      mExitBootServicesSeen = FALSE;

// Per-CPU VMX-state arena (VMXON regions, VMCSes, MSR/I-O bitmaps, host
// stacks).  Allocated here as EfiReservedMemoryType so the OS leaves
// it alone after ExitBootServices.  Vmx.c's VmxAllocateVmxonRegion /
// VmxAllocateVmcs / VmxSetupVmcsHost sub-allocate from this arena via
// VmxHostAllocAlignedRuntimePages().
STATIC EFI_PHYSICAL_ADDRESS  mHostArenaBase        = 0;
STATIC UINTN                 mHostArenaSize         = 0;
STATIC UINTN                 mHostArenaNextOff      = 0;
STATIC volatile UINT32       mHostArenaLock         = 0;

// Public host-block descriptor.  Populated by VmxHostPrepare; consumed
// by S3Resume.c's VmxSetupVmcsParkGuest.  All fields point into the
// EfiReservedMemoryType arena so they survive S3 suspend + resume.
VMX_HOST_BLOCK  gVmxHostBlock;

//
#pragma pack(1)
typedef struct {
  UINT16  Limit;
  UINT64  Base;
} VMX_DESCRIPTOR_POINTER;
#pragma pack()

// Loaded by the VM-exit trampoline because VMCS host state supplies the
// GDTR/IDTR bases but does not restore their limits.
VMX_DESCRIPTOR_POINTER  gVmxHostGdtr;
VMX_DESCRIPTOR_POINTER  gVmxHostIdtr;

// Per-CPU arena footprint.  This MUST match what the per-CPU bring-up
// path actually allocates, or the last allocation (the host stack) fails
// and the CPU silently never enters VMX.  The budget used to say 13 and
// omit the three MSR load/store list pages added in v0.25.8, which made
// every launch - even a single-CPU one - fail with EFI_OUT_OF_RESOURCES.
//
//   VMXON region     : 1 page  (4 KiB, 4 KiB-aligned)
//   VMCS             : 1 page
//   MSR bitmap       : 1 page
//   I/O bitmap A+B   : 2 pages
//   MSR lists x3     : 3 pages  (exit-store, exit-load, entry-load)
//   Host stack       : 8 pages (32 KiB)
//   ---------------------------------------------------------------
//   total            : 16 pages = 64 KiB per CPU
//
// 2026-12-03 (v48 audit F-10): the budget must account for the S3 park VMCS as
// well (S3BuildParkVmcs takes one extra arena page per AP), and it must keep
// real headroom.  Before this change it was 17 + 8 = 25 pages/CPU against
// 16 + 8 pool + 1 park = 25: ZERO headroom, so any new per-CPU allocation
// flipped S3 arming into "arena exhausted" - a fail-closed path that looked
// like a random regression (the same class as the v46 reason-33 livelock).
// Keep four spare pages per CPU; the cost is 16 KiB per CPU.
//
// 2026-12-02 (throughput): + 8 pages per CPU for the CONTIGUOUS host-stack
// pool (Vmx.c), from which the VM-exit CPU index is derived by pointer
// arithmetic.  The pool cannot be carved out of the per-CPU allocations - it
// has to be one block with a fixed stride - so it needs its own pages, and an
// arena sized without them presents as a *later* allocation failing rather
// than the pool one: on the Clover 2-CPU rig the AP's park VMCS was the
// allocation that failed, and the AP then livelocked on "VM-entry failure:
// reason=33 field=7" (guest RFLAGS 0) with no other symptom.
//
#define VMX_HOST_ARENA_STACK_POOL_PAGES  8
#define VMX_HOST_ARENA_CPU_BASE_PAGES    16   // VMXON+VMCS+bitmaps+lists+stack
#define VMX_HOST_ARENA_S3_PARK_PAGES     1    // one park VMCS per AP
#define VMX_HOST_ARENA_CPU_HEADROOM      4    // fail-safe slack per CPU
#define VMX_HOST_ARENA_PER_CPU_PAGES \
  (VMX_HOST_ARENA_CPU_BASE_PAGES + VMX_HOST_ARENA_S3_PARK_PAGES + \
   VMX_HOST_ARENA_CPU_HEADROOM + VMX_HOST_ARENA_STACK_POOL_PAGES)
//
// H-2: the TSS is no longer one page shared by every vCPU and by both the
// host TR and the VM86 guest TR.  Each CPU owns TWO slots of
// VMX_TSS_SLOT_STRIDE bytes - one for the host TR, one for the guest TR - in
// a single fixed block.  Two slots per CPU because the host TR and the VM86
// guest TR have different consumers (VM-exit TR reload vs. the VME interrupt
// redirection bitmap) and must not alias; a fixed block because the slots
// must survive S3 and be addressable from the relocated exit path without a
// per-CPU allocation (the S3 park VMCS is built from the BSP).
//
// The VME redirection bitmap lives at TSS+0x48..0x67 (IomapBase = 0x68), so
// a 0x80-byte stride keeps every slot's bitmap inside its own slot.  The
// static assertions below make a layout drift a build error.
//
#define VMX_TSS_SLOT_STRIDE           0x80
#define VMX_TSS_SLOTS_PER_CPU         2
#define VMX_TSS_SLOT_PAGES            4    // 64 CPUs * 2 slots * 0x80 = 16 KiB
#define VMX_HOST_ARENA_INFRA_PAGES    74  // PML4 + PDPT + 64 PDs + GDT + TSS slots + IDT + teardown mailbox
#define VMX_HOST_ARENA_ALIGNMENT      4096
#define VMX_HOST_PHYSICAL_LIMIT       0x1000000000ULL  // 2^36, Wolfdale MAXPHYADDR

// Page-table helpers for the identity-mapped PML4 we build so the S3
// path (whose guest is the firmware's boot-script executor) has a CR3
// that points at memory the OS can never reclaim.
#define VMX_PAGE_PRESENT  BIT0
#define VMX_PAGE_RW       BIT1
#define VMX_PAGE_USER     BIT2   // required for a CPL3 (VM86) guest
#define VMX_PAGE_PS       BIT7   // 2 MiB page (PDE only)

STATIC
EFI_STATUS
VmxHostBuildIdentityPageTables (
  VOID
  )
{
  //
  // Build a 1:1 identity map of the Wolfdale physical-address space
  // (2^36 = 64 GiB) using 2-MiB pages.  All host-side mappings are UC
  // (PWT|PCD) deliberately: this is conservative for MMIO and avoids
  // accidentally caching device apertures.  It is a correctness-first
  // bring-up mapping; root-mode accesses will be slower until the EFI
  // memory map is used to build RAM-WB/MMIO-UC ranges.
  //
  // Layout: PML4 (1), PDPT (1), PD[0..63] (64) = 66 pages.
  // Each PDPT entry covers 1 GiB; each PD has 512 2-MiB PDEs.
  //
  UINT64  *Pml4;
  UINT64  *Pdpt;
  UINT64  *Pd;
  UINTN    i;
  UINTN    j;
  UINT64   PdeBase;

  Pml4 = (UINT64 *)VmxHostAllocAlignedRuntimePages (1);
  Pdpt = (UINT64 *)VmxHostAllocAlignedRuntimePages (1);
  if (Pml4 == NULL || Pdpt == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Pml4[0] = ((UINT64)(UINTN)Pdpt) | VMX_PAGE_PRESENT | VMX_PAGE_RW;
  for (i = 0; i < 64; ++i) {
    Pd = (UINT64 *)VmxHostAllocAlignedRuntimePages (1);
    if (Pd == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    PdeBase = (UINT64)i * SIZE_1GB;
    Pdpt[i] = ((UINT64)(UINTN)Pd) | VMX_PAGE_PRESENT | VMX_PAGE_RW;
    for (j = 0; j < 512; ++j) {
      UINT64  PdeFlags = VMX_PAGE_PRESENT | VMX_PAGE_RW | VMX_PAGE_PS;

      //
      // RAM is WB: the exit path runs from this map and UC there costs an order
      // of magnitude.  The top of the 4 GB space is the device window (local APIC
      // at 0xFEE00000, LPC/IOAPIC below it), so those pages are marked UC
      // explicitly instead of trusting the firmware MTRRs.
      //
      // The 4 GB-1 device window is UC, everything else WB - decided per 2 MiB
      // PDE, not per 1 GiB PD: PdeBase is the PD's base (i * 1 GiB) and never
      // advances with j, so testing it marked *every* page of a PD UC as soon
      // as the PD's base was above 3.5 GiB (all RAM above 4 GiB) and left the
      // actual device window WB.
      //

      //
      // A VM86 guest runs at CPL 3, and legacy PAE PDPTEs cannot carry U/S
      // (bits 2:1 are reserved), so user access must be granted by the PDE.
      // Only the first four page directories are reachable through the 32-bit
      // PDPT (0-4 GB); CPL0 long-mode guests are unaffected by U/S=1.
      //
      // N9 - ACCEPTED DESIGN CONSTRAINT, DO NOT "FIX" WITHOUT READING THIS.
      // This makes all of 0-4 GiB user-accessible and writable from CPL 3, so
      // a VM86 thunk can write the hypervisor's own image, the VMX-root page
      // tables and the VMCS.  That is accepted because the thunk is the
      // firmware's own trusted code (CloverEFI's BiosVideo/BiosBlockIO), and
      // the firmware's real-mode thunks legitimately write low memory (IVT,
      // BDA, their own scratch/trampoline pages); denying user writes would
      // break them.  It stops being acceptable the moment a *guest-supplied*
      // blob can run in VM86 - e.g. an OS-provided 16-bit thunk image, or a
      // thunk placed in memory the guest can rewrite between calls.  At that
      // point the VM86 address space must be isolated from hypervisor memory
      // (separate page tables with U/S=0 on every hypervisor/VMCS page, plus a
      // policy for which guest pages the thunk may touch) before such a blob
      // is allowed to execute.
      //
      if (i < 4) {
        PdeFlags |= VMX_PAGE_USER;
      }
      {
        UINT64  PdeAddr    = PdeBase + (UINT64)j * SIZE_2MB;
        UINT64  EntryFlags = PdeFlags;

        if (PdeAddr >= 0xE0000000ULL && PdeAddr < 0x100000000ULL) {
          EntryFlags |= BIT3 | BIT4;   // PWT | PCD: UC for the device window
        }
        Pd[j] = PdeAddr | EntryFlags;
      }
    }
  }

  //
  // v42 (audit P3-1): classify the identity map from the firmware memory map
  // instead of assuming "WB everywhere below 0xE0000000".  On real G41-class
  // firmware the top of low RAM (TOLUD) is typically 0xC0000000-0xE0000000 and
  // PCI BARs sit in the hole just below it; a WB mapping of a device aperture is
  // undefined on real silicon (bus errors / machine check).  Bochs does not
  // model that, which is why the rigs stayed green.  Every EfiMemoryMappedIO /
  // EfiMemoryMappedIOPortSpace range from the DXE map is now marked UC
  // (PWT|PCD on its 2 MiB PDEs).  The [0xE0000000, 4 GiB) window below keeps
  // its unconditional UC marking (local APIC, LPC, IO-APIC).
  //
  {
    UINTN                  MapSize   = 0;
    UINTN                  MapKey    = 0;
    UINTN                  DescSize  = 0;
    UINT32                 DescVer   = 0;
    EFI_MEMORY_DESCRIPTOR *Map       = NULL;
    EFI_MEMORY_DESCRIPTOR *Desc;
    EFI_STATUS             MapStatus;
    UINTN                  DescCount;
    UINTN                  RangeCount = 0;

    MapStatus = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
    if ((MapStatus == EFI_BUFFER_TOO_SMALL) && (MapSize != 0) && (DescSize != 0)) {
      MapSize += 2 * DescSize;
      Map = AllocatePool (MapSize);
      if (Map != NULL) {
        MapStatus = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
        if (!EFI_ERROR (MapStatus)) {
          DescCount = MapSize / DescSize;
          for (Desc = Map; DescCount-- > 0;
               Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Desc + DescSize)) {
            UINT64  Base;
            UINT64  End;
            UINT64  Pde;

            if ((Desc->Type != EfiMemoryMappedIO) &&
                (Desc->Type != EfiMemoryMappedIOPortSpace)) {
              continue;
            }
            Base = Desc->PhysicalStart;
            End  = Base + Desc->NumberOfPages * SIZE_4KB;
            if (Base >= 0x100000000ULL) {
              continue;                       // not mapped by the PDPT32 path
            }
            if (End > 0x100000000ULL) {
              End = 0x100000000ULL;
            }
            for (Pde = Base & ~(UINT64)(SIZE_2MB - 1); Pde < End; Pde += SIZE_2MB) {
              UINTN    PdIndex  = (UINTN)(Pde >> 30);
              UINTN    PdeIndex = (UINTN)((Pde >> 21) & 0x1FF);
              UINT64  *Pd;

              if (PdIndex >= 4) {
                break;
              }
              Pd = (UINT64 *)(UINTN)(Pdpt[PdIndex] & ~(UINT64)0xFFF);
              Pd[PdeIndex] |= BIT3 | BIT4;    // PWT|PCD -> PAT index 3 = UC
            }
            RangeCount++;
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] VmxHost: MMIO range 0x%lx..0x%lx type=%u -> UC\n",
                    Base, End, (UINT32)Desc->Type));
          }
        }
        FreePool (Map);
      }
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VmxHost: %lu MMIO range(s) marked UC from the firmware "
            "memory map\n", (UINT64)RangeCount));
  }

  //
  // v42 (audit N9): the identity map grants U/S=1 below 4 GiB because a VM86
  // guest runs at CPL3 and legacy PAE PDPTEs cannot carry U/S (the permission
  // must come from the PDE).  That also made the hypervisor's own image and
  // VMX arena user-writable from any CPL3 VM86 guest.  The in-tree acceptance
  // argument said the only VM86 code is firmware thunks, but the S3 wake path
  // runs the OS-supplied FACS vector in the same environment, so the argument
  // did not cover it.  Clear U/S on exactly the two host ranges; the exit path
  // and every other CPL0 consumer still reach them, CPL3 does not.
  //
  {
    UINT64  Ranges[2][2];
    UINTN   r;
    UINT64  Base;
    UINT64  End;

    Ranges[0][0] = (UINT64)mRelocatedImageBase;
    Ranges[0][1] = (UINT64)mRelocatedImageBase + mRelocatedImageSize;
    Ranges[1][0] = (UINT64)mHostArenaBase;
    Ranges[1][1] = (UINT64)mHostArenaBase + mHostArenaSize;

    for (r = 0; r < 2; r++) {
      Base = Ranges[r][0];
      End  = Ranges[r][1];
      if ((Base == 0) || (Base >= 0x100000000ULL)) {
        continue;                             // above 4 GiB: no U/S bit set
      }
      if (End > 0x100000000ULL) {
        End = 0x100000000ULL;
      }
      for (; Base < End; Base += SIZE_2MB) {
        UINTN    PdIndex  = (UINTN)(Base >> 30);
        UINTN    PdeIndex = (UINTN)((Base >> 21) & 0x1FF);
        UINT64  *Pd;

        if (PdIndex >= 4) {
          break;
        }
        Pd = (UINT64 *)(UINTN)(Pdpt[PdIndex] & ~(UINT64)0xFFF);
        Pd[PdeIndex] &= ~(UINT64)VMX_PAGE_USER;
      }
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VmxHost: host image/arena marked supervisor-only "
            "(U/S=0) in the identity map: image 0x%lx+0x%lx arena 0x%lx+0x%lx\n",
            (UINT64)mRelocatedImageBase, (UINT64)mRelocatedImageSize,
            (UINT64)mHostArenaBase, (UINT64)mHostArenaSize));
  }

  //
  // A non-IA-32e PAE guest (a VM86 AP, or a guest that cleared CR0.PG) has its
  // CR3 read as a 4-entry PDPT.  Give those paths a dedicated table: four
  // entries pointing at the same PDPTs, allocated below 4 GB because a 32-bit
  // CR3 cannot reach higher.
  //
  // EXPERIMENT (vm86-feasibility): a legacy PAE PDPTE has NO R/W or U/S bits -
  // bits 2:1 are reserved and must be 0 (SDM Vol.3 Fig. "PAE PDPTE"), and a
  // present entry that sets them is an invalid PDPTE.  Bochs's VM-entry
  // CheckPDPTR rejects it ("Guest State PDPTRs Checks Failed"), and real
  // Wolfdale checks the same bits, so this was the VM86 entry blocker.  Write
  // address + P only; write permission comes from the PDE/PTE (the PD entries
  // already carry VMX_PAGE_RW).
  //
  // v48 (audit H-03): this page USED to be a standalone
  // gBS->AllocatePages(EfiReservedMemoryType) allocation, i.e. outside the
  // arena.  The identity map grants U/S=1 below 4 GiB for the CPL3 VM86 guest,
  // and the N9 hardening clears U/S only on the image and the arena - so that
  // page stayed CPL3-writable, and a VM86 guest could point a PDPTE at a page
  // directory it controls and map every physical byte below 4 GiB.  Allocate
  // it from the arena instead: the N9 range then covers it, and VmxHostTeardown
  // frees it with the arena.  VmxPrepareGuestEntryMode also rebuilds the four
  // entries from the host PDPT on every VM86 entry (defence in depth).
  //
  {
    UINT64  *Pdpt32;

    Pdpt32 = (UINT64 *)VmxHostAllocAlignedRuntimePages (1);
    if (Pdpt32 != NULL) {
      UINTN  k;

      ZeroMem (Pdpt32, 4096);
      for (k = 0; k < 4; ++k) {
        Pdpt32[k] = (((UINT64)(UINTN)Pdpt[k]) & ~(UINT64)0xFFF) | VMX_PAGE_PRESENT;
      }
      gVmxHostBlock.Pdpt32Phys = (UINT64)(UINTN)Pdpt32;
    } else {
      gVmxHostBlock.Pdpt32Phys = 0;
    }
  }

  //
  // v48 (audit H-01): shared AP-teardown mailbox.  The refusal/failure paths
  // must be able to ask every already-launched AP to leave VMX, and the ack has
  // to cross the two-image boundary (the BSP reads the original image, the AP
  // runs the relocated copy), so it lives in the arena and its physical
  // address is published in gVmxHostBlock (which is copied wholesale into the
  // relocated image).
  //
  {
    VOID  *Mailbox = VmxHostAllocAlignedRuntimePages (1);

    gVmxHostBlock.ApTeardownPhys = (Mailbox != NULL) ? (UINT64)(UINTN)Mailbox : 0;
  }

  gVmxHostBlock.Pml4Phys = (UINT64)(UINTN)Pml4;
  return EFI_SUCCESS;
}

//
// Minimal 64-bit TSS layout (SDM -7.7).  We only need it to satisfy
// VM-entry's TR consistency check; the S3 path does not task-switch.
//
// The layout must be the ARCHITECTURAL one, byte for byte, so it is packed:
// UINT32 Reserved0 followed by UINT64 fields would otherwise pad Reserved0 to
// 8 bytes and shift every subsequent field by 4.  That is not academic - offset
// 102 holds the I/O map base, and with the natural alignment the word the CPU
// reads there was part of Reserved2 (zero), so a CR4.VME `INT n` in VM86
// computed (0 - 32 + n/8) as the interrupt-redirection-bitmap offset, found it
// beyond the TSS limit and raised #GP instead of vectoring through the V86 IVT
// (Bochs: "v86_redirect_interrupt(): failed to fetch VME redirection bitmap").
// RSP0 at offset 4 matters just as much on real hardware: it is the stack a
// privilege change to ring 0 switches to.
//
#pragma pack (push, 1)
typedef struct {
  UINT32  Reserved0;
  UINT64  Rsp0;
  UINT64  Rsp1;
  UINT64  Rsp2;
  UINT64  Reserved1;
  UINT64  Ist1;
  UINT64  Ist2;
  UINT64  Ist3;
  UINT64  Ist4;
  UINT64  Ist5;
  UINT64  Ist6;
  UINT64  Ist7;
  UINT64  Reserved2;
  UINT16  Reserved3;
  UINT16  IomapBase;
} VMX_TSS_64;
#pragma pack (pop)

//
// Byte offsets the architecture fixes (SDM -7.7); the static assertions below
// trip at compile time if the struct ever drifts again.
//
#define VMX_TSS64_RSP0_OFFSET      4
#define VMX_TSS64_IOMAP_BASE_OFFSET 102
#define VMX_TSS64_SIZE             104

STATIC_ASSERT (OFFSET_OF (VMX_TSS_64, Rsp0) == VMX_TSS64_RSP0_OFFSET,
               "VMX_TSS_64.Rsp0 must be at architectural offset 4");
STATIC_ASSERT (OFFSET_OF (VMX_TSS_64, IomapBase) == VMX_TSS64_IOMAP_BASE_OFFSET,
               "VMX_TSS_64.IomapBase must be at architectural offset 102");
STATIC_ASSERT (sizeof (VMX_TSS_64) == VMX_TSS64_SIZE,
               "VMX_TSS_64 must be 104 bytes: limit 0x67 is checked by the CPU");

//
// A 64-bit GDT entry is 8 bytes for code/data, 16 bytes for the TSS
// (system 64-bit).  We build a minimal GDT:
//
//   selector 0x00: null
//   selector 0x08: 64-bit code (L=1, P=1, S=1, type=0xB)
//   selector 0x10: 64-bit data (P=1, S=1, type=0x3)
//   selector 0x18: 64-bit TSS (system, present, type=0x9)
//
#define VMX_GDT_NULL_SEL    0x00
#define VMX_GDT_CODE_SEL    0x08
#define VMX_GDT_DATA_SEL    0x10
#define VMX_GDT_TSS_SEL     0x18

// 16-byte interrupt gate used by the VMX-root IDT.
typedef struct {
  UINT16  OffsetLow;
  UINT16  Selector;
  UINT8   Ist;
  UINT8   TypeAttributes;
  UINT16  OffsetMiddle;
  UINT32  OffsetHigh;
  UINT32  Reserved;
} VMX_IDT_GATE;

extern VOID EFIAPI VmxHostFatalException (VOID);

//
// 5a: VMX-root NMI handler.  NMI_EXITING covers NMIs delivered to the guest
// in VMX non-root (they become exit reason 0 / vector 2 and are re-injected).
// An NMI that arrives while the CPU is already in root - during any exit
// handler - is delivered through this IDT; without a dedicated entry it lands
// on VmxHostFatalException's cli/hlt sink and stops the machine.  The handler
// records the event (count + interrupted RIP + this CPU's pending byte) and
// returns; see VmxExitAsm.S.  VmxExitDispatch then injects the pending NMI into
// the guest, or keeps it pending until the guest can take it (v33: never drop).
//
#define VMX_HOST_NMI_VECTOR  2

extern VOID EFIAPI VmxHostNmiHandler (VOID);

//
// Written by VmxHostNmiHandler (VmxExitAsm.S), read/cleared by
// VmxDeliverPendingRootNmi (VmxExit.c).  volatile: the handler runs
// asynchronously with respect to those readers.
//
volatile UINT64  gVmxRootNmiCount   = 0;
volatile UINT64  gVmxRootNmiLastRip = 0;
volatile UINT8   gVmxRootNmiPending[SSE42HV_MAX_VCPU] = { 0 };

//
// H2 (v0.25.8): dedicated #GP handler for VMX root.  Recovers from a
// #GP raised by a pass-through RDMSR/WRMSR to a non-existent MSR
// (see VmxExitAsm.S).  Installed at IDT vector 13 only; every other
// vector still routes to VmxHostFatalException.
//
extern VOID EFIAPI VmxHostGpHandler (VOID);

#define VMX_HOST_GP_VECTOR  13

//
// V34 (audit 2.8): dedicated #PF handler for VMX root.  It logs CR2 and the
// interrupted RIP through VmxHostPageFaultFatal (VmxExit.c) and stops, instead
// of the silent `cli; hlt` sink.  It does NOT recover: a root page fault means
// the hypervisor touched an address the identity map does not have, and
// resuming an unknown instruction with unknown state is how silent corruption
// happens (the same reasoning as V29's #GP restriction).
//
extern VOID EFIAPI VmxHostPfHandler (VOID);

#define VMX_HOST_PF_VECTOR  14

STATIC
EFI_STATUS
VmxHostBuildIdt (
  VOID
  )
{
  VMX_IDT_GATE  *Idt;
  UINT64         Handler;
  UINT64         GpHandler;
  UINT64         NmiHandler;
  UINT64         PfHandler;
  UINTN          Vector;

  Idt = (VMX_IDT_GATE *)VmxHostAllocAlignedRuntimePages (1);
  if (Idt == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  ZeroMem (Idt, SIZE_4KB);
  Handler = VmxHostGetRelocatedSymbol ((UINTN)VmxHostFatalException);
  for (Vector = 0; Vector < 256; ++Vector) {
    Idt[Vector].OffsetLow = (UINT16)Handler;
    Idt[Vector].Selector = VMX_GDT_CODE_SEL;
    Idt[Vector].Ist = 0;
    Idt[Vector].TypeAttributes = 0x8E; // present, DPL0, interrupt gate
    Idt[Vector].OffsetMiddle = (UINT16)(Handler >> 16);
    Idt[Vector].OffsetHigh = (UINT32)(Handler >> 32);
    Idt[Vector].Reserved = 0;
  }

  //
  // H2 (v0.25.8): override vector 13 (#GP) with the recovery handler.
  // A pass-through RDMSR/WRMSR to a non-existent MSR raises #GP in VMX
  // root; the dedicated handler advances RIP past the faulting
  // instruction and zeros RAX/RDX, so HandleMsrRead/HandleMsrWrite can
  // return a clean 0 instead of halting the machine.
  //
  // V29: that recovery is now restricted to the two dedicated pass-through
  // instructions in VmxExitAsm.S (the handler validates the faulting RIP);
  // every other root #GP halts with POST 0xEF instead of being skipped.
  //
  GpHandler = VmxHostGetRelocatedSymbol ((UINTN)VmxHostGpHandler);
  Idt[VMX_HOST_GP_VECTOR].OffsetLow    = (UINT16)GpHandler;
  Idt[VMX_HOST_GP_VECTOR].OffsetMiddle = (UINT16)(GpHandler >> 16);
  Idt[VMX_HOST_GP_VECTOR].OffsetHigh  = (UINT32)(GpHandler >> 32);
  // Selector / TypeAttributes / Ist stay as set by the loop (DPL0
  // interrupt gate, host code selector, IST=0).  #GP pushes an error
  // code, but that is handled by the handler (it discards it before
  // IRET); the IDT gate type does not change for error-code vectors.

  //
  // 5a: override vector 2 (NMI) with the recording handler.  An NMI is the
  // one event that can arrive while the CPU is in VMX root (NMI_EXITING only
  // applies to NMIs delivered to the guest), and the fatal cli/hlt sink would
  // turn it into a dead machine.  The handler counts it, records the
  // interrupted RIP and IRETs; forwarding it to the guest is deliberately not
  // attempted (there may be no guest to forward to, and losing one NMI is a
  // lost watchdog tick, not a fault).
  //
  NmiHandler = VmxHostGetRelocatedSymbol ((UINTN)VmxHostNmiHandler);
  Idt[VMX_HOST_NMI_VECTOR].OffsetLow    = (UINT16)NmiHandler;
  Idt[VMX_HOST_NMI_VECTOR].OffsetMiddle = (UINT16)(NmiHandler >> 16);
  Idt[VMX_HOST_NMI_VECTOR].OffsetHigh   = (UINT32)(NmiHandler >> 32);

  //
  // V34 (audit 2.8): override vector 14 (#PF) with the recording handler.  The
  // gate type does not change (an interrupt gate with an error code is legal);
  // the handler discards the error code by never returning.
  //
  PfHandler = VmxHostGetRelocatedSymbol ((UINTN)VmxHostPfHandler);
  Idt[VMX_HOST_PF_VECTOR].OffsetLow    = (UINT16)PfHandler;
  Idt[VMX_HOST_PF_VECTOR].OffsetMiddle = (UINT16)(PfHandler >> 16);
  Idt[VMX_HOST_PF_VECTOR].OffsetHigh   = (UINT32)(PfHandler >> 32);

  gVmxHostBlock.Idt = Idt;
  gVmxHostBlock.IdtLimit = (UINT16)(256 * sizeof (VMX_IDT_GATE) - 1);
  gVmxHostIdtr.Limit = gVmxHostBlock.IdtLimit;
  gVmxHostIdtr.Base = (UINT64)(UINTN)Idt;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
VmxHostBuildGdtAndTss (
  VOID
  )
{
  UINT8      *Gdt;
  UINT16      GdtLimit;
  VMX_TSS_64 *Tss;
  UINTN       Slot;

  STATIC_ASSERT (sizeof (VMX_TSS_64) <= VMX_TSS_SLOT_STRIDE,
                 "a VMX_TSS_64 (including the VME bitmap at +0x48..+0x67) "
                 "must fit inside one per-vCPU TSS slot");
  STATIC_ASSERT (SSE42HV_MAX_VCPU * VMX_TSS_SLOTS_PER_CPU *
                   VMX_TSS_SLOT_STRIDE <= VMX_TSS_SLOT_PAGES * SIZE_4KB,
                 "VMX_TSS_SLOT_PAGES is too small for every vCPU's host+guest "
                 "TSS slot");
  STATIC_ASSERT (VMX_TSS_SLOTS_PER_CPU == 2,
                 "the slot map below assumes host=2*cpu, guest=2*cpu+1");

  Gdt = (UINT8 *)VmxHostAllocAlignedRuntimePages (1);
  Tss = (VMX_TSS_64 *)VmxHostAllocAlignedRuntimePages (VMX_TSS_SLOT_PAGES);
  if (Gdt == NULL || Tss == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Gdt, SIZE_4KB);
  ZeroMem (Tss, VMX_TSS_SLOT_PAGES * SIZE_4KB);
  //
  // Every slot is a valid 64-bit TSS with its I/O map base at the
  // architectural offset, and every slot's VME redirection bitmap
  // (IomapBase - 32 .. IomapBase + 31 = +0x48..+0x67) is zero: "redirect
  // every vector through the V86 IVT", which is what a VM86 guest needs.
  // The bitmap must be zero in EVERY slot, not just the first one: with
  // H-2 each CPU now uses its own guest slot.
  //
  for (Slot = 0; Slot < SSE42HV_MAX_VCPU * VMX_TSS_SLOTS_PER_CPU; Slot++) {
    VMX_TSS_64  *SlotTss =
      (VMX_TSS_64 *)((UINT8 *)Tss + Slot * VMX_TSS_SLOT_STRIDE);

    SlotTss->IomapBase = sizeof (VMX_TSS_64);
  }

  //
  // Code segment (selector 0x08): L=1, D=0, P=1, S=1, type=0xB (exec/read).
  //   access byte = 0x9B (P|S|code|accessed)
  //   flags nibble = 0xA (L|G)
  //
  Gdt[0x08 + 0] = 0x00;  // limit 15:00 = 0
  Gdt[0x08 + 1] = 0x00;
  Gdt[0x08 + 2] = 0x00;  // base 15:00 = 0
  Gdt[0x08 + 3] = 0x00;
  Gdt[0x08 + 4] = 0x00;  // base 23:16 = 0
  Gdt[0x08 + 5] = 0x9B;  // access
  Gdt[0x08 + 6] = 0xA0;  // flags | limit 19:16
  Gdt[0x08 + 7] = 0x00;  // base 31:24 = 0

  //
  // Data segment (selector 0x10): P=1, S=1, type=0x3 (read/write, accessed).
  //
  Gdt[0x10 + 0] = 0xFF;  // limit 15:00 = 0xFFFF
  Gdt[0x10 + 1] = 0xFF;
  Gdt[0x10 + 2] = 0x00;  // base 15:00 = 0
  Gdt[0x10 + 3] = 0x00;
  Gdt[0x10 + 4] = 0x00;
  Gdt[0x10 + 5] = 0x93;  // access
  Gdt[0x10 + 6] = 0xCF;  // flags | limit 19:16 (G=1, limit = 0xFFFFF)
  Gdt[0x10 + 7] = 0x00;

  //
  // 64-bit TSS (selector 0x18): system descriptor, 16 bytes.
  //   access = 0x8B (P|system|busy 64-bit TSS)
  //   The high 8 bytes hold bits 32:63 of the TSS base.
  //
  {
    UINT64  TssBase = (UINT64)(UINTN)Tss;
    UINT32  Limit   = (UINT32)(sizeof (VMX_TSS_64) - 1);

    Gdt[0x18 + 0] = (UINT8)(Limit & 0xFF);
    Gdt[0x18 + 1] = (UINT8)((Limit >> 8) & 0xFF);
    Gdt[0x18 + 2] = (UINT8)(TssBase & 0xFF);
    Gdt[0x18 + 3] = (UINT8)((TssBase >> 8) & 0xFF);
    Gdt[0x18 + 4] = (UINT8)((TssBase >> 16) & 0xFF);
    Gdt[0x18 + 5] = 0x8B;
    Gdt[0x18 + 6] = 0x00;
    Gdt[0x18 + 7] = (UINT8)((TssBase >> 24) & 0xFF);
    Gdt[0x18 + 8] = (UINT8)((TssBase >> 32) & 0xFF);
    Gdt[0x18 + 9] = (UINT8)((TssBase >> 40) & 0xFF);
    Gdt[0x18 +10] = (UINT8)((TssBase >> 48) & 0xFF);
    Gdt[0x18 +11] = (UINT8)((TssBase >> 56) & 0xFF);
    Gdt[0x18 +12] = 0x00;
    Gdt[0x18 +13] = 0x00;
    Gdt[0x18 +14] = 0x00;
    Gdt[0x18 +15] = 0x00;
  }

  GdtLimit = 0x28 - 1;   // covers null + code + data + busy TSS (16 bytes)
  gVmxHostBlock.GuestGdt       = Gdt;
  gVmxHostBlock.GuestGdtLimit  = GdtLimit;
  gVmxHostBlock.Tss            = Tss;
  gVmxHostBlock.GuestTrSelector = VMX_GDT_TSS_SEL;
  gVmxHostGdtr.Limit = GdtLimit;
  gVmxHostGdtr.Base = (UINT64)(UINTN)Gdt;

  return EFI_SUCCESS;
}

/**
  Return this CPU's TSS slot.

  H-2 (v52 audit): the host TR and the VM86 guest TR used to be the same page
  for every vCPU, and all vCPUs shared it.  The page is now divided into two
  slots per CPU:

    slot 2*Cpu     host TR - only VM-exit's TR reload and the (unused) RSP0
                   privilege-transition stack ever look at it;
    slot 2*Cpu + 1 guest TR - carries the 32-byte VME interrupt-redirection
                   bitmap at +0x48..+0x67 that a CR4.VME `INT n` in VM86
                   walks, and nothing the host relies on.

  The GDT's 0x18 descriptor still points at slot 0: on VM exit the processor
  validates the descriptor's TYPE from the GDT and takes the BASE from
  VMCS_HOST_TR_BASE (SDM 26.2.2), so one descriptor serves every CPU while the
  per-CPU base supplies the isolation.

  @param[in] Cpu    Logical CPU index (clamped to SSE42HV_MAX_VCPU-1).
  @param[in] Guest  TRUE for the VM86 guest slot, FALSE for the host slot.

  @return The slot, or NULL if the TSS block has not been built yet.
**/
VOID *
VmxHostTssForCpu (
  IN UINTN    Cpu,
  IN BOOLEAN  Guest
  )
{
  UINTN  Slot;

  if (gVmxHostBlock.Tss == NULL) {
    return NULL;
  }
  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = SSE42HV_MAX_VCPU - 1;
  }
  Slot = Cpu * VMX_TSS_SLOTS_PER_CPU + (Guest ? 1u : 0u);
  return (VOID *)((UINT8 *)gVmxHostBlock.Tss +
                  Slot * VMX_TSS_SLOT_STRIDE);
}

/**
  Is [Base, Base+Length) entirely inside a range this driver itself allocated
  and therefore knows is mapped, RAM-backed and guest-unreachable?

  Used by the DIAG-only range asserts on the few remaining raw dereferences in
  the VM-exit path (the host identity page tables, the AP teardown mailbox).
  A guest-controlled address reaching one of those asserts is a C-1-class bug;
  in a DIAG build it trips loudly here instead of faulting somewhere further
  down, and in a shipped build the assert compiles out.

  @param[in] Base    Start of the range.
  @param[in] Length  Length in bytes (0 is allowed and returns FALSE).

  @retval TRUE   the whole range is inside the relocated image or the arena.
**/
BOOLEAN
VmxHostRangeIsHostOwned (
  IN UINT64  Base,
  IN UINT64  Length
  )
{
  UINT64  End;

  if ((Length == 0) || (Base + Length < Base)) {
    return FALSE;
  }
  End = Base + Length;
  if ((mRelocatedImageBase != 0) &&
      (Base >= (UINT64)mRelocatedImageBase) &&
      (End <= (UINT64)mRelocatedImageBase + mRelocatedImageSize)) {
    return TRUE;
  }
  if ((mHostArenaBase != 0) &&
      (Base >= (UINT64)mHostArenaBase) &&
      (End <= (UINT64)mHostArenaBase + mHostArenaSize)) {
    return TRUE;
  }
  return FALSE;
}

// -------------------------------------------------------------------
// VmxHostGetRelocatedSymbol
//
// Map an address in the original driver image to its corresponding
// address in the relocated copy.  If the image has not been relocated
// yet (VmxHostPrepare not yet called) or the input is outside the image
// range, return the input unchanged - callers (notably VmxSetupVmcsHost
// before VmxHostPrepare finishes) must tolerate this.
//
UINTN
VmxHostGetRelocatedSymbol (
  IN UINTN  OriginalAddr
  )
{
  if (mRelocatedImageBase == 0 || mOriginalImageBase == 0) {
    return OriginalAddr;
  }
  if (OriginalAddr < mOriginalImageBase ||
      OriginalAddr >= mOriginalImageBase + mOriginalImageSize) {
    return OriginalAddr;
  }
  return (UINTN)(mRelocatedImageBase + (OriginalAddr - mOriginalImageBase));
}

//
// VmxHostCopyOf - pointer-typed convenience wrapper.  Existing call
// sites in S3Resume.c pass (VOID *) function pointers (e.g. S3VmxReArm)
// through this.  Returns the corresponding pointer in the relocated
// copy, or the input unchanged before relocation has run.
//
VOID *
VmxHostCopyOf (
  IN VOID  *OriginalAddr
  )
{
  return (VOID *)VmxHostGetRelocatedSymbol ((UINTN)OriginalAddr);
}

// -------------------------------------------------------------------
// VmxHostAllocAlignedRuntimePages
//
// Sub-allocate 4 KiB-aligned pages from the per-CPU runtime arena.
// Returns NULL on exhaustion (treated as fatal by callers, same as
// AllocateAlignedPages).  The arena is EfiReservedMemoryType (see
// VmxHostPrepare), so the allocation survives ExitBootServices and is
// never recycled by the OS.
//
// We keep this allocator deliberately simple - bump-pointer, no free
// - because every allocation is per-CPU and lives for the lifetime
// of the hypervisor on this CPU.  VmxHostTeardown frees the whole
// arena in one shot.
// -------------------------------------------------------------------
VOID *
VmxHostAllocAlignedRuntimePages (
  IN UINTN  Pages
  )
{
  UINTN  Need;
  UINTN  AlignedOff;
  UINTN  Bytes;
  UINT8  *Ptr;

  if (Pages == 0 || mHostArenaBase == 0 || Pages > (~(UINTN)0 / SIZE_4KB)) {
    return NULL;
  }
  Bytes = Pages * SIZE_4KB;

  // StartupAllAPs may allocate per-CPU VMX resources concurrently. Serialize
  // the bump allocator so two APs cannot receive overlapping runtime pages.
  while (InterlockedCompareExchange32 (&mHostArenaLock, 0, 1) != 0) {
  }
  AlignedOff = (mHostArenaNextOff + VMX_HOST_ARENA_ALIGNMENT - 1) &
               ~((UINTN)(VMX_HOST_ARENA_ALIGNMENT - 1));
  if (AlignedOff > mHostArenaSize || Bytes > mHostArenaSize - AlignedOff) {
    InterlockedExchange32 (&mHostArenaLock, 0);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxHost: arena exhausted (need 0x%lx, have 0x%lx)\n",
            (UINT64)(AlignedOff + Bytes), (UINT64)mHostArenaSize));
    return NULL;
  }
  Need = AlignedOff + Bytes;
  mHostArenaNextOff = Need;
  Ptr = (UINT8 *)(UINTN)mHostArenaBase + AlignedOff;
  InterlockedExchange32 (&mHostArenaLock, 0);

  ZeroMem (Ptr, Bytes);
  return Ptr;
}

//
// VmxHostVaToPa - translate a virtual address to a physical one by walking the
// *current* page tables.
//
// The driver is a DXE_DRIVER and runs before SetVirtualAddressMap, where the
// firmware's page tables identity-map all RAM.  The arena and page allocations
// below are therefore already identity mapped, which is why
// VmxHostBuildIdentityPageTables may store the raw arena pointer in Pml4[0]
// and publish Pml4Phys as that same address.  This helper exists for the paths
// that must hand a physical address to the hardware (VMXON / VMPTRLD /
// VMCS_ADDR in Vmx.c) and for the S3 low-page sanity checks.  When a level is
// absent it returns the input unchanged, so callers use it as a check, not as
// proof that a page is mapped.
//
// Do not "fix" the identity-page-table build by translating Pml4[0]: the 1:1
// mapping above is the platform invariant.  An earlier VMXON failure was
// misdiagnosed as a non-identity pool mapping; the actual cause was the broken
// InterlockedExchange32 wrapper documented in docs/VMXON_FINDING.md.
//
UINT64
VmxHostVaToPa (
  IN VOID  *Va
  )
{
  UINT64   Cr3;
  UINT64   *Pml4;
  UINT64   *Pdpt;
  UINT64   *Pd;
  UINT64   *Pt;
  UINTN    Addr = (UINTN)Va;
  UINTN    I4  = (Addr >> 39) & 0x1FF;
  UINTN    I3  = (Addr >> 30) & 0x1FF;
  UINTN    I2  = (Addr >> 21) & 0x1FF;
  UINTN    I1  = (Addr >> 12) & 0x1FF;
  UINT64   Entry;

  Cr3  = AsmReadCr3 () & ~((UINT64)0xFFF);
  Pml4 = (UINT64 *)(UINTN)Cr3;
  Entry = Pml4[I4];
  //
  // L-9: this used to be an unconditional DEBUG_INFO.  It runs for every VMCS
  // address field (VMXON/VMPTRLD/VMCS_ADDR, S3 low-page checks), and on the
  // UART transport a line in a setup path that can run per CPU is pure noise;
  // on the ring transport it still costs a ring record per call.  Keep it as
  // VERBOSE (compiled in only with SSE42HV_TRACE_EXITS builds that enable it).
  //
  #if SSE42HV_TRACE_EXITS
  DEBUG ((DEBUG_VERBOSE, "[Sse42Hv] VaToPa: va=0x%lx cr3=0x%lx pml4e=0x%lx\n",
          (UINT64)Addr, Cr3, Entry));
  #endif
  if ((Entry & VMX_PAGE_PRESENT) == 0) {
    return (UINT64)(UINTN)Va;
  }
  Pdpt = (UINT64 *)(UINTN)(Entry & 0x000FFFFFFFFFF000ULL);
  Entry = Pdpt[I3];
  if ((Entry & VMX_PAGE_PRESENT) == 0) {
    return (UINT64)(UINTN)Va;
  }
  if ((Entry & 0x80) != 0) {                    // 1 GiB page
    return (Entry & 0x000FFFFFC0000000ULL) | (Addr & 0x3FFFFFFF);
  }
  Pd = (UINT64 *)(UINTN)(Entry & 0x000FFFFFFFFFF000ULL);
  Entry = Pd[I2];
  if ((Entry & VMX_PAGE_PRESENT) == 0) {
    return (UINT64)(UINTN)Va;
  }
  if ((Entry & 0x80) != 0) {                    // 2 MiB page
    return (Entry & 0x000FFFFFFFE00000ULL) | (Addr & 0x1FFFFF);
  }
  Pt = (UINT64 *)(UINTN)(Entry & 0x000FFFFFFFFFF000ULL);
  Entry = Pt[I1];
  if ((Entry & VMX_PAGE_PRESENT) == 0) {
    return (UINT64)(UINTN)Va;
  }
  return (Entry & 0x000FFFFFFFFFF000ULL) | (Addr & 0xFFF);
}

//
// VmxHostAllocPages - short alias used by S3Resume.c.  Equivalent to
// VmxHostAllocAlignedRuntimePages (the arena allocator is always
// 4 KiB-aligned by construction).
//
VOID *
VmxHostAllocPages (
  IN UINTN  Pages
  )
{
  return VmxHostAllocAlignedRuntimePages (Pages);
}

//
// VMX-root guest-physical accessors.  VmxSetupVmcsHost installs the
// private identity-map CR3 before any guest execution.  These routines
// must only be called from VMX root after that transition; they are not
// firmware/DXE general-purpose physical-memory accessors.
//
EFI_STATUS
EFIAPI
VmxHostReadGuestPhysical (
  IN  VOID   *Context,
  IN  UINT64  PhysicalAddress,
  OUT VOID   *Buffer,
  IN  UINTN   Length
  )
{
  (VOID)Context;
  if (Buffer == NULL || Length == 0) {
    return EFI_INVALID_PARAMETER;
  }
  //
  // v52 (audit L-2): an out-of-range PHYSICAL address is an architectural
  // page fault, not a bad call.  EmulatorTransferGuestMemory maps
  // EFI_INVALID_PARAMETER to #GP and EFI_NO_MAPPING to #PF; a guest PTE that
  // points above the enforced 36-bit width must raise #PF(#0/RSVD), like any
  // other unmapped translation.
  //
  if (PhysicalAddress >= VMX_HOST_PHYSICAL_LIMIT ||
      (UINT64)(Length - 1) >= VMX_HOST_PHYSICAL_LIMIT - PhysicalAddress) {
    return EFI_NO_MAPPING;
  }
  CopyMem (Buffer, (CONST VOID *)(UINTN)PhysicalAddress, Length);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
VmxHostWriteGuestPhysical (
  IN  VOID         *Context,
  IN  UINT64        PhysicalAddress,
  IN  CONST VOID   *Buffer,
  IN  UINTN         Length
  )
{
  (VOID)Context;
  if (Buffer == NULL || Length == 0) {
    return EFI_INVALID_PARAMETER;
  }
  if (PhysicalAddress >= VMX_HOST_PHYSICAL_LIMIT ||
      (UINT64)(Length - 1) >= VMX_HOST_PHYSICAL_LIMIT - PhysicalAddress) {
    return EFI_NO_MAPPING;              // out-of-range physical = #PF (#L-2)
  }
  CopyMem ((VOID *)(UINTN)PhysicalAddress, Buffer, Length);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
VmxHostAtomicOrGuestPhysical64 (
  IN  VOID     *Context,
  IN  UINT64    PhysicalAddress,
  IN  UINT64    Expected,
  IN  UINT64    Bits,
  OUT UINT64   *Observed,
  OUT BOOLEAN  *Applied
  )
{
#define VMX_HOST_CAS_ATTEMPTS  64
  volatile UINT64  *Slot;
  UINT64            Old;
  UINTN             Attempt;

  (VOID)Context;
  if ((PhysicalAddress & 7) != 0 ||
      PhysicalAddress > VMX_HOST_PHYSICAL_LIMIT - sizeof (UINT64) ||
      Observed == NULL || Applied == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Slot = (volatile UINT64 *)(UINTN)PhysicalAddress;
  //
  // v46 (audit): BOUND the CAS retry.  A guest that rewrites this PTE from
  // another vCPU can keep the compare-and-exchange failing forever, and this
  // runs in VMX root with IF=0: an unbounded loop here is a machine hang, not a
  // contended update.  The page walker above has an 8-attempt budget and turns
  // EFI_DEVICE_ERROR into its own escalation; give it the same answer after a
  // fixed number of tries instead of spinning.
  //
  for (Attempt = 0; Attempt < VMX_HOST_CAS_ATTEMPTS; Attempt++) {
    Old = *Slot;
    if (Old != Expected) {
      //
      // A concurrent vCPU replaced (or cleared) the entry after the walker
      // validated it.  Report the value it now holds; the walker restarts
      // instead of mixing this replacement's frame with the old permissions.
      //
      *Observed = Old;
      *Applied  = FALSE;
      return EFI_SUCCESS;
    }
    if (InterlockedCompareExchange64 (Slot, Old, Old | Bits) == Old) {
      *Observed = Old | Bits;
      *Applied  = TRUE;
      return EFI_SUCCESS;
    }
  }
  //
  // The slot kept changing between the read and the CAS.  Do NOT report a
  // value we did not observe atomically: fail and let the caller escalate.
  //
  return EFI_DEVICE_ERROR;
}

// -------------------------------------------------------------------
// PeCoffApplyRelocations
//
// Walk the PE/COFF base-relocation directory of the copied image and
// apply delta = (NewBase - OldBase) to every fixup.  Implements only
// the relocation types that EDK II emits for X64 PE/COFF images
// (IMAGE_REL_BASED_DIR64 and IMAGE_REL_BASED_ABSOLUTE); other types
// are logged and skipped.
//
// PE/COFF layout (relevant fields, see the PE/COFF spec -5):
//
//   ImageBase + 0x00              DOS header (EFI_IMAGE_DOS_HEADER)
//   ImageBase + e_lfanew          PE/COFF header (EFI_IMAGE_NT_HEADERS_64)
//     + sizeof (EFI_IMAGE_NT_HEADERS_64)
//                                 First section header (EFI_IMAGE_SECTION_HEADER)
//   ...                           Section headers
//
//   The optional header's DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC]
//   field gives (VirtualAddress, Size) of the base-reloc directory in
//   the loaded image.  The directory is a sequence of
//   EFI_IMAGE_BASE_RELOCATION blocks, each:
//
//     UINT32  VirtualAddress;   // page RVA this block applies to
//     UINT32  SizeOfBlock;      // bytes in this block, including header
//     UINT16  TypeOffset[];     // (Type << 12) | (offset within page)
//
//   Type IMAGE_REL_BASED_DIR64 (10): the 8 bytes at
//   (NewBase + VirtualAddress + Offset) are an absolute address that
//   must be adjusted by delta.
// -------------------------------------------------------------------
//
// AMD-V (SVM) twin note: this walker is vendor-neutral PE/COFF machinery - it
// reads this image's own relocation directory and applies one delta - so the
// SVM backend's SvmHostPrepare() calls it instead of carrying a second copy.
// It is not static for that reason, and nothing else about it changed.
//
EFI_STATUS
PeCoffApplyRelocations (
  IN VOID  *OldBase,
  IN VOID  *NewBase,
  IN UINTN  ImageSize
  )
{
  EFI_IMAGE_DOS_HEADER          *DosHdr;
  EFI_IMAGE_NT_HEADERS64        *NtHdr;
  EFI_IMAGE_DATA_DIRECTORY      *RelocDir;
  EFI_IMAGE_BASE_RELOCATION     *Block;
  UINT8                         *RelocStart;
  UINT8                         *RelocEnd;
  UINT8                         *ImageEnd;
  INT64                          Delta;

  ImageEnd = (UINT8 *)NewBase + ImageSize;

  DosHdr = (EFI_IMAGE_DOS_HEADER *)OldBase;
  if (DosHdr->e_magic != EFI_IMAGE_DOS_SIGNATURE) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VmxHost: not a PE/COFF image (no MZ)\n"));
    return EFI_UNSUPPORTED;
  }

  NtHdr = (EFI_IMAGE_NT_HEADERS64 *)((UINT8 *)OldBase + DosHdr->e_lfanew);
  if (NtHdr->Signature != EFI_IMAGE_NT_SIGNATURE) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VmxHost: bad PE/COFF signature\n"));
    return EFI_UNSUPPORTED;
  }

  if (NtHdr->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VmxHost: not a 64-bit PE image (magic=0x%x)\n",
            NtHdr->OptionalHeader.Magic));
    return EFI_UNSUPPORTED;
  }

  RelocDir = &NtHdr->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC];
  if (RelocDir->Size == 0 || RelocDir->VirtualAddress == 0) {
    //
    // No base-reloc directory: image was linked at its preferred base
    // with no relocations needed.  A byte copy is enough.
    //
    DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxHost: no base-reloc directory (image is position-fixed)\n"));
    return EFI_SUCCESS;
  }

  //
  // The relocation directory is addressed by RVA (offset from ImageBase).
  // We compute the in-image pointer once; the directory survives the
  // byte copy unchanged because it lives inside the image.
  //
  RelocStart = (UINT8 *)NewBase + RelocDir->VirtualAddress;
  RelocEnd   = RelocStart + RelocDir->Size;
  if (RelocEnd > ImageEnd) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VmxHost: reloc dir runs past image end\n"));
    return EFI_VOLUME_CORRUPTED;
  }

  Delta = (INT64)((UINTN)NewBase - (UINTN)OldBase);

  Block = (EFI_IMAGE_BASE_RELOCATION *)RelocStart;
  while ((UINT8 *)Block + sizeof (EFI_IMAGE_BASE_RELOCATION) <= RelocEnd) {
    UINT16  *Entry;
    UINT16  *EntryEnd;
    UINT8   *PageBase;

    if (Block->SizeOfBlock < sizeof (EFI_IMAGE_BASE_RELOCATION)) {
      break;
    }
    if ((UINT8 *)Block + Block->SizeOfBlock > RelocEnd) {
      break;
    }

    PageBase = (UINT8 *)NewBase + Block->VirtualAddress;
    if (PageBase > ImageEnd) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxHost: reloc page RVA 0x%x past image end\n",
              Block->VirtualAddress));
      Block = (EFI_IMAGE_BASE_RELOCATION *)((UINT8 *)Block + Block->SizeOfBlock);
      continue;
    }

    Entry    = (UINT16 *)((UINT8 *)Block + sizeof (EFI_IMAGE_BASE_RELOCATION));
    EntryEnd = (UINT16 *)((UINT8 *)Block + Block->SizeOfBlock);

    while (Entry < EntryEnd) {
      UINT16  Type   = (UINT16)(*Entry >> 12);
      UINT16  Offset = (UINT16)(*Entry & 0x0FFF);
      UINT8   *Target = PageBase + Offset;

      switch (Type) {
        case EFI_IMAGE_REL_BASED_ABSOLUTE:
          //
          // Padding - no fixup.
          //
          break;
        case EFI_IMAGE_REL_BASED_DIR64:
          if (Target + 8 <= ImageEnd) {
            *(UINT64 *)Target += (UINT64)Delta;
          } else {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] VmxHost: DIR64 fixup at 0x%lx past image end\n",
                    (UINT64)(UINTN)Target));
          }
          break;
        case EFI_IMAGE_REL_BASED_HIGHLOW:
          if (Target + 4 <= ImageEnd) {
            *(UINT32 *)Target += (UINT32)Delta;
          }
          break;
        default:
          //
          // Unknown relocation type.  Log once and continue; X64 UEFI
          // images only emit ABSOLUTE / DIR64 / HIGHLOW, so this is
          // a "should never happen" path.
          //
          DEBUG ((DEBUG_WARN,
                  "[Sse42Hv] VmxHost: unknown reloc type %u at page 0x%x off 0x%x\n",
                  Type, Block->VirtualAddress, Offset));
          break;
      }
      Entry++;
    }

    Block = (EFI_IMAGE_BASE_RELOCATION *)((UINT8 *)Block + Block->SizeOfBlock);
  }

  return EFI_SUCCESS;
}

// -------------------------------------------------------------------
// VmxHostRelocateSelfEarly
//
// Copy this driver's own image into EfiReservedMemoryType and apply the
// PE/COFF base relocations as the FIRST action of the driver entry point,
// before any other initialization.
//
// WHY: the driver must keep running after ExitBootServices, so it has to run
// from memory the OS never reclaims.  The old design copied the image late
// (after the CPU gate, the self-tests and gfx init) and then mirrored
// individual mutable globals into the copy; any variable that had been
// initialized to the address of an ORIGINAL-image structure (an event
// callback, a protocol interface, the S3 dispatch hook, an AP entry, a GDT
// or IDT gate) kept an original-image address that the OS later reclaims and
// reuses.  Making the copy BEFORE any state is initialized, and executing
// everything from the copy, removes that class of defect: every address
// initialized later is a copy address and the original image is never used
// again after the jump.
//
// Both back-ends run from the SAME copy.  The base/size variables of both
// relocation mappers are set here, BEFORE the byte copy, so the copy
// inherits them (they are plain scalars, not PE relocations) and the
// mapping helpers are already correct on the copy's first instruction.
//
// The copy is placed below 4 GiB: the SVM identity map covers 0..4 GiB, the
// VT-x identity map covers 0..64 GiB, and the S3 park/wake stubs load a
// 32-bit CR3.
//
// @param[in] ImageHandle  The driver's own image handle.
//
// @retval EFI_SUCCESS  The copy exists; callers must execute from it.
// @retval other        No copy; nothing else has been set up.
// -------------------------------------------------------------------
EFI_STATUS
VmxHostRelocateSelfEarly (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  UINTN                      ImagePages;
  EFI_PHYSICAL_ADDRESS       ImagePhys;

  if (mRelocatedImageBase != 0) {
    return EFI_SUCCESS;
  }

  Status = gBS->HandleProtocol (
                  ImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&LoadedImage
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] early self-copy: LoadedImage locate failed: %r\n",
            Status));
    return Status;
  }

  mOriginalImageBase = (EFI_PHYSICAL_ADDRESS)(UINTN)LoadedImage->ImageBase;
  mOriginalImageSize = (UINTN)LoadedImage->ImageSize;
  ImagePages = EFI_SIZE_TO_PAGES (mOriginalImageSize);

  //
  // Below 4 GiB: both identity maps reach it (see the header comment).
  // EfiReservedMemoryType so the OS never hands these pages out (the note on
  // e820/runtime memory in VmxHostPrepare is the measurement behind that).
  //
  ImagePhys = 0xFFFFFFFFULL;
  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiReservedMemoryType,
                  ImagePages,
                  &ImagePhys
                  );
  if (EFI_ERROR (Status) ||
      ((ImagePhys + (UINT64)ImagePages * EFI_PAGE_SIZE) > 0x100000000ULL)) {
    if (!EFI_ERROR (Status)) {
      gBS->FreePages (ImagePhys, ImagePages);
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] early self-copy: cannot allocate %lu reserved pages "
            "below 4 GiB: %r\n", (UINT64)ImagePages, Status));
    return EFI_OUT_OF_RESOURCES;
  }

  //
  // Record the mapping BEFORE the byte copy so the copy inherits the values.
  //
  mRelocatedImageBase = ImagePhys;
  mRelocatedImageSize = mOriginalImageSize;
  SvmHostAdoptImageCopy (mOriginalImageBase, mOriginalImageSize,
                         mRelocatedImageBase, mRelocatedImageSize);

  CopyMem (
    (VOID *)(UINTN)ImagePhys,
    (VOID *)(UINTN)mOriginalImageBase,
    mOriginalImageSize
    );

  Status = PeCoffApplyRelocations (
             (VOID *)(UINTN)mOriginalImageBase,
             (VOID *)(UINTN)ImagePhys,
             mOriginalImageSize
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] early self-copy: PE/COFF relocation failed: %r\n",
            Status));
    gBS->FreePages (ImagePhys, ImagePages);
    mRelocatedImageBase = 0;
    mRelocatedImageSize = 0;
    SvmHostAdoptImageCopy (0, 0, 0, 0);
    return Status;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] early self-copy: orig=0x%lx new=0x%lx size=0x%lx "
          "(below 4 GiB); the driver runs from the copy from here on\n",
          (UINT64)mOriginalImageBase, (UINT64)mRelocatedImageBase,
          (UINT64)mRelocatedImageSize));

  return EFI_SUCCESS;
}

// -------------------------------------------------------------------
// VmxHostPrepare
//
//   ImageHandle   the driver's own image handle (passed to its entry
//                 point by the DXE core).
//   NumCpus       number of logical CPUs to size the per-CPU arena for.
// -------------------------------------------------------------------
EFI_STATUS
VmxHostPrepare (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN        NumCpus
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  UINTN                      ImagePages;
  UINTN                      ArenaPages;
  EFI_PHYSICAL_ADDRESS       ImagePhys;
  EFI_PHYSICAL_ADDRESS       ArenaPhys;
  BOOLEAN                    ImageCreatedHere;

  if (NumCpus == 0) {
    NumCpus = 1;
  }
  if (NumCpus > SSE42HV_MAX_VCPU) {
    NumCpus = SSE42HV_MAX_VCPU;
  }

  ImagePhys        = 0;
  ImagePages       = 0;
  ArenaPhys        = 0;
  ArenaPages       = 0;
  ImageCreatedHere = FALSE;

  //
  // The relocated image copy is normally made at the very START of the
  // driver entry, before ANY other initialization, by
  // VmxHostRelocateSelfEarly(), and the driver then runs from that copy.
  // Only a caller that arrives here without it needs the copy made now;
  // that path is kept so this function remains self-contained.
  //
  if (mRelocatedImageBase == 0) {
    //
    // Locate our own loaded image protocol to get ImageBase / ImageSize.
    //
    Status = gBS->HandleProtocol (
                    ImageHandle,
                    &gEfiLoadedImageProtocolGuid,
                    (VOID **)&LoadedImage
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxHost: LoadedImage locate failed: %r\n", Status));
      return Status;
    }

    mOriginalImageBase = (EFI_PHYSICAL_ADDRESS)(UINTN)LoadedImage->ImageBase;
    mOriginalImageSize = (UINTN)LoadedImage->ImageSize;
    ImagePages = EFI_SIZE_TO_PAGES (mOriginalImageSize);

    //
    // Allocate EfiReservedMemoryType for the relocated image copy.
    //
    // This memory must survive ExitBootServices AND must never be handed to
    // the OS.  EfiRuntimeServicesCode/Data survive ExitBootServices but the
    // loader's e820 conversion (harness SelfTest.c: EfiTypeToE820) reports
    // runtime memory as *usable RAM*, so starting with the kernel's page
    // allocator init the OS hands out these very pages and overwrites the
    // VMXON region, the VMCS, the MSR load/store areas and the host stacks -
    // which shows up as "VMX LoadMSRs 1: broken msr index" + VMXABORT a few
    // seconds into the kernel boot.  EfiReservedMemoryType is reported as
    // e820 reserved, so nothing in the OS ever touches it.
    //
    ImagePhys = VMX_HOST_PHYSICAL_LIMIT - 1;
    Status = gBS->AllocatePages (
                    AllocateMaxAddress,
                    EfiReservedMemoryType,
                    ImagePages,
                    &ImagePhys
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxHost: rt-code alloc %lu pages failed: %r\n",
              (UINT64)ImagePages, Status));
      return Status;
    }
    ImageCreatedHere = TRUE;
  }

  //
  // Allocate EfiReservedMemoryType for the per-CPU VMX-state arena (see the
  // note above the image allocation: runtime memory is reported as usable
  // RAM by the loader's e820 conversion and would be recycled by the OS).
  //
  // Sizing: VMX_HOST_ARENA_PER_CPU_PAGES per CPU (VMXON region, VMCS,
  // MSR bitmap, I/O bitmap A+B, host stack) PLUS a fixed infrastructure
  // allowance for VmxHostBuildIdentityPageTables (1 PML4 + 1 PDPT +
  // 64 PD = 66 pages), VmxHostBuildGdtAndTss (1 GDT + 1 TSS = 2
  // pages), and the private 256-entry IDT (1 page) = 69 pages of
  // per-image infrastructure, regardless of CPU
  // count, PLUS 1 alignment slack page.
  //
  // The infrastructure is reserved separately from the per-CPU budget;
  // all allocations are bounds-checked by the arena allocator.
  //
  ArenaPages = NumCpus * VMX_HOST_ARENA_PER_CPU_PAGES +
               VMX_HOST_ARENA_INFRA_PAGES + 1;  // +1 for slack/align
  //
  // WIN-CRITICAL: the arena must live below 4 GiB.  It holds the host
  // identity page tables, and the S3 park/wake stubs load the PML4 with a
  // 32-bit `movl %eax, %cr3` (S3Resume.c S3ParkStubTemplate /
  // S3ApStartStubTemplate).  Allocating anywhere in the 36-bit physical
  // space (VMX_HOST_PHYSICAL_LIMIT) put Pml4Phys above 4 GiB whenever the
  // firmware handed out a high page, and the stub then loaded a truncated
  // CR3 - a triple fault at resume on a machine with memory above 4 GiB.
  //
  ArenaPhys = 0xFFFFFFFFULL;              // strictly below 4 GiB
  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiReservedMemoryType,
                  ArenaPages,
                  &ArenaPhys
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxHost: rt-data arena alloc %lu pages failed: %r\n",
            (UINT64)ArenaPages, Status));
    if (ImageCreatedHere) {
      gBS->FreePages (ImagePhys, ImagePages);
    }
    return Status;
  }

  //
  // Record everything so the relocator and the arena allocator can run.
  //
  mHostArenaBase      = ArenaPhys;
  mHostArenaSize      = ArenaPages * SIZE_4KB;
  mHostArenaNextOff   = 0;

  if (ImageCreatedHere) {
    mRelocatedImageBase = ImagePhys;
    mRelocatedImageSize = mOriginalImageSize;

    //
    // Byte-copy the entire image (header + code + data + BSS) into the
    // runtime-surviving region.  After this, the copy is byte-identical
    // to the original; every absolute address still points at the
    // original image.
    //
    CopyMem (
      (VOID *)(UINTN)ImagePhys,
      (VOID *)(UINTN)mOriginalImageBase,
      mOriginalImageSize
      );

    //
    // Walk the PE/COFF base-reloc directory and apply delta = new - old
    // to every absolute fixup.  After this step every static absolute
    // address inside the copy points at the copy.
    //
    Status = PeCoffApplyRelocations (
               (VOID *)(UINTN)mOriginalImageBase,
               (VOID *)(UINTN)ImagePhys,
               mOriginalImageSize
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxHost: PE/COFF relocation failed: %r\n", Status));
      gBS->FreePages (ImagePhys, ImagePages);
      gBS->FreePages (ArenaPhys, ArenaPages);
      mRelocatedImageBase = 0;
      mHostArenaBase      = 0;
      return Status;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VmxHost: image relocated orig=0x%lx new=0x%lx size=0x%lx; "
          "arena=0x%lx size=0x%lx (%lu CPUs)\n",
          (UINT64)mOriginalImageBase, (UINT64)mRelocatedImageBase,
          (UINT64)mRelocatedImageSize,
          (UINT64)mHostArenaBase, (UINT64)mHostArenaSize, (UINT64)NumCpus));

  //
  // Build persistent root-mode infrastructure: identity page tables,
  // private GDT/TSS and a private fatal-exception IDT. All allocations
  // come from the runtime arena.
  //
  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxHost: building identity page tables\n"));
  Status = VmxHostBuildIdentityPageTables ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxHost: identity PT build failed: %r\n", Status));
    gBS->FreePages (ArenaPhys, ArenaPages);
    mHostArenaBase = 0;
    if (ImageCreatedHere) {
      gBS->FreePages (ImagePhys, ImagePages);
      mRelocatedImageBase = 0;
    }
    return Status;
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxHost: identity PT ok"));
  Status = VmxHostBuildGdtAndTss ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxHost: GDT/TSS build failed: %r\n", Status));
    gBS->FreePages (ArenaPhys, ArenaPages);
    mHostArenaBase = 0;
    if (ImageCreatedHere) {
      gBS->FreePages (ImagePhys, ImagePages);
      mRelocatedImageBase = 0;
    }
    return Status;
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxHost: GDT/TSS ok"));
  Status = VmxHostBuildIdt ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxHost: private IDT build failed: %r\n", Status));
    gBS->FreePages (ArenaPhys, ArenaPages);
    mHostArenaBase = 0;
    if (ImageCreatedHere) {
      gBS->FreePages (ImagePhys, ImagePages);
      mRelocatedImageBase = 0;
    }
    return Status;
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxHost: private IDT ok"));

  //
  // Cache IA32_VMX_MISC bit 8 (WaitForSipiActivityStateSupported) so
  // HandleInit can branch on it without re-reading the MSR on every
  // INIT-SIPI exit.  This is a CAPABILITY test, not a per-part fact: VM-entry
  // with GUEST_ACTIVITY_STATE = 3 (WAIT_FOR_SIPI) fails the guest-state
  // consistency check when the bit is clear, and neither answer may be assumed
  // for a CPU model.  (An earlier version of this comment asserted that
  // Penryn / Wolfdale (Core 2 E8x00) advertises bit 8 = 0.  The audit's
  // reading of a real Wolfdale IA32_VMX_MISC = 0x403C0 has bits 6/7/8 set,
  // i.e. WAIT_FOR_SIPI IS supported there - see
  // docs/S3_REAL_HARDWARE_UNVALIDATED.md.  Do not encode a per-part answer.)
  // Reading the MSR here (once, at DXE entry) is the only way to be correct
  // across both classes of hardware.
  //
  // We test bit 8 directly on the raw MSR value rather than via the
  // typed MSR_IA32_VMX_MISC_REGISTER union, because that union is
  // only exposed when MdePkg's MSR_ENABLE / __GNUC__ guards line up -
  // a raw bit test is portable and unambiguous (SDM Vol. 3D -A.6
  // names bit 8 WaitForSipiActivityStateSupported).
  //
  {
    UINT64  VmxMisc = AsmReadMsr64 (MSR_IA32_VMX_MISC);
    gVmxHostBlock.VmxMiscWaitForSipiHw =
      (BOOLEAN)((VmxMisc & BIT8) != 0);
    gVmxHostBlock.VmxMiscWaitForSipiSupported =
      gVmxHostBlock.VmxMiscWaitForSipiHw;
    //
    // WIN-CRITICAL: this used to force VmxMiscWaitForSipiSupported = FALSE so
    // the rigs always exercised the HLT fallback.  That made every test hide
    // the path the hardware may really support, and made a genuine Core 2
    // indistinguishable from a rig artefact.  The policy now follows the real
    // IA32_VMX_MISC bit; the HLT fallback below stays for parts with bit 8
    // clear.  Whether a given part (including Wolfdale) clears it is a
    // hardware property this code must never re-assume - the audit's reading
    // of a real Wolfdale value (0x403C0) says bit 8 is SET there.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VmxHost: IA32_VMX_MISC=0x%lx bit8 (WAIT_FOR_SIPI) = %d "
            "(real hardware value)\n",
            VmxMisc, gVmxHostBlock.VmxMiscWaitForSipiSupported ? 1 : 0));
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VmxHost: identity PML4=0x%lx GDT=0x%lx TSS=0x%lx\n",
          (UINT64)gVmxHostBlock.Pml4Phys,
          (UINT64)(UINTN)gVmxHostBlock.GuestGdt,
          (UINT64)(UINTN)gVmxHostBlock.Tss));

  // The relocated PE image has an independent copy of its data/BSS.
  // gVmxHostBlock was populated after the byte-copy/relocation above,
  // so publish it explicitly before any relocated VM-exit can read it.
  {
    VMX_HOST_BLOCK  *RelocatedBlock;

    RelocatedBlock = (VMX_HOST_BLOCK *)VmxHostGetRelocatedSymbol (
                                         (UINTN)&gVmxHostBlock);
    if (RelocatedBlock != &gVmxHostBlock) {
      CopyMem (RelocatedBlock, &gVmxHostBlock, sizeof (gVmxHostBlock));
    }
  }

  return EFI_SUCCESS;
}

// -------------------------------------------------------------------
// VmxHostSyncState
//
// The relocated PE image has its own data/BSS copy.  VMX contexts are
// initialized after VmxHostPrepare(), so the original gVmxContext[] must
// be copied into the relocated image once allocation has populated its
// runtime arena pointers.  VM-exit code running from the relocated image
// references the relocated instance, not the original DXE instance.
// Keep allocator/image metadata coherent in the relocated runtime image.
// The allocator is used during DXE from the original image, while the S3
// path may later execute the same code from the relocated image.
STATIC
VOID
VmxHostSyncRuntimeMetadata (
  VOID
  )
{
#define SYNC_RELOCATED_SCALAR(Variable) \
  CopyMem ((VOID *)VmxHostGetRelocatedSymbol ((UINTN)&(Variable)), \
           &(Variable), sizeof (Variable))
  if (mRelocatedImageBase == 0) {
    return;
  }
  // Snapshot the bump pointer while no allocator can mutate it.
  while (InterlockedCompareExchange32 (&mHostArenaLock, 0, 1) != 0) {
  }
  SYNC_RELOCATED_SCALAR (mOriginalImageBase);
  SYNC_RELOCATED_SCALAR (mOriginalImageSize);
  SYNC_RELOCATED_SCALAR (mRelocatedImageBase);
  SYNC_RELOCATED_SCALAR (mRelocatedImageSize);
  SYNC_RELOCATED_SCALAR (mHostArenaBase);
  SYNC_RELOCATED_SCALAR (mHostArenaSize);
  SYNC_RELOCATED_SCALAR (mHostArenaNextOff);
  CopyMem ((VOID *)VmxHostGetRelocatedSymbol ((UINTN)&gVmxHostGdtr),
           &gVmxHostGdtr, sizeof (gVmxHostGdtr));
  CopyMem ((VOID *)VmxHostGetRelocatedSymbol ((UINTN)&gVmxHostIdtr),
           &gVmxHostIdtr, sizeof (gVmxHostIdtr));
  //
  // v56 (audit L-5): publish the copy's unlocked arena lock while the ORIGINAL
  // lock is still held.  The old order released the original lock first and
  // only then forced the copy's lock to 0; an allocation on this CPU between
  // the two bumped the original NextOff without publishing it, so a later
  // copy-side sub-allocation could hand out already-owned pages.  Holding the
  // original lock across the copy-lock write closes that window (a copy-side
  // allocator cannot start until the copy's lock is observed unlocked).
  //
  {
    UINT32  Unlocked;

    Unlocked = 0;
    CopyMem ((VOID *)VmxHostGetRelocatedSymbol ((UINTN)&mHostArenaLock),
             &Unlocked, sizeof (Unlocked));
  }
  InterlockedExchange32 (&mHostArenaLock, 0);
#undef SYNC_RELOCATED_SCALAR
}

// -------------------------------------------------------------------
VOID
VmxHostSyncCpuState (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *RelocatedContext;

  if (CpuIndex >= SSE42HV_MAX_VCPU || mRelocatedImageBase == 0) {
    return;
  }

  VmxHostSyncRuntimeMetadata ();
  RelocatedContext = (VMX_CPU_CONTEXT *)VmxHostGetRelocatedSymbol (
                                          (UINTN)&gVmxContext[CpuIndex]);
  if (RelocatedContext == NULL || RelocatedContext == &gVmxContext[CpuIndex]) {
    return;
  }

  // Refresh shared host metadata as well as this CPU's slot.  The
  // metadata is immutable after VmxHostPrepare(), but copying it here
  // makes the publication order explicit before the CPU can VMLAUNCH.
  {
    VMX_HOST_BLOCK  *RelocatedBlock;

    RelocatedBlock = (VMX_HOST_BLOCK *)VmxHostGetRelocatedSymbol (
                                         (UINTN)&gVmxHostBlock);
    if (RelocatedBlock != &gVmxHostBlock) {
      CopyMem (RelocatedBlock, &gVmxHostBlock, sizeof (gVmxHostBlock));
    }
  }

  // Copy only this CPU's slot.  A whole-array copy after another AP has
  // entered non-root could overwrite state that the relocated VM-exit
  // handler has since updated for that already-running AP.
  CopyMem (RelocatedContext, &gVmxContext[CpuIndex], sizeof (*RelocatedContext));
}

VOID
VmxHostSyncState (
  VOID
  )
{
  UINTN  CpuIndex;

  // Reserved for pre-launch/S3 transitions when no vCPU is concurrently
  // running.  The normal startup path uses VmxHostSyncCpuState() from
  // VmxInitializeForCpu() immediately before that CPU's VMLAUNCH.
  for (CpuIndex = 0; CpuIndex < SSE42HV_MAX_VCPU; CpuIndex++) {
    VmxHostSyncCpuState (CpuIndex);
  }
}

// -------------------------------------------------------------------
// VmxHostSyncScalar
//
// Publish one original-image variable into the relocated image's copy.
// The VM-exit path reads its own .data, so any state that is decided after
// VmxHostPrepare() and consumed by an exit handler (the x2APIC platform
// lock taken at ReadyToBoot/ExitBootServices is the first such state) must
// be mirrored explicitly.  No-op before relocation and if the address is
// outside the image.
// -------------------------------------------------------------------
VOID
VmxHostSyncScalar (
  IN VOID   *Variable,
  IN UINTN  Size
  )
{
  VOID  *Relocated;

  if (Variable == NULL || Size == 0 || mRelocatedImageBase == 0) {
    return;
  }
  //
  // Only a variable of the ORIGINAL image maps into the copy by delta.  The
  // same function is reachable from code running in the COPY (post-EBS exits,
  // e.g. the DRBG seeding in EmulatorCrypto.c): passing a copy address would
  // compute copy + (copyaddr - originalbase), i.e. write outside the image.
  // A copy address is not in [OriginalBase, OriginalBase+Size), so this guard
  // makes the publish direction explicit.
  //
  if ((UINTN)Variable < (UINTN)mOriginalImageBase ||
      (UINTN)Variable >= (UINTN)mOriginalImageBase + mOriginalImageSize) {
    return;
  }
  Relocated = (VOID *)VmxHostGetRelocatedSymbol ((UINTN)Variable);
  if (Relocated == NULL || Relocated == Variable) {
    return;
  }
  CopyMem (Relocated, Variable, Size);
  MemoryFence ();
}

// v48 (audit M-03 / F-06): the two-image design is correct only by discipline.
// Every field below is decided in the original image AFTER VmxHostPrepare() and
// consumed by code running from the relocated copy; each has an explicit publish
// point.  A forgotten publish shows up as a stale read deep inside the exit path,
// where it looks like a guest bug.  This manifest turns that into a ReadyToBoot
// line - and it is compiled into EVERY build, not just SSE42HV_DEBUG_CHECKS.
//
// Keep this list in step with the publish sites (S3PublishArmState /
// Sse42HvAcpiPublishToContext / S3ResumePrepare).  A field that the copy is
// supposed to own (the SIPI state machine, GuestEfer, ...) must NOT be listed.
//
typedef struct {
  const char  *Name;
  UINTN        Offset;
  UINTN        Size;
} COPY_SYNC_FIELD;

#define COPY_SYNC_FIELD_ENTRY(Name) \
  { #Name, OFFSET_OF (VMX_CPU_CONTEXT, Name), \
    sizeof (((VMX_CPU_CONTEXT *)0)->Name) }

STATIC CONST COPY_SYNC_FIELD  mCopySyncFields[] = {
  COPY_SYNC_FIELD_ENTRY (Present),
  COPY_SYNC_FIELD_ENTRY (ApicId),
  COPY_SYNC_FIELD_ENTRY (Pm1aCntPort),
  COPY_SYNC_FIELD_ENTRY (Pm1bCntPort),
  COPY_SYNC_FIELD_ENTRY (SleepTrusted),
  COPY_SYNC_FIELD_ENTRY (S3SlpTyp),
  COPY_SYNC_FIELD_ENTRY (S3SlpTypValid),
  COPY_SYNC_FIELD_ENTRY (S3Found),
  COPY_SYNC_FIELD_ENTRY (S5SlpTyp),
  COPY_SYNC_FIELD_ENTRY (S5SlpTypValid),
  COPY_SYNC_FIELD_ENTRY (S3Armed),
  COPY_SYNC_FIELD_ENTRY (S3WakeChain),
  COPY_SYNC_FIELD_ENTRY (S3NumCpus),
  COPY_SYNC_FIELD_ENTRY (S3WakePagePhys),
  COPY_SYNC_FIELD_ENTRY (S3WakePml4Phys),
  COPY_SYNC_FIELD_ENTRY (S3WakePdpt32Phys),
  COPY_SYNC_FIELD_ENTRY (S3FacsPhys),
  COPY_SYNC_FIELD_ENTRY (S3FacsLength),
  COPY_SYNC_FIELD_ENTRY (S3FacsVersion),
  COPY_SYNC_FIELD_ENTRY (ParkVmcsPhys),
  COPY_SYNC_FIELD_ENTRY (ParkSlotAddr),
  COPY_SYNC_FIELD_ENTRY (ParkFlagAddr),
};
// v48 (audit M-03 / F-06): this manifest and the check below are PRODUCTION
// code, not debug-only.  The two-image design is correct only by discipline,
// and a forgotten publish is a silent stale read deep in the exit path; one
// CompareMem pass per present CPU at ReadyToBoot costs microseconds.  The
// debug build additionally runs the RIP-progress check and the pre-launch
// refusal (see DxeMain.c), but drift detection itself is always compiled.

/**
  v48 (audit M-03 / F-06): copy-sync check, run in every build.  Compares every
  manifest field of the original gVmxContext[] with the relocated copy, for
  every present CPU.

  Call at ReadyToBoot, after every publish point has run.  Returns the number of
  (CPU, field) mismatches; 0 also means "not applicable" before relocation.

  @return number of fields that differ between original and copy.
**/
UINTN
VmxHostCheckCopySync (
  VOID
  )
{
  VMX_CPU_CONTEXT  *Copy;
  UINTN             Cpu;
  UINTN             i;
  UINTN             Drift = 0;
  UINTN             Checked = 0;
  UINTN             Cpus = 0;

  Copy = (VMX_CPU_CONTEXT *)VmxHostCopyOf ((VOID *)gVmxContext);
  if (Copy == (VMX_CPU_CONTEXT *)gVmxContext) {
    DEBUG ((DEBUG_INFO,
            "[KAT] PASS COPY_SYNC (pre-relocation: original == copy, nothing "
            "to compare)\n"));
    return 0;
  }
  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    if (!gVmxContext[Cpu].Present && !Copy[Cpu].Present) {
      continue;
    }
    Cpus++;
    for (i = 0; i < ARRAY_SIZE (mCopySyncFields); i++) {
      CONST UINT8  *OrigField;
      CONST UINT8  *CopyField;

      OrigField = (CONST UINT8 *)&gVmxContext[Cpu] + mCopySyncFields[i].Offset;
      CopyField = (CONST UINT8 *)&Copy[Cpu] + mCopySyncFields[i].Offset;
      Checked++;
      if (CompareMem (OrigField, CopyField, mCopySyncFields[i].Size) != 0) {
        UINT64  OrigValue = 0;
        UINT64  CopyValue = 0;
        UINTN   b;

        //
        // Bounded field read: never read past the field (a UINT8 field at the
        // end of the struct must not be widened to a UINT64 load).
        //
        for (b = 0; (b < mCopySyncFields[i].Size) && (b < sizeof (UINT64)); b++) {
          OrigValue |= (UINT64)OrigField[b] << (b * 8);
          CopyValue |= (UINT64)CopyField[b] << (b * 8);
        }
        Drift++;
        if (Drift <= 16) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] COPY-SYNC DRIFT: cpu%lu %a differs (original 0x%lx "
                  "copy 0x%lx) - a publish was forgotten; the exit path reads "
                  "the copy\n",
                  (UINT64)Cpu, mCopySyncFields[i].Name,
                  OrigValue, CopyValue));
        }
      }
    }
  }
  if (Drift == 0) {
    DEBUG ((DEBUG_INFO,
            "[KAT] PASS COPY_SYNC (%lu field(s) in sync across %lu CPU(s))\n",
            (UINT64)Checked, (UINT64)Cpus));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL COPY_SYNC (%lu/%lu field(s) drifted between the "
            "original image and the exit-path copy)\n",
            (UINT64)Drift, (UINT64)Checked));
  }
  return Drift;
}

// -------------------------------------------------------------------
// VmxHostNotifyExitBootServices
//
// Called from the ExitBootServices notification.  Records the
// transition so any future teardown path knows it must not touch gBS.
// The VM-exit path itself is already self-contained in the relocated
// image and uses only raw port I/O for serial logging, so it needs
// no boot services.
// -------------------------------------------------------------------
VOID
VmxHostNotifyExitBootServices (
  VOID
  )
{
  mExitBootServicesSeen = TRUE;
  //
  // M-3: the copy runs the exit path.  Publish the transition before any
  // post-EBS exit can reach a boot-service call in the emulator (the DRBG
  // seed fallback is the only such caller left).
  //
  VmxHostSyncScalar (&mExitBootServicesSeen, sizeof (mExitBootServicesSeen));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VmxHost: ExitBootServices seen - exit path runs from "
          "relocated image at 0x%lx\n", (UINT64)mRelocatedImageBase));
  //
  // Arm the bounded post-EBS handoff trace (no-op unless the diagnostic is
  // compiled in).  The OS loader's jump to the kernel, and the kernel's first
  // exits, are the only record of the handoff if the OS prints nothing.
  // Guarded so a production build (SSE42HV_POST_EBS_TRACE = 0) emits exactly
  // the code it emitted before the diagnostic existed.
  //
#if SSE42HV_POST_EBS_TRACE
  VmxExitArmPostBootTrace ();
#endif
}

// -------------------------------------------------------------------
// VmxHostTeardown
//
// Release the runtime arena (the legacy-PAE PDPT and the AP-teardown mailbox
// are arena sub-allocations, so they go with it).
//
// The RELOCATED IMAGE COPY is deliberately NOT freed here.  Since the early
// self-copy (VmxHostRelocateSelfEarly) the driver executes FROM that copy,
// and the native-fallback paths that reach this function run in it too, so
// freeing it would unmap the caller's own instructions.  The original
// firmware-loaded image is reclaimed by the firmware at ExitBootServices;
// the reserved copy is a few hundred KiB and stays reserved until reset on
// the rare refusal path.
//
// The arena is not code and VMX is already off when this runs (VmxTeardown
// precedes it), so releasing the arena here is safe.  It is never called
// after APs were launched: those APs halt inside the relocated image, and
// Sse42HvRefuseOrFailStop POST-halts instead of claiming a native fallback
// (see the H-01/H-02 comments in DxeMain.c).
// -------------------------------------------------------------------
VOID
VmxHostTeardown (
  VOID
  )
{
  if (mHostArenaBase != 0) {
    gBS->FreePages (mHostArenaBase, EFI_SIZE_TO_PAGES (mHostArenaSize));
    mHostArenaBase = 0;
    mHostArenaSize = 0;
    mHostArenaNextOff = 0;
  }
  gVmxHostBlock.Pml4Phys       = 0;
  gVmxHostBlock.Pdpt32Phys     = 0;
  gVmxHostBlock.ApTeardownPhys = 0;
}

/**
  v48 (audit F-10): arena budget accounting.

  Pure arithmetic over the constants above and the allocation sites in Vmx.c /
  S3Resume.c.  The boot KAT refuses to launch on FALSE, so an arena that lost
  its headroom is a named failure at startup instead of a late "park VMCS arena
  exhausted" during S3 arming.

  @retval TRUE   the per-CPU budget covers every allocation with >= 4 spare
                 pages, and the fixed infrastructure covers the page tables,
                 the GDT/TSS/IDT and the AP-teardown mailbox.
  @retval FALSE  a constant was edited below its requirement.
**/
BOOLEAN
VmxHostArenaBudgetSelfTest (
  VOID
  )
{
  UINTN  RequiredPerCpu;
  UINTN  RequiredInfra;

  //
  // Worst case of the two stack shapes: without the contiguous pool Vmx.c
  // allocates the 8-page host stack from the arena and no pool exists; with
  // the pool the stack comes from those 8 pool pages.  Either way it is
  // 16 pages of per-CPU structures, plus the S3 park VMCS, plus headroom,
  // plus the pool's own 8 pages.
  //
  RequiredPerCpu = VMX_HOST_ARENA_CPU_BASE_PAGES +
                   VMX_HOST_ARENA_S3_PARK_PAGES +
                   VMX_HOST_ARENA_CPU_HEADROOM +
                   VMX_HOST_ARENA_STACK_POOL_PAGES;
  // 1 PML4 + 1 PDPT + 64 PDs + 1 legacy (32-bit PAE) PDPT + 1 GDT + TSS slots
  // + 1 IDT + 1 AP-teardown mailbox.  The legacy PDPT was missing from the old
  // count; the arena's +1 slack page hid it.  H-2 then takes the TSS from one
  // page to VMX_TSS_SLOT_PAGES.
  RequiredInfra  = 1 + 1 + 64 + 1 + 1 + VMX_TSS_SLOT_PAGES + 1 + 1;

  if (VMX_HOST_ARENA_PER_CPU_PAGES < RequiredPerCpu) {
    return FALSE;
  }
  if (VMX_HOST_ARENA_INFRA_PAGES < RequiredInfra) {
    return FALSE;
  }
  //
  // And the two derived constants must still fit the 36-bit physical limit
  // with the maximum CPU count (the arena is allocated below 4 GiB anyway).
  //
  if ((SSE42HV_MAX_VCPU * (UINT64)VMX_HOST_ARENA_PER_CPU_PAGES +
       VMX_HOST_ARENA_INFRA_PAGES + 1) * SIZE_4KB >
      VMX_HOST_PHYSICAL_LIMIT) {
    return FALSE;
  }
  return TRUE;
}