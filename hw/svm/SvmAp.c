/** @file
  Phase A of the OS-facing AP path: pre-stage every AP into SVM and park it in
  its own VMCB before the OS gets control.

  THE PROPERTY
  ============
  The BSP is virtualized at ExitBootServices and reports SSE4.2/POPCNT as
  emulated.  An AP that runs native would execute those instructions for real,
  and an OS thread scheduled there would see different behaviour.  Therefore no
  CPU the OS can run may be outside SVM.  This file gives every AP its own
  VMCB and parks it in guest HLT with the INIT intercept armed; the guest's
  visible CPU set stays one (the pin in SvmHost.c), so the OS cannot start the
  APs, and an INIT that arrives anyway becomes #VMEXIT(INIT) instead of a
  native reset.

  WHY THE PARK HAPPENS AT ExitBootServices AND NOT EARLIER
  =======================================================
  The firmware's own EBS handshake (CpuDxe's MpInitChangeApLoopCallback) sends
  the APs an INIT-SIPI and waits for them.  That handshake runs *inside the
  launch guest*, i.e. after the BSP's VMRUN.  An AP parked before it would
  swallow the firmware's INIT and the firmware would wait forever (the exact
  failure docs/SVM_DESIGN.md section 15.12.5 records).  So the APs are
  pre-staged at driver init - SVM is enabled and the VMCB/HSAVE are built and
  verified on every AP - and then actually parked from the driver's own
  gBS->ExitBootServices wrapper, immediately after the ORIGINAL
  ExitBootServices returns.  That point is after the firmware's own EBS
  notification has completed its AP handshake (the notification queue is LIFO,
  so an EBS event cannot be ordered after CpuDxe's), and still before the OS
  loader regains control.

  THE PARK MECHANISM, AND WHY THERE IS NO APIC TRAP
  =================================================
  The BSP sends each AP its own INIT-SIPI-SIPI to a stub the driver owns (a
  reserved page below 1 MiB, so its vector is ours, not the OS's and not the
  firmware's).  The stub runs in real mode, enters 32-bit protected mode
  (VMRUN requires protected mode), programs EFER.SVME and VM_HSAVE_PA, and
  VMRUNs the AP's VMCB.  The VMCB's guest is real mode at CR0=0x10 with a
  `vmmcall; hlt` at CS.base = the AP's code page:

    * first entry has VMMCALL intercepted.  #VMEXIT(VMMCALL) is the "this AP
      really entered guest mode" handshake; the host clears the VMMCALL
      intercept and resumes at the HLT,
    * second entry has the HLT intercept CLEAR and the INIT intercept ARMED.
      The AP halts inside its VMCB.

  The INIT disposition is the dangerous part.  #VMEXIT sets GIF=0 and leaves
  the INIT pending; taking it would clear EFER and reset the core (APM Vol. 2
  Table 14-1 and section 15.13.4).  The stub therefore never executes STGI and
  never calls SvmDisable(); after #VMEXIT(INIT) it reads EFER (reloaded from the
  HSAVE page with SVME still 1), records it, and halts.  The AP stays ours with
  the INIT pending forever.  A later SIPI is dropped because the AP is not in
  the architectural INIT state (it is halted inside a VMCB), which the canary
  page in this file proves.

  No APIC page is trapped and no ICR write is intercepted: the SIPI vector the
  BSP uses is the driver's own stub, so the driver knows it without seeing the
  OS's ICR.  The OS's INIT-SIPI pair to a parked AP becomes #VMEXIT(INIT) plus
  a dropped SIPI.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CpuLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/MpService.h>

#include "Svm.h"
#include "SvmApParkBlob.h"
#include "Apic.h"

#if SSE42HV_SVM_LAUNCH

//
// The per-AP status record the low-memory stub writes and the BSP polls.  The
// offsets are pinned: the stub has no C compiler to generate them from this
// declaration.
//
typedef struct {
  UINT32  Entered;              ///< 0x00 first VMRUN returned (VMMCALL exit)
  UINT32  Parked;               ///< 0x04 second VMRUN is about to run
  UINT32  ExitCode;             ///< 0x08 VMCB ExitCode at the last exit
  UINT32  InitSeen;             ///< 0x0C #VMEXIT(INIT) was taken
  UINT32  EferSvme;             ///< 0x10 EFER.SVME read after that exit
  UINT32  VmrunCount;           ///< 0x14 1 after the first entry
  UINT32  ApicId;               ///< 0x18 the CPU's initial APIC ID
  UINT32  Reserved;             ///< 0x1C
  EFI_STATUS  StageStatus;      ///< 0x20 stage-step result (host side only)
  UINT32  Staged;               ///< 0x28 stage-step reached SVM
} SVM_AP_PARK_STATUS;

STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Entered) == 0x00, "Entered offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, Parked) == 0x04, "Parked offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ExitCode) == 0x08, "ExitCode offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, InitSeen) == 0x0C, "InitSeen offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, EferSvme) == 0x10, "EferSvme offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, VmrunCount) == 0x14, "VmrunCount offset");
STATIC_ASSERT (OFFSET_OF (SVM_AP_PARK_STATUS, ApicId) == 0x18, "ApicId offset");

//
// One parameter-table entry in the low page.  The stub matches on the APIC ID
// because a SIPI starts the AP with all GPRs reset.
//
typedef struct {
  UINT32  ApicId;
  UINT32  VmcbPa;
  UINT32  HsavePa;
  UINT32  StatusPa;
} SVM_AP_PARK_ENTRY;

STATIC_ASSERT (sizeof (SVM_AP_PARK_ENTRY) == 16, "entry size");

#define SVM_AP_TABLE_MAX  16

//
// The stub's 32-bit stack lives at the top of its page.
//
#define SVM_AP_STUB_STACK_TOP  0x800

//
// Low-memory placement for the park stub and its canary.  Never a hard-coded
// address: the pages are derived from the firmware's own reservations.
//
// The SIPI vector is the page number (`vector = page >> 12`), so the first page
// must be addressable in real mode and therefore stays below 0xA0000, where the
// VGA/ROM hole begins.  The usable window is then narrowed by what the firmware
// itself owns:
//
//   * BDA 0x40E names the EBDA base when the firmware keeps an EBDA.  The EBDA
//     runs from that base to 0xA0000, so the ceiling is the base rounded DOWN
//     to a page - a page that merely contains the base already overlaps it.
//   * BDA 0x413 (base memory in KiB) can only lower that ceiling further.
//   * the first 64 KiB are the IVT/BDA and real-mode scratch: never used.
//   * the shipped loader's low-memory image and its boot page table at
//     0x93000..0x99000 occupy [0x73000,0x99000): never used.
//   * among the pages the UEFI memory map still reports as
//     EfiConventionalMemory below that ceiling, the HIGHEST pair of consecutive
//     pages is reserved, so the stub sits as far as the map allows from the
//     firmware's own low allocations.
//
#define SVM_AP_LOW_LIMIT      0x000A0000ULL   // 0xA0000: VGA/ROM begins
#define SVM_AP_LOW_FIRST      0x00010000ULL   // leave the IVT/BDA/real-mode area
#define SVM_AP_EBDA_MIN       0x00080000ULL   // a lower BDA 0x40E is not an EBDA
#define SVM_AP_LOADER_PT_LO   0x00073000ULL   // shipped loader image / page table
#define SVM_AP_LOADER_PT_HI   0x00099000ULL
#define SVM_AP_LOW_PAGES      (UINTN)(SVM_AP_LOW_LIMIT / EFI_PAGE_SIZE)
#define SVM_AP_FIRST_PAGE     (SVM_AP_LOW_FIRST / EFI_PAGE_SIZE)

extern UINT64
Sse42HvTscMsToTicks (
  IN UINT64  Milliseconds
  );

extern UINTN
VmxInitApicIdMap (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices
  );

extern UINTN
VmxGetCurrentCpuIndex (
  VOID
  );

VOID
SvmApParkAfterEbs (
  VOID
  );

STATIC UINTN       mSvmApMachineCpus;      // MP services logical CPU count
STATIC UINTN       mSvmApStagedMask;       // bit per CPU index, staged at init
STATIC UINTN       mSvmApParkedMask;       // bit per CPU index, parked at EBS
STATIC BOOLEAN     mSvmApPrepared;
STATIC BOOLEAN     mSvmApAllParked;
STATIC UINT32      mSvmApApicId[SVM_MAX_VCPU];
STATIC UINTN       mSvmApTableCount;
STATIC EFI_PHYSICAL_ADDRESS  mSvmApStubPa;
STATIC EFI_PHYSICAL_ADDRESS  mSvmApCanaryPa;
STATIC UINT8      *mSvmApStub;
STATIC UINT8      *mSvmApCanary;

/**
  Return the status record for one CPU.  Vcpu->Data is the per-CPU data page
  SvmVcpuPrepare allocated from runtime memory below 4 GiB; the driver runs
  identity-mapped, so the virtual address and the physical address the stub
  receives are the same page.
**/
STATIC
SVM_AP_PARK_STATUS *
SvmApStatus (
  IN UINTN  CpuIndex
  )
{
  if ((CpuIndex >= SVM_MAX_VCPU) || (gSvmVcpu[CpuIndex].Data == NULL)) {
    return NULL;
  }
  return (SVM_AP_PARK_STATUS *)gSvmVcpu[CpuIndex].Data;
}

