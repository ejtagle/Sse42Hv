/** @file
  AMD-V (SVM) backend: the deferred launch - image relocation, the host identity
  map, and the ExitBootServices capture-and-launch.

  WHY THIS FILE EXISTS
  ====================
  Phase 4 ended with the guest owning its paging and the backend still running
  from the DXE image on the firmware's page tables, before ExitBootServices
  (docs/SVM_DESIGN.md section 13.3).  A real launch has two requirements that
  the DXE image cannot meet:

    1. LIFETIME.  The exit path must live in memory the OS will not recycle.  A
       single vendor-neutral byte-copy of the PE image is made in
       EfiReservedMemoryType at the very start of the driver entry, before any
       other initialization, and the driver runs from that copy from then on
       (VmxHostRelocateSelfEarly; this file only adopts the bases through
       SvmHostAdoptImageCopy).  The copy and its PE/COFF base relocations are
       shared with the VT-x backend, which keeps only its own arena, VMX MSRs
       and VMCS host fields here.

    2. A HOST ADDRESS SPACE.  On VT-x the host CR3 comes from a VMCS field, so
       the VMM gets to name the page tables that are live during a VM exit by
       writing the VMCS.  On SVM the host CR3 is *whatever CR3 was*: VMRUN saves
       it into the HSAVE page and #VMEXIT reloads it.  Before ExitBootServices
       that is the firmware's identity map, which happens to map the driver.  At
       ExitBootServices the loader is about to install its own page tables (and
       the OS will replace them again), and neither maps this driver's linear
       addresses.  The backend must therefore install its OWN identity page
       tables as CR3 before the first post-EBS VMRUN.  Those tables are built
       here, below 4 GiB, in EfiReservedMemoryType.

  THE LAUNCH ITSELF is the VT-x capture-and-launch design expressed as a VMCB:
  AsmSvmLaunchGuest captures the caller's RIP/RSP/RFLAGS, SvmLaunchGuestPrepare
  fills the VMCB's save area from the LIVE CPU state (segments, GDTR/IDTR/TR,
  CR0/CR3/CR4, EFER) with those three captured values as the guest's entry
  point, and `vmrun` enters it.  On success the caller - the gBS->
  ExitBootServices wrapper, the firmware's own implementation and the payload
  that called it - continues in guest mode, exactly as the VT-x path continues
  in VMX non-root.  The host's state is in the HSAVE page and the exit path runs
  from the relocated copy on the identity map.

  DIFFERENCES FROM THE VT-X TWIN, both recorded in the design doc:
    * the identity map is built and INSTALLED here (VT-x names it in the VMCS);
    * the relocated image is forced below 4 GiB so one 0..4 GiB map covers both
      the exit path and every guest-physical access the exit path makes.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CpuLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/PrintLib.h>
#include <Library/PcdLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/Timer.h>

#include "Svm.h"
//
// GUEST_CPU_STATE and gGuest[] live in the emulator's public header (the exit
// trampoline spills into gGuest[CpuIndex]); this file needs the type for its
// stack-local pointer, not the emulator's API.
//
#include "Emulator.h"
//
// The OS-facing CPU pin edits the firmware's MADT at the launch, so the guest
// cannot see a processor this backend does not run.
//
#include "MadtX2Apic.h"

//
// The PE/COFF relocator and the host-physical translation live in VmxHost.c and
// are vendor-neutral; declared here rather than including Internal.h so this
// backend can be read without the VMX type graph (the same choice Svm.c makes).
//
extern EFI_STATUS
PeCoffApplyRelocations (
  IN VOID   *OldBase,
  IN VOID   *NewBase,
  IN UINTN  ImageSize
  );

extern UINT64
VmxHostVaToPa (
  IN VOID  *Va
  );


//
// The identity map: PML4 (1) + PDPT (1) + one page directory per 1 GiB (4) = 6
// pages, covering 0..4 GiB with 2 MiB pages.  4 GiB is not arbitrary: the
// relocated image and every per-CPU block are forced below it (see
// SvmHostPrepare and SvmVcpuPrepare), so "every address the exit path can touch"
// is inside this map by construction, not by luck.
//
#define SVM_HOST_IDENTITY_PAGES  6
#define SVM_HOST_IDENTITY_LIMIT  0x100000000ULL

#define SVM_PAGE_PRESENT  BIT0
#define SVM_PAGE_RW       BIT1
#define SVM_PAGE_PS       BIT7

STATIC EFI_PHYSICAL_ADDRESS  mSvmOriginalBase = 0;
STATIC UINTN                 mSvmOriginalSize = 0;
STATIC EFI_PHYSICAL_ADDRESS  mSvmRelocatedBase = 0;
STATIC UINTN                 mSvmRelocatedSize = 0;
STATIC EFI_PHYSICAL_ADDRESS  mSvmPml4Physical = 0;
STATIC UINT64                mSvmCr3BeforeLaunch = 0;
STATIC UINT64                mSvmGuestCr3 = 0;
STATIC BOOLEAN               mSvmDeferredArmed = FALSE;

//
// The NMI doorbell's host gate.  A 4 KiB IDT with vector 2 pointing at the
// relocated AsmSvmHostNmiGate; every other gate points at the fail-closed
// unexpected-event halt.  The copy installs it into IDTR before the launch
// VMRUN (and again from the S3 wake entry before the AP re-park), so #VMEXIT
// restores it as the host IDTR from the HSAVE page.  The flag and the table
// live in RAM and survive S3; SvmHostInstallNmiGate() trusts only the live
// IDTR, so the resumed run rebuilds the gate over the wake stub's IDTR.
// SvmHostTakePendingNmi() briefly sets GIF (STGI) after masking IF, and the
// latched NMI is delivered to this gate.
//
STATIC UINT64                mSvmHostNmiIdt[512];      // 4 KiB, 256 gates
STATIC IA32_DESCRIPTOR       mSvmHostNmiSavedIdtr;
STATIC BOOLEAN               mSvmHostNmiReady = FALSE;
volatile UINT64              mSvmHostNmiTakes = 0;

//
// Deferred-launch evidence.  The dispatcher (Svm.c) counts exits into
// mSvmExitStats; these are the launch-specific facts that only this file knows.
//
STATIC BOOLEAN  mSvmLaunchEntered = FALSE;
STATIC UINT64   mSvmLaunchEntryRip = 0;
STATIC UINT32   mSvmLaunchEntryInCopy = 0;
STATIC UINT64   mSvmLastExitRip = 0;
STATIC UINT32   mSvmLastExitInCopy = 0;
STATIC UINT64   mSvmExitPathCopyHits = 0;
STATIC UINT64   mSvmExitPathOriginalHits = 0;
STATIC UINT64   mSvmLaunchGuestRip = 0;
STATIC UINT64   mSvmLaunchGuestRsp = 0;
STATIC UINT64   mSvmLaunchGuestCr3 = 0;
STATIC UINT64   mSvmLaunchHostCr3 = 0;
STATIC UINT64   mSvmLaunchHsavedCr3 = 0;
STATIC UINT64   mSvmLaunchHsavedRip = 0;
STATIC UINT32   mSvmLaunchExitCount = 0;
//
// VMM-owned launch state.  SvmDeferredLaunch and the trampoline run from the
// relocated copy, but the C locals of SvmDeferredLaunch are on the CALLER's
// stack.  Once the guest has run that stack is the guest's (an OS reuses it),
// so the stop path must not read a single byte of it.  These live in the copy's
// BSS - memory the VMM allocated and the OS was told is reserved - and are the
// only state the stop refusal may use.
//
STATIC UINT64   mSvmLaunchSavedEfer = 0;
UINT64          mSvmLaunchLastExit = 0;
//
// Set by SvmLaunchNoteExit() on the first #VMEXIT of the launch.  The launch
// trampoline reads it before returning to the caller's stack: zero means the
// guest never ran (a prepare failure), so the caller's frame is intact and a
// normal return is safe; nonzero means the caller's frame is guest memory and
// the stop must be refused on the VMM-owned stack instead.
//
volatile UINT32 mSvmLaunchStopped = 0;

//
// The OS-facing CPU set (docs/SVM_DESIGN.md section 16).  The deferred launch
// virtualizes CPU0 only, so the guest must be told it has one CPU; these record
// the pin and whether it modified the firmware's MADT (so a launch that never
// entered the guest can put the table back).
//
STATIC BOOLEAN  mSvmGuestCpuPinDone = FALSE;
STATIC UINT32   mSvmGuestCpuCount = 0;
STATIC UINTN    mSvmGuestApEntriesDisabled = 0;

/**
  Physical address of the relocated copy, or 0.  The exit path's own addresses
  can be tested against it, which is how the deferred launch's evidence proves
  that the exit path ran from the copy rather than from the DXE image.
**/
UINT64
SvmHostImagePhysical (
  VOID
  )
{
  return (UINT64)mSvmRelocatedBase;
}

/**
  Physical address of this backend's identity PML4, or 0.
**/
UINT64
SvmHostPml4Physical (
  VOID
  )
{
  return (UINT64)mSvmPml4Physical;
}

/**
  TRUE when the relocated copy exists.
**/
BOOLEAN
SvmHostReady (
  VOID
  )
{
  return (BOOLEAN)(mSvmRelocatedBase != 0);
}

/**
  The value of RIP at the call site.  This is how "the code that ran is the
  copy" is decided: the copy has its own absolute addresses, so a function
  invoked through SvmHostRelocated() reports an address inside
  [copy, copy + size), and the same function invoked directly reports one inside
  the DXE image.  (Non-PIC code cannot tell the two apart from a symbol's
  address; only the running RIP can.)
**/
STATIC
UINT64
SvmCurrentRip (
  VOID
  )
{
  UINT64  Rip;

  __asm__ __volatile__ ("lea 0(%%rip), %0" : "=r" (Rip));
  return Rip;
}

