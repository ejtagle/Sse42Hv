/** @file
  AMD-V (SVM) backend scaffold: host probe, fail-closed gate support, SVM
  enable/disable, and the minimal VMRUN bring-up test.

  This file is the AMD twin of the *container* around the instruction
  emulator, not of the emulator.  See Svm.h for the design rules and the VMCB
  layout; docs/SVM_DESIGN.md for the mapping and the plan.

  BUILD NOTE
  ==========
  The repository keeps this module under hw/svm/, but the EDK II module is
  staged from the repository root by .github/scripts/build-profiles.ps1 and
  .github/scripts/prepare-ovmf.ps1 (the same flattening that puts DxeMain.c,
  Vmx.c and friends next to Sse42HvDxe.inf).  Those scripts copy every file in hw/svm into
  the module directory, so the includes below are module-relative at build
  time: "Svm.h", "CpuGate.h", "VmxAsmAbi.h" in the assembly twins.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Protocol/MpService.h>

#include "Svm.h"
#include "CpuGate.h"
//
// The emulator's public API: the phase-2 dispatcher hands it the intercepted
// bytes and the spilled guest state, and the emulator does not know (and must
// not know) that an SVM backend called it.  Emulator.h also carries the
// GUEST_CPU_STATE layout and the decode-mode constants.
//
#include "Emulator.h"
//
// Phase 3: the length decoder for intercepts the emulator does not own.  It is
// deliberately a separate module (see SvmDecode.h): Emulator.c's Decode() is a
// ModR/M-operand decoder for its own opcode subset, not a length decoder.
//
#include "SvmDecode.h"

//
// Physical-address translation for a page this driver just allocated.  The
// helper lives in VmxHost.c and walks the current (host) page tables.  UEFI's
// 1:1 mapping is a documented invariant of this project (see the long comment
// on VmxHostVaToPa), but going through the walker keeps the SVM test honest on
// a firmware that breaks it.  Declared here rather than including Internal.h
// so this backend can be read without the VMX type graph.
//
extern UINT64
VmxHostVaToPa (
  IN VOID  *Va
  );

//
// The guest-physical accessors the paging-state walker uses.  They live in
// VmxHost.c and are the VMX-root identity-map primitives; in SVM root the same
// 1:1 mapping is in effect because the driver never switches CR3.
//
extern EFI_STATUS
EFIAPI
VmxHostReadGuestPhysical (
  IN  VOID    *Context,
  IN  UINT64   PhysicalAddress,
  OUT VOID    *Buffer,
  IN  UINTN    Length
  );

extern EFI_STATUS
EFIAPI
VmxHostAtomicOrGuestPhysical64 (
  IN  VOID     *Context,
  IN  UINT64    PhysicalAddress,
  IN  UINT64    Expected,
  IN  UINT64    Bits,
  OUT UINT64   *Observed,
  OUT BOOLEAN  *Applied
  );

//
// Phase-3 helpers used before their definitions (the phase-1 launch test's
// CPUID length decode).  The definitions sit with the rest of phase 3 below,
// which is bring-up code: a shipped build has neither the definitions nor
// these declarations (an unused static declaration is a -Werror failure).
//
#if SSE42HV_SVM_LAUNCH
STATIC
EFI_STATUS
SvmDecodeAtLinear (
  IN  SVM_VMCB          *Vmcb,
  IN  UINT64             LinearAddress,
  OUT SVM_DECODED_INSN  *Insn
  );

STATIC
EFI_STATUS
SvmReadGuestLinear (
  IN  SVM_VMCB  *Vmcb,
  IN  UINT64     LinearAddress,
  OUT VOID      *Buffer,
  IN  UINTN      Length,
  IN  BOOLEAN    Execute,
  OUT UINT32    *PfError,
  OUT UINT64    *FaultLinear
  );
#endif // SSE42HV_SVM_LAUNCH

//
// CPUID.0 vendor words, "AuthenticAMD" in little-endian register order.
//
#define SVM_AMD_VENDOR_EBX  0x68747541u   // 'htuA'
#define SVM_AMD_VENDOR_EDX  0x69746E65u   // 'ineE'
#define SVM_AMD_VENDOR_ECX  0x444D4163u   // 'cAMD'

//
// CPUID feature bits used by the probe.
//
#define SVM_CPUID_1_ECX_SSE42   BIT20
#define SVM_CPUID_EXT1_EDX_LM   BIT29

//
// The minimal test's guest is intentionally tiny and flat: no paging, no
// stack use, no callee-saved GPR touched.  That is what lets the first launch
// omit the full GPR-swap trampoline.
//
#define SVM_TEST_CODE_MOV_EAX  0xB8u
#define SVM_TEST_CODE_CPUID    0x0Fu
#define SVM_TEST_CODE_CPUID_2  0xA2u
#define SVM_TEST_CODE_HLT      0xF4u
#define SVM_TEST_CPUID_LEAF    0x80000001u

#define SVM_TEST_TOTAL_PAGES   9
#define SVM_TEST_VMCB_PAGE     0
#define SVM_TEST_HSAVE_PAGE    1
#define SVM_TEST_IOPM_PAGE     2
#define SVM_TEST_MSRPM_PAGE    5
#define SVM_TEST_CODE_PAGE     7
#define SVM_TEST_STACK_PAGE    8

STATIC CONST CHAR8  *mSvmVerdictNames[] = {
  "not an AMD CPU",
  "AMD CPU without 64-bit mode",
  "SVM not advertised (CPUID.80000001H:ECX[2]=0)",
  "SVM disabled by firmware (VM_CR.SVMDIS=1)",
  "SVM present and enabled"
};

SVM_STATIC_ASSERT (ARRAY_SIZE (mSvmVerdictNames) == (SvmSupportUsable + 1));

/**
  Probe CPUID and the two SVM MSRs.  No writes, no allocation.
**/
EFI_STATUS
SvmProbeHost (
  OUT SVM_HOST_INFO  *Info
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Info, sizeof (*Info));

  AsmCpuid (0, &Info->MaxBasicLeaf, &Ebx, &Ecx, &Edx);
  Info->AmdVendor = (BOOLEAN)((Ebx == SVM_AMD_VENDOR_EBX) &&
                              (Edx == SVM_AMD_VENDOR_EDX) &&
                              (Ecx == SVM_AMD_VENDOR_ECX));

  if (Info->MaxBasicLeaf >= 1) {
    AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
    Sse42HvDecodeCpuidSignature (Eax, &Info->Family, &Info->Model, &Info->Stepping);
    Info->HasSse42 = (BOOLEAN)((Ecx & SVM_CPUID_1_ECX_SSE42) != 0);
  }

  //
  // CPUID.80000000H is safe to issue on any x86 CPU: a CPU without extended
  // leaves returns its basic maximum, and the comparison below then rejects
  // the leaf.  Do not gate this on MaxBasicLeaf: the basic maximum on a K8 is
  // 1, not 0x80000000.
  //
  AsmCpuid (0x80000000u, &Info->MaxExtLeaf, &Ebx, &Ecx, &Edx);

  if (Info->MaxExtLeaf >= 0x80000001u) {
    AsmCpuid (0x80000001u, &Eax, &Ebx, &Ecx, &Edx);
    Info->LongMode = (BOOLEAN)((Edx & SVM_CPUID_EXT1_EDX_LM) != 0);
    Info->Svm      = (BOOLEAN)((Ecx & SVM_CPUID_EXT1_ECX_SVM) != 0);
  }

  //
  // CPUID.8000000AH exists only when the SVM bit is set.  Reading it
  // unconditionally would be harmless on AMD but would return another vendor's
  // extended leaf on a non-AMD CPU, so gate it on the bit.
  //
  if (Info->Svm) {
    AsmCpuidEx ((UINT32)SVM_CPUID_SVM_REVISION, 0, &Eax, &Ebx, &Ecx, &Edx);
    Info->SvmRevision    = Eax;
    Info->Nasid          = Ebx;
    Info->SvmFeaturesEcx = Ecx;
    Info->SvmFeaturesEdx = Edx;
    Info->HasNpt         = (BOOLEAN)((Edx & SVM_CPUID_SVM_NPT) != 0);
    Info->HasLbrVirt     = (BOOLEAN)((Edx & SVM_CPUID_SVM_LBR_VIRT) != 0);
    Info->HasSvmLock     = (BOOLEAN)((Edx & SVM_CPUID_SVM_SVM_LOCK) != 0);
    Info->HasNripSave    = (BOOLEAN)((Edx & SVM_CPUID_SVM_NRIP_SAVE) != 0);
    Info->HasTscRateMsr  = (BOOLEAN)((Edx & SVM_CPUID_SVM_TSC_RATE) != 0);
    Info->HasVmcbCleanBits = (BOOLEAN)((Edx & SVM_CPUID_SVM_VMCB_CLEAN) != 0);
    Info->HasFlushByAsid = (BOOLEAN)((Edx & SVM_CPUID_SVM_FLUSH_BY_ASID) != 0);
    Info->HasDecodeAssists = (BOOLEAN)((Edx & SVM_CPUID_SVM_DECODE_ASSIST) != 0);
    Info->HasPauseFilter = (BOOLEAN)((Edx & SVM_CPUID_SVM_PAUSE_FILTER) != 0);
    Info->HasAvic        = (BOOLEAN)((Edx & SVM_CPUID_SVM_AVIC) != 0);
  }

  //
  // VM_CR and EFER are AMD MSRs.  Read them only when the corresponding
  // architectural feature exists: VM_CR is part of SVM, EFER is part of long
  // mode.  Reading either on an AMD part that lacks it raises #GP, which would
  // turn a clean "no AMD-V" refusal into a firmware fault.
  //
  if (Info->AmdVendor && Info->Svm) {
    Info->VmCr = AsmReadMsr64 (SVM_MSR_VM_CR);
    Info->VmCrSvmdIs = (BOOLEAN)((Info->VmCr & SVM_VM_CR_SVMDIS) != 0);
    Info->VmCrLocked = (BOOLEAN)((Info->VmCr & SVM_VM_CR_LOCK) != 0);
  }
  if (Info->AmdVendor && Info->LongMode) {
    Info->Efer = AsmReadMsr64 (SVM_MSR_EFER);
    Info->EferSvme = (BOOLEAN)((Info->Efer & SVM_EFER_SVME) != 0);
  }

  return EFI_SUCCESS;
}

/**
  Apply the AMD-V policy.  This is the only place the verdict is decided; the
  runtime gate and any future KAT call this same function.
**/
SVM_SUPPORT_VERDICT
SvmClassifyHost (
  IN CONST SVM_HOST_INFO  *Info
  )
{
  if (Info == NULL || !Info->AmdVendor) {
    return SvmSupportNotAmd;
  }

  //
  // 64-bit mode comes first: the root image and the VMCB are 64-bit-only, and
  // an Athlon XP / early K8 without long mode cannot run this driver at all.
  //
  if (!Info->LongMode) {
    return SvmSupportNoLongMode;
  }

  if (!Info->Svm) {
    return SvmSupportNoSvmCpuid;
  }

  if (Info->VmCrSvmdIs) {
    return SvmSupportFirmwareDisabled;
  }

  return SvmSupportUsable;
}

CONST CHAR8 *
SvmVerdictName (
  IN SVM_SUPPORT_VERDICT  Verdict
  )
{
  if ((UINT32)Verdict >= ARRAY_SIZE (mSvmVerdictNames)) {
    return "unknown SVM verdict";
  }
  return mSvmVerdictNames[Verdict];
}

CONST CHAR8 *
SvmCpuClassName (
  IN CONST SVM_HOST_INFO  *Info
  )
{
  if (Info == NULL) {
    return "unknown";
  }

  switch (Info->Family) {
    case 0xFu:
      //
      // K8: display model = base + extended model.  Rev F (Windsor, Orleans,
      // Brisbane, Tyler) is model 0x40 and later; rev E and earlier are the
      // 0x00-0x3F range.  Rev F is the oldest part this backend targets.
      //
      if (Info->Model >= 0x60) {
        return "K8 rev G (Turion 64 X2 / Athlon 64 X2)";
      }
      if (Info->Model >= 0x40) {
        return "K8 rev F (Athlon 64 X2 / Turion 64 X2)";
      }
      if (Info->Model >= 0x20) {
        return "K8 rev E (Athlon 64 / Turion 64)";
      }
      return "K8";
    case 0x10u:
      return "K10 (Phenom / Athlon II / Opteron)";
    case 0x11u:
      return "K11 (Turion X2 Ultra / Athlon X2 7xx0)";
    case 0x12u:
      return "K12 (Llano)";
    case 0x14u:
      return "Bobcat";
    case 0x15u:
      return "Bulldozer / Jaguar";
    case 0x16u:
      return "Jaguar / Puma";
    case 0x17u:
      return "Zen";
    case 0x19u:
      return "Zen 3 / Zen 4";
    default:
      return "AMD family unknown";
  }
}