/**
  Write a fixed ASCII marker to one 16550 port without DebugLib.  In the
  launched guest each byte is an I/O exit that the existing IOPM handler
  forwards to the host UART, which is exactly what the park evidence needs: a
  marker that does not depend on the DEBUG print mask or on the firmware's
  serial driver state.

  COM2 carries the driver's own evidence; COM1 is also written once, after a
  successful park, so the ordering "firmware AP handshake -> park -> loader's
  post-ExitBootServices line" is visible in the loader's own capture instead of
  being an inference across two files.
**/
STATIC
VOID
SvmApSerialPort (
  IN UINT16       Base,
  IN CONST CHAR8  *Text
  )
{
  UINTN  Spin;

  while (*Text != '\0') {
    //
    // Wait for THRE before each byte.  The host 16550 behind the IOPM
    // emulation is the same device the firmware's serial library polls; a
    // raw burst without this check loses characters (and can stall the
    // notification behind a full transmitter).
    //
    for (Spin = 0; Spin < 1000000u; Spin++) {
      if ((IoRead8 ((UINT16)(Base + 5)) & 0x20u) != 0) {
        break;
      }
      CpuPause ();
    }
    IoWrite8 (Base, (UINT8)*Text);
    Text++;
  }
}

STATIC
VOID
SvmApSerial (
  IN CONST CHAR8  *Text
  )
{
  SvmApSerialPort (0x2F8, Text);
}