/**
  The live task-priority register (CR8).  VMCS has no counterpart: on VT-x the
  guest's TPR is a guest-state field, while on SVM it is the VMCB Control
  Area's V_TPR (IntCtl bits 0..7).  A capture launch must inherit it: the
  caller raises TPL to HIGH around the launch, and a guest started with
  V_TPR=0 would take the timer interrupt inside that critical section and
  storm (measured before this fix).
**/
STATIC
UINT8
SvmReadTpr (
  VOID
  )
{
  UINT64  Cr8;

  __asm__ __volatile__ ("mov %%cr8, %0" : "=r" (Cr8));
  return (UINT8)(Cr8 & 0xF);
}

/**
  Return the RIP this function is executing at, as a value.  Called through
  SvmHostRelocated() it answers from the relocated copy; called directly it
  answers from the DXE image.  No data is touched, so the copy needs no sync.
**/
UINT64
SvmHostCopyProbe (
  VOID
  )
{
  return SvmCurrentRip ();
}

/**
  The identity PML4's physical address (see Svm.h).  Zero before SvmHostPrepare.
**/
UINT64
SvmHostIdentityPml4Physical (
  VOID
  )
{
  return (UINT64)mSvmPml4Physical;
}

/**
  Map an address in the ORIGINAL image into the relocated copy.
**/
UINTN
SvmHostRelocated (
  IN UINTN  Address
  )
{
  if ((mSvmRelocatedBase == 0) || (mSvmOriginalBase == 0)) {
    return Address;
  }
  if ((Address < (UINTN)mSvmOriginalBase) ||
      (Address >= (UINTN)(mSvmOriginalBase + mSvmOriginalSize))) {
    return Address;
  }
  return (UINTN)(mSvmRelocatedBase + (Address - (UINTN)mSvmOriginalBase));
}

/**
  Call SvmHostCopyProbe() through the relocated address and report where it ran.
  This is the arming step's proof that the same call the ExitBootServices
  wrapper makes - SvmHostRelocated (SvmDeferredLaunch) - lands in the copy, and
  it is done while a failure can still be reported instead of after boot
  services are gone.

  @param[out] RanAt     The RIP the probe executed at.
  @param[out] Expected  SvmHostRelocated (SvmHostCopyProbe).
  @param[out] Original  SvmHostCopyProbe in the DXE image.
  @retval EFI_SUCCESS     RanAt is inside the relocated copy.
  @retval EFI_NOT_READY   No relocated copy exists yet.
  @retval EFI_DEVICE_ERROR The call ran outside the copy.

  With the early self-copy the driver already executes from the copy, so the
  probe address is already a copy address and SvmHostRelocated() returns it
  unchanged (Expect == Orig); the call still lands in the copy and the Ran
  range check below is the invariant that actually matters.
**/
EFI_STATUS
SvmHostCheckRelocatedCall (
  OUT UINT64  *RanAt,
  OUT UINT64  *Expected,
  OUT UINT64  *Original
  )
{
  typedef UINT64 (*SVM_COPY_PROBE_FN) (VOID);
  SVM_COPY_PROBE_FN  Probe;
  UINT64             Ran;
  UINT64             Expect;
  UINT64             Orig;

  Orig   = (UINT64)(UINTN)SvmHostCopyProbe;
  Expect = (UINT64)SvmHostRelocated ((UINTN)SvmHostCopyProbe);
  Probe  = (SVM_COPY_PROBE_FN)(UINTN)Expect;
  Ran    = Probe ();

  if (RanAt != NULL) {
    *RanAt = Ran;
  }
  if (Expected != NULL) {
    *Expected = Expect;
  }
  if (Original != NULL) {
    *Original = Orig;
  }

  if (mSvmRelocatedBase == 0) {
    return EFI_NOT_READY;
  }
  if ((Ran < (UINT64)mSvmRelocatedBase) ||
      (Ran >= (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize))) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

/**
  Write one 64-bit interrupt gate into the host NMI IDT copy.
**/
STATIC
VOID
SvmHostWriteGate (
  IN UINTN   Vector,
  IN UINT64  Offset,
  IN UINT16  Selector
  )
{
  UINT64  *Gate;

  Gate    = &mSvmHostNmiIdt[Vector * 2];
  Gate[0] = (Offset & 0xFFFFULL) |
            ((UINT64)Selector << 16) |
            ((UINT64)0x8E00ULL << 32) |          // P=1, DPL=0, 64-bit interrupt gate
            (((Offset >> 16) & 0xFFFFULL) << 48);
  Gate[1] = (Offset >> 32);
}

/**
  Install the host NMI gate.  The live IDT is replaced by a 4 KiB table whose
  vector 2 is the relocated AsmSvmHostNmiGate and whose every other vector is
  the fail-closed halt: the gate is only ever entered for the NMI handoff, and
  a host exception inside it must stop the machine rather than run a firmware
  handler with a half-switched context.

  Called in the relocated copy from SvmDeferredLaunch before the launch VMRUN,
  and again from the S3 wake entry before the AP re-park (both before the VMRUN
  whose HSAVE page then holds this IDTR as the host IDTR).

  A failure leaves mSvmHostNmiReady FALSE: SvmApDoorbellArmAtLaunch() then does
  not arm the NMI intercept and no AP rings.

  The ready flag alone is NOT "installed": it lives in RAM, which survives an
  S3 suspend/resume, while the live IDTR does not.  The wake stub runs on
  IDTR = 0/0xFFFF (a real-mode IVT), and the platform reset reloads the
  firmware's IDT; so a flag left TRUE by the cold boot would otherwise skip
  the rebuild and leave the resumed host on a non-long-mode IDTR.  The first
  AP doorbell NMI released by STGI then faults with no host gate to take it
  and resets the machine (measured on the flat WinPE AMD-V S3 cell: host
  #GP/triple fault with RIP in AsmSvmStgi, before the post-resume AP start).
  Only the loaded gate copy counts as installed.
**/
VOID
SvmHostInstallNmiGate (
  VOID
  )
{
  IA32_DESCRIPTOR  Idtr;
  UINT16           Cs;
  UINTN            Vector;

  AsmReadIdtr (&Idtr);

  //
  // Already installed and still live: nothing to do (the second call in one
  // host context must not overwrite mSvmHostNmiSavedIdtr with the gate itself).
  //
  if (mSvmHostNmiReady &&
      (Idtr.Base == (UINT64)(UINTN)mSvmHostNmiIdt) &&
      (Idtr.Limit == 0xFFF)) {
    return;
  }
  mSvmHostNmiReady = FALSE;

  if ((Idtr.Limit < 0x2Fu) ||
      ((Idtr.Limit > 0xFFFu) && (Idtr.Base != 0))) {
    //
    // No vector 2 slot, or an IDT too large to layer the self-contained gate
    // copy over.  Fail the feature, not the launch: the capture keeps the
    // opportunistic arm.
    //
    // The one exception is the S3 wake stub's real-mode sentinel (base 0,
    // limit 0xFFFF): a long-mode host cannot run on it at all, and the gate
    // copy writes every vector itself, so installing the gate is the only
    // usable state for the resumed run.
    //
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] SVM: host IDT limit 0x%x/base 0x%lx cannot carry the NMI "
            "doorbell gate - the doorbell stays off\n",
            (UINT32)Idtr.Limit, (UINT64)Idtr.Base));
    return;
  }

  Cs = AsmReadCs ();
  for (Vector = 0; Vector < 256; Vector++) {
    SvmHostWriteGate (Vector, (UINT64)(UINTN)AsmSvmHostUnexpectedGate, Cs);
  }
  SvmHostWriteGate (2, (UINT64)(UINTN)AsmSvmHostNmiGate, Cs);

  mSvmHostNmiSavedIdtr = Idtr;
  Idtr.Base  = (UINT64)(UINTN)mSvmHostNmiIdt;
  Idtr.Limit = 0xFFF;
  AsmWriteIdtr (&Idtr);

  mSvmHostNmiTakes = 0;
  mSvmHostNmiReady = TRUE;
}

BOOLEAN
SvmHostNmiGateReady (
  VOID
  )
{
  return mSvmHostNmiReady;
}

/**
  Put the pre-launch IDTR back.  Called from the host-mode unwind, before any
  STGI that would let a firmware-timer interrupt reach the halt gate.
**/
VOID
SvmHostRestoreNmiGate (
  VOID
  )
{
  if (!mSvmHostNmiReady) {
    return;
  }
  AsmWriteIdtr (&mSvmHostNmiSavedIdtr);
  mSvmHostNmiReady = FALSE;
}

/**
  Take every NMI the NMI intercept left latched.  With GIF=0 a pending NMI is
  held (APM Vol. 2 Table 15-10/15-13); STGI releases it to the host IDT vector
  2, whose gate counts the entry and IRETs.  IF is forced to 0 for the window so
  only the NMI can be delivered, then restored.  CLGI re-masks before the exit
  dispatcher continues; the next VMRUN sets GIF for the guest anyway.

  The STGI/CLGI instructions are the existing wrappers, so the launch image's
  SVM-instruction profile is unchanged (three VMRUN + VMMCALL + VMLOAD + VMSAVE
  + STGI + CLGI = 8 in the launch profile, 0 in the shipped one).

  @return The number of host NMI gate entries observed (0 = not installed).
**/
UINT32
SvmHostTakePendingNmi (
  VOID
  )
{
  UINT64  Before;
  UINT64  Flags;

  if (!mSvmHostNmiReady) {
    return 0;
  }

  Before = mSvmHostNmiTakes;
  Flags  = AsmReadEflags ();
  DisableInterrupts ();
  AsmSvmStgi ();
  CpuPause ();
  AsmSvmClgi ();
  if ((Flags & BIT9) != 0) {
    EnableInterrupts ();
  }
  return (UINT32)(mSvmHostNmiTakes - Before);
}