/**
  Set EFER.SVME and program VM_HSAVE_PA on the current CPU.
**/
EFI_STATUS
SvmEnable (
  IN  UINT64  HsavedPa,
  OUT UINT64  *SavedEfer
  )
{
  UINT64  Efer;
  UINT64  VmCr;
  UINT64  ReadBack;

  if (SavedEfer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if ((HsavedPa & 0xFFFu) != 0) {
    return EFI_INVALID_PARAMETER;
  }

  VmCr = AsmReadMsr64 (SVM_MSR_VM_CR);
  if ((VmCr & SVM_VM_CR_SVMDIS) != 0) {
    return EFI_UNSUPPORTED;
  }

  Efer = AsmReadMsr64 (SVM_MSR_EFER);
  *SavedEfer = Efer;

  if ((Efer & SVM_EFER_SVME) == 0) {
    AsmWriteMsr64 (SVM_MSR_EFER, Efer | SVM_EFER_SVME);
  }

  //
  // VM_HSAVE_PA must be programmed before the first VMRUN even though the
  // minimal test never takes an exit that needs the host segment caches: the
  // architectural requirement is a valid HSAVE page for every VMRUN.
  //
  AsmWriteMsr64 (SVM_MSR_VM_HSAVE_PA, HsavedPa);

  ReadBack = AsmReadMsr64 (SVM_MSR_EFER);
  if ((ReadBack & SVM_EFER_SVME) == 0) {
    //
    // EFER.SVME is hard-wired to zero when SVMDIS is latched, and some
    // firmware disables the write even with SVMDIS clear.  Do not pretend.
    //
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Restore the EFER the caller saved before SvmEnable.  Runs on the same CPU.
**/
EFI_STATUS
SvmDisable (
  IN UINT64  SavedEfer
  )
{
  AsmWriteMsr64 (SVM_MSR_EFER, SavedEfer);
  return EFI_SUCCESS;
}

#if SSE42HV_SVM_LAUNCH

/**
  Fill one flat segment record.  Base 0, limit 4 GiB, attribute from the
  caller.  Used for the six data/code segments of the minimal guest.
**/
STATIC
VOID
SvmFillFlatSegment (
  IN OUT SVM_SEGMENT  *Segment,
  IN     UINT16        Selector,
  IN     UINT16        Attributes
  )
{
  Segment->Selector = Selector;
  Segment->Attrib   = Attributes;
  Segment->Limit    = 0xFFFFFFFFu;
  Segment->Base     = 0;
}

/**
  Build the minimal flat 32-bit protected-mode guest and run it until HLT.
**/
EFI_STATUS
SvmRunMinimalLaunchTest (
  OUT SVM_LAUNCH_RESULT  *Result
  )
{
  EFI_STATUS  Status;
  VOID        *Block;
  UINTN       BlockPages;
  EFI_PHYSICAL_ADDRESS  MaxAddress;
  SVM_VMCB    *Vmcb;
  UINT8       *Code;
  UINT64      VmcbPa;
  UINT64      HsavedPa;
  UINT64      IopmPa;
  UINT64      MsrpmPa;
  UINT64      CodePa;
  UINT64      StackPa;
  UINT64      SavedEfer;
  UINT64      ExitCode;
  UINT32      Iteration;
  BOOLEAN     SvmEnabled;

  if (Result == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Result, sizeof (*Result));
  Result->Attempted = TRUE;
  Result->Status    = EFI_DEVICE_ERROR;

  Block      = NULL;
  BlockPages = SVM_TEST_TOTAL_PAGES;

  //
  // One contiguous, page-aligned, below-4-GiB block.  Below 4 GiB matters for
  // the guest: its 32-bit protected-mode CS base is zero, so RIP is a 32-bit
  // physical address.  It also keeps the IOPM/MSRPM physical addresses inside
  // the 36-bit maximum this CPU generation supports.
  //
  // AllocateMaxAddress takes the maximum as an in/out EFI_PHYSICAL_ADDRESS,
  // not as a VOID *: passing a pointer to a NULL VOID * would ask for address
  // 0 and fail.  Keep the value in its own variable.
  //
  MaxAddress = 0x00000000FFFFFFFFULL;
  BlockPages = SVM_TEST_TOTAL_PAGES;
  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiBootServicesData,
                  BlockPages,
                  &MaxAddress
                  );
  Block = (VOID *)(UINTN)MaxAddress;
  if (EFI_ERROR (Status) || Block == NULL || MaxAddress > 0xFFFFFFFFULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: launch test cannot allocate %u pages below 4 GiB: %r\n",
            (UINT32)BlockPages, Status));
    Result->Status = EFI_ERROR (Status) ? Status : EFI_OUT_OF_RESOURCES;
    return Result->Status;
  }
  ZeroMem (Block, BlockPages * EFI_PAGE_SIZE);

  Vmcb    = (SVM_VMCB *)Block;
  Code    = (UINT8 *)Block + (SVM_TEST_CODE_PAGE * EFI_PAGE_SIZE);

  VmcbPa    = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_VMCB_PAGE * EFI_PAGE_SIZE));
  HsavedPa  = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_HSAVE_PAGE * EFI_PAGE_SIZE));
  IopmPa    = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_IOPM_PAGE * EFI_PAGE_SIZE));
  MsrpmPa   = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_MSRPM_PAGE * EFI_PAGE_SIZE));
  CodePa    = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_CODE_PAGE * EFI_PAGE_SIZE));
  StackPa   = VmxHostVaToPa ((VOID *)((UINT8 *)Block + SVM_TEST_STACK_PAGE * EFI_PAGE_SIZE));
  Result->Status = EFI_DEVICE_ERROR;

  if (((VmcbPa | HsavedPa | IopmPa | MsrpmPa | CodePa | StackPa) & 0xFFFu) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: launch test got an unaligned physical address "
            "(vmcb=0x%Lx hsave=0x%Lx code=0x%Lx)\n",
            VmcbPa, HsavedPa, CodePa));
    gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)Block, BlockPages);
    return EFI_DEVICE_ERROR;
  }

  Code[0] = SVM_TEST_CODE_MOV_EAX;       // mov eax, imm32
  Code[1] = (UINT8)(SVM_TEST_CPUID_LEAF & 0xFF);
  Code[2] = (UINT8)((SVM_TEST_CPUID_LEAF >> 8) & 0xFF);
  Code[3] = (UINT8)((SVM_TEST_CPUID_LEAF >> 16) & 0xFF);
  Code[4] = (UINT8)((SVM_TEST_CPUID_LEAF >> 24) & 0xFF);
  Code[5] = SVM_TEST_CODE_CPUID;         // cpuid  (intercepted)
  Code[6] = SVM_TEST_CODE_CPUID_2;
  Code[7] = SVM_TEST_CODE_HLT;           // hlt    (intercepted)

  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  //
  // Intercepts: CPUID and HLT are the two observations the test reports.
  //
  // VMRUN is deliberately NOT intercepted.  Upstream Bochs used to reject a
  // VMCB whose VMRUN-intercept bit was clear - a requirement the APM does not
  // have (the bit only matters once a *guest* executes VMRUN).  Harness patch
  // 0010 removes it, so this VMCB is now APM-clean and the test proves the
  // harness matches the architecture: if the old check were still in place,
  // this launch would fail with EXITCODE 0xFFFFFFFF (VMEXIT_INVALID).
  //
  Vmcb->Control.Intercept = SVM_INTERCEPT_CPUID | SVM_INTERCEPT_HLT;
  Vmcb->Control.IopmBasePa  = IopmPa;
  Vmcb->Control.MsrpmBasePa = MsrpmPa;
  Vmcb->Control.GuestAsid   = 1;         // 0 is the host ASID and is illegal
  Vmcb->Control.TlbControl  = 0;
  Vmcb->Control.ExitCode    = SVM_EXIT_INVALID;

  SvmFillFlatSegment (&Vmcb->Save.Es, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Cs, 0x08, SVM_SEG_ATTR_CODE32);
  SvmFillFlatSegment (&Vmcb->Save.Ss, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Ds, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Fs, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Gs, 0x10, SVM_SEG_ATTR_DATA32);

  //
  // GDTR/IDTR are architecturally present but unused by this guest.  LDTR is
  // null; TR is a plausible busy 32-bit TSS record because VMRUN validates the
  // task register even when the guest never uses it.
  //
  Vmcb->Save.Gdtr.Selector = 0;
  Vmcb->Save.Gdtr.Attrib   = 0;
  Vmcb->Save.Gdtr.Limit    = 0;
  Vmcb->Save.Gdtr.Base     = 0;
  Vmcb->Save.Idtr.Selector = 0;
  Vmcb->Save.Idtr.Attrib   = 0;
  Vmcb->Save.Idtr.Limit    = 0;
  Vmcb->Save.Idtr.Base     = 0;
  Vmcb->Save.Ldtr.Selector = 0;
  Vmcb->Save.Ldtr.Attrib   = 0;
  Vmcb->Save.Ldtr.Limit    = 0;
  Vmcb->Save.Ldtr.Base     = 0;
  Vmcb->Save.Tr.Selector   = 0;
  Vmcb->Save.Tr.Attrib     = 0x008Bu;     // busy 32-bit TSS, P=1, DPL=0
  Vmcb->Save.Tr.Limit      = 0x0067u;
  Vmcb->Save.Tr.Base       = 0;

  Vmcb->Save.Cpl    = 0;
  Vmcb->Save.Cr0    = 0x00000011u;        // PE=1, ET=1, PG=0
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;      // guest EFER.SVME must be 1 for VMRUN
  Vmcb->Save.Rflags = 0x00000002u;        // IF=0: no interrupt can reach this guest
  Vmcb->Save.Rip    = CodePa & 0xFFFFFFFFu;
  Vmcb->Save.Rsp    = (StackPa + EFI_PAGE_SIZE) & 0xFFFFFFFFu;
  Vmcb->Save.Rax    = 0;                  // the guest's first instruction sets it
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;

  Status = SvmEnable (HsavedPa, &SavedEfer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: launch test cannot enable SVM: %r (VM_CR=0x%Lx)\n",
            Status, AsmReadMsr64 (SVM_MSR_VM_CR)));
    Result->Status = Status;
    gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)Block, BlockPages);
    return Status;
  }

  SvmEnabled = TRUE;
  Result->SavedEfer = SavedEfer;
  Result->SvmEnabled = TRUE;

  for (Iteration = 0; Iteration < 4; Iteration++) {
    //
    // The hardware writes EXITCODE; seed it with an impossible value so a
    // missing write is visible as SVM_EXIT_INVALID rather than as the previous
    // exit's code.
    //
    Vmcb->Control.ExitCode = SVM_EXIT_INVALID;
    MemoryFence ();
    AsmSvmVmrun (VmcbPa);
    MemoryFence ();

    ExitCode = Vmcb->Control.ExitCode;
    Result->ExitCount++;

    if (Iteration == 0) {
      Result->FirstExitCode      = ExitCode;
      Result->FirstExitRip       = Vmcb->Save.Rip;
      Result->GuestRaxAtFirstExit = Vmcb->Save.Rax;
    } else if (Iteration == 1) {
      Result->SecondExitCode = ExitCode;
      Result->SecondExitRip  = Vmcb->Save.Rip;
    }

    if (ExitCode == SVM_EXIT_CPUID) {
      //
      // SVM does not advance RIP and K8/K10 have no NRIP/decode assist: the
      // VMM must decode the instruction.  Phase 3 uses the real length
      // decoder here, through the guest's paging state (paging is off for this
      // guest, so that is a physical read), instead of the phase-1 hard-coded
      // "+2".  If the decoder ever disagreed with the architecture, the
      // second exit's RIP below would be wrong too - the check is independent.
      //
      SVM_DECODED_INSN  Insn;
      UINT8             Probe;
      UINT32            ProbePf;
      UINT64            ProbeFault;

      Probe    = 0;
      ProbePf  = 0;
      ProbeFault = 0;
      Result->ProbeStatus = SvmReadGuestLinear (
                              Vmcb, Vmcb->Save.Cs.Base + Vmcb->Save.Rip,
                              &Probe, 1, TRUE, &ProbePf, &ProbeFault);
      Result->ProbeByte = Probe;
      Result->DecodeStatus = SvmDecodeAtLinear (
                               Vmcb, Vmcb->Save.Cs.Base + Vmcb->Save.Rip,
                               &Insn);
      Result->DecodeLength = Insn.Length;
      Result->DecodeBytes[0] = Insn.Bytes[0];
      Result->DecodeBytes[1] = Insn.Bytes[1];
      Status = Result->DecodeStatus;
      if (EFI_ERROR (Status)) {
        Result->Status = Status;
        break;
      }
      Vmcb->Save.Rip += Insn.Length;
      continue;
    }

    if (ExitCode == SVM_EXIT_HLT) {
      break;
    }

    Result->UnexpectedExitCode = ExitCode;
    break;
  }

  if (SvmEnabled) {
    SvmDisable (SavedEfer);
    Result->SvmEnabled = FALSE;
  }

  gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)Block, BlockPages);

  if ((Result->FirstExitCode == SVM_EXIT_CPUID) &&
      (Result->SecondExitCode == SVM_EXIT_HLT)) {
    Result->Status = EFI_SUCCESS;
  } else {
    Result->Status = EFI_DEVICE_ERROR;
  }
  return Result->Status;
}

// ===========================================================================
// Phase 2: per-CPU VMCB/HSAVE, the exit trampoline, and M2.
// ===========================================================================

//
// The per-CPU context and the trampoline's recorded host RSP.  Both are
// image-relative arrays: a future launch from the relocated image copy finds
// them at the same offset, which is why only the *physical addresses* inside
// SVM_VCPU_PUBLISHED are published with VmxHostSyncScalar.
//
SVM_VCPU  gSvmVcpu[SVM_MAX_VCPU];
UINT64    gSvmVmrunRsp[SVM_MAX_VCPU];