/**
  Fill one 16-bit real-mode segment record (the AP is reset into real mode).
**/
STATIC
VOID
SvmApFillRealModeSegment (
  IN OUT SVM_SEGMENT  *Segment,
  IN     UINT16        Attributes
  )
{
  Segment->Selector = 0;
  Segment->Attrib   = Attributes;
  Segment->Limit    = 0xFFFFu;
  Segment->Base     = 0;
}

/**
  Build the AP's park VMCB.

  The guest is the receiver shape of docs/SVM_DESIGN.md section 17.1: CR0 =
  0x10 (ET only, PE=0, PG=0), 16-bit segments, CS.base = the AP's code page,
  RIP = 0.  The code page holds `vmmcall; hlt`.

  Intercepts: INIT (bit 3) and VMMCALL (bit 33).  HLT is deliberately NOT
  intercepted - the final state is a halted guest, not an exit loop.  There is
  no I/O, MSR, CR or exception intercept: the guest executes two instructions
  and never touches any of them, and a smaller intercept set is one less way
  for the park to produce an unexpected exit.
**/
STATIC
VOID
SvmApBuildParkVmcb (
  IN UINTN  CpuIndex
  )
{
  SVM_VCPU  *Vcpu;
  SVM_VMCB  *Vmcb;
  UINT8     *Code;

  Vcpu = &gSvmVcpu[CpuIndex];
  Vmcb = Vcpu->Vmcb;
  Code = Vcpu->Code;
  if ((Vmcb == NULL) || (Code == NULL)) {
    return;
  }

  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept           = SVM_INTERCEPT_INIT |
                                      SVM_INTERCEPT_VMMCALL;
  Vmcb->Control.InterceptExceptions = 0;
  Vmcb->Control.IopmBasePa          = 0;
  Vmcb->Control.MsrpmBasePa         = 0;
  Vmcb->Control.GuestAsid           = (UINT32)CpuIndex + 1;  // 0 = host
  Vmcb->Control.TlbControl          = 1;                     // flush stale TLB
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmApFillRealModeSegment (&Vmcb->Save.Es, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Ss, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Ds, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Fs, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Gs, 0x0092);
  SvmApFillRealModeSegment (&Vmcb->Save.Cs, 0x009A);
  Vmcb->Save.Cs.Base = Vcpu->Published.CodePhysical;

  Vmcb->Save.Gdtr.Base = 0;
  Vmcb->Save.Gdtr.Limit = 0;
  Vmcb->Save.Idtr.Base = 0;
  Vmcb->Save.Idtr.Limit = 0;
  Vmcb->Save.Ldtr.Base = 0;
  Vmcb->Save.Ldtr.Limit = 0;
  Vmcb->Save.Tr.Attrib = 0x008Bu;      // a busy 32-bit TSS is required
  Vmcb->Save.Tr.Limit  = 0x0067u;
  Vmcb->Save.Tr.Base   = 0;

  Vmcb->Save.Cpl    = 0;
  Vmcb->Save.Cr0    = 0x00000010u;     // ET only: PE=0, PG=0
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;
  Vmcb->Save.Rflags = 0x00000002u;     // IF=0
  Vmcb->Save.Rip    = 0;
  Vmcb->Save.Rsp    = 0x00001000u;
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;

  //
  // The guest's only code.  `vmmcall` is 0F 01 D9; `hlt` is F4.  Both are
  // fetched from Vcpu->Published.CodePhysical with paging off, so this copy is
  // what the AP executes.
  //
  Code[0] = 0x0Fu;
  Code[1] = 0x01u;
  Code[2] = 0xD9u;
  Code[3] = 0xF4u;

  MemoryFence ();
}

/**
  MP-services procedure: run on each AP at driver init.  This is the
  "pre-stage" half.  It enables SVM on the AP, proves EFER.SVME reads back,
  and builds the AP's VMCB; then it restores EFER and clears VM_HSAVE_PA so
  the firmware continues to run natively until the EBS park.  It deliberately
  does not call SvmDisable(): that helper executes STGI, and the AP park path
  must never take a pending INIT.

  The AP returns to MP services after this.  The VMCB and the code page stay
  in runtime memory, and the low-memory stub rebuilds the SVM state after the
  firmware's EBS INIT resets the AP.
**/
STATIC
VOID
EFIAPI
SvmApStageEntry (
  IN OUT VOID  *Buffer
  )
{
  UINTN                CpuIndex;
  SVM_VCPU             *Vcpu;
  SVM_AP_PARK_STATUS   *Status;
  UINT64               SavedEfer;
  EFI_STATUS           EnableStatus;

  (VOID)Buffer;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if ((CpuIndex == 0) || (CpuIndex >= mSvmApMachineCpus) ||
      (CpuIndex >= SVM_MAX_VCPU)) {
    return;
  }

  Vcpu   = &gSvmVcpu[CpuIndex];
  Status = SvmApStatus (CpuIndex);
  if ((Status == NULL) || (Vcpu->Vmcb == NULL)) {
    return;
  }

  ZeroMem (Status, sizeof (*Status));
  SvmApBuildParkVmcb (CpuIndex);

  SavedEfer = 0;
  EnableStatus = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (EnableStatus)) {
    Status->StageStatus = EnableStatus;
    return;
  }

  Status->EferSvme = (UINT32)(((AsmReadMsr64 (SVM_MSR_EFER) &
                                SVM_EFER_SVME) != 0) ? 1 : 0);

  //
  // Return the AP to the firmware exactly as it was, except for the VMCB
  // contents.  Clearing VM_HSAVE_PA is deliberate: until the EBS park this
  // CPU must not look like a runnable VMM, and a stale HSAVE pointer is one
  // more thing an SMI or a stray VMRUN could use.
  //
  AsmWriteMsr64 (SVM_MSR_VM_HSAVE_PA, 0);
  AsmWriteMsr64 (SVM_MSR_EFER, SavedEfer);

  Status->Staged = 1;
}