/**
  The old two-image copy-sync publish.  With the single-image early copy this
  runs in the copy and SvmHostRelocated() answers the same address, so it is an
  identity no-op; the call sites are kept as an explicit record of the fields
  the launch depends on, paired with SvmHostCheckCopySync() below.
**/
VOID
SvmHostSyncScalar (
  IN VOID   *Variable,
  IN UINTN  Size
  )
{
  VOID  *Relocated;

  if ((Variable == NULL) || (Size == 0) || (mSvmRelocatedBase == 0)) {
    return;
  }
  Relocated = (VOID *)SvmHostRelocated ((UINTN)Variable);
  if ((Relocated == NULL) || (Relocated == Variable)) {
    return;
  }
  CopyMem (Relocated, Variable, Size);
}

/**
  The copy-sync manifest: every per-vCPU field that is a pointer or a physical
  address the exit path dereferences.  With one image the manifest compares the
  copy with itself (drift is always 0); it stays as the list of fields that
  must not be forgotten if a second image ever returns.
**/
typedef struct {
  CONST CHAR8  *Name;
  UINTN         Offset;
  UINTN         Size;
} SVM_COPY_SYNC_FIELD;

#define SVM_SYNC_FIELD(Field) \
  { #Field, (UINTN)(UINTN)(&((SVM_VCPU *)0)->Field), sizeof (((SVM_VCPU *)0)->Field) }

STATIC CONST SVM_COPY_SYNC_FIELD  mSvmCopySyncFields[] = {
  SVM_SYNC_FIELD (Published.VmcbPhysical),
  SVM_SYNC_FIELD (Published.HsavedPhysical),
  SVM_SYNC_FIELD (Published.IopmPhysical),
  SVM_SYNC_FIELD (Published.MsrpmPhysical),
  SVM_SYNC_FIELD (Published.CodePhysical),
  SVM_SYNC_FIELD (Published.DataPhysical),
  SVM_SYNC_FIELD (Published.Active),
  SVM_SYNC_FIELD (Published.CpuIndex),
  SVM_SYNC_FIELD (BlockPhysical),
  SVM_SYNC_FIELD (HsavedRipExpected),
};

/**
  How many published fields differ between the original image's gSvmVcpu[] and
  the copy's.  With the single-image early copy SvmHostRelocated() is the
  identity, so this is 0; the check remains as a launch self-consistency guard.
**/
UINTN
SvmHostCheckCopySync (
  VOID
  )
{
  SVM_VCPU  *Copy;
  UINTN      Cpu;
  UINTN      i;
  UINTN      Drift;

  if (mSvmRelocatedBase == 0) {
    return 0;
  }
  Copy  = (SVM_VCPU *)SvmHostRelocated ((UINTN)&gSvmVcpu[0]);
  Drift = 0;
  for (Cpu = 0; Cpu < SVM_MAX_VCPU; Cpu++) {
    for (i = 0; i < ARRAY_SIZE (mSvmCopySyncFields); i++) {
      if (CompareMem ((UINT8 *)&gSvmVcpu[Cpu] + mSvmCopySyncFields[i].Offset,
                      (UINT8 *)&Copy[Cpu] + mSvmCopySyncFields[i].Offset,
                      mSvmCopySyncFields[i].Size) != 0) {
        Drift++;
        if (Drift == 1) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] SVM: copy-sync drift in CPU%lu.%a\n",
                  (UINT64)Cpu, mSvmCopySyncFields[i].Name));
        }
      }
    }
  }
  return Drift;
}

/**
  Build the identity page tables: a 1:1 map of 0..4 GiB with 2 MiB pages.
  RAM is WB and the top 512 MiB device window is UC, decided per 2 MiB entry
  (the VT-x identity map's rule, minus the 64 GiB and CPL3 handling this
  backend has no use for).

  @retval EFI_SUCCESS       mSvmPml4Physical is valid.
  @retval EFI_OUT_OF_RESOURCES The reserved pages could not be allocated.
**/
STATIC
EFI_STATUS
SvmHostBuildIdentityPageTables (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                *Pml4;
  UINT64                *Pdpt;
  UINTN                 Table;
  UINTN                 i;
  UINTN                 j;

  Base = 0xFFFFFFFFULL;                    // strictly below 4 GiB
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType,
                                     SVM_HOST_IDENTITY_PAGES, &Base))) {
    return EFI_OUT_OF_RESOURCES;
  }
  ZeroMem ((VOID *)(UINTN)Base, SVM_HOST_IDENTITY_PAGES * EFI_PAGE_SIZE);

  Pml4 = (UINT64 *)(UINTN)Base;
  Pdpt = (UINT64 *)(UINTN)(Base + EFI_PAGE_SIZE);
  Pml4[0] = ((UINT64)(UINTN)Pdpt) | SVM_PAGE_PRESENT | SVM_PAGE_RW;

  for (Table = 0; Table < 4; Table++) {
    UINT64  *Pd;
    UINT64  PdBase;

    Pd     = (UINT64 *)(UINTN)(Base + (2 + Table) * EFI_PAGE_SIZE);
    PdBase = (UINT64)Table * SIZE_1GB;
    Pdpt[Table] = ((UINT64)(UINTN)Pd) | SVM_PAGE_PRESENT | SVM_PAGE_RW;
    for (j = 0; j < 512; j++) {
      UINT64  Addr  = PdBase + (UINT64)j * SIZE_2MB;
      UINT64  Flags = SVM_PAGE_PRESENT | SVM_PAGE_RW | SVM_PAGE_PS;

      if (Addr >= 0xE0000000ULL) {
        Flags |= BIT3 | BIT4;              // PWT | PCD: UC for the device window
      }
      Pd[j] = Addr | Flags;
    }
  }

  mSvmPml4Physical = Base;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM: identity map at 0x%Lx (0..4 GiB, 2 MiB pages, "
          "%u tables)\n", (UINT64)Base, (UINT32)4));
  (VOID)i;
  return EFI_SUCCESS;
}

/**
  Adopt the image copy made at the very start of the driver entry
  (VmxHostRelocateSelfEarly).  Called in the ORIGINAL image before the byte
  copy, so the copy inherits these scalar bases and SvmHostRelocated() is
  correct from its first instruction.  The copy itself is vendor-neutral and
  is made once for both back-ends; SvmHostPrepare() no longer makes a second
  one.
**/
VOID
SvmHostAdoptImageCopy (
  IN EFI_PHYSICAL_ADDRESS  OriginalBase,
  IN UINTN                 OriginalSize,
  IN EFI_PHYSICAL_ADDRESS  CopyBase,
  IN UINTN                 CopySize
  )
{
  mSvmOriginalBase  = OriginalBase;
  mSvmOriginalSize  = OriginalSize;
  mSvmRelocatedBase = CopyBase;
  mSvmRelocatedSize = CopySize;
}

/**
  Build this backend's identity page tables.  The runtime-surviving copy of
  this image was already made at the very start of the driver entry by the
  vendor-neutral VmxHostRelocateSelfEarly() (which also called
  SvmHostAdoptImageCopy), and the driver is running from it; there is no second
  copy and no fallback here.  Allocations happen here, at driver entry; the
  launch itself is allocation-free.
**/
EFI_STATUS
SvmHostPrepare (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;

  (VOID)ImageHandle;

  //
  // The copy is made at the very START of the driver entry
  // (VmxHostRelocateSelfEarly), before any other initialization, and the
  // driver runs from it.  Reaching here without it cannot happen through the
  // entry point; refusing is the only safe answer if it ever does.
  //
  if (mSvmRelocatedBase == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: no early image copy - refusing to prepare\n"));
    return EFI_NOT_READY;
  }

  //
  // The identity page tables are built here, not at the early copy: only the
  // AMD-V back-end needs them.  mSvmPml4Physical makes the build idempotent.
  //
  if (mSvmPml4Physical == 0) {
    Status = SvmHostBuildIdentityPageTables ();
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: identity page-table build failed: %r\n", Status));
      return Status;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM: launch copy orig=0x%Lx new=0x%Lx size=0x%Lx, "
          "identity PML4=0x%Lx (both EfiReservedMemoryType, below 4 GiB)\n",
          (UINT64)mSvmOriginalBase, (UINT64)mSvmRelocatedBase,
          (UINT64)mSvmRelocatedSize, (UINT64)mSvmPml4Physical));

  //
  // gSvmVcpu[] is image data: the copy has its own.  The per-CPU blocks are
  // allocated later (SvmArmDeferredLaunch), which publishes each slot with
  // SvmPublishVcpu(); nothing else in the backend is pointer state the exit
  // path reads.
  //
  return EFI_SUCCESS;
}