//
// Results of the two-CPU proof, one slot per logical CPU, filled by the BSP run
// and by each AP's procedure.
//
STATIC SVM_M2_RESULT  mSvmAllResults[SVM_MAX_VCPU];

//
// Phase-3 evidence, same per-CPU shape as the M2 array above.
//
STATIC SVM_M3A_RESULT     mSvmM3aAllResults[SVM_MAX_VCPU];
STATIC SVM_INJECT_RESULT  mSvmInjectionAllResults[SVM_MAX_VCPU];

//
// externs into the VMX-side host services.  Declared here, as VmxHostVaToPa
// above is, so this backend can be read without the VMX type graph.
//
extern UINT64
VmxHostVaToPa (
  IN VOID  *Va
  );

extern EFI_STATUS
EFIAPI
VmxHostReadGuestPhysical (
  IN VOID    *Context,
  IN UINT64  PhysicalAddress,
  OUT VOID   *Buffer,
  IN UINTN   Length
  );

extern VOID
VmxHostSyncScalar (
  IN VOID   *Variable,
  IN UINTN  Size
  );

extern UINTN
VmxInitApicIdMap (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices
  );

extern UINTN
VmxGetCurrentCpuIndex (
  VOID
  );

STATIC_ASSERT (SVM_MAX_VCPU == SSE42HV_MAX_VCPU_EMITOR,
  "SVM_MAX_VCPU must match the emulator's per-CPU array (Emulator.h)");

/**
  Mirror this CPU's absolute physical addresses into the relocated image copy.
  A no-op while the copy does not exist yet, which is the normal case at driver
  entry: phase 3's ExitBootServices launch path must call it again after
  VmxHostPrepare.
**/
VOID
SvmPublishVcpu (
  IN UINTN  CpuIndex
  )
{
  if (CpuIndex >= SVM_MAX_VCPU) {
    return;
  }
  VmxHostSyncScalar (&gSvmVcpu[CpuIndex].Published, sizeof (SVM_VCPU_PUBLISHED));
}

/**
  Little-endian 32-bit store into the guest payload being built.
**/
STATIC
VOID
SvmPut32 (
  IN OUT UINT8   *Code,
  IN OUT UINTN   *Offset,
  IN     UINT32  Value
  )
{
  Code[(*Offset)++] = (UINT8)(Value & 0xFF);
  Code[(*Offset)++] = (UINT8)((Value >> 8) & 0xFF);
  Code[(*Offset)++] = (UINT8)((Value >> 16) & 0xFF);
  Code[(*Offset)++] = (UINT8)((Value >> 24) & 0xFF);
}

/**
  Build the M2 guest: register-form POPCNT and CRC32 (the two instructions a K8
  does not have), each followed by a native store of the result into the
  guest's own data page, then a branch-free self-check and HLT.

  Register forms are deliberate: the emulator's memory-operand path resolves
  the guest's paging state through the VMX adapter, and the SVM backend does not
  have that adapter yet (phase 3).  A register-form instruction exercises the
  decoder, the operand fetch, the computation and the result write-back without
  needing it - and proves the part of the product this milestone is about.
**/
STATIC
VOID
SvmM2BuildGuest (
  IN SVM_VCPU  *Vcpu
  )
{
  UINT8   *Code;
  UINTN   i;
  UINT32  DataPa;

  Code   = Vcpu->Code;
  DataPa = (UINT32)Vcpu->Published.DataPhysical;
  ZeroMem (Vcpu->Data, EFI_PAGE_SIZE);
  ZeroMem (Code, EFI_PAGE_SIZE);
  i = 0;

  //
  // mov ecx, SVM_M2_POPCNT_SOURCE
  // popcnt eax, ecx                     F3 0F B8 C1   -> #UD on this CPU
  // mov [Data + RESULT0], eax           A3 disp32
  //
  Code[i++] = 0xB9;
  SvmPut32 (Code, &i, (UINT32)SVM_M2_POPCNT_SOURCE);
  Code[i++] = 0xF3;
  Code[i++] = 0x0F;
  Code[i++] = 0xB8;
  Code[i++] = 0xC1;
  Code[i++] = 0xA3;
  SvmPut32 (Code, &i, DataPa + SVM_M2_DATA_RESULT0);

  //
  // mov eax, SVM_M2_CRC32_SEED
  // mov edx, SVM_M2_CRC32_DATA
  // crc32 eax, edx                      F2 0F 38 F1 C2 -> #UD on this CPU
  // mov [Data + RESULT1], eax           A3 disp32
  //
  Code[i++] = 0xB8;
  SvmPut32 (Code, &i, (UINT32)SVM_M2_CRC32_SEED);
  Code[i++] = 0xBA;
  SvmPut32 (Code, &i, (UINT32)SVM_M2_CRC32_DATA);
  Code[i++] = 0xF2;
  Code[i++] = 0x0F;
  Code[i++] = 0x38;
  Code[i++] = 0xF1;
  Code[i++] = 0xC2;
  Code[i++] = 0xA3;
  SvmPut32 (Code, &i, DataPa + SVM_M2_DATA_RESULT1);

  //
  // The guest checks its own results against the architectural values and
  // stores a 1 verdict, without a branch (so a wrong result is a value, never a
  // wild jump):
  //
  //   mov ecx, [Data + RESULT0]
  //   cmp ecx, SVM_M2_POPCNT_EXPECTED
  //   sete al
  //   movzx eax, al
  //   mov ecx, [Data + RESULT1]
  //   cmp ecx, SVM_M2_CRC32_EXPECTED
  //   sete dl
  //   movzx edx, dl
  //   and eax, edx
  //   mov [Data + VERDICT], eax
  //   hlt
  //
  Code[i++] = 0x8B;
  Code[i++] = 0x0D;
  SvmPut32 (Code, &i, DataPa + SVM_M2_DATA_RESULT0);
  Code[i++] = 0x81;
  Code[i++] = 0xF9;
  SvmPut32 (Code, &i, (UINT32)SVM_M2_POPCNT_EXPECTED);
  Code[i++] = 0x0F;
  Code[i++] = 0x94;
  Code[i++] = 0xC0;
  Code[i++] = 0x0F;
  Code[i++] = 0xB6;
  Code[i++] = 0xC0;
  Code[i++] = 0x8B;
  Code[i++] = 0x0D;
  SvmPut32 (Code, &i, DataPa + SVM_M2_DATA_RESULT1);
  Code[i++] = 0x81;
  Code[i++] = 0xF9;
  SvmPut32 (Code, &i, (UINT32)SVM_M2_CRC32_EXPECTED);
  Code[i++] = 0x0F;
  Code[i++] = 0x94;
  Code[i++] = 0xC2;
  Code[i++] = 0x0F;
  Code[i++] = 0xB6;
  Code[i++] = 0xD2;
  Code[i++] = 0x21;
  Code[i++] = 0xD0;
  Code[i++] = 0xA3;
  SvmPut32 (Code, &i, DataPa + SVM_M2_DATA_VERDICT);

  Code[i++] = 0xF4;                     // hlt (intercepted: ends the run)

  STATIC_ASSERT (sizeof (SVM_VCPU_PUBLISHED) == 0x38,
    "SVM_VCPU_PUBLISHED is published as one scalar block; keep it packed and sized");
}

/**
  Fill one CPU's VMCB for the M2 guest: flat 32-bit protected mode, paging off,
  interrupts off, only HLT and the #UD exception vector intercepted.

  The VMRUN intercept bit is deliberately left CLEAR: harness patch 0010 removed
  Bochs's non-architectural requirement for it, so this VMCB is now exactly what
  the APM allows (the bit only matters once a *guest* executes VMRUN).
**/
STATIC
VOID
SvmM2FillVmcb (
  IN SVM_VCPU  *Vcpu
  )
{
  SVM_VMCB  *Vmcb;

  Vmcb = Vcpu->Vmcb;
  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept           = SVM_INTERCEPT_HLT | SVM_INTERCEPT_SHUTDOWN;
  Vmcb->Control.InterceptExceptions = BIT6;      // vector 6 = #UD
  Vmcb->Control.IopmBasePa          = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa         = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid           = Vcpu->Published.CpuIndex + 1;  // 0 = host
  Vmcb->Control.TlbControl          = 0;
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmFillFlatSegment (&Vmcb->Save.Es, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Cs, 0x08, SVM_SEG_ATTR_CODE32);
  SvmFillFlatSegment (&Vmcb->Save.Ss, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Ds, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Fs, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Gs, 0x10, SVM_SEG_ATTR_DATA32);

  Vmcb->Save.Tr.Attrib = 0x008Bu;                // busy 32-bit TSS
  Vmcb->Save.Tr.Limit  = 0x0067u;
  Vmcb->Save.Cpl       = 0;
  Vmcb->Save.Cr0       = 0x00000011u;            // PE=1, ET=1, PG=0
  Vmcb->Save.Cr3       = 0;
  Vmcb->Save.Cr4       = 0;
  Vmcb->Save.Efer      = SVM_EFER_SVME;          // required in a guest VMCB
  Vmcb->Save.Rflags    = 0x00000002u;            // IF=0
  Vmcb->Save.Rip       = Vcpu->Published.CodePhysical;
  Vmcb->Save.Rsp       = (Vcpu->Published.CodePhysical +
                          (SVM_VCPU_STACK_PAGE - SVM_VCPU_CODE_PAGE) * EFI_PAGE_SIZE +
                          EFI_PAGE_SIZE);
  Vmcb->Save.Rax       = 0;
  Vmcb->Save.Dr6       = 0xFFFF0FF0u;
  Vmcb->Save.Dr7       = 0x00000400u;
}

/**
  Give this CPU its own VMCB, HSAVE, IOPM and MSRPM pages plus the guest
  payload, and publish the physical addresses.  Idempotent: a second call on the
  same CPU reuses the block.

  Runtime-typed pages on purpose: they survive ExitBootServices, which is what a
  later phase's deferred launch needs, and the address a guest's #VMEXIT returns
  to must not be recycled underneath it.
**/
STATIC
EFI_STATUS
SvmVcpuPrepare (
  IN UINTN  CpuIndex
  )
{
  SVM_VCPU              *Vcpu;
  EFI_PHYSICAL_ADDRESS  MaxAddress;
  EFI_STATUS            Status;
  UINTN                 Pages;
  UINT64                BlockPa;

  if (CpuIndex >= SVM_MAX_VCPU) {
    return EFI_UNSUPPORTED;
  }

  Vcpu = &gSvmVcpu[CpuIndex];
  if (Vcpu->Block != NULL) {
    return EFI_SUCCESS;
  }

  Pages      = SVM_VCPU_BLOCK_PAGES;
  MaxAddress = 0x00000000FFFFFFFFULL;
  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiRuntimeServicesData,
                  Pages,
                  &MaxAddress
                  );
  if (EFI_ERROR (Status) ||
      (MaxAddress + (UINT64)Pages * EFI_PAGE_SIZE) > 0x100000000ULL) {
    if (!EFI_ERROR (Status)) {
      gBS->FreePages (MaxAddress, Pages);
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: CPU%lu cannot allocate %u pages below 4 GiB: %r\n",
            (UINT64)CpuIndex, (UINT32)Pages, Status));
    return EFI_OUT_OF_RESOURCES;
  }

  Vcpu->Block = (VOID *)(UINTN)MaxAddress;
  ZeroMem (Vcpu->Block, (UINTN)Pages * EFI_PAGE_SIZE);

  Vcpu->Vmcb   = (SVM_VMCB *)((UINT8 *)Vcpu->Block + SVM_VCPU_VMCB_PAGE  * EFI_PAGE_SIZE);
  Vcpu->Hsaved = (UINT8 *)Vcpu->Block + SVM_VCPU_HSAVE_PAGE * EFI_PAGE_SIZE;
  Vcpu->Code   = (UINT8 *)Vcpu->Block + SVM_VCPU_CODE_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Data   = (UINT8 *)Vcpu->Block + SVM_VCPU_DATA_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Idt    = (UINT8 *)Vcpu->Block + SVM_VCPU_IDT_PAGE   * EFI_PAGE_SIZE;
  Vcpu->Decoy  = (UINT8 *)Vcpu->Block + SVM_VCPU_DECOY_PAGE * EFI_PAGE_SIZE;

  BlockPa = VmxHostVaToPa (Vcpu->Block);
  Vcpu->BlockPhysical          = BlockPa;
  Vcpu->Published.VmcbPhysical   = BlockPa + SVM_VCPU_VMCB_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Published.HsavedPhysical = BlockPa + SVM_VCPU_HSAVE_PAGE * EFI_PAGE_SIZE;
  Vcpu->Published.IopmPhysical   = BlockPa + SVM_VCPU_IOPM_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Published.MsrpmPhysical  = BlockPa + SVM_VCPU_MSRPM_PAGE * EFI_PAGE_SIZE;
  Vcpu->Published.CodePhysical   = BlockPa + SVM_VCPU_CODE_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Published.DataPhysical   = BlockPa + SVM_VCPU_DATA_PAGE  * EFI_PAGE_SIZE;
  Vcpu->Published.CpuIndex       = (UINT32)CpuIndex;
  Vcpu->Published.Active         = 1;

  if (((Vcpu->Published.VmcbPhysical | Vcpu->Published.HsavedPhysical |
        Vcpu->Published.IopmPhysical | Vcpu->Published.MsrpmPhysical |
        Vcpu->Published.CodePhysical | Vcpu->Published.DataPhysical) & 0xFFFu) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: CPU%lu context is not page aligned "
            "(vmcb=0x%Lx hsave=0x%Lx code=0x%Lx)\n",
            (UINT64)CpuIndex, Vcpu->Published.VmcbPhysical,
            Vcpu->Published.HsavedPhysical, Vcpu->Published.CodePhysical));
    return EFI_DEVICE_ERROR;
  }

  //
  // Publish the absolute physical addresses.  Before VmxHostPrepare has built
  // the relocated image copy this is a no-op; phase 3 calls SvmPublishVcpu()
  // again after it, and the copy then holds the same six addresses.
  //
  SvmPublishVcpu (CpuIndex);
  return EFI_SUCCESS;
}