/**
  Read the firmware's own low-memory reservations and reserve the two pages the
  park stub and its canary live in.

  The rule is stated where the SVM_AP_LOW_* constants are defined.  Both pages
  are allocated with AllocateAddress at the derived base, so the address the
  debug line prints is exactly the address the stub uses, and a page the memory
  map claims is free but the firmware actually owns cannot be taken silently:
  the allocation would either fail or the explicit overlap checks below would
  refuse it.

  @param[out] StubPa      Receives the first of the two reserved pages.
  @param[out] EbdaBase    Receives the measured EBDA base (0 when there is none).
  @param[out] Ceiling     Receives the derived page-aligned ceiling.

  @retval EFI_SUCCESS            Two consecutive pages were reserved.
  @retval EFI_OUT_OF_RESOURCES   No pair of free pages fits the rule.
**/
STATIC
EFI_STATUS
SvmApSelectStubPages (
  OUT EFI_PHYSICAL_ADDRESS  *StubPa,
  OUT UINT64                *EbdaBase,
  OUT UINT64                *Ceiling
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVersion;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *Desc;
  UINTN                  Count;
  UINTN                  Index;
  UINT64                 Ebda;
  UINT64                 MemBytes;
  UINT64                 Limit;
  UINT64                 PagePa;
  UINTN                  Page;
  BOOLEAN                Free[SVM_AP_LOW_PAGES];
  EFI_PHYSICAL_ADDRESS   Address;

  if ((StubPa == NULL) || (EbdaBase == NULL) || (Ceiling == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *StubPa   = 0;
  *EbdaBase = 0;
  *Ceiling  = 0;

  //
  // The firmware's own low-memory reservations, measured rather than assumed.
  // A real-mode EBDA base is a segment; BDA 0x40E holds it.  Values below
  // 0x80000 are not an EBDA (0 is the common "no EBDA" value).
  //
  Ebda = ((UINT64)(*(UINT16 *)(UINTN)0x40E)) << 4;
  *EbdaBase = Ebda;

  Limit = SVM_AP_LOW_LIMIT;
  if ((Ebda >= SVM_AP_EBDA_MIN) && (Ebda < Limit)) {
    Limit = Ebda & ~(UINT64)(EFI_PAGE_SIZE - 1);
  }
  MemBytes = (UINT64)(*(UINT16 *)(UINTN)0x413) * 1024ULL;
  if ((MemBytes >= SVM_AP_LOW_FIRST) && (MemBytes < Limit)) {
    Limit = MemBytes & ~(UINT64)(EFI_PAGE_SIZE - 1);
  }
  *Ceiling = Limit;

  ZeroMem (Free, sizeof (Free));

  //
  // Mark every 4 KiB page the firmware reports as free conventional memory.
  // GetMemoryMap is a boot service; this runs at driver entry, before the
  // launch, and the map is read-only here.
  //
  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize,
                               &DescVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
  }
  MapSize += 8 * DescSize;
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    return Status;
  }

  Count = MapSize / DescSize;
  for (Index = 0; Index < Count; Index++) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Index * DescSize);
    if (Desc->Type != EfiConventionalMemory) {
      continue;
    }
    for (PagePa = Desc->PhysicalStart;
         PagePa < Desc->PhysicalStart + Desc->NumberOfPages * EFI_PAGE_SIZE;
         PagePa += EFI_PAGE_SIZE) {
      if (PagePa >= Limit) {
        break;
      }
      if (PagePa < SVM_AP_LOW_FIRST) {
        continue;
      }
      if ((PagePa + EFI_PAGE_SIZE > SVM_AP_LOADER_PT_LO) &&
          (PagePa < SVM_AP_LOADER_PT_HI)) {
        continue;
      }
      Free[PagePa / EFI_PAGE_SIZE] = TRUE;
    }
  }
  FreePool (Map);

  //
  // Highest pair of consecutive free pages, scanning down from the ceiling.
  //
  for (Page = (UINTN)(Limit / EFI_PAGE_SIZE) - 1; Page > SVM_AP_FIRST_PAGE;
       Page--) {
    if (Free[Page - 1] && Free[Page]) {
      break;
    }
  }
  if (Page <= SVM_AP_FIRST_PAGE) {
    return EFI_OUT_OF_RESOURCES;
  }

  Address = (EFI_PHYSICAL_ADDRESS)(Page - 1) * EFI_PAGE_SIZE;
  Status  = gBS->AllocatePages (AllocateAddress, EfiReservedMemoryType, 2,
                                &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (Address != (EFI_PHYSICAL_ADDRESS)(Page - 1) * EFI_PAGE_SIZE) {
    gBS->FreePages (Address, 2);
    return EFI_DEVICE_ERROR;
  }

  //
  // Belt and braces: the derivation above already excludes each of these, so a
  // failure here means the memory map and the firmware's own conventions
  // disagree - refuse the arm rather than trust the page.
  //
  if (((Address & (EFI_PAGE_SIZE - 1)) != 0) ||
      (Address < SVM_AP_LOW_FIRST) ||
      (Address + 2 * EFI_PAGE_SIZE > Limit) ||
      ((Address + 2 * EFI_PAGE_SIZE > SVM_AP_LOADER_PT_LO) &&
       (Address < SVM_AP_LOADER_PT_HI)) ||
      ((Ebda >= SVM_AP_EBDA_MIN) && (Ebda < SVM_AP_LOW_LIMIT) &&
       (Address + 2 * EFI_PAGE_SIZE > Ebda))) {
    gBS->FreePages (Address, 2);
    return EFI_DEVICE_ERROR;
  }

  *StubPa = Address;
  return EFI_SUCCESS;
}