/**
  Arm the deferred launch.  Allocations and VMCB construction happen here; the
  ExitBootServices path may only use what this function produced.
**/
EFI_STATUS
SvmArmDeferredLaunch (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;
  UINTN       CpuIndex;

  if (mSvmDeferredArmed) {
    return EFI_SUCCESS;
  }

  Status = SvmHostPrepare (ImageHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Prove the relocated-address call before anything depends on it: the same
  // mechanism the ExitBootServices wrapper uses to enter SvmDeferredLaunch.
  //
  {
    UINT64  RanAt;
    UINT64  Expected;
    UINT64  Original;
    UINT64  EntryRip;

    Status = SvmHostCheckRelocatedCall (&RanAt, &Expected, &Original);
    EntryRip = (UINT64)(UINTN)SvmDeferredLaunch;
    DEBUG ((EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
            "[Sse42Hv] SVM: relocated call %a - probe ran at 0x%Lx, copy "
            "0x%Lx..0x%Lx, original 0x%Lx; SvmDeferredLaunch 0x%Lx relocates to "
            "0x%Lx\n",
            EFI_ERROR (Status) ? "FAILED" : "PASS", RanAt,
            (UINT64)mSvmRelocatedBase,
            (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize), Original,
            EntryRip, (UINT64)SvmHostRelocated ((UINTN)EntryRip)));
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  CpuIndex = 0;
  Status   = SvmVcpuPrepareForLaunch (CpuIndex);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: deferred launch cannot prepare CPU0: %r\n",
            Status));
    return Status;
  }
  SvmPublishVcpu (CpuIndex);
  SvmHostSyncScalar (&gSvmVcpu[CpuIndex], sizeof (SVM_VCPU));
  SvmHostSyncScalar (&gSvmVcpu[CpuIndex].Published,
                     sizeof (SVM_VCPU_PUBLISHED));

  //
  // Phase A: pre-stage every AP into SVM and install the below-1-MiB park
  // stub + its EBS notification.  This runs at driver entry because boot
  // services (MP services, page allocation) are needed; the APs are not
  // VMRUNed yet - the firmware's own EBS AP handshake has to complete first,
  // and that happens inside the launch guest.  A failure is a refusal to arm.
  //
  Status = SvmApPrepareLaunch ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: AP pre-stage failed (%r) - the deferred launch "
            "stays unarmed; the OS continues natively with no split-brain "
            "APs\n", Status));
    return Status;
  }

  //
  // The AP pre-staging, the launch and the exit path all run in this one image
  // (the single-image early copy), so SvmApSyncDoorbellState() is an identity
  // publish; it is kept as the record of the doorbell fields the launch reads.
  //
  SvmApSyncDoorbellState ();

  if (SvmHostCheckCopySync () != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: copy-sync drift after arming - NOT arming the "
            "deferred launch\n"));
    return EFI_DEVICE_ERROR;
  }

  //
  // The launch runs from the RELOCATED copy (that is the whole point: the exit
  // path's lifetime must outlive ExitBootServices), so this file's own state -
  // which the copy also owns, as image data - has to be published into it.
  //
  SvmHostSyncScalar (&mSvmOriginalBase, sizeof (mSvmOriginalBase));
  SvmHostSyncScalar (&mSvmOriginalSize, sizeof (mSvmOriginalSize));
  SvmHostSyncScalar (&mSvmRelocatedBase, sizeof (mSvmRelocatedBase));
  SvmHostSyncScalar (&mSvmRelocatedSize, sizeof (mSvmRelocatedSize));
  SvmHostSyncScalar (&mSvmPml4Physical, sizeof (mSvmPml4Physical));
  SvmHostSyncScalar (&mSvmDeferredArmed, sizeof (mSvmDeferredArmed));

  mSvmDeferredArmed = TRUE;
  SvmHostSyncScalar (&mSvmDeferredArmed, sizeof (mSvmDeferredArmed));
  return EFI_SUCCESS;
}

/**
  TRUE when the deferred launch is armed.
**/
BOOLEAN
SvmDeferredLaunchArmed (
  VOID
  )
{
  return mSvmDeferredArmed;
}

/**
  Disarm a previously armed deferred launch (see the header).  Every CPU-gate
  refusal that runs after SvmArmDeferredLaunch() - the host identity-map
  self-test, the protocol install - must call this, or the armed flag outlives
  the refusal and SvmDeferredLaunch()/Sse42HvDeferredLaunch() fire the launch
  at ExitBootServices anyway.  The flag is also a published scalar (the exit
  path reads the copy's BSS), so the disarmed value is synced into it; the
  launch itself refuses with EFI_NOT_READY when unarmed.
**/
VOID
SvmDisarmDeferredLaunch (
  VOID
  )
{
  if (!mSvmDeferredArmed) {
    return;
  }
  mSvmDeferredArmed = FALSE;
  SvmHostSyncScalar (&mSvmDeferredArmed, sizeof (mSvmDeferredArmed));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM: deferred launch DISARMED - a post-arm refusal stands; "
          "ExitBootServices must not launch (the machine continues natively)\n"));
}