/**
  Write the software guest state back into the VMCB save area.  VMRUN reads
  RAX/RSP/RIP/RFLAGS from there, not from the registers, so this is what carries
  an emulated instruction's result (and the advanced RIP) into the guest.
**/
STATIC
VOID
SvmWriteBackGuest (
  IN SVM_VMCB              *Vmcb,
  IN CONST GUEST_CPU_STATE  *Guest
  )
{
  Vmcb->Save.Rax    = Guest->Rax;
  Vmcb->Save.Rsp    = Guest->OrigRsp;
  Vmcb->Save.Rip    = Guest->OrigRip;
  Vmcb->Save.Rflags = Guest->OrigRflags;
}

// ===========================================================================
// Phase 3: backend-supplied paging state, guest-linear access, and EVENTINJ.
// ===========================================================================

/**
  Read the guest paging state out of the VMCB save area.

  This is the value the emulator consumes.  It is a plain structure, not a
  pointer into the backend: EmulatorGetPagingState() calls the registered
  provider and never learns that a VMCB produced it.
**/
STATIC
VOID
SvmPagingStateFromVmcb (
  IN  SVM_VMCB           *Vmcb,
  OUT GUEST_PAGING_STATE *State
  )
{
  ZeroMem (State, sizeof (*State));
  State->Cr0  = Vmcb->Save.Cr0;
  State->Cr3  = Vmcb->Save.Cr3;
  State->Cr4  = Vmcb->Save.Cr4;
  State->Efer = Vmcb->Save.Efer;
  State->Cpl  = (UINT8)(Vmcb->Save.Cpl & 3);
  //
  // K8/K10 expose a 36-bit guest physical-address width; the walker's reserved
  // bit checks must use the same limit the hardware does.
  //
  State->PhysicalAddressBits = 36;
}