/**
  Reserve two pages below 1 MiB, copy the stub and the canary into them, and
  patch the fields whose values only exist at run time.  Both pages are
  EfiReservedMemoryType: the AP's post-#VMEXIT host RIP lives in the stub page,
  so the OS must never be able to reuse it.
**/
STATIC
EFI_STATUS
SvmApInstallStub (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Address;
  UINT64                EbdaBase;
  UINT64                Ceiling;
  UINTN                 Cpu;
  SVM_AP_PARK_ENTRY     *Entry;
  SVM_AP_PARK_STATUS    *ParkStatus;

  Address  = 0;
  EbdaBase = 0;
  Ceiling  = 0;
  Status   = SvmApSelectStubPages (&Address, &EbdaBase, &Ceiling);
  if (EFI_ERROR (Status) || (Address == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP: no free pair of pages below 0x%Lx for the park "
            "stub after excluding the EBDA (BDA 0x40E=0x%04x) and the loader "
            "page tables (0x%Lx..0x%Lx): %r - refusing to arm\n",
            Ceiling, (UINT32)(*(UINT16 *)(UINTN)0x40E),
            (UINT64)SVM_AP_LOADER_PT_LO, (UINT64)SVM_AP_LOADER_PT_HI,
            Status));
    return EFI_OUT_OF_RESOURCES;
  }

  mSvmApStubPa = Address;
  mSvmApCanaryPa = Address + EFI_PAGE_SIZE;
  mSvmApStub   = (UINT8 *)(UINTN)mSvmApStubPa;
  mSvmApCanary = (UINT8 *)(UINTN)mSvmApCanaryPa;

  ZeroMem (mSvmApStub, EFI_PAGE_SIZE);
  CopyMem (mSvmApStub, mSvmApParkMain, SVM_AP_PARK_MAIN_SIZE);
  ZeroMem (mSvmApCanary, EFI_PAGE_SIZE);
  CopyMem (mSvmApCanary, mSvmApParkCanary, SVM_AP_PARK_CANARY_SIZE);

  //
  // Segment selector whose base is the page itself: a 16-bit real-mode
  // segment limit is 64 KiB, and every offset the stub uses is inside the
  // page.
  //
  *(UINT16 *)(mSvmApStub + SVM_AP_PARK_OFF_TRAMP_SEG) =
    (UINT16)(mSvmApStubPa >> 4);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_PM_FAR) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_PM_ENTRY);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_PM_ESP) =
    (UINT32)(mSvmApStubPa + SVM_AP_STUB_STACK_TOP);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE_BASE) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_TABLE);
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE_COUNT) =
    (UINT32)mSvmApTableCount;
  *(UINT32 *)(mSvmApStub + SVM_AP_PARK_OFF_GDTDESC_BASE) =
    (UINT32)(mSvmApStubPa + SVM_AP_PARK_OFF_GDT);

  //
  // The canary is a separate SIPI vector.  If a SIPI is ever accepted while
  // the AP is parked, the AP runs this page natively and increments the
  // counter; the BSP checks it after the synthetic INIT.
  //
  *(UINT16 *)(mSvmApCanary + SVM_AP_PARK_OFF_CANARY_SEG) =
    (UINT16)(mSvmApCanaryPa >> 4);
  *(UINT16 *)(mSvmApCanary + SVM_AP_PARK_OFF_CANARY_COUNTER) = 0;

  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    ParkStatus = SvmApStatus (Cpu);
    Entry = (SVM_AP_PARK_ENTRY *)(mSvmApStub + SVM_AP_PARK_OFF_TABLE) +
            (Cpu - 1);
    Entry->ApicId   = mSvmApApicId[Cpu];
    Entry->VmcbPa   = (UINT32)gSvmVcpu[Cpu].Published.VmcbPhysical;
    Entry->HsavePa  = (UINT32)gSvmVcpu[Cpu].Published.HsavedPhysical;
    Entry->StatusPa = (UINT32)gSvmVcpu[Cpu].Published.DataPhysical;
    if (ParkStatus == NULL) {
      return EFI_DEVICE_ERROR;
    }
    ParkStatus->ApicId = mSvmApApicId[Cpu];
  }

  MemoryFence ();

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM AP: low memory - EBDA base 0x%Lx (BDA 0x40E=0x%04x, "
          "BDA 0x413=%u KiB), usable ceiling 0x%Lx; loader image/page tables "
          "0x%Lx..0x%Lx excluded; park stub at 0x%Lx (SIPI vector 0x%02x), "
          "canary at 0x%Lx (SIPI vector 0x%02x), %lu parameter entr(ies); both "
          "EfiReservedMemoryType, no EBDA/loader overlap\n",
          EbdaBase, (UINT32)(*(UINT16 *)(UINTN)0x40E),
          (UINT32)(*(UINT16 *)(UINTN)0x413), Ceiling,
          (UINT64)SVM_AP_LOADER_PT_LO, (UINT64)SVM_AP_LOADER_PT_HI,
          (UINT64)mSvmApStubPa, (UINT32)(mSvmApStubPa >> 12),
          (UINT64)mSvmApCanaryPa, (UINT32)(mSvmApCanaryPa >> 12),
          (UINT64)mSvmApTableCount));

  return EFI_SUCCESS;
}