/**
  Fill the BSP's guest VMCB from the LIVE firmware state.

  This is the heart of the capture-and-launch design: the guest the VMM creates
  at ExitBootServices is the context that called ExitBootServices.  The three
  captured values (RIP/RSP/RFLAGS) are the entry point; everything else is read
  from the CPU with BaseLib's intrinsics and the three descriptor-table helpers.

  The intercept set is deliberately small: I/O (the marker's UART), MSR (the
  policy's rows), CPUID (so the payload's probe is observable), HLT, SHUTDOWN,
  and #UD.  The #UD intercept is the product path, not a test one: an
  instruction this CPU lacks (POPCNT/CRC32/SSE4.2 on a K8) has to be handed to
  the emulator for the OS-facing guest exactly as it is for every M2/M3 guest.
  Without it a #UD in the launch guest is delivered natively to the firmware's
  own IDT (the exception dump the proof run produced before this round's fix),
  and the emulation the product exists for never runs on the CPU the OS sees.
  No CR intercepts: SVM runs the guest with the guest's own CR
  registers natively - the host's CRs are in the HSAVE page - so a firmware
  context switch is none of the VMM's business, unlike on VT-x where the CR
  mask has to own the host's paging bits.
**/
EFI_STATUS
SvmLaunchGuestPrepare (
  IN UINT64  VmcbPhysical,
  IN UINT64  VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN   CpuIndex,
  IN UINT64  GuestRip,
  IN UINT64  GuestRsp,
  IN UINT64  GuestRflags
  )
{
  SVM_VCPU  *Vcpu;
  SVM_VMCB  *Vmcb;
  IA32_DESCRIPTOR  Descriptor;
  UINT64    TrDescriptor;
  UINT16    TrSelector;
  UINT64    LiveEfer;

  if ((VmcbPhysical == 0) || (VmcbVirtual == 0) || (CpuIndex >= SVM_MAX_VCPU)) {
    return EFI_INVALID_PARAMETER;
  }
  Vcpu = &gSvmVcpu[CpuIndex];
  if (Vcpu->Published.VmcbPhysical != VmcbPhysical) {
    return EFI_INVALID_PARAMETER;
  }
  Vmcb = Vcpu->Vmcb;
  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept = SVM_INTERCEPT_HLT | SVM_INTERCEPT_SHUTDOWN |
                            SVM_INTERCEPT_IO | SVM_INTERCEPT_MSR |
                            SVM_INTERCEPT_CPUID;
  //
  // The NMI doorbell has to be armed at LAUNCH: the VMCB control area is
  // latched at VMRUN, so a write from the AP's INIT handler to this VMCB is
  // inert until this CPU re-enters.  The AP's NMI is what causes that
  // re-entry; the intercept is left armed until SvmApIcrDisarm() closes the
  // capture window (capture or named miss).
  //
  if (SvmApDoorbellArmAtLaunch ()) {
    Vmcb->Control.Intercept |= SVM_INTERCEPT_NMI;
  }
  Vmcb->Control.InterceptExceptions = BIT6;  // vector 6 = #UD -> emulator
  //
  // CR4 read/write intercepts for the OS guest: the shared CPUID overlay
  // advertises XSAVE/OSXSAVE, so the guest's `mov cr4, OSXSAVE` must be
  // accepted into GuestCr4View and read back (the live CR4 cannot hold it on a
  // K8/K10).  CR0/CR3 stay native.  Being instrumented (SvmHandleCrExit trace)
  // while the launch-guest early-boot regression is bisected.
  //
  Vmcb->Control.InterceptCrRead  = BIT4;   // CR4 read -> GuestCr4View
  Vmcb->Control.InterceptCrWrite = BIT4;   // CR4 write -> OSXSAVE shadow
  Vmcb->Control.IopmBasePa  = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid   = Vcpu->Published.CpuIndex + 1;
  Vmcb->Control.TlbControl  = 1;           // the guest's CR3 is its own
  Vmcb->Control.IntCtl      = SvmReadTpr(); // V_TPR = the caller's CR8
  Vmcb->Control.ExitCode    = SVM_EXIT_INVALID;

  //
  // Segments: the guest is the running firmware, so its code is 64-bit.  The
  // selectors are the firmware's; the attributes are the canonical flat ones
  // for the mode (L=1 for CS, G=1/D=1 for the data segments).
  //
  SvmFillFlatSegment (&Vmcb->Save.Es, AsmReadEs (), SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Cs, AsmReadCs (), SVM_SEG_ATTR_CODE64);
  SvmFillFlatSegment (&Vmcb->Save.Ss, AsmReadSs (), SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Ds, AsmReadDs (), SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Fs, AsmReadFs (), SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Gs, AsmReadGs (), SVM_SEG_ATTR_DATA32);
  //
  // The flat record above sets Base = 0, which is right for the six test
  // guests but wrong for a capture launch: FS/GS bases are live MSRs the guest
  // inherits from the caller.  The firmware's ExceptionHandler or CPU-local
  // state may use a non-zero base, and a guest running with it cleared faults
  // on an address the host had mapped.
  //
  Vmcb->Save.Fs.Base = AsmReadMsr64 (SVM_MSR_FS_BASE);
  Vmcb->Save.Gs.Base = AsmReadMsr64 (SVM_MSR_GS_BASE);

  //
  // GDTR/IDTR come from BaseLib's intrinsics.  The TR is different: BaseLib
  // only returns its selector, and the VMCB needs the TSS's base/limit/access
  // rights, so the descriptor is decoded from the GDT the guest is running on.
  // (The VMCB's TR record is required to be a busy TSS; getting it wrong makes
  // VMRUN reject the guest.)
  //
  AsmReadGdtr (&Descriptor);
  Vmcb->Save.Gdtr.Limit = Descriptor.Limit;
  Vmcb->Save.Gdtr.Base  = Descriptor.Base;
  //
  // The guest IDTR is the IDT the caller was running on - NOT the host NMI
  // gate table SvmHostInstallNmiGate() loaded into the live IDTR just before
  // this capture.  The gate table is the HOST IDT (HSAVE.IDTR at VMRUN) and
  // every vector in it but NMI is the fail-closed halt gate, so a guest that
  // took an interrupt on it would execute cli; hlt at
  // AsmSvmHostUnexpectedGate instead of the firmware's handler (measured on
  // the entry-time AMD launch: the first #VMEXIT was an HLT at the unexpected
  // gate, right after the firmware's first timer interrupt).  Restore the
  // pre-gate IDTR SvmHostInstallNmiGate() saved.  When the gate could not be
  // installed the live IDTR is the caller's and is used as it is.
  //
  if (mSvmHostNmiReady) {
    Vmcb->Save.Idtr.Limit = mSvmHostNmiSavedIdtr.Limit;
    Vmcb->Save.Idtr.Base  = mSvmHostNmiSavedIdtr.Base;
  } else {
    AsmReadIdtr (&Descriptor);
    Vmcb->Save.Idtr.Limit = Descriptor.Limit;
    Vmcb->Save.Idtr.Base  = Descriptor.Base;
  }

  TrSelector = AsmReadTr ();
  {
    IA32_DESCRIPTOR  Gdt;

    AsmReadGdtr (&Gdt);
    TrDescriptor = *(volatile UINT64 *)(UINTN)(Gdt.Base + (TrSelector & ~7u));
  }
  Vmcb->Save.Tr.Selector = TrSelector;
  Vmcb->Save.Tr.Base     = ((TrDescriptor >> 16) & 0xFFFFFFULL) |
                           ((TrDescriptor >> 32) & 0xFF000000ULL);
  Vmcb->Save.Tr.Limit    = (UINT32)((TrDescriptor & 0xFFFFULL) |
                                    ((TrDescriptor >> 32) & 0x000F0000ULL));
  Vmcb->Save.Tr.Attrib   = (UINT16)(((TrDescriptor >> 40) & 0xFFULL) |
                                    (((TrDescriptor >> 52) & 0xFULL) << 8));

  Vmcb->Save.Cpl = 0;

  //
  // Control registers and EFER: the live values.  CR3 is the GUEST's page
  // tables (the firmware's, captured before the host identity map was
  // installed), which is exactly the point of the split: the host runs on the
  // identity map, the guest on its own.
  //
  LiveEfer = AsmReadMsr64 (SVM_MSR_EFER);
  Vmcb->Save.Cr0  = AsmReadCr0 ();
  Vmcb->Save.Cr3  = mSvmGuestCr3;
  Vmcb->Save.Cr4  = AsmReadCr4 ();
  //
  // The software views the CR4 read/write intercepts answer from.
  //
  Vcpu->GuestCr0View = Vmcb->Save.Cr0;
  Vcpu->GuestCr3View = Vmcb->Save.Cr3;
  Vcpu->GuestCr4View = Vmcb->Save.Cr4;
  Vmcb->Save.Efer = LiveEfer | SVM_EFER_SVME;
  Vmcb->Save.Pat  = AsmReadMsr64 (SVM_MSR_PAT);
  Vmcb->Save.Dr6  = AsmReadDr6 ();
  Vmcb->Save.Dr7  = AsmReadDr7 ();
  Vmcb->Save.Cr2  = AsmReadCr2 ();
  Vmcb->Save.Star = AsmReadMsr64 (SVM_MSR_STAR);
  Vmcb->Save.Lstar = AsmReadMsr64 (SVM_MSR_LSTAR);
  Vmcb->Save.Cstar = AsmReadMsr64 (SVM_MSR_CSTAR);
  Vmcb->Save.Fmask = AsmReadMsr64 (SVM_MSR_FMASK);
  Vmcb->Save.SysenterCs  = AsmReadMsr64 (SVM_MSR_SYSENTER_CS);
  Vmcb->Save.SysenterEsp = AsmReadMsr64 (SVM_MSR_SYSENTER_ESP);
  Vmcb->Save.SysenterEip = AsmReadMsr64 (SVM_MSR_SYSENTER_EIP);

  //
  // The captured entry point.  RAX = 0 so the continuation sees the return value
  // of the `call` that launched it (EFI_SUCCESS), exactly like the VT-x
  // trampoline's explicit `xor eax, eax` before VMLAUNCH.
  //
  Vmcb->Save.Rip    = GuestRip;
  Vmcb->Save.Rsp    = GuestRsp;
  Vmcb->Save.Rflags = GuestRflags;
  Vmcb->Save.Rax    = 0;

  Vcpu->MsrInterceptsOn = TRUE;
  Vcpu->IoInterceptsOn  = TRUE;
  SvmVcpuViewsFromVmcb (Vcpu);
  //
  // PDPTR investigation: the guest-visible EFER/CR views this VMCB seeds, and
  // the intercepts that will be active at VMRUN.  A guest that reads EFER from a
  // stale shadow writes a stale value straight back into the VMCB's EFER field,
  // so the seed is the first thing to rule out.
  //
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SVM: launch views - Save.Efer=0x%Lx (lme=%u lma=%u) "
          "MsrEferView=0x%Lx (lme=%u) | Save.Cr0=0x%Lx (pg=%u) "
          "GuestCr0View=0x%Lx ShadowPaging=%u | Save.Cr4=0x%Lx pae=%u | "
          "intercept=0x%Lx msrpm=0x%Lx cs.attrib=0x%x\n",
          Vmcb->Save.Efer,
          (UINT32)((Vmcb->Save.Efer & SVM_EFER_LME) != 0),
          (UINT32)((Vmcb->Save.Efer & SVM_EFER_LMA) != 0),
          Vcpu->MsrEferView, (UINT32)((Vcpu->MsrEferView & SVM_EFER_LME) != 0),
          Vmcb->Save.Cr0, (UINT32)((Vmcb->Save.Cr0 & BIT31) != 0),
          Vcpu->GuestCr0View, Vcpu->ShadowPaging ? 1 : 0,
          Vmcb->Save.Cr4, (UINT32)((Vmcb->Save.Cr4 & BIT5) != 0),
          Vmcb->Control.Intercept, Vmcb->Control.MsrpmBasePa,
          (UINT32)Vmcb->Save.Cs.Attrib));

  //
  // Section 18: this is the OS-facing guest, so its HLT is an idle and not the
  // end of the run.  SvmExitDispatch() drops the HLT intercept for one re-entry
  // and lets the instruction execute natively instead of returning 1 here; the
  // flag is per-VCPU and the synthetic test VMCBs leave it FALSE, because their
  // HLT is the test's completion signal.  Set in the relocated copy at launch
  // time, read by the same copy's dispatcher - it is not a copy-sync field.
  //
  Vcpu->HltResumable = TRUE;

  mSvmLaunchGuestRip = GuestRip;
  mSvmLaunchGuestRsp = GuestRsp;
  mSvmLaunchGuestCr3 = mSvmGuestCr3;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM: launch prepare - guest rip=0x%Lx rsp=0x%Lx "
          "rflags=0x%Lx cr0=0x%Lx cr3=0x%Lx cr4=0x%Lx efer=0x%Lx tpr=%u\n",
          GuestRip, GuestRsp, GuestRflags, Vmcb->Save.Cr0, Vmcb->Save.Cr3,
          Vmcb->Save.Cr4, Vmcb->Save.Efer,
          (UINT32)(Vmcb->Control.IntCtl & 0xFF)));
  return EFI_SUCCESS;
}

/**
  Quiesce the firmware's periodic timer and drain its pending notifications
  before a capture launch.

  This is not optional politeness.  The launch is performed from inside the
  ExitBootServices wrapper while the TPL is raised to TPL_HIGH_LEVEL, so the
  FIRST instruction the guest executes after `SvmDeferredLaunch` returns is
  DxeMain's `gBS->RestoreTPL (OldTpl)`.  Restoring below HIGH_LEVEL re-enables
  interrupts and runs CoreDispatchEventNotifies(), which is correct firmware
  behaviour: the terminal driver's periodic TimerEvent is pending and its
  notification polls the serial ports.  On silicon that poll costs microseconds
  and the queue drains.  Under an SVM whose I/O intercept path costs more than
  the terminal timer's 20 ms period, the handler is still running when the next
  tick signals the event again, so CoreRestoreTpl()'s `while (gEventPending)`
  loop never empties and the guest never returns to ExitBootServices.  The same
  loop can then reappear at the event-lock release inside CoreExitBootServices
  (`CoreNotifySignalList(&gEfiEventExitBootServicesGuid)`).

  Stopping the periodic timer makes the queue finite; draining it HERE runs the
  terminal notification in root mode (native serial I/O, no VM exits), so the
  guest's own RestoreTPL finds an empty queue and continues.  The EBS
  implementation disables the same timer a few instructions later, so this does
  not change the machine state ExitBootServices is about to establish.

  @param[in] BootServicesIntact  TRUE when the call comes from the
                                 ExitBootServices wrapper (boot services are
                                 still usable).  The notification fallback runs
                                 after the memory map may be gone and must not
                                 touch them.
**/
VOID
SvmLaunchQuiesceTimer (
  IN BOOLEAN  BootServicesIntact
  )
{
  EFI_TIMER_ARCH_PROTOCOL  *Timer;
  EFI_STATUS               Status;

  if (!BootServicesIntact) {
    return;
  }

  Timer  = NULL;
  Status = gBS->LocateProtocol (&gEfiTimerArchProtocolGuid, NULL,
                                (VOID **)&Timer);
  if (EFI_ERROR (Status) || (Timer == NULL) || (Timer->SetTimerPeriod == NULL)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: launch quiesce - no TimerArch (%r); the guest's "
            "first TPL restore may dispatch a pending timer notification\n",
            Status));
    return;
  }

  Status = Timer->SetTimerPeriod (Timer, 0);
  DEBUG ((EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
          "[Sse42Hv] SVM: launch quiesce - firmware timer period=0 (%r), "
          "draining pending notifications in root mode\n", Status));

  //
  // Drain the notifications already queued.  The caller is at
  // TPL_APPLICATION (the EBS wrapper); if it is not, this lowers to it and
  // DxeMain raises back to HIGH_LEVEL immediately before VMRUN.  Every event
  // dispatched here runs in root mode, where the serial driver's I/O is native
  // and the notification finishes well inside the timer period.
  //
  gBS->RestoreTPL (TPL_APPLICATION);
}