STATIC
EFI_STATUS
EFIAPI
SvmGetGuestPagingState (
  IN  VOID               *Context,
  OUT GUEST_PAGING_STATE *State
  )
{
  SVM_VCPU  *Vcpu;

  Vcpu = (SVM_VCPU *)Context;
  if ((Vcpu == NULL) || (Vcpu->Vmcb == NULL) || (State == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  SvmPagingStateFromVmcb (Vcpu->Vmcb, State);
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
SvmGuestIs64Bit (
  IN CONST SVM_VMCB  *Vmcb
  )
{
  return (BOOLEAN)((Vmcb->Save.Cs.Attrib & 0x0200u) != 0);
}

/**
  Read guest linear memory through the guest's own page tables.

  This is the one path the dispatcher and the decoder use to touch guest
  memory.  It is not VmxHostReadGuestPhysical: that helper only moves bytes at a
  *physical* address.  Here the CPU's own translation rules apply (CR0.PG,
  CR4.PAE, EFER.LMA, CPL, NX), and a failure comes back as the architectural
  fault (EFI_NO_MAPPING with the page-fault error code and the faulting linear
  address) so the caller can inject it.

  Paging off (CR0.PG=0) is handled here rather than in the shared walker: the
  walker implements IA-32e and legacy PAE, and the phase-1 guest runs with
  paging off, where linear == physical by definition.
**/
STATIC
EFI_STATUS
SvmReadGuestLinear (
  IN  SVM_VMCB  *Vmcb,
  IN  UINT64     LinearAddress,
  OUT VOID      *Buffer,
  IN  UINTN      Length,
  IN  BOOLEAN    Execute,
  OUT UINT32    *PfError,
  OUT UINT64    *FaultLinear
  )
{
  GUEST_PAGING_STATE  State;
  EFI_STATUS          Status;
  UINT32              LocalPf;
  UINT64              LocalFault;
  UINT64              Linear;

  if ((Vmcb == NULL) || (Buffer == NULL) || (Length == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  Linear = SvmGuestIs64Bit (Vmcb) ? LinearAddress : (LinearAddress & 0xFFFFFFFFULL);

  //
  // CR0.PG is bit 31, not bit 0 (bit 0 is PE, which every protected-mode guest
  // sets): testing the wrong bit here made the phase-1 launch test's fetch go
  // through the paging walker with CR4.PAE=0, which is EFI_UNSUPPORTED.
  //
  if ((Vmcb->Save.Cr0 & BIT31) == 0) {
    //
    // Paging off: the linear address *is* the physical address.  A 32-bit
    // guest cannot name anything above 4 GiB, and a range that wraps is not a
    // translation failure but an invalid address (#GP, not #PF).
    //
    if ((Length - 1 > ~(UINT64)0 - Linear) ||
        (!SvmGuestIs64Bit (Vmcb) && (Length - 1 > 0xFFFFFFFFULL - Linear))) {
      if (PfError != NULL) {
        *PfError = 0;
      }
      if (FaultLinear != NULL) {
        *FaultLinear = Linear;
      }
      return EFI_INVALID_PARAMETER;
    }
    return VmxHostReadGuestPhysical (NULL, Linear, Buffer, Length);
  }
  if (Length - 1 > ~(UINT64)0 - Linear) {
    return EFI_INVALID_PARAMETER;
  }

  SvmPagingStateFromVmcb (Vmcb, &State);
  LocalPf    = 0;
  LocalFault = Linear;
  if (Execute) {
    Status = GuestMemoryFetchLinearEx (&State, Linear, Buffer, Length,
               VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64,
               NULL, &LocalPf, &LocalFault);
  } else {
    Status = GuestMemoryReadLinearEx (&State, Linear, Buffer, Length,
               VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64,
               NULL, &LocalPf, &LocalFault);
  }
  if (PfError != NULL) {
    *PfError = LocalPf;
  }
  if (FaultLinear != NULL) {
    *FaultLinear = LocalFault;
  }
  return Status;
}

//
// The decoder fetches one byte at a time through the guest's page tables.
// Deliberately *not* a 4 KiB page cache: this runs on APs whose stack is the
// MP protocol's PcdCpuApStackSize (4 KiB), and a page-sized local frame
// overflowed it.  An intercept is a rare event; up to 15 walks is affordable
// (and the M3a control run makes the cost visible only in the test).
//
typedef struct {
  SVM_VMCB  *Vmcb;
} SVM_DECODE_FETCH_CONTEXT;

STATIC
EFI_STATUS
EFIAPI
SvmDecodeFetchByte (
  IN  VOID    *Context,
  IN  UINT64   LinearAddress,
  OUT UINT8   *Byte
  )
{
  SVM_DECODE_FETCH_CONTEXT  *Fetch;

  Fetch = (SVM_DECODE_FETCH_CONTEXT *)Context;
  if ((Fetch == NULL) || (Fetch->Vmcb == NULL) || (Byte == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  return SvmReadGuestLinear (Fetch->Vmcb, LinearAddress, Byte, 1, TRUE,
                             NULL, NULL);
}

/**
  Decode the length of an instruction at a guest linear address, through the
  guest's own paging.  Returns EFI_UNSUPPORTED for an encoding outside the
  decoder's scope; the caller must then stop the run rather than advance RIP.
**/
STATIC
EFI_STATUS
SvmDecodeAtLinear (
  IN  SVM_VMCB            *Vmcb,
  IN  UINT64               LinearAddress,
  OUT SVM_DECODED_INSN    *Insn
  )
{
  SVM_DECODE_FETCH_CONTEXT  Fetch;
  UINT8                     Mode;

  if ((Vmcb == NULL) || (Insn == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (&Fetch, sizeof (Fetch));
  Fetch.Vmcb = Vmcb;

  if (SvmGuestIs64Bit (Vmcb)) {
    Mode = X86_DECODE_MODE_64;
  } else if ((Vmcb->Save.Cs.Attrib & 0x0400u) != 0) {
    Mode = X86_DECODE_MODE_32;
  } else {
    Mode = X86_DECODE_MODE_16;
  }
  return SvmDecodeInstructionLength (Mode, SvmDecodeFetchByte, &Fetch,
                                      LinearAddress, Insn);
}

/**
  Program VMCB.EVENTINJ for the next VMRUN.

  Type 3 is a hardware exception (APM Vol. 2 15.24: 0=external interrupt,
  2=NMI, 3=hardware exception, 4=software interrupt).  Bit 11 says the error
  code in EVENTINJ.ERRORCODE is pushed; #UD, #DE, #BP etc. have none, #PF/#GP
  do.  Bit 31 is VALID.
**/
STATIC
VOID
SvmInjectEvent (
  IN OUT SVM_VMCB  *Vmcb,
  IN     UINT8      Vector,
  IN     UINT32     ErrorCode,
  IN     BOOLEAN    PushErrorCode
  )
{
  Vmcb->Control.EventInj = (UINT32)Vector |
                           ((UINT32)3u << 8) |
                           (PushErrorCode ? BIT11 : 0) |
                           BIT31;
  Vmcb->Control.EventInjErrorCode = ErrorCode;
}

STATIC
BOOLEAN
SvmGuestHasIdt (
  IN CONST SVM_VMCB  *Vmcb
  )
{
  //
  // A guest with no IDT must not receive an injected event: delivering it
  // would raise #GP/#DF in the guest for a reason the guest did not cause.
  // Stop and name the instruction instead (the phase-2 behaviour).
  //
  return (BOOLEAN)((Vmcb->Save.Idtr.Limit >= 7) && (Vmcb->Save.Idtr.Base != 0));
}

//
// What the dispatcher records per CPU for the currently running test.  The
// phase-2 M2 evidence and the phase-3 M3a/injection records are all read out of
// this one structure, so the dispatcher does not need a per-test mode.
//
typedef struct {
  UINT32      Exits;
  UINT32      UdExits;
  UINT32      HltExits;
  UINT32      OtherExits;
  UINT32      Emulated;
  UINT32      Injected;
  UINT64      FirstUdRip;
  UINT64      SecondUdRip;
  UINT64      OtherExitCode;
  UINT64      LastUdRip;
  BOOLEAN     Faulted;
  UINT64      FaultVector;
  UINT64      FaultCr2;
  EFI_STATUS  Status;
} SVM_EXIT_STATS;

STATIC SVM_EXIT_STATS  mSvmExitStats[SVM_MAX_VCPU];


/**
  Fetch the intercepted instruction's bytes and hand them to the product's own
  EmulatorEmulateStream().  The emulator is not modified and does not know which
  backend called it: the SVM side supplies the bytes and the spilled guest
  state, exactly as the VMX side supplies them through its page walker.

  The fetch goes through the *guest's* page tables (phase 3).  In M2/M1 that is
  a no-op in practice - paging is off and CS.base + RIP is already a physical
  address - but it is the same code path M3a needs, so the two cannot diverge.
**/
STATIC
EFI_STATUS
SvmEmulateAtRip (
  IN OUT SVM_VMCB        *Vmcb,
  IN OUT GUEST_CPU_STATE  *Guest,
  OUT    UINT32          *PfError,
  OUT    UINT64          *FaultLinear
  )
{
  UINT8                     Bytes[16];
  UINT64                    Linear;
  UINTN                     i;
  EFI_STATUS                Status;
  GUEST_CPU_STATE          *Current;
  SVM_DECODE_FETCH_CONTEXT  Fetch;
  UINT32                    Pf;
  UINT64                    Fault;

  //
  // Decoder mode from the guest's CS attributes: L (bit 13) = long mode,
  // D (bit 14) = 32-bit protected mode, neither = 16-bit.
  //
  if ((Vmcb->Save.Cs.Attrib & 0x0200u) != 0) {
    EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  } else if ((Vmcb->Save.Cs.Attrib & 0x0400u) != 0) {
    EmulatorSetDecodeMode (X86_DECODE_MODE_32);
  } else {
    EmulatorSetDecodeMode (X86_DECODE_MODE_16);
  }

  Linear = Vmcb->Save.Cs.Base + Guest->OrigRip;
  if (!SvmGuestIs64Bit (Vmcb)) {
    Linear &= 0xFFFFFFFFULL;
  }

  ZeroMem (Bytes, sizeof (Bytes));
  ZeroMem (&Fetch, sizeof (Fetch));
  Fetch.Vmcb = Vmcb;

  //
  // Byte 0 decides whether there is anything to decode at all; its failure is
  // the architectural fault (a #PF/#GP the guest must see), so it is fetched
  // with the fault information kept.
  //
  Pf    = 0;
  Fault = Linear;
  Status = SvmReadGuestLinear (Vmcb, Linear, &Bytes[0], 1, TRUE, &Pf, &Fault);
  if (EFI_ERROR (Status)) {
    if (PfError != NULL) {
      *PfError = Pf;
    }
    if (FaultLinear != NULL) {
      *FaultLinear = Fault;
    }
    return Status;
  }

  for (i = 1; i < 15; i++) {
    Status = SvmDecodeFetchByte (&Fetch, Linear + i, &Bytes[i]);
    if (EFI_ERROR (Status)) {
      //
      // A short fetch after the first byte is acceptable: the decoder
      // zero-pads and rejects an instruction longer than the bytes we have.
      //
      break;
    }
  }

  //
  // The emulator works on gGuestCurrent; on this CPU that must be the slot the
  // trampoline spilled into.  A mismatch would emulate against another CPU's
  // registers, so it is a hard failure, not a warning.
  //
  Current = VmxGetCurrentGuestState ();
  if (Current != Guest) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: guest state slot mismatch at RIP=0x%Lx "
            "(trampoline=0x%Lx emulator=0x%Lx)\n",
            Guest->OrigRip, (UINT64)(UINTN)Guest, (UINT64)(UINTN)Current));
    return EFI_DEVICE_ERROR;
  }

  return EmulatorEmulateStream (Bytes, sizeof (Bytes));
}

/**
  One #VMEXIT.  Called by the trampoline with the guest's GPR/XMM file already
  spilled.  Returns 0 to resume the guest, non-zero to stop the run.

  The #UD path is the product path: hand the bytes to the emulator, write the
  result back and resume.  When the emulator does not own the instruction (or
  the instruction itself faulted), phase 3 delivers the architectural event to
  the guest through VMCB.EVENTINJ instead of stopping the run - but only when
  the guest has an IDT.  A guest with no IDT is still stopped and named, because
  injecting into it would raise a fault it never caused.
**/
UINTN
EFIAPI
SvmExitDispatch (
  IN UINT64  VmcbVirtual,
  IN VOID    *GuestState,
  IN UINTN   CpuIndex
  )
{
  SVM_VMCB         *Vmcb;
  GUEST_CPU_STATE  *Guest;
  SVM_EXIT_STATS   *Stats;
  UINT64            ExitCode;
  UINT32            PfError;
  UINT64            FaultLinear;
  UINT64            Cr2;
  UINT8             Vector;
  UINT32            ErrorCode;
  EFI_STATUS        Status;

  if ((VmcbVirtual == 0) || (GuestState == NULL) || (CpuIndex >= SVM_MAX_VCPU)) {
    return 1;
  }

  Vmcb     = (SVM_VMCB *)(UINTN)VmcbVirtual;
  Guest    = (GUEST_CPU_STATE *)GuestState;
  Stats    = &mSvmExitStats[CpuIndex];
  ExitCode = Vmcb->Control.ExitCode;
  Stats->Exits++;

  //
  // An injected event is consumed by the VMRUN that follows this call.  Clear
  // the field first: real hardware is not required to clear VALID for software,
  // and a stale event must never be delivered on a later entry.
  //
  Vmcb->Control.EventInj          = 0;
  Vmcb->Control.EventInjErrorCode = 0;

  if (ExitCode == SVM_EXIT_HLT) {
    Stats->HltExits++;
    SvmWriteBackGuest (Vmcb, Guest);
    return 1;
  }

  if (ExitCode == (UINT64)(SVM_EXIT_EXCEPTION_BASE + 6)) {
    //
    // The guest executed an instruction this CPU does not implement: #UD.
    //
    Stats->UdExits++;
    Stats->LastUdRip = Guest->OrigRip;
    if (Stats->UdExits == 1) {
      Stats->FirstUdRip = Guest->OrigRip;
    } else if (Stats->UdExits == 2) {
      Stats->SecondUdRip = Guest->OrigRip;
    }

    PfError     = 0;
    FaultLinear = Guest->OrigRip;
    Status      = SvmEmulateAtRip (Vmcb, Guest, &PfError, &FaultLinear);
    if (!EFI_ERROR (Status)) {
      Stats->Emulated++;
      SvmWriteBackGuest (Vmcb, Guest);
      return 0;
    }

    //
    // Decide which event the guest sees.  A pending fault recorded by the
    // emulator wins (the instruction was emulatable but its operand faulted);
    // otherwise the architectural answer to an unemulated instruction is the
    // original #UD, and an unreadable first byte is the fetch's own #PF/#GP.
    //
    Vector    = 6;
    ErrorCode = 0;
    Cr2       = 0;
    if (EmulatorGetPendingFault (&Vector, &ErrorCode, &Cr2)) {
      EmulatorClearPendingFault ();
    } else if (Status == EFI_NO_MAPPING) {
      Vector    = 14;
      ErrorCode = PfError;
      Cr2       = FaultLinear;
    } else if (Status == EFI_INVALID_PARAMETER) {
      Vector    = 13;
      ErrorCode = 0;
      Cr2       = 0;
    }
    if (Vector == 14) {
      Vmcb->Save.Cr2 = Cr2;
    }

    if (SvmGuestHasIdt (Vmcb)) {
      SvmInjectEvent (Vmcb, Vector, ErrorCode,
                      (BOOLEAN)((Vector == 14) || (Vector == 13)));
      Stats->Injected++;
      Stats->Faulted     = TRUE;
      Stats->FaultVector = Vector;
      Stats->FaultCr2    = Cr2;
      SvmWriteBackGuest (Vmcb, Guest);
      return 0;
    }

    Stats->Status = Status;
    if (Status != EFI_UNSUPPORTED) {
      Stats->Faulted     = TRUE;
      Stats->FaultVector = Vector;
      Stats->FaultCr2    = Cr2;
    }
    SvmWriteBackGuest (Vmcb, Guest);
    return 1;
  }

  Stats->OtherExits++;
  if (Stats->OtherExits == 1) {
    Stats->OtherExitCode = ExitCode;
  }
  SvmWriteBackGuest (Vmcb, Guest);
  return 1;
}

/**
  Run the M2 guest on the calling CPU.
**/
EFI_STATUS
SvmRunEmulationTest (
  OUT SVM_M2_RESULT  *Result
  )
{
  SVM_VCPU         *Vcpu;
  SVM_VMCB         *Vmcb;
  GUEST_CPU_STATE  *Guest;
  UINTN             CpuIndex;
  UINT64            SavedEfer;
  EFI_STATUS        Status;
  UINT64            HsavedRip;
  UINT64            HsavedRsp;
  UINT64            HsavedRax;

  if (Result == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Result, sizeof (*Result));
  Result->Attempted = TRUE;
  Result->Status    = EFI_DEVICE_ERROR;

  CpuIndex = VmxGetCurrentCpuIndex ();
  Result->CpuIndex = (UINT32)CpuIndex;
  if (CpuIndex >= SVM_MAX_VCPU) {
    Result->Status = EFI_UNSUPPORTED;
    return Result->Status;
  }

  Status = SvmVcpuPrepare (CpuIndex);
  if (EFI_ERROR (Status)) {
    Result->Status = Status;
    return Status;
  }

  Vcpu  = &gSvmVcpu[CpuIndex];
  Vmcb  = Vcpu->Vmcb;
  Guest = &gGuest[CpuIndex];

  ZeroMem (&mSvmExitStats[CpuIndex], sizeof (SVM_EXIT_STATS));
  SvmM2BuildGuest (Vcpu);
  SvmM2FillVmcb (Vcpu);
  ZeroMem (Guest, sizeof (*Guest));

  Result->VmcbPhysical   = Vcpu->Published.VmcbPhysical;
  Result->HsavedPhysical = Vcpu->Published.HsavedPhysical;

  Status = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: CPU%lu cannot enable SVM for M2: %r (VM_CR=0x%Lx)\n",
            (UINT64)CpuIndex, Status, AsmReadMsr64 (SVM_MSR_VM_CR)));
    Result->Status = Status;
    return Status;
  }

  (VOID)AsmSvmRunLoop (Vcpu->Published.VmcbPhysical, Vmcb, Guest, CpuIndex);

  SvmDisable (SavedEfer);

  //
  // What the guest itself read back from its own memory: the architectural
  // answer, not the host's assumption about it.
  //
  Result->GuestPopcnt  = *(volatile UINT32 *)(Vcpu->Data + SVM_M2_DATA_RESULT0);
  Result->GuestCrc32   = *(volatile UINT32 *)(Vcpu->Data + SVM_M2_DATA_RESULT1);
  Result->GuestVerdict = *(volatile UINT32 *)(Vcpu->Data + SVM_M2_DATA_VERDICT);

  //
  // What the CPU wrote into the HSAVE page at the VMRUN.  Three fields are
  // exact and comparable:
  //   RIP  -> the instruction after the trampoline's `vmrun`
  //   RSP  -> the host RSP the trampoline recorded at that same moment
  //   RAX  -> the VMCB physical address VMRUN was given
  // A driver that programmed the wrong page, or a CPU that did not write it,
  // fails these; nothing else in this milestone checks the host round trip.
  //
  HsavedRip = *(volatile UINT64 *)(Vcpu->Hsaved + SVM_VMCB_SAVE_RIP);
  HsavedRsp = *(volatile UINT64 *)(Vcpu->Hsaved + SVM_VMCB_SAVE_RSP);
  HsavedRax = *(volatile UINT64 *)(Vcpu->Hsaved + SVM_VMCB_SAVE_RAX);
  Result->HsavedRip = HsavedRip;
  Result->HsavedRsp = HsavedRsp;
  Result->HsavedRax = HsavedRax;
  Result->HsavedRipMatches = (BOOLEAN)(HsavedRip == (UINT64)(UINTN)AsmSvmVmrunReturnPc);
  Result->HsavedRspMatches = (BOOLEAN)(HsavedRsp == gSvmVmrunRsp[CpuIndex]);
  Result->HsavedRaxMatches = (BOOLEAN)(HsavedRax == Vcpu->Published.VmcbPhysical);

  //
  // The dispatcher's record of the run.
  //
  Result->Exits      = mSvmExitStats[CpuIndex].Exits;
  Result->UdExits    = mSvmExitStats[CpuIndex].UdExits;
  Result->HltExits   = mSvmExitStats[CpuIndex].HltExits;
  Result->OtherExits = mSvmExitStats[CpuIndex].OtherExits;
  Result->Emulated   = mSvmExitStats[CpuIndex].Emulated;
  Result->FirstUdExitCode  = (Result->UdExits >= 1) ? (SVM_EXIT_EXCEPTION_BASE + 6) : 0;
  Result->FirstUdRip       = mSvmExitStats[CpuIndex].FirstUdRip;
  Result->SecondUdExitCode = (Result->UdExits >= 2) ? (SVM_EXIT_EXCEPTION_BASE + 6) : 0;
  Result->SecondUdRip      = mSvmExitStats[CpuIndex].SecondUdRip;
  Result->OtherExitCode    = mSvmExitStats[CpuIndex].OtherExitCode;
  Result->Status           = mSvmExitStats[CpuIndex].Status;

  if ((Result->UdExits == 2) && (Result->HltExits == 1) &&
      (Result->OtherExits == 0) && (Result->Emulated == 2) &&
      (Result->GuestPopcnt == SVM_M2_POPCNT_EXPECTED) &&
      (Result->GuestCrc32 == SVM_M2_CRC32_EXPECTED) &&
      (Result->GuestVerdict == 1) &&
      Result->HsavedRipMatches && Result->HsavedRspMatches &&
      Result->HsavedRaxMatches) {
    Result->Status = EFI_SUCCESS;
  } else if (!EFI_ERROR (Result->Status)) {
    Result->Status = EFI_DEVICE_ERROR;
  }

  return Result->Status;
}

/**
  AP procedure for the two-CPU proof: run M2 on this AP with its own VMCB and
  HSAVE page.

  Only M2 runs here.  M3a and EVENTINJ run on the BSP in DxeMain: this harness
  ignores a second SIPI issued to an AP that is no longer parked (Bochs logs
  "was not halted at that time"), so a second StartupThisAP round never reaches
  the AP; and keeping those tests out of the AP procedure means a guest fault
  in one of them cannot reset the machine before the BSP has published the M3a
  evidence.  The per-CPU VMCB/HSAVE machinery is proven by M2 on both CPUs.
**/
STATIC
VOID
EFIAPI
SvmM2ApEntry (
  IN OUT VOID  *Buffer
  )
{
  SVM_M2_RESULT  Result;
  UINTN          CpuIndex;

  (VOID)Buffer;
  (VOID)SvmRunEmulationTest (&Result);
  CpuIndex = Result.CpuIndex;
  if (CpuIndex < SVM_MAX_VCPU) {
    CopyMem (&mSvmAllResults[CpuIndex], &Result, sizeof (Result));
  }
}

/**
  Run M2 on this CPU and, when EFI_MP_SERVICES is available, on every AP - each
  with its own VMCB and HSAVE page.  Returns a per-CPU record array.
**/
EFI_STATUS
SvmRunEmulationTestAllCpus (
  OUT SVM_M2_RESULT  *Results,
  OUT UINTN          *CpuCount
  )
{
  EFI_MP_SERVICES_PROTOCOL  *MpServices;
  EFI_STATUS                Status;
  EFI_STATUS                FirstStatus;
  UINTN                     NumCpus;
  UINTN                     Cpu;
  UINTN                     Here;
  SVM_M2_RESULT             Result;
  EFI_PROCESSOR_INFORMATION  Info;

  if ((Results == NULL) || (CpuCount == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (mSvmAllResults, sizeof (mSvmAllResults));
  *CpuCount = 0;

  //
  // The per-CPU lookups (VmxGetCurrentCpuIndex, and through it the emulator's
  // gGuestCurrent) need the APIC-ID -> index table.  On the AMD path this is
  // the first thing that needs it, so build it here; the driver entry path
  // builds it again later (the function is idempotent).
  //
  Status = gBS->LocateProtocol (
                  &gEfiMpServiceProtocolGuid,
                  NULL,
                  (VOID **)&MpServices
                  );
  if (EFI_ERROR (Status)) {
    MpServices = NULL;
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] SVM: MP services not available (%r); the two-CPU proof "
            "is limited to this CPU\n", Status));
  }
  NumCpus = VmxInitApicIdMap (MpServices);
  Here    = VmxGetCurrentCpuIndex ();
  if (Here >= SVM_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SVM: the current CPU has no APIC-ID map entry\n"));
    return EFI_DEVICE_ERROR;
  }

  FirstStatus = EFI_SUCCESS;

  Status = SvmRunEmulationTest (&Result);
  if (EFI_ERROR (Status)) {
    FirstStatus = Status;
  }
  CopyMem (&mSvmAllResults[Result.CpuIndex], &Result, sizeof (Result));
  *CpuCount = 1;

  if ((MpServices != NULL) && (NumCpus > 1)) {
    for (Cpu = 0; Cpu < NumCpus; Cpu++) {
      if (Cpu == Here) {
        continue;
      }
      if (EFI_ERROR (MpServices->GetProcessorInfo (MpServices, Cpu, &Info))) {
        continue;
      }
      Status = MpServices->StartupThisAP (
                             MpServices,
                             SvmM2ApEntry,
                             Cpu,
                             NULL,             // wait until the AP is done
                             5000000,          // 5 s, in microseconds
                             NULL,
                             NULL
                             );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM: CPU%lu could not run M2: %r\n",
                (UINT64)Cpu, Status));
        if (!EFI_ERROR (FirstStatus)) {
          FirstStatus = Status;
        }
        continue;
      }
      (*CpuCount)++;
    }
  }

  CopyMem (Results, mSvmAllResults, sizeof (mSvmAllResults));
  return FirstStatus;
}