/**
  Pre-stage every AP and register the EBS park notification.  Called from
  SvmArmDeferredLaunch() at driver init, where boot services (and therefore MP
  services and page allocation) are still available.

  A failure here is a refusal to arm: the launch is not attempted, so the OS
  continues natively with no hypervisor at all rather than with a virtualized
  BSP and native APs.
**/
EFI_STATUS
SvmApPrepareLaunch (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_MP_SERVICES_PROTOCOL  *MpServices;
  EFI_PROCESSOR_INFORMATION Info;
  UINTN                     NumCpus;
  UINTN                     Cpu;
  SVM_AP_PARK_STATUS        *ParkStatus;

  if (mSvmApPrepared) {
    return EFI_SUCCESS;
  }

  mSvmApMachineCpus = 1;
  mSvmApStagedMask  = 0;
  mSvmApParkedMask  = 0;
  mSvmApTableCount  = 0;

  Status = gBS->LocateProtocol (
                  &gEfiMpServiceProtocolGuid,
                  NULL,
                  (VOID **)&MpServices
                  );
  if (EFI_ERROR (Status) || (MpServices == NULL)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] SVM AP: MP services not available (%r); this machine "
            "is treated as one CPU and no AP is staged\n", Status));
    mSvmApPrepared = TRUE;
    return EFI_SUCCESS;
  }

  NumCpus = VmxInitApicIdMap (MpServices);
  if (NumCpus > SVM_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP: MP services reports %lu CPUs, above the "
            "backend's %u-vCPU limit - refusing to arm\n",
            (UINT64)NumCpus, (UINT32)SVM_MAX_VCPU));
    return EFI_UNSUPPORTED;
  }
  mSvmApMachineCpus = NumCpus;

  if (NumCpus > 1) {
    if ((NumCpus - 1) > SVM_AP_TABLE_MAX) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP: %lu APs exceed the stub's %u-entry table - "
              "refusing to arm\n",
              (UINT64)(NumCpus - 1), (UINT32)SVM_AP_TABLE_MAX));
      return EFI_UNSUPPORTED;
    }

    for (Cpu = 1; Cpu < NumCpus; Cpu++) {
      if (EFI_ERROR (MpServices->GetProcessorInfo (MpServices, Cpu, &Info))) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu has no MP processor information - "
                "refusing to arm\n", (UINT64)Cpu));
        return EFI_DEVICE_ERROR;
      }
      if (Info.ProcessorId > 0xFF) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu APIC ID 0x%Lx does not fit the "
                "xAPIC 8-bit destination field - refusing to arm\n",
                (UINT64)Cpu, (UINT64)Info.ProcessorId));
        return EFI_UNSUPPORTED;
      }
      mSvmApApicId[Cpu] = (UINT32)Info.ProcessorId;

      Status = SvmVcpuPrepareForLaunch (Cpu);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: cannot prepare CPU%lu's VMCB/HSAVE: %r - "
                "refusing to arm\n", (UINT64)Cpu, Status));
        return Status;
      }

      Status = MpServices->StartupThisAP (
                             MpServices,
                             SvmApStageEntry,
                             Cpu,
                             NULL,             // blocking: it must finish
                             5000000,          // 5 s
                             NULL,
                             NULL
                             );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu could not run the staging step: %r "
                "- refusing to arm\n", (UINT64)Cpu, Status));
        return Status;
      }

      ParkStatus = SvmApStatus (Cpu);
      if ((ParkStatus == NULL) || (ParkStatus->Staged == 0) ||
          (ParkStatus->EferSvme == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM AP: CPU%lu staging FAILED (status=%r svme=%u) - "
                "refusing to arm\n", (UINT64)Cpu,
                ParkStatus == NULL ? EFI_NOT_FOUND : ParkStatus->StageStatus,
                ParkStatus == NULL ? 0 : ParkStatus->EferSvme));
        return EFI_DEVICE_ERROR;
      }
      mSvmApStagedMask |= ((UINTN)1 << Cpu);

      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] SVM AP: CPU%lu APIC %u pre-staged - EFER.SVME=%u "
              "read back, VMCB=0x%Lx HSAVE=0x%Lx built, EFER restored so the "
              "firmware keeps running this AP natively until EBS\n",
              (UINT64)Cpu, mSvmApApicId[Cpu], ParkStatus->EferSvme,
              gSvmVcpu[Cpu].Published.VmcbPhysical,
              gSvmVcpu[Cpu].Published.HsavedPhysical));
    }

    mSvmApTableCount = NumCpus - 1;
    Status = SvmApInstallStub ();
    if (EFI_ERROR (Status)) {
      return Status;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM AP: %lu AP(s) pre-staged; park runs after the "
            "firmware's ExitBootServices handshake returns\n",
            (UINT64)mSvmApTableCount));
  }

  mSvmApPrepared = TRUE;
  return EFI_SUCCESS;
}