/**
  Number of CPUs the guest is told it has, or 0 before the launch pin ran.
  Svm.c's CPUID handler uses it to keep the topology leaves consistent with the
  pinned MADT; every earlier SVM test guest runs with 0 and sees the hardware
  values unchanged.
**/
UINT32
SvmHostGuestCpuCount (
  VOID
  )
{
  return mSvmGuestCpuCount;
}

/**
  Pin the guest-visible CPU set to the CPUs this backend actually virtualizes.

  The property that matters is *every CPU the guest can run is one this VMM
  runs*.  There are two ways to satisfy it and this backend now has both:

    * The AP park/start path is armed (every machine CPU pre-staged into SVM and
      the below-1-MiB stub installed): SvmApGuestCpuSet() names the BSP and
      every AP, and the MADT is rewritten to enable exactly those entries and
      disable any other processor entry.  The OS then sees N CPUs, sends each AP
      the architectural INIT-SIPI-SIPI, the AP's INIT is intercepted, and its
      STARTUP starts it as a VMRUN guest at the OS's own vector - so the CPU the
      OS runs is this VMM's vCPU.
    * Otherwise (no MP services, an AP that failed staging, a machine with one
      CPU): the set is the BSP alone and the old one-CPU pin applies.  The guest
      cannot start a CPU it cannot see.

  Either way the refusal rule is the same: a MADT the code cannot prove - no
  MADT, a bad length or checksum, a keep ID that is missing or duplicated -
  refuses the launch.  Advertising a CPU this VMM does not run is a split brain
  (the native AP executes for real every instruction the BSP emulates), so it is
  never a warning.

  @param[out] Count  Receives the number of guest-visible CPUs.

  @retval EFI_SUCCESS             The MADT now advertises exactly the kept set.
  @retval EFI_SECURITY_VIOLATION  The CPU set could not be proven; refuse.
**/
STATIC
EFI_STATUS
SvmPinGuestCpuSet (
  OUT UINT32  *Count
  )
{
  UINT32      Eax;
  UINT32      Ebx;
  UINT32      Ecx;
  UINT32      Edx;
  UINT32      BspApicId;
  UINT32      KeptApicId;
  UINT32      KeepIds[SVM_MAX_VCPU];
  UINTN       KeepCount;
  UINTN       Enabled;
  UINTN       Disabled;
  BOOLEAN     Found;

  if (Count == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Count = 0;
  if (mSvmGuestCpuPinDone) {
    *Count = mSvmGuestCpuCount;
    return EFI_SUCCESS;
  }

  //
  // The BSP's APIC ID as the architecture reports it.  CPUID.1H:EBX[31:24] is
  // the initial APIC ID on this CPU class (xAPIC mode; the launch does not
  // enable x2APIC, and a K8 has none).
  //
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  BspApicId = (Ebx >> 24) & 0xFFu;

  KeepCount = SvmApGuestCpuSet (KeepIds, SVM_MAX_VCPU);
  if (KeepCount == 0) {
    //
    // Fallback: the AP path is not armed, so only the BSP may be visible.
    //
    KeepIds[0] = BspApicId;
    KeepCount  = 1;
    Enabled = Sse42HvMadtKeepOnlyProcessor (BspApicId, &Found, &KeptApicId,
                                            &Disabled);
    if (!Found) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: guest CPU pin FAILED - no usable MADT, so the "
              "guest's CPU set cannot be proven; refusing the launch\n"));
      return EFI_SECURITY_VIOLATION;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: guest CPU pin - AP park/start not armed; MADT "
            "enabled=%lu (BSP APIC ID %u, kept entry %u), disabled %lu AP "
            "entr(ies); the guest will see 1 CPU (the virtualized BSP)\n",
            (UINT64)Enabled, BspApicId, KeptApicId, (UINT64)Disabled));
    if ((Enabled != 1) || (KeptApicId != BspApicId)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: guest CPU pin FAILED - enabled=%lu kept=%u BSP=%u; "
              "the guest would see a CPU this VMM does not run - refusing the "
              "launch\n", (UINT64)Enabled, KeptApicId, BspApicId));
      return EFI_SECURITY_VIOLATION;
    }
  } else {
    //
    // Every CPU the guest will see is pre-staged into SVM and has the park and
    // start machinery: enable exactly those processor entries.
    //
    UINTN  Kept;

    Kept = Sse42HvMadtKeepProcessorSet (KeepIds, KeepCount, &Found, &Enabled,
                                        &Disabled);
    if (!Found) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: guest CPU pin FAILED - no usable MADT, so the "
              "guest's CPU set cannot be proven; refusing the launch\n"));
      return EFI_SECURITY_VIOLATION;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: guest CPU pin - MADT enabled=%lu of %lu "
            "virtualized CPU(s) (BSP APIC ID %u + %lu pre-staged AP(s)), "
            "disabled %lu entr(ies); every visible CPU is started and run under "
            "SVM (the OS's own INIT-SIPI-SIPI starts each AP as a VMRUN guest)\n",
            (UINT64)Enabled, (UINT64)KeepCount, BspApicId,
            (UINT64)(KeepCount - 1), (UINT64)Disabled));
    if ((Kept != KeepCount) || (Enabled != KeepCount)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: guest CPU pin FAILED - the MADT enables %lu "
              "processor entr(ies) for a %lu-CPU virtualized set; the guest "
              "would see a CPU this VMM does not run - refusing the launch\n",
              (UINT64)Enabled, (UINT64)KeepCount));
      return EFI_SECURITY_VIOLATION;
    }
  }

  mSvmGuestApEntriesDisabled = Disabled;
  mSvmGuestCpuCount          = (UINT32)Enabled;
  mSvmGuestCpuPinDone        = TRUE;
  *Count                     = mSvmGuestCpuCount;
  return EFI_SUCCESS;
}

/**
  Entry-time launch: pin the guest-visible CPU set at ExitBootServices.

  With PcdSse42HvLaunchAtEntry=TRUE the BSP is already the SVM guest when the
  ExitBootServices wrapper runs.  The MADT did not exist at driver entry (the
  firmware publishes the ACPI tables during BDS), so the CPU-set pin and the
  AP invariant that SvmDeferredLaunch() does for the deferred launch run here
  instead - in the guest, before the original ExitBootServices hands control
  to the OS loader.  Idempotent: SvmPinGuestCpuSet() checks
  mSvmGuestCpuPinDone.

  @retval EFI_SUCCESS  the MADT advertises exactly the CPUs this backend runs.
  @retval other        the pin/invariant refused; the caller fails closed.
**/
EFI_STATUS
SvmEntryLaunchPinGuestCpuSet (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Count;

  Count  = 0;
  Status = SvmPinGuestCpuSet (&Count);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return SvmApVerifyLaunchInvariant (Count);
}