// ===========================================================================
// Phase 3: M3a (guest memory operands through the guest's own page tables)
// ===========================================================================

/**
  Emit the branch-free self-check shared by the M2 and M3a guests: compare the
  two dwords the guest stored with the architectural answers, AND the two
  comparisons, store the verdict.

  @param[in]  Result0Off  data-page offset of the POPCNT result
  @param[in]  Result1Off  data-page offset of the CRC32 result
  @param[in]  VerdictOff  data-page offset of the verdict
**/
STATIC
VOID
SvmEmitResultCheck (
  IN OUT UINT8  *Code,
  IN OUT UINTN  *Offset,
  IN     UINT32  DataPa,
  IN     UINT32  Result0Off,
  IN     UINT32  Result1Off,
  IN     UINT32  VerdictOff
  )
{
  Code[(*Offset)++] = 0x8B;             // mov ecx, [Data+Result0]
  Code[(*Offset)++] = 0x0D;
  SvmPut32 (Code, Offset, DataPa + Result0Off);
  Code[(*Offset)++] = 0x81;             // cmp ecx, imm32
  Code[(*Offset)++] = 0xF9;
  SvmPut32 (Code, Offset, (UINT32)SVM_M2_POPCNT_EXPECTED);
  Code[(*Offset)++] = 0x0F;             // sete al
  Code[(*Offset)++] = 0x94;
  Code[(*Offset)++] = 0xC0;
  Code[(*Offset)++] = 0x0F;             // movzx eax, al
  Code[(*Offset)++] = 0xB6;
  Code[(*Offset)++] = 0xC0;
  Code[(*Offset)++] = 0x8B;             // mov ecx, [Data+Result1]
  Code[(*Offset)++] = 0x0D;
  SvmPut32 (Code, Offset, DataPa + Result1Off);
  Code[(*Offset)++] = 0x81;             // cmp ecx, imm32
  Code[(*Offset)++] = 0xF9;
  SvmPut32 (Code, Offset, (UINT32)SVM_M2_CRC32_EXPECTED);
  Code[(*Offset)++] = 0x0F;             // sete dl
  Code[(*Offset)++] = 0x94;
  Code[(*Offset)++] = 0xC2;
  Code[(*Offset)++] = 0x0F;             // movzx edx, dl
  Code[(*Offset)++] = 0xB6;
  Code[(*Offset)++] = 0xD2;
  Code[(*Offset)++] = 0x21;             // and eax, edx
  Code[(*Offset)++] = 0xD0;
  Code[(*Offset)++] = 0xA3;             // mov [Data+Verdict], eax
  SvmPut32 (Code, Offset, DataPa + VerdictOff);
}

/**
  Build the M3a guest: POPCNT and CRC32 with *memory* operands.

    popcnt eax, [X]          F3 0F B8 05 <X>
    mov    [Data+8], eax
    mov    eax, seed
    crc32  eax, [X+4]        F2 0F 38 F1 05 <X+4>
    mov    [Data+12], eax
    <branch-free self-check, verdict at Data+16>
    hlt

  X is the *virtual* address the guest's page tables map to the data page, so
  the emulator can only produce 13 / 0x92A950E4 by walking the guest's tables.
  The data page also carries the real source dwords (offsets 0 and 4), and the
  decoy page holds deliberately different values for the control run.
**/
STATIC
VOID
SvmM3aBuildGuest (
  IN SVM_VCPU  *Vcpu
  )
{
  UINT8   *Code;
  UINT8   *Data;
  UINT8   *Decoy;
  UINTN   i;
  UINT32  DataPa;
  UINT32  DecoyVa;
  UINT32  Result0;
  UINT32  Result1;

  Code   = Vcpu->Code;
  Data   = Vcpu->Data;
  Decoy  = Vcpu->Decoy;
  DataPa = (UINT32)Vcpu->Published.DataPhysical;
  DecoyVa = (UINT32)(Vcpu->BlockPhysical + SVM_VCPU_DECOY_PAGE * EFI_PAGE_SIZE);
  Result0 = DataPa + SVM_M3A_DATA_POPCNT_RES;
  Result1 = DataPa + SVM_M3A_DATA_CRC32_RES;

  ZeroMem (Code, EFI_PAGE_SIZE);
  ZeroMem (Data, EFI_PAGE_SIZE);
  ZeroMem (Decoy, EFI_PAGE_SIZE);

  //
  // The real sources live at the data page (Y); the decoy page (X) holds the
  // values a host-CR3 translation would see.  Writing both makes the control
  // run a comparison of values, not of luck.
  //
  *(volatile UINT32 *)(Data + SVM_M3A_DATA_POPCNT_SRC) = SVM_M2_POPCNT_SOURCE;
  *(volatile UINT32 *)(Data + SVM_M3A_DATA_CRC32_SRC)  = SVM_M2_CRC32_DATA;
  *(volatile UINT32 *)(Decoy + 0) = SVM_M3A_DECOY_POPCNT;
  *(volatile UINT32 *)(Decoy + 4) = SVM_M3A_DECOY_CRC32;

  //
  // Bytes the decoder reads through the guest's paging at virtual X+0x100.
  // 0F 01 38 is INVLPG [eax] (a real non-emulated intercept encoding, length
  // 3).  A decoder that used the host's identity mapping would read the decoy
  // page's zero bytes there and report length 2, so this is also a check that
  // the decoder reads *guest* memory.
  //
  Data[0x100] = 0x0F;
  Data[0x101] = 0x01;
  Data[0x102] = 0x38;

  i = 0;
  Code[i++] = 0xF3;                     // popcnt eax, [X]
  Code[i++] = 0x0F;
  Code[i++] = 0xB8;
  Code[i++] = 0x05;
  SvmPut32 (Code, &i, DecoyVa);
  Code[i++] = 0xA3;                     // mov [Data+8], eax (identity mapping)
  SvmPut32 (Code, &i, Result0);
  Code[i++] = 0xB8;                     // mov eax, seed
  SvmPut32 (Code, &i, (UINT32)SVM_M2_CRC32_SEED);
  Code[i++] = 0xF2;                     // crc32 eax, [X+4]
  Code[i++] = 0x0F;
  Code[i++] = 0x38;
  Code[i++] = 0xF1;
  Code[i++] = 0x05;
  SvmPut32 (Code, &i, DecoyVa + 4);
  Code[i++] = 0xA3;                     // mov [Data+12], eax
  SvmPut32 (Code, &i, Result1);

  SvmEmitResultCheck (Code, &i, DataPa, SVM_M3A_DATA_POPCNT_RES,
                      SVM_M3A_DATA_CRC32_RES, SVM_M3A_DATA_VERDICT);

  Code[i++] = 0xF4;                     // hlt (intercepted: ends the run)
}

/**
  Build the guest's own page tables: 32-bit PAE, PDPT[0] -> PD, one PD entry
  per 2-MiB region the block occupies -> PT, identity entries for everything,
  and one PTE overridden so that virtual DecoyVa resolves to the data page.

  Two PT pages (12 and the spare page) cover the case where the 16-page block
  straddles a 2-MiB boundary, which AllocatePages does not prevent.
**/
STATIC
VOID
SvmM3aBuildPageTables (
  IN SVM_VCPU  *Vcpu
  )
{
  UINT8   *Block;
  UINT64  *Pdpt;
  UINT64  *Pd;
  UINT64  *Pt[2];
  UINT64   BlockPa;
  UINT64   PdptPa;
  UINT64   PdPa;
  UINT64   PtPa[2];
  UINT64   DataPa;
  UINT64   DecoyVa;
  UINT64   RegionBase[2];
  UINTN    Region;
  UINTN    i;

  Block  = (UINT8 *)Vcpu->Block;
  BlockPa = Vcpu->BlockPhysical;
  Pdpt   = (UINT64 *)(Block + SVM_VCPU_PDPT_PAGE * EFI_PAGE_SIZE);
  Pd     = (UINT64 *)(Block + SVM_VCPU_PD_PAGE   * EFI_PAGE_SIZE);
  Pt[0]  = (UINT64 *)(Block + SVM_VCPU_PT_PAGE   * EFI_PAGE_SIZE);
  Pt[1]  = (UINT64 *)(Block + SVM_VCPU_SPARE_PAGE * EFI_PAGE_SIZE);

  PdptPa = BlockPa + SVM_VCPU_PDPT_PAGE * EFI_PAGE_SIZE;
  PdPa   = BlockPa + SVM_VCPU_PD_PAGE   * EFI_PAGE_SIZE;
  PtPa[0] = BlockPa + SVM_VCPU_PT_PAGE   * EFI_PAGE_SIZE;
  PtPa[1] = BlockPa + SVM_VCPU_SPARE_PAGE * EFI_PAGE_SIZE;
  DataPa  = Vcpu->Published.DataPhysical;
  DecoyVa = BlockPa + SVM_VCPU_DECOY_PAGE * EFI_PAGE_SIZE;

  ZeroMem (Pdpt, EFI_PAGE_SIZE);
  ZeroMem (Pd, EFI_PAGE_SIZE);
  ZeroMem (Pt[0], EFI_PAGE_SIZE);
  ZeroMem (Pt[1], EFI_PAGE_SIZE);

  RegionBase[0] = BlockPa & ~(UINT64)0x1FFFFFULL;
  RegionBase[1] = RegionBase[0] + 0x200000ULL;

  //
  // Legacy PAE PDPTE: present only (R/W and U/S are reserved there).
  //
  Pdpt[0] = PdPa | BIT0;

  for (Region = 0; Region < 2; Region++) {
    if (RegionBase[Region] >= BlockPa + (UINT64)SVM_VCPU_BLOCK_PAGES * EFI_PAGE_SIZE) {
      break;
    }
    Pd[(RegionBase[Region] >> 21) & 0x1FF] = PtPa[Region] | BIT0 | BIT1;
    for (i = 0; i < 512; i++) {
      Pt[Region][i] = (RegionBase[Region] + (UINT64)i * EFI_PAGE_SIZE) |
                      BIT0 | BIT1;
    }
  }

  //
  // The one non-identity mapping: virtual DecoyVa -> physical DataPa.
  //
  Region = (UINTN)((DecoyVa & ~(UINT64)0x1FFFFFULL) != RegionBase[0]);
  Pt[Region][(DecoyVa >> 12) & 0x1FF] = DataPa | BIT0 | BIT1;

  Vcpu->Vmcb->Save.Cr3 = PdptPa;
}