/**
  Busy-wait for a number of milliseconds with a fixed pause count.

  Not the TSC: under the Bochs rig the driver's TSC-millisecond calibration is
  wildly slower than real time (a 10 ms wait stretched to tens of seconds), and
  this path must not depend on a calibration made for a different clock.  The
  counts are generous for silicon and cheap in the emulator; they only space
  the architectural INIT-SIPI-SIPI sequence.
**/
STATIC
VOID
SvmApWaitMs (
  IN UINT32  Milliseconds
  )
{
  UINTN  Spin;

  for (Spin = 0; Spin < (UINTN)Milliseconds * 200000u; Spin++) {
    CpuPause ();
  }
}

/**
  Wait until a status field reaches a value, or the timeout expires.
**/
STATIC
BOOLEAN
SvmApWaitForValue (
  IN volatile UINT32  *Field,
  IN UINT32            Expected,
  IN UINT32            TimeoutMs
  )
{
  UINTN  Spin;

  //
  // A fixed pause budget, for the same reason SvmApWaitMs does not use the
  // TSC.  The loop returns as soon as the field reaches the value; the bound
  // only decides how long a failed park is given before it is called a
  // failure.
  //
  for (Spin = 0; Spin < (UINTN)TimeoutMs * 200000u; Spin++) {
    if (*Field == Expected) {
      return TRUE;
    }
    CpuPause ();
  }
  return (BOOLEAN)(*Field == Expected);
}

/**
  Fail-closed stop for the post-launch half.  If an AP cannot be parked, the
  guest must not return to the OS: the OS would then run on a virtualized BSP
  with a native AP it cannot see (the MADT pin) but that firmware or an SMI
  could still use.  Halt the BSP inside the guest instead.

  The marker is direct COM2 I/O, not DEBUG: this function runs in the launch
  guest, where a serial-library DEBUG write has hung (the UART readiness poll
  behind the IOPM emulation); the halt and the marker must not depend on it.
**/
STATIC
VOID
SvmApFailClosed (
  IN CONST CHAR8  *Why
  )
{
  (VOID)Why;
  SvmApSerial ("[AP-FAIL]");
  CpuDeadLoop ();
}

/**
  Park every AP.  Called from the gBS->ExitBootServices wrapper *after* the
  original ExitBootServices has returned, i.e. after the firmware's own EBS
  notification (CpuDxe's MpInitChangeApLoopCallback) has completed its
  INIT-SIPI handshake with the native APs.  That ordering is what makes this
  path safe: parking earlier would swallow the firmware's INIT and the
  handshake would wait forever.

  From here the BSP sends every AP its own INIT-SIPI-SIPI to the stub,
  verifies the park handshake, then sends a synthetic INIT and a canary SIPI
  to prove the pending-INIT disposition and the dropped SIPI.

  All evidence is written with SvmApSerial, not DEBUG: inside the launch guest
  a DEBUG line goes through the serial library's readiness poll, which is an
  I/O exit per poll and was measured to stall this notification.
**/
VOID
SvmApParkAfterEbs (
  VOID
  )
{
  UINTN                Cpu;
  UINTN                Parked;
  UINTN                Failed;
  SVM_AP_PARK_STATUS   *Status;
  UINT32               InitSeenBefore;
  UINT32               CanaryBefore;
  EFI_STATUS           IpiStatus;
  UINT8                StubVector;
  UINT8                CanaryVector;

  if (mSvmApAllParked || !mSvmApPrepared || (mSvmApMachineCpus <= 1)) {
    return;
  }

  SvmApSerial ("\r\n[AP-EBS]\r\n");
  StubVector   = (UINT8)(mSvmApStubPa >> 12);
  CanaryVector = (UINT8)(mSvmApCanaryPa >> 12);
  Parked       = 0;
  Failed       = 0;

  //
  // Phase 1: wake each AP at the driver's own vector and wait for the
  // VMMCALL handshake that proves it entered guest mode.
  //
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    Status = SvmApStatus (Cpu);
    if ((Status == NULL) || ((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0)) {
      Failed++;
      continue;
    }

    ZeroMem (Status, sizeof (*Status));
    Status->ApicId = mSvmApApicId[Cpu];

    IpiStatus = ApicSendInitIpi (mSvmApApicId[Cpu]);
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }
    SvmApWaitMs (10);

    IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    if (!EFI_ERROR (IpiStatus)) {
      SvmApWaitMs (1);
      IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], StubVector);
    }
    if (EFI_ERROR (IpiStatus)) {
      Failed++;
      continue;
    }

    if (!SvmApWaitForValue (&Status->Parked, 1, 1000)) {
      SvmApSerial ("[AP-TIMEOUT]");
      Failed++;
      continue;
    }
    mSvmApParkedMask |= ((UINTN)1 << Cpu);
    SvmApSerial ("[AP-OK]");
    Parked++;
  }

  (VOID)Parked;

  if (Failed != 0) {
    SvmApFailClosed ("one or more APs did not park");
  }

  //
  // Phase 2: the synthetic INIT.  This is the OS's INIT against a parked AP:
  // #VMEXIT(INIT 0x63), INIT left pending, EFER.SVME still 1, and no STGI in
  // the stub, so no reset.  A SIPI afterwards must be dropped because the AP
  // is not in architectural INIT state; the canary page proves it.
  //
  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    Status = SvmApStatus (Cpu);
    if ((Status == NULL) || ((mSvmApParkedMask & ((UINTN)1 << Cpu)) == 0)) {
      continue;
    }

    InitSeenBefore = Status->InitSeen;
    CanaryBefore   = *(volatile UINT16 *)(mSvmApCanary +
                                          SVM_AP_PARK_OFF_CANARY_COUNTER);

    IpiStatus = ApicSendInitIpi (mSvmApApicId[Cpu]);
    if (EFI_ERROR (IpiStatus)) {
      SvmApFailClosed ("synthetic INIT could not be sent");
    }
    SvmApWaitMs (10);

    if (!SvmApWaitForValue (&Status->InitSeen, InitSeenBefore + 1, 1000)) {
      SvmApFailClosed ("a parked AP did not take #VMEXIT(INIT)");
    }
    if (Status->ExitCode != SVM_EXIT_INIT) {
      SvmApFailClosed ("the AP left the INIT intercept path");
    }
    if (Status->EferSvme == 0) {
      SvmApFailClosed ("EFER.SVME was cleared after #VMEXIT(INIT)");
    }

    IpiStatus = ApicSendSipi (mSvmApApicId[Cpu], CanaryVector);
    if (EFI_ERROR (IpiStatus)) {
      SvmApFailClosed ("the canary SIPI could not be sent");
    }
    SvmApWaitMs (2);
    if (*(volatile UINT16 *)(mSvmApCanary +
                             SVM_AP_PARK_OFF_CANARY_COUNTER) != CanaryBefore) {
      SvmApFailClosed ("a SIPI to a parked AP was accepted (canary ran)");
    }

    SvmApSerial ("[AP-INIT-63-SIPIDROP]");
  }

  SvmApSerial ("[AP-PARKED]");
  //
  // One marker on the loader's own COM1 capture too: the loader prints its
  // post-ExitBootServices line there, so the capture shows "firmware AP
  // handshake (MpInitChangeApLoopCallback done!) -> [AP-PARKED] -> loader
  // continues" in order instead of requiring a cross-file inference.
  //
  SvmApSerialPort (0x3F8, "\r\n[AP-PARKED]\r\n");
  mSvmApAllParked = TRUE;
  SvmApSerial ("[AP-RET]");
}

