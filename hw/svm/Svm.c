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

#include "Svm.h"
#include "CpuGate.h"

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
  // VMRUN is set too: on Bochs 3.1 VMRUN refuses to enter a VMCB whose VMRUN
  // intercept is clear (a harness deviation from the APM, where the bit only
  // matters once a guest executes VMRUN).  On real hardware the bit is
  // harmless because this guest never executes VMRUN.
  //
  Vmcb->Control.Intercept = SVM_INTERCEPT_CPUID | SVM_INTERCEPT_HLT | SVM_INTERCEPT_VMRUN;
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
      // VMM must decode the instruction.  CPUID is two bytes, no prefixes.
      //
      Vmcb->Save.Rip += 2;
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

#endif // SSE42HV_SVM_LAUNCH