/**
  Fill the M3a VMCB: 32-bit protected mode with PAE paging on, the guest's own
  page tables in CR3, only HLT and the #UD exception intercepted.
**/
STATIC
VOID
SvmM3aFillVmcb (
  IN SVM_VCPU  *Vcpu
  )
{
  SVM_VMCB  *Vmcb;
  UINT64     PdptPa;

  Vmcb   = Vcpu->Vmcb;
  PdptPa = Vcpu->BlockPhysical + SVM_VCPU_PDPT_PAGE * EFI_PAGE_SIZE;

  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept           = SVM_INTERCEPT_HLT | SVM_INTERCEPT_SHUTDOWN;
  Vmcb->Control.InterceptExceptions = BIT6;      // vector 6 = #UD
  Vmcb->Control.IopmBasePa          = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa         = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid           = Vcpu->Published.CpuIndex + 1;
  Vmcb->Control.TlbControl          = 0;
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmFillFlatSegment (&Vmcb->Save.Es, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Cs, 0x08, SVM_SEG_ATTR_CODE32);
  SvmFillFlatSegment (&Vmcb->Save.Ss, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Ds, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Fs, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Gs, 0x10, SVM_SEG_ATTR_DATA32);

  Vmcb->Save.Tr.Attrib = 0x008Bu;
  Vmcb->Save.Tr.Limit  = 0x0067u;
  Vmcb->Save.Cpl       = 0;

  Vmcb->Save.Cr0  = 0x80000011u;       // PG=1, PE=1, ET=1
  Vmcb->Save.Cr3  = PdptPa;
  Vmcb->Save.Cr4  = 0x00000020u;       // PAE=1
  Vmcb->Save.Efer = SVM_EFER_SVME;     // LME=0: 32-bit PAE, not IA-32e
  Vmcb->Save.Rflags = 0x00000002u;     // IF=0
  Vmcb->Save.Rip    = Vcpu->Published.CodePhysical;
  Vmcb->Save.Rsp    = (Vcpu->Published.CodePhysical +
                       (SVM_VCPU_STACK_PAGE - SVM_VCPU_CODE_PAGE) * EFI_PAGE_SIZE +
                       EFI_PAGE_SIZE);
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;
  Vmcb->Save.Idtr.Limit = 0;           // no handler: a fault stops the run
}

/**
  Run M3a on the calling CPU: the memory-operand guest with the SVM paging-state
  provider registered, then the same guest again with the provider cleared.

  The control is the load-bearing proof.  With no provider the emulator falls
  back to the live (host) CR3, exactly as it did before phase 3; X then resolves
  to the decoy page instead of Y, so the guest reads a different value - or the
  translation faults.  Either outcome fails the guest's own verdict.
**/
EFI_STATUS
SvmRunMemoryOperandTest (
  OUT SVM_M3A_RESULT  *Result
  )
{
  SVM_VCPU          *Vcpu;
  SVM_VMCB          *Vmcb;
  GUEST_CPU_STATE   *Guest;
  SVM_DECODED_INSN   Insn;
  UINTN              CpuIndex;
  UINT64             SavedEfer;
  UINT64             DecoyVa;
  EFI_STATUS         Status;
  EFI_STATUS         RunStatus;

  if (Result == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Result, sizeof (*Result));
  Result->Attempted = TRUE;
  Result->Status    = EFI_DEVICE_ERROR;

  CpuIndex = VmxGetCurrentCpuIndex ();
  Result->CpuIndex = (UINT32)CpuIndex;
  if (CpuIndex >= SVM_MAX_VCPU) {
    Result->Status = EFI_UNSUPPORTED;
    return Result->Status;
  }
  Status = SvmVcpuPrepare (CpuIndex);
  if (EFI_ERROR (Status)) {
    Result->Status = Status;
    return Status;
  }

  Vcpu    = &gSvmVcpu[CpuIndex];
  Vmcb    = Vcpu->Vmcb;
  Guest   = &gGuest[CpuIndex];
  DecoyVa = Vcpu->BlockPhysical + SVM_VCPU_DECOY_PAGE * EFI_PAGE_SIZE;

  SvmM3aBuildGuest (Vcpu);
  SvmM3aFillVmcb (Vcpu);
  SvmM3aBuildPageTables (Vcpu);       // needs DataPa from the build above
  Vmcb->Save.Cr3 = Vcpu->BlockPhysical + SVM_VCPU_PDPT_PAGE * EFI_PAGE_SIZE;

  Result->VmcbPhysical   = Vcpu->Published.VmcbPhysical;
  Result->HsavedPhysical = Vcpu->Published.HsavedPhysical;
  Result->Cr3Guest       = Vmcb->Save.Cr3;
  Result->GuestVirtual   = DecoyVa;
  Result->GuestPhysical  = Vcpu->Published.DataPhysical;
  Result->DecoyPhysical  = DecoyVa;

  //
  // The decoder, reading through the guest's own paging: X+0x100 holds the
  // INVLPG encoding in the data page (Y), while the decoy page's bytes there
  // are zero.  Length 3 therefore proves the walker used the guest CR3.
  //
  ZeroMem (&Insn, sizeof (Insn));
  Status = SvmDecodeAtLinear (Vmcb, DecoyVa + 0x100, &Insn);
  if (!EFI_ERROR (Status) && (Insn.Length == 3) && (Insn.Bytes[0] == 0x0F) &&
      (Insn.Bytes[1] == 0x01) && (Insn.Bytes[2] == 0x38)) {
    Result->DecodeOk     = TRUE;
    Result->DecodeLength = Insn.Length;
  } else {
    Result->DecodeOk     = FALSE;
    Result->DecodeLength = Insn.Length;
  }
  Vcpu->Data[SVM_M3A_DATA_DECODE_LEN] = Insn.Length;
  Vcpu->Data[SVM_M3A_DATA_DECODE_OK]  = Result->DecodeOk ? 1 : 0;

  ZeroMem (&mSvmExitStats[CpuIndex], sizeof (SVM_EXIT_STATS));
  ZeroMem (Guest, sizeof (*Guest));

  Status = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (Status)) {
    Result->Status = Status;
    return Status;
  }

  EmulatorSetPagingStateProvider (SvmGetGuestPagingState, Vcpu);
  (VOID)AsmSvmRunLoop (Vcpu->Published.VmcbPhysical, Vmcb, Guest, CpuIndex);
  EmulatorClearPagingStateProvider ();

  Result->Exits      = mSvmExitStats[CpuIndex].Exits;
  Result->UdExits    = mSvmExitStats[CpuIndex].UdExits;
  Result->HltExits   = mSvmExitStats[CpuIndex].HltExits;
  Result->OtherExits = mSvmExitStats[CpuIndex].OtherExits;
  Result->Emulated   = mSvmExitStats[CpuIndex].Emulated;
  Result->FirstUdRip = mSvmExitStats[CpuIndex].FirstUdRip;
  Result->SecondUdRip = mSvmExitStats[CpuIndex].SecondUdRip;
  Result->GuestPopcnt  = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_POPCNT_RES);
  Result->GuestCrc32   = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_CRC32_RES);
  Result->GuestVerdict = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_VERDICT);

  //
  // Control run: identical guest, identical bytes, no provider registered.
  //
  SvmM3aBuildGuest (Vcpu);
  SvmM3aFillVmcb (Vcpu);
  SvmM3aBuildPageTables (Vcpu);
  Vmcb->Save.Cr3 = Vcpu->BlockPhysical + SVM_VCPU_PDPT_PAGE * EFI_PAGE_SIZE;
  ZeroMem (&mSvmExitStats[CpuIndex], sizeof (SVM_EXIT_STATS));
  ZeroMem (Guest, sizeof (*Guest));

  RunStatus = AsmSvmRunLoop (Vcpu->Published.VmcbPhysical, Vmcb, Guest, CpuIndex);
  (VOID)RunStatus;

  Result->ControlRan      = TRUE;
  Result->ControlExits    = mSvmExitStats[CpuIndex].Exits;
  Result->ControlUdExits  = mSvmExitStats[CpuIndex].UdExits;
  Result->ControlHltExits = mSvmExitStats[CpuIndex].HltExits;
  Result->ControlOtherExits = mSvmExitStats[CpuIndex].OtherExits;
  Result->ControlEmulated = mSvmExitStats[CpuIndex].Emulated;
  Result->ControlPopcnt   = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_POPCNT_RES);
  Result->ControlCrc32    = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_CRC32_RES);
  Result->ControlVerdict  = *(volatile UINT32 *)(Vcpu->Data + SVM_M3A_DATA_VERDICT);
  Result->ControlFaulted  = mSvmExitStats[CpuIndex].Faulted;
  Result->ControlFaultVector = mSvmExitStats[CpuIndex].FaultVector;
  Result->ControlFaultCr2    = mSvmExitStats[CpuIndex].FaultCr2;
  Result->ControlStatus   = EFI_ERROR (mSvmExitStats[CpuIndex].Status)
                              ? mSvmExitStats[CpuIndex].Status
                              : ((Result->ControlHltExits == 1)
                                   ? EFI_SUCCESS : EFI_DEVICE_ERROR);

  SvmDisable (SavedEfer);

  Result->Status = EFI_DEVICE_ERROR;
  if ((Result->UdExits == 2) && (Result->HltExits == 1) &&
      (Result->OtherExits == 0) && (Result->Emulated == 2) &&
      (Result->GuestPopcnt == SVM_M2_POPCNT_EXPECTED) &&
      (Result->GuestCrc32 == SVM_M2_CRC32_EXPECTED) &&
      (Result->GuestVerdict == 1) && Result->DecodeOk &&
      Result->ControlRan &&
      (Result->ControlFaulted ||
       (Result->ControlPopcnt != SVM_M2_POPCNT_EXPECTED) ||
       (Result->ControlCrc32 != SVM_M2_CRC32_EXPECTED) ||
       (Result->ControlVerdict != 1))) {
    Result->Status = EFI_SUCCESS;
  }
  return Result->Status;
}