/**
  Launch-time invariant.  Called after the CPU-set pin and before VMRUN.

  At this point the guest's visible set is already fixed: the pin refuses
  unless exactly one MADT processor entry - the BSP's APIC ID - remains
  enabled.  The additional requirement here is that every other CPU the
  firmware exported through MP services has been pre-staged (SVM enabled and
  its VMCB built).  The park itself happens after VMRUN, after the firmware's
  own ExitBootServices returns (the wrapper in DxeMain.c) because the firmware's
  handshake must complete first; if any park fails there, SvmApParkAfterEbs
  halts the guest instead of returning to the OS.

  The property this enforces is the one the task names:

      every CPU is either virtualized-and-parked (the BSP, and every AP by the
      post-ExitBootServices park) or excluded from the guest's visible set
      (every AP, by the MADT pin).

  The launch refuses if the visible count is not one, if a machine CPU was not
  pre-staged, or if a staged CPU's EFER.SVME read-back failed.
**/
EFI_STATUS
SvmApVerifyLaunchInvariant (
  IN UINT32  GuestVisibleCpus
  )
{
  UINTN  Cpu;

  if (GuestVisibleCpus != 1) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM AP invariant FAILED: the guest would see %u CPUs; "
            "this backend virtualizes one\n", GuestVisibleCpus));
    return EFI_SECURITY_VIOLATION;
  }

  if (mSvmApMachineCpus <= 1) {
    return EFI_SUCCESS;
  }

  for (Cpu = 1; Cpu < mSvmApMachineCpus; Cpu++) {
    if ((mSvmApStagedMask & ((UINTN)1 << Cpu)) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP invariant FAILED: machine CPU%lu was never "
              "pre-staged into SVM - refusing the launch\n", (UINT64)Cpu));
      return EFI_SECURITY_VIOLATION;
    }
    if ((SvmApStatus (Cpu) == NULL) || (SvmApStatus (Cpu)->Staged == 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM AP invariant FAILED: CPU%lu has no staged SVM "
              "context - refusing the launch\n", (UINT64)Cpu));
      return EFI_SECURITY_VIOLATION;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SVM AP invariant: launch allowed - guest_visible=1 "
          "(BSP), machine CPUs=%lu, APs pre-staged=%lu, every other CPU is "
          "excluded by the MADT pin and will be parked at the EBS "
          "notification\n",
          (UINT64)mSvmApMachineCpus, (UINT64)(mSvmApMachineCpus - 1)));
  return EFI_SUCCESS;
}

/**
  TRUE once every AP reached guest HLT with the INIT intercept armed.  Used by
  the evidence line only; the enforcement is the halt in SvmApParkAfterEbs.
**/
BOOLEAN
SvmApAllParked (
  VOID
  )
{
  return mSvmApAllParked;
}

#endif // SSE42HV_SVM_LAUNCH