/**
  The SVM capture-and-launch.  Called from the gBS->ExitBootServices wrapper
  with boot services still usable, or from the notification fallback after they
  are not: nothing here allocates, opens a protocol or calls a boot service.

  With the shipped default (PcdSse42HvLaunchAtEntry=TRUE) it is called at
  driver entry instead, from the AMD-V gate, so the guest starts at the
  instruction after the call and the firmware (and the OS loader) runs under
  SVM from the first instruction.  The MADT CPU-set pin and the AP invariant
  then cannot run here (the ACPI tables are published later by BDS): they run
  at ExitBootServices, in the guest (SvmEntryLaunchPinGuestCpuSet).
**/
EFI_STATUS
SvmDeferredLaunch (
  IN BOOLEAN  BootServicesIntact
  )
{
  SVM_VCPU   *Vcpu;
  SVM_VMCB   *Vmcb;
  GUEST_CPU_STATE  *Guest;
  UINTN       CpuIndex;
  UINT64      SavedEfer;
  UINT64      HostCr3;
  EFI_STATUS  Status;
  UINTN       Result;

  if (!mSvmDeferredArmed) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: deferred launch requested but not armed - "
            "refusing (boot services intact=%u)\n",
            BootServicesIntact ? 1 : 0));
    return EFI_NOT_READY;
  }

  mSvmLaunchEntryRip = SvmCurrentRip ();
  mSvmLaunchEntryInCopy = (UINT32)((mSvmRelocatedBase != 0) &&
                                   (mSvmLaunchEntryRip >= (UINT64)mSvmRelocatedBase) &&
                                   (mSvmLaunchEntryRip <
                                    (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize)));

  CpuIndex = 0;
  Vcpu     = &gSvmVcpu[CpuIndex];
  Vmcb     = Vcpu->Vmcb;
  Guest    = &gGuest[CpuIndex];

  //
  // The host CR3: the OS's page tables are what is live at ExitBootServices,
  // and they do not map this driver's linear addresses.  Capture the GUEST's
  // CR3 first (the firmware's own tables - what the guest must keep running on)
  // and then install this backend's identity map, which maps the relocated exit
  // path, the per-CPU blocks and every guest-physical page the emulator can
  // name.  VMRUN saves it into the HSAVE page, so every #VMEXIT reloads exactly
  // this map.
  //
  HostCr3 = AsmReadCr3 ();
  mSvmCr3BeforeLaunch = HostCr3;
  mSvmGuestCr3        = HostCr3;
  mSvmLaunchHostCr3   = (UINT64)mSvmPml4Physical;
  AsmWriteCr3 ((UINTN)mSvmPml4Physical);
  mSvmLaunchHsavedCr3 = AsmReadCr3 ();

  Status = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: deferred launch cannot enable SVM: %r "
            "(VM_CR=0x%Lx)\n", Status, AsmReadMsr64 (SVM_MSR_VM_CR)));
    AsmWriteCr3 ((UINTN)HostCr3);
    return Status;
  }
  //
  // Publish the EFER restore value into VMM-owned memory BEFORE the guest can
  // run.  SavedEfer is a C local of this function, and this function's frame is
  // on the caller's stack - after the first #VMEXIT that stack belongs to the
  // guest, and an OS will reuse it.  The stop path therefore reads the copy's
  // BSS, never this frame.  Measured before this fix: the frame held 0x0 by the
  // time the unwind ran, and SvmDisable(0x0) with CR0.PG=1 is a #GP.
  //
  mSvmLaunchSavedEfer = SavedEfer;
  mSvmLaunchStopped   = 0;
  mSvmLaunchLastExit  = 0;

  //
  // The OS-facing CPU set and the AP invariant.
  //
  // For the EBS-deferred launch (PCD FALSE) they run HERE, after SvmEnable (a
  // failed enable leaves the MADT untouched) and before the VMRUN; a failure
  // refuses the launch.  This is a safety property, not a warning: the guest
  // must see exactly the CPUs this backend runs.
  //
  // For the entry-time launch (PCD TRUE, the default) the firmware publishes
  // the ACPI tables only during BDS, after driver entry, so the pin cannot
  // run at the launch: SvmEntryLaunchPinGuestCpuSet() runs it in the launch
  // guest at ExitBootServices instead, before the handoff.
  //
  if (FeaturePcdGet (PcdSse42HvLaunchAtEntry)) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: entry-time launch - the guest CPU-set pin and the "
            "AP invariant run at ExitBootServices (the MADT does not exist "
            "yet)\n"));
  } else {
    Status = SvmPinGuestCpuSet (&mSvmGuestCpuCount);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: guest CPU pin failed (%r) - refusing the deferred "
              "launch; the OS continues natively on the real CPU\n", Status));
      SvmDisable (SavedEfer);
      AsmWriteCr3 ((UINTN)HostCr3);
      return Status;
    }

    //
    // Phase A enforcement at the launch point: every CPU the guest can see is
    // the BSP or a pre-staged AP.  The park itself is the EBS notification's
    // job (the firmware's AP handshake must complete first); if it fails
    // there, that notification halts the guest rather than letting the OS run
    // beside a native AP.
    //
    Status = SvmApVerifyLaunchInvariant (mSvmGuestCpuCount);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: AP invariant failed (%r) - refusing the deferred "
              "launch\n", Status));
      SvmDisable (SavedEfer);
      AsmWriteCr3 ((UINTN)HostCr3);
      return Status;
    }
  }

  mSvmLaunchEntered   = TRUE;
  mSvmLaunchExitCount = 0;

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM: deferred launch - entry rip=0x%Lx (in copy=%u), "
          "guest rip=0x%Lx cr3=0x%Lx, guest CPUs=%u (MADT-pinned), host "
          "identity CR3=0x%Lx, VMCB=0x%Lx, exit path copy=0x%Lx..0x%Lx\n",
          mSvmLaunchEntryRip, mSvmLaunchEntryInCopy,
          mSvmLaunchGuestRip, (UINT64)mSvmGuestCr3, mSvmGuestCpuCount,
          (UINT64)mSvmPml4Physical, (UINT64)Vcpu->Published.VmcbPhysical,
          (UINT64)mSvmRelocatedBase,
          (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize)));

  //
  // The capture is in the trampoline: it records the caller's RIP/RSP/RFLAGS,
  // switches to this CPU's dedicated host stack, calls
  // SvmLaunchGuestPrepare() (which fills the VMCB) and VMRUNs from there.  The
  // guest's RSP stays the caller's; the resume frame is on the host stack, so
  // the guest cannot overwrite it.  On success this does NOT return as the
  // host: the instruction after the call is the guest's first instruction,
  // with the firmware's register file and the firmware's CR3, so the code below
  // runs in guest mode and must do nothing.
  //
  if (Vcpu->HostStackTop == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: deferred launch has no host stack for CPU0 - "
            "refusing rather than VMRUN on the guest's stack\n"));
    SvmDisable (SavedEfer);
    AsmWriteCr3 ((UINTN)HostCr3);
    return EFI_NOT_READY;
  }

  //
  // The NMI doorbell's host gate must be live before the launch VMCB is
  // filled: SvmLaunchGuestPrepare() asks SvmHostNmiGateReady() before it sets
  // SVM_INTERCEPT_NMI.  If the gate cannot be installed the launch proceeds
  // without it (no doorbell; capture stays opportunistic).
  //
  SvmHostInstallNmiGate ();

  //
  // The M2/M3a/M3b/M3c runs before this one left their exits in the counters.
  // The launch's evidence starts at VMRUN: clear them so the first guest I/O
  // exit is #1 and the M3 summary counts only the launch.
  //
  SvmLaunchResetCounters (CpuIndex);

  //
  // The emulator must translate guest linear addresses through the guest's own
  // page tables for this run.  Without the VMCB-backed provider it falls back
  // to the live host CRs (this backend never fills the VT-x machine model in),
  // so the first emulated instruction after the OS installs its page tables is
  // fetched at a virtual address read as physical (measured: Linux, host #GP
  // inside EmulatorFetchGuestInstruction).
  //
  // The provider is published here and must STAY published for the guest's
  // whole life: on success the instruction after the call below is the guest's
  // first instruction, so this function's continuation runs in GUEST mode.  A
  // SvmPagingStateProviderOff() there cleared the slot before the guest ran
  // its first emulated instruction - measured on WinPE AMD-V run 50335905882:
  // provider=0 at the first #UD, so the operand walk used the live host CR3
  // (0xBFB60000, the identity map) instead of the VMCB's 0x1AD000 and failed
  // with EFI_NO_MAPPING.  It is withdrawn only in the HOST-mode branch below.
  //
  SvmPagingStateProviderOn (Vcpu);
  Result = AsmSvmLaunchGuest (Vcpu->Published.VmcbPhysical,
                              (UINT64)(UINTN)Vmcb, Guest, CpuIndex,
                              (UINTN)Vcpu->HostStackTop);

  //
  // Which mode is this?  The host runs with the identity map installed above;
  // the guest runs with the firmware's CR3.  They cannot be the same page, so
  // the value decides whether the cleanup below belongs to us.
  //
  if (AsmReadCr3 () != (UINTN)mSvmPml4Physical) {
    //
    // GUEST MODE: the launch succeeded and this is the firmware continuing.
    // Nothing to undo - the host's state is in the HSAVE page and will be
    // restored at every exit; the paging-state provider stays published for
    // every later emulated instruction (see above).
    //
    return EFI_SUCCESS;
  }

  //
  // HOST MODE: the guest never ran (prepare failed / VMRUN refused), or it
  // stopped (HLT) or an exit could not be handled.  Withdraw the provider so
  // host-mode emulation cannot see stale guest state, then leave the machine
  // as it was and let the ExitBootServices path continue natively.
  //
  SvmPagingStateProviderOff ();
  SvmHostRestoreNmiGate ();
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SVM: deferred launch guest STOPPED (dispatcher=%lu) after "
          "%u exit(s); last exit=0x%Lx; guest rip=0x%Lx cr3=0x%Lx, host CR3=0x%Lx\n",
          (UINT64)Result, mSvmLaunchExitCount, mSvmLaunchLastExit,
          mSvmLaunchGuestRip, mSvmLaunchGuestCr3, (UINT64)AsmReadCr3 ()));
  //
  // No exit at all means the VMRUN itself did not enter the guest (or the
  // guest halted before the harness could count one): put back the Enabled
  // flags the CPU pin cleared, so a refused launch leaves the machine's own
  // CPU list exactly as the firmware published it.  Once the guest has run, the
  // table is the guest's (the OS loader may have consumed it), so it is left
  // alone.
  //
  if ((mSvmLaunchExitCount == 0) && mSvmGuestCpuPinDone &&
      (mSvmGuestApEntriesDisabled != 0)) {
    Sse42HvMadtUndoKeepOnlyProcessor ();
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: launch never entered the guest - restored the %lu "
            "MADT processor entr(ies) the CPU pin disabled\n",
            (UINT64)mSvmGuestApEntriesDisabled));
  }
  SvmDisable (SavedEfer);
  AsmWriteCr3 ((UINTN)HostCr3);
  return (Result == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/**
  Record the HSAVE page's RIP at the first post-launch exit and count launches.
  Called by the C half of the exit path so the evidence lives next to the launch
  state it describes.
**/
VOID
SvmLaunchNoteExit (
  IN UINT32  ExitCode,
  IN UINTN   CpuIndex
  )
{
  //
  // Where did the exit path itself run?  This reads RIP, not a symbol, so it
  // answers for the copy and the DXE image alike; it is evidence for every exit
  // (the identity-map test uses it too), not only for a launched guest.
  //
  mSvmLastExitRip    = SvmCurrentRip ();
  mSvmLastExitInCopy = (UINT32)((mSvmRelocatedBase != 0) &&
                                (mSvmLastExitRip >= (UINT64)mSvmRelocatedBase) &&
                                (mSvmLastExitRip <
                                 (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize)));
  if (mSvmLastExitInCopy) {
    mSvmExitPathCopyHits++;
  } else {
    mSvmExitPathOriginalHits++;
  }

  //
  // The launch counters are CPU0's.  An OS-started AP's exits run through the
  // same dispatcher, and letting them into these fields would rewrite the
  // BSP's "last exit / stopped" evidence with an AP's.
  //
  if (CpuIndex != 0) {
    return;
  }

  if (!mSvmLaunchEntered) {
    return;
  }
  //
  // The guest ran: from here on the caller's stack frame is guest memory.  The
  // first exit is recorded before anything reads the frame, and the trampoline's
  // unwind decision uses it.
  //
  mSvmLaunchStopped = 1;
  mSvmLaunchLastExit = ExitCode;
  mSvmLaunchExitCount++;
  if (mSvmLaunchExitCount == 1) {
    SVM_VMCB  *CanonicalVmcb;
    UINT64    GuestRspAtExit;
    UINT64    GuestRipAtExit;
    UINT64    OldFrameBase;
    UINT64    OldFrameTop;
    UINT64    OldFrameOverlap;
    UINT64    HostFrameBase;
    UINT64    HostFrameTop;
    UINT64    HostFrameOverlap;

    mSvmLaunchHsavedRip = *(volatile UINT64 *)(gSvmVcpu[0].Hsaved +
                                              SVM_VMCB_SAVE_RIP);

    //
    // DIAGNOSTIC (round 5c), and the measurement that justifies the host
    // stack.  mSvmLaunchGuestRsp is the caller's RSP + 8, captured before the
    // switch.  Had the frame stayed on the caller's stack it would occupy
    // [caller RSP - 0x88, caller RSP) = [GuestRsp - 0x90, GuestRsp - 8).  The
    // canonical VMCB is the page VMRUN was actually given (RAX), so its save
    // area is the CPU's own record of the guest's RSP/RIP at this exit -
    // independent of anything the exit path reads from its frame.  The host
    // stack range is printed beside it; if the guest RSP is below the old
    // frame and outside the host stack, the guest's own pushes covered the
    // frame the old trampoline would have used, while the new frame is intact.
    //
    CanonicalVmcb  = gSvmVcpu[0].Vmcb;
    GuestRspAtExit = CanonicalVmcb->Save.Rsp;
    GuestRipAtExit = CanonicalVmcb->Save.Rip;
    OldFrameTop    = mSvmLaunchGuestRsp - 8;      // caller RSP at the `call`
    OldFrameBase   = OldFrameTop - 0x88;
    OldFrameOverlap = (OldFrameTop > GuestRspAtExit) ?
                      (OldFrameTop - GuestRspAtExit) : 0;
    HostFrameTop    = (UINT64)(UINTN)gSvmVcpu[0].HostStackTop;
    HostFrameBase   = HostFrameTop - 0x88;
    HostFrameOverlap = ((GuestRspAtExit >= HostFrameBase) &&
                        (GuestRspAtExit < HostFrameTop)) ?
                       (HostFrameTop - GuestRspAtExit) : 0;

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: launch frame DIAG - guest rsp at exit=0x%Lx, guest "
            "rip at exit=0x%Lx; caller-stack frame would be 0x%Lx..0x%Lx, "
            "overwritten bytes=0x%Lx; host frame 0x%Lx..0x%Lx, overlap=0x%Lx; "
            "canonical exitcode=0x%x recorded=0x%x\n",
            GuestRspAtExit, GuestRipAtExit, OldFrameBase, OldFrameTop,
            OldFrameOverlap, HostFrameBase, HostFrameTop, HostFrameOverlap,
            (UINT32)CanonicalVmcb->Control.ExitCode, ExitCode));
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: launch guest's first #VMEXIT code=0x%x - exit path "
            "rip=0x%Lx (in copy=%u, copy 0x%Lx..0x%Lx), HSAVE rip=0x%Lx, host "
            "CR3=0x%Lx, guest CR3=0x%Lx\n",
            ExitCode, mSvmLastExitRip, mSvmLastExitInCopy,
            (UINT64)mSvmRelocatedBase,
            (UINT64)(mSvmRelocatedBase + mSvmRelocatedSize),
            mSvmLaunchHsavedRip, (UINT64)AsmReadCr3 (), mSvmLaunchGuestCr3));
  }
}