/**
  M3a on this CPU.

  Deliberately not dispatched to APs: this harness does not deliver a second
  StartupThisAP round to an AP that is no longer parked, and a guest fault in
  the M3a run must not be able to reset the machine before the evidence is
  printed.  The per-CPU context is proven by M2 on both CPUs; the M3a mapping
  and the control run are properties of the memory path, not of one core.
**/
EFI_STATUS
SvmRunMemoryOperandTestAllCpus (
  OUT SVM_M3A_RESULT  *Results,
  OUT UINTN           *CpuCount
  )
{
  EFI_STATUS      Status;
  UINTN           Cpu;
  SVM_M3A_RESULT  Result;

  if ((Results == NULL) || (CpuCount == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (mSvmM3aAllResults, sizeof (mSvmM3aAllResults));
  *CpuCount = 0;

  if (VmxGetCurrentCpuIndex () >= SVM_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }

  Status = SvmRunMemoryOperandTest (&Result);
  if (Result.CpuIndex < SVM_MAX_VCPU) {
    CopyMem (&mSvmM3aAllResults[Result.CpuIndex], &Result, sizeof (Result));
  }
  for (Cpu = 0; Cpu < SVM_MAX_VCPU; Cpu++) {
    if (mSvmM3aAllResults[Cpu].Attempted) {
      (*CpuCount)++;
    }
  }

  CopyMem (Results, mSvmM3aAllResults, sizeof (mSvmM3aAllResults));
  return Status;
}

// ===========================================================================
// Phase 3: EVENTINJ
// ===========================================================================

/**
  Build the injection guest.  It installs its own IDT with a native LIDT (the
  descriptor is in guest memory), executes UD2 - which no emulator owns - and
  records that it continued after the handler's IRET.
**/
STATIC
VOID
SvmInjectionBuildGuest (
  IN SVM_VCPU  *Vcpu
  )
{
  UINT8   *Code;
  UINT8   *Data;
  UINT8   *Idt;
  UINTN    i;
  UINT32   DataPa;
  UINT32   IdtPa;
  UINT32   Handler;
  UINT32   Continue;
  UINT32   Mark;

  Code = Vcpu->Code;
  Data = Vcpu->Data;
  Idt  = Vcpu->Idt;
  DataPa = (UINT32)Vcpu->Published.DataPhysical;
  IdtPa  = (UINT32)(Vcpu->BlockPhysical + SVM_VCPU_IDT_PAGE * EFI_PAGE_SIZE);
  Handler  = (UINT32)Vcpu->Published.CodePhysical + SVM_INJ_HANDLER_OFFSET;
  Continue = DataPa + SVM_INJ_DATA_CONTINUE;
  Mark     = DataPa + SVM_INJ_DATA_UD_MARK;

  ZeroMem (Code, EFI_PAGE_SIZE);
  ZeroMem (Data, EFI_PAGE_SIZE);
  ZeroMem (Idt, EFI_PAGE_SIZE);

  //
  // The LIDT operand: 16-bit limit, 32-bit base, in guest memory.
  //
  *(volatile UINT16 *)(Data + SVM_INJ_DATA_IDTR + 0) = 0x07FFu;
  *(volatile UINT32 *)(Data + SVM_INJ_DATA_IDTR + 2) = IdtPa;

  //
  // A real GDT.  It is not needed for the guest's own execution (the segment
  // caches come from the VMCB), but an *event delivery* loads CS from the
  // gate's selector through the GDT, and so does IRET.  With GDTR.limit = 0
  // the injected #UD - or the handler's IRET - raises #GP(selector), which
  // cascades to #DF and a triple fault.  Descriptors: null, flat 32-bit code
  // at 0x08, flat 32-bit data at 0x10.
  //
  *(volatile UINT64 *)(Data + SVM_INJ_DATA_GDT + 0x00) = 0x0000000000000000ULL;
  *(volatile UINT64 *)(Data + SVM_INJ_DATA_GDT + 0x08) = 0x00CF9A000000FFFFULL;
  *(volatile UINT64 *)(Data + SVM_INJ_DATA_GDT + 0x10) = 0x00CF92000000FFFFULL;

  //
  // The guest's own IDT: one present 32-bit interrupt gate for #UD, pointing
  // at the handler below.  Every other vector is not present.
  //
  Idt[SVM_INJ_IDT_VECTOR * 8 + 0] = (UINT8)(Handler & 0xFF);
  Idt[SVM_INJ_IDT_VECTOR * 8 + 1] = (UINT8)((Handler >> 8) & 0xFF);
  Idt[SVM_INJ_IDT_VECTOR * 8 + 2] = 0x08;     // the flat code selector
  Idt[SVM_INJ_IDT_VECTOR * 8 + 3] = 0x00;
  Idt[SVM_INJ_IDT_VECTOR * 8 + 4] = 0x00;     // reserved
  Idt[SVM_INJ_IDT_VECTOR * 8 + 5] = 0x8E;     // P=1, DPL=0, 32-bit trap
  Idt[SVM_INJ_IDT_VECTOR * 8 + 6] = (UINT8)((Handler >> 16) & 0xFF);
  Idt[SVM_INJ_IDT_VECTOR * 8 + 7] = (UINT8)((Handler >> 24) & 0xFF);

  i = 0;
  Code[i++] = 0x0F;                           // lidt [Data+IDTR]
  Code[i++] = 0x01;
  Code[i++] = 0x1D;
  SvmPut32 (Code, &i, DataPa + SVM_INJ_DATA_IDTR);
  Code[i++] = 0xEB;                           // jmp short to the UD2
  Code[i]   = (UINT8)(SVM_INJ_UD2_OFFSET - (i + 1));
  i++;

  i = SVM_INJ_UD2_OFFSET;
  Code[i++] = 0x0F;                           // ud2 -> #UD (intercepted)
  Code[i++] = 0x0B;
  Code[i++] = 0xC7;                           // mov dword [Data+CONTINUE], imm32
  Code[i++] = 0x05;
  SvmPut32 (Code, &i, Continue);
  SvmPut32 (Code, &i, SVM_INJ_CONTINUE_VALUE);
  Code[i++] = 0xF4;                           // hlt (intercepted: ends the run)

  i = SVM_INJ_HANDLER_OFFSET;
  Code[i++] = 0xC7;                           // mov dword [Data+MARK], imm32
  Code[i++] = 0x05;
  SvmPut32 (Code, &i, Mark);
  SvmPut32 (Code, &i, SVM_INJ_UD_MARK_VALUE);
  Code[i++] = 0x83;                           // add dword [esp], 2
  Code[i++] = 0x04;
  Code[i++] = 0x24;
  Code[i++] = 0x02;
  Code[i++] = 0xCF;                           // iretd
}

STATIC
VOID
SvmInjectionFillVmcb (
  IN SVM_VCPU  *Vcpu
  )
{
  SVM_VMCB  *Vmcb;

  Vmcb = Vcpu->Vmcb;
  ZeroMem (Vmcb, SVM_VMCB_SIZE);

  Vmcb->Control.Intercept           = SVM_INTERCEPT_HLT | SVM_INTERCEPT_SHUTDOWN;
  Vmcb->Control.InterceptExceptions = BIT6;      // vector 6 = #UD
  Vmcb->Control.IopmBasePa          = Vcpu->Published.IopmPhysical;
  Vmcb->Control.MsrpmBasePa         = Vcpu->Published.MsrpmPhysical;
  Vmcb->Control.GuestAsid           = Vcpu->Published.CpuIndex + 1;
  Vmcb->Control.ExitCode            = SVM_EXIT_INVALID;

  SvmFillFlatSegment (&Vmcb->Save.Es, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Cs, 0x08, SVM_SEG_ATTR_CODE32);
  SvmFillFlatSegment (&Vmcb->Save.Ss, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Ds, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Fs, 0x10, SVM_SEG_ATTR_DATA32);
  SvmFillFlatSegment (&Vmcb->Save.Gs, 0x10, SVM_SEG_ATTR_DATA32);

  //
  // A real GDT is part of the guest state, not just decoration: delivering an
  // event through a gate reloads CS from the gate's selector, and IRET reloads
  // it again.  The guest never executes LGDT, so the VMCB supplies it.
  //
  Vmcb->Save.Gdtr.Base  = Vcpu->Published.DataPhysical + SVM_INJ_DATA_GDT;
  Vmcb->Save.Gdtr.Limit = 0x17u;

  Vmcb->Save.Tr.Attrib = 0x008Bu;
  Vmcb->Save.Tr.Limit  = 0x0067u;
  Vmcb->Save.Cpl       = 0;

  //
  // Paging off: this test is about event delivery, so nothing else varies.
  // The guest installs its own IDT with LIDT; Idtr starts empty on purpose.
  //
  Vmcb->Save.Cr0    = 0x00000011u;
  Vmcb->Save.Cr3    = 0;
  Vmcb->Save.Cr4    = 0;
  Vmcb->Save.Efer   = SVM_EFER_SVME;
  Vmcb->Save.Rflags = 0x00000002u;
  Vmcb->Save.Rip    = Vcpu->Published.CodePhysical;
  Vmcb->Save.Rsp    = (Vcpu->Published.CodePhysical +
                       (SVM_VCPU_STACK_PAGE - SVM_VCPU_CODE_PAGE) * EFI_PAGE_SIZE +
                       EFI_PAGE_SIZE);
  Vmcb->Save.Rax    = 0;
  Vmcb->Save.Dr6    = 0xFFFF0FF0u;
  Vmcb->Save.Dr7    = 0x00000400u;
}

EFI_STATUS
SvmRunInjectionTest (
  OUT SVM_INJECT_RESULT  *Result
  )
{
  SVM_VCPU         *Vcpu;
  SVM_VMCB         *Vmcb;
  GUEST_CPU_STATE  *Guest;
  UINTN             CpuIndex;
  UINT64            SavedEfer;
  EFI_STATUS        Status;

  if (Result == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Result, sizeof (*Result));
  Result->Attempted = TRUE;
  Result->Status    = EFI_DEVICE_ERROR;

  CpuIndex = VmxGetCurrentCpuIndex ();
  Result->CpuIndex = (UINT32)CpuIndex;
  if (CpuIndex >= SVM_MAX_VCPU) {
    Result->Status = EFI_UNSUPPORTED;
    return Result->Status;
  }
  Status = SvmVcpuPrepare (CpuIndex);
  if (EFI_ERROR (Status)) {
    Result->Status = Status;
    return Status;
  }

  Vcpu  = &gSvmVcpu[CpuIndex];
  Vmcb  = Vcpu->Vmcb;
  Guest = &gGuest[CpuIndex];

  SvmInjectionBuildGuest (Vcpu);
  SvmInjectionFillVmcb (Vcpu);
  ZeroMem (&mSvmExitStats[CpuIndex], sizeof (SVM_EXIT_STATS));
  ZeroMem (Guest, sizeof (*Guest));

  Result->VmcbPhysical   = Vcpu->Published.VmcbPhysical;
  Result->HsavedPhysical = Vcpu->Published.HsavedPhysical;

  Status = SvmEnable (Vcpu->Published.HsavedPhysical, &SavedEfer);
  if (EFI_ERROR (Status)) {
    Result->Status = Status;
    return Status;
  }

  (VOID)AsmSvmRunLoop (Vcpu->Published.VmcbPhysical, Vmcb, Guest, CpuIndex);
  SvmDisable (SavedEfer);

  Result->Exits       = mSvmExitStats[CpuIndex].Exits;
  Result->UdExits     = mSvmExitStats[CpuIndex].UdExits;
  Result->HltExits    = mSvmExitStats[CpuIndex].HltExits;
  Result->OtherExits  = mSvmExitStats[CpuIndex].OtherExits;
  Result->Emulated    = mSvmExitStats[CpuIndex].Emulated;
  Result->Injected    = mSvmExitStats[CpuIndex].Injected;
  Result->FirstExitCode = (mSvmExitStats[CpuIndex].UdExits != 0)
                            ? (SVM_EXIT_EXCEPTION_BASE + 6) : 0;
  Result->UdRip        = mSvmExitStats[CpuIndex].FirstUdRip;
  Result->IdtBase      = Vmcb->Save.Idtr.Base;
  Result->IdtLimit     = Vmcb->Save.Idtr.Limit;
  Result->HandlerMarker  = *(volatile UINT32 *)(Vcpu->Data + SVM_INJ_DATA_UD_MARK);
  Result->ContinueMarker = *(volatile UINT32 *)(Vcpu->Data + SVM_INJ_DATA_CONTINUE);

  if ((Result->Injected >= 1) && (Result->UdExits == 1) &&
      (Result->HltExits == 1) && (Result->OtherExits == 0) &&
      (Result->HandlerMarker == SVM_INJ_UD_MARK_VALUE) &&
      (Result->ContinueMarker == SVM_INJ_CONTINUE_VALUE) &&
      (Result->IdtLimit == 0x07FFu)) {
    Result->Status = EFI_SUCCESS;
  }
  return Result->Status;
}
/**
  EVENTINJ on this CPU.  See SvmRunMemoryOperandTestAllCpus for why the
  phase-3 tests are not dispatched to APs.
**/
EFI_STATUS
SvmRunInjectionTestAllCpus (
  OUT SVM_INJECT_RESULT  *Results,
  OUT UINTN              *CpuCount
  )
{
  EFI_STATUS         Status;
  UINTN              Cpu;
  SVM_INJECT_RESULT  Result;

  if ((Results == NULL) || (CpuCount == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (mSvmInjectionAllResults, sizeof (mSvmInjectionAllResults));
  *CpuCount = 0;

  if (VmxGetCurrentCpuIndex () >= SVM_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }

  Status = SvmRunInjectionTest (&Result);
  if (Result.CpuIndex < SVM_MAX_VCPU) {
    CopyMem (&mSvmInjectionAllResults[Result.CpuIndex], &Result,
             sizeof (Result));
  }
  for (Cpu = 0; Cpu < SVM_MAX_VCPU; Cpu++) {
    if (mSvmInjectionAllResults[Cpu].Attempted) {
      (*CpuCount)++;
    }
  }

  CopyMem (Results, mSvmInjectionAllResults,
           sizeof (mSvmInjectionAllResults));
  return Status;
}

// ===========================================================================
// Phase 3: instruction-length decoder self-test
// ===========================================================================

#include "SvmDecodeTests.h"

typedef struct {
  CONST UINT8  *Bytes;
  UINT64        Base;
  UINTN         Length;
} SVM_FLAT_FETCH;

STATIC
EFI_STATUS
EFIAPI
SvmFlatFetchByte (
  IN  VOID    *Context,
  IN  UINT64   LinearAddress,
  OUT UINT8   *Byte
  )
{
  SVM_FLAT_FETCH  *Flat;

  Flat = (SVM_FLAT_FETCH *)Context;
  if ((Flat == NULL) || (Byte == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((LinearAddress < Flat->Base) ||
      ((LinearAddress - Flat->Base) >= (UINT64)Flat->Length)) {
    return EFI_NO_MAPPING;
  }
  *Byte = Flat->Bytes[LinearAddress - Flat->Base];
  return EFI_SUCCESS;
}

VOID
SvmRunDecoderSelfTest (
  OUT SVM_DECODE_RESULT  *Result
  )
{
  SVM_DECODED_INSN  Insn;
  SVM_FLAT_FETCH    Flat;
  EFI_STATUS        Status;
  UINTN             i;
  UINTN             Failures;

  if (Result == NULL) {
    return;
  }
  ZeroMem (Result, sizeof (*Result));
  Result->Ran = TRUE;
  Failures    = 0;

  for (i = 0; i < SVM_DECODE_TEST_COUNT; i++) {
    CONST SVM_DECODE_TEST_CASE  *Test = &mSvmDecodeTests[i];

    Flat.Bytes  = Test->Bytes;
    Flat.Base   = 0x1000;
    Flat.Length = SVM_DECODE_MAX_INSN_LEN;
    ZeroMem (&Insn, sizeof (Insn));
    Status = SvmDecodeInstructionLength (Test->Mode, SvmFlatFetchByte, &Flat,
                                          Flat.Base, &Insn);
    Result->Cases++;

    if (Test->Supported) {
      if ((Status == EFI_SUCCESS) && (Insn.Length == Test->Length)) {
        Result->Passed++;
        continue;
      }
    } else {
      //
      // A fail-closed case may be rejected either as unsupported or as
      // over-long; both are refusals to invent a length.
      //
      if ((Status == EFI_UNSUPPORTED) || (Status == EFI_BAD_BUFFER_SIZE)) {
        Result->Passed++;
        continue;
      }
    }

    Failures++;
    if (Failures == 1) {
      AsciiStrnCpyS (Result->FirstFailure, sizeof (Result->FirstFailure),
                     Test->Name, sizeof (Result->FirstFailure) - 1);
      Result->FirstFailureMode     = Test->Mode;
      Result->FirstFailureExpected = Test->Length;
      Result->FirstFailureActual   = Insn.Length;
      Result->FirstFailureStatus   = Status;
    }
  }

  //
  // Bounds check: an instruction whose bytes run off the end of the fetchable
  // range must fault, not decode from whatever follows.  Only one byte is
  // readable here, so even the two-byte CPUID cannot be decoded.
  //
  Flat.Bytes  = mSvmDecodeTests[0].Bytes;
  Flat.Base   = 0x2000;
  Flat.Length = 1;
  ZeroMem (&Insn, sizeof (Insn));
  Status = SvmDecodeInstructionLength (X86_DECODE_MODE_32, SvmFlatFetchByte,
                                        &Flat, Flat.Base, &Insn);
  Result->BoundsCheckOk = (BOOLEAN)(Status == EFI_NO_MAPPING);
  if (!Result->BoundsCheckOk) {
    Failures++;
  }

  Result->Failed = (UINT32)Failures;
}

#endif // SSE42HV_SVM_LAUNCH