/**
  The exit path's own address evidence: the RIP of the most recent exit-path
  entry and whether it was inside the relocated copy.  Before a launch the
  dispatcher runs from the DXE image, so InCopy is 0; after one it must be 1.
**/
VOID
SvmHostExitPathEvidence (
  OUT UINT64  *Rip,
  OUT UINT32  *InCopy
  )
{
  if (Rip != NULL) {
    *Rip = mSvmLastExitRip;
  }
  if (InCopy != NULL) {
    *InCopy = mSvmLastExitInCopy;
  }
}

/**
  The deferred-launch evidence record, for the entry point's log line.
**/
VOID
SvmLaunchEvidence (
  OUT UINT64  *GuestRip,
  OUT UINT64  *GuestCr3,
  OUT UINT64  *HostIdentityCr3,
  OUT UINT64  *Exits
  )
{
  if (GuestRip != NULL) {
    *GuestRip = mSvmLaunchGuestRip;
  }
  if (GuestCr3 != NULL) {
    *GuestCr3 = mSvmLaunchGuestCr3;
  }
  if (HostIdentityCr3 != NULL) {
    *HostIdentityCr3 = mSvmLaunchHsavedCr3;
  }
  if (Exits != NULL) {
    *Exits = mSvmLaunchExitCount;
  }
}

/**
  TRUE once the deferred launch has entered the guest.  The HLT policy and the
  stop refusal key on this, not only on the per-VCPU BOOLEAN: the launch runs
  from the relocated copy, and this flag is set by SvmDeferredLaunch in the same
  copy the exit dispatcher runs from.  It answers "is this the OS-facing
  launch?", which is the question the HLT branch actually asks.
**/
BOOLEAN
SvmHostLaunchGuestActive (
  VOID
  )
{
  return mSvmLaunchEntered;
}

/**
  The launch stop refusal: the last word of a deferred launch whose guest ran
  and then stopped.

  WHY THIS IS NOT A NORMAL RETURN
  ===============================
  The launch guest IS the caller's context: its first instruction is the one
  after the `call AsmSvmLaunchGuest`, and it runs on the caller's stack.  Every
  C frame between that call and the ExitBootServices wrapper - including
  SvmDeferredLaunch's locals - is therefore guest stack from the first #VMEXIT
  on, and an OS reuses it.  A stop that "returns" to SvmDeferredLaunch reads
  that frame: measured on the AMD-V Linux arm, the frame's SavedEfer read 0x0
  while the live EFER was 0xD01, SvmDisable refused (LME=0 with CR0.PG=1), and
  the return then executed the relocated copy with the GUEST's CR3 installed -
  a #GP with no handler, i.e. a silent machine reset.

  So the trampoline never returns to that frame once the guest has run.  It
  calls this function with RSP still on the VMM-owned host stack, the identity
  map still in CR3, and every input read from VMM-owned state (the copy's BSS).
  This function cannot restore the caller's context - the caller's stack is
  gone - so it does not pretend to: it reports the stop by name, restores EFER
  from the saved live value (the one thing that is provably safe), and halts.
  The alternative, resuming firmware on a half-restored context, is the reset
  this function exists to prevent.

  @param[in] Status  The dispatcher's return value (already in RAX).
**/
VOID
EFIAPI
SvmHostStopRefuse (
  IN UINTN  Status
  )
{
  EFI_STATUS  Restore;

  //
  // Put the pre-launch IDTR back before any STGI.  With the NMI gate still
  // installed, an interrupt taken in this unwind would land on the halt gate.
  //
  SvmHostRestoreNmiGate ();

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SVM: STOP-UNWIND REFUSED - dispatcher=%lu last exit=0x%Lx "
          "exits=%u\n",
          (UINT64)Status, mSvmLaunchLastExit, mSvmLaunchExitCount));
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SVM: STOP-UNWIND VMM state: saved EFER=0x%Lx live CR3=0x%Lx "
          "identity=0x%Lx guest CR3=0x%Lx hltresumable=%u\n",
          mSvmLaunchSavedEfer, (UINT64)AsmReadCr3 (),
          (UINT64)mSvmPml4Physical, (UINT64)mSvmGuestCr3,
          (UINT32)gSvmVcpu[0].HltResumable));
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SVM: STOP-UNWIND evidence: exit path in copy=%u, launch "
          "entered=%u, VCPU=0x%Lx\n",
          mSvmLastExitInCopy, (UINT32)mSvmLaunchEntered,
          (UINT64)(UINTN)&gSvmVcpu[0]));

  //
  // EFER is the one register the refusal can restore honestly: the value was
  // captured into VMM-owned memory at SvmEnable, before the guest could touch
  // the stack.  SvmDisable() itself refuses a value that would fault, so an
  // implausible saved value leaves EFER alone instead of turning the refusal
  // into a #GP.
  //
  Restore = SvmDisable (mSvmLaunchSavedEfer);
  DEBUG ((EFI_ERROR (Restore) ? DEBUG_ERROR : DEBUG_INFO,
          "[Sse42Hv] SVM: STOP-UNWIND REFUSED - EFER restore from 0x%Lx: %r; "
          "the identity map stays installed and the machine halts on the "
          "VMM-owned stack\n",
          mSvmLaunchSavedEfer, Restore));

  DisableInterrupts ();
  for ( ; ; ) {
    CpuDeadLoop ();
  }
}
