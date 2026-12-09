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
// What the exit dispatcher records for the CPU it is running on; the test
// function merges this into the SVM_M2_RESULT it returns.
//
STATIC SVM_M2_RESULT  mSvmM2[SVM_MAX_VCPU];

//
// Results of the two-CPU proof, one slot per logical CPU, filled by the BSP run
// and by each AP's procedure.
//
STATIC SVM_M2_RESULT  mSvmAllResults[SVM_MAX_VCPU];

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

  Vmcb->Control.Intercept           = SVM_INTERCEPT_HLT;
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

  BlockPa = VmxHostVaToPa (Vcpu->Block);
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

/**
  Fetch the intercepted instruction's bytes and hand them to the product's own
  EmulatorEmulateStream().  The emulator is not modified and does not know which
  backend called it: the SVM side supplies the bytes and the spilled guest
  state, exactly as the VMX side supplies them through its page walker.

  Guest paging is off in this milestone, so CS.base + RIP *is* the physical
  address (and CS.base is 0 here).  Phase 3 replaces this with the guest paging
  state, the same way the VMX side does.
**/
STATIC
EFI_STATUS
SvmEmulateAtRip (
  IN OUT SVM_VMCB        *Vmcb,
  IN OUT GUEST_CPU_STATE  *Guest
  )
{
  UINT8             Bytes[16];
  UINT64            Linear;
  UINTN             i;
  EFI_STATUS        Status;
  GUEST_CPU_STATE  *Current;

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
  ZeroMem (Bytes, sizeof (Bytes));
  for (i = 0; i < 15; i++) {
    Status = VmxHostReadGuestPhysical (NULL, Linear + i, &Bytes[i], 1);
    if (EFI_ERROR (Status)) {
      //
      // A short fetch is acceptable: the decoder zero-pads and rejects an
      // instruction longer than the bytes we have.  A fault on the first byte
      // is not: there is nothing to decode at all.
      //
      if (i == 0) {
        return Status;
      }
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
  SVM_M2_RESULT    *Result;
  UINT64            ExitCode;
  EFI_STATUS        Status;

  if ((VmcbVirtual == 0) || (GuestState == NULL) || (CpuIndex >= SVM_MAX_VCPU)) {
    return 1;
  }

  Vmcb   = (SVM_VMCB *)(UINTN)VmcbVirtual;
  Guest  = (GUEST_CPU_STATE *)GuestState;
  Result = &mSvmM2[CpuIndex];
  ExitCode = Vmcb->Control.ExitCode;
  Result->Exits++;

  if (ExitCode == SVM_EXIT_HLT) {
    Result->HltExits++;
    SvmWriteBackGuest (Vmcb, Guest);
    return 1;
  }

  if (ExitCode == (UINT64)(SVM_EXIT_EXCEPTION_BASE + 6)) {
    //
    // The guest executed an instruction this CPU does not implement: #UD.  This
    // is the product path - the bytes go to the emulator, its result is written
    // back, and VMRUN resumes the guest at the advanced RIP.
    //
    Result->UdExits++;
    if (Result->UdExits == 1) {
      Result->FirstUdExitCode = ExitCode;
      Result->FirstUdRip      = Guest->OrigRip;
    } else if (Result->UdExits == 2) {
      Result->SecondUdExitCode = ExitCode;
      Result->SecondUdRip      = Guest->OrigRip;
    }

    Status = SvmEmulateAtRip (Vmcb, Guest);
    if (EFI_ERROR (Status)) {
      //
      // EFI_UNSUPPORTED means the instruction is not one this product
      // emulates: a complete backend reinjects the #UD (EVENTINJ).  This
      // milestone does not implement event injection yet, so it stops and says
      // so rather than resuming a guest that would #UD again forever.
      //
      Result->Status = Status;
      SvmWriteBackGuest (Vmcb, Guest);
      return 1;
    }

    Result->Emulated++;
    SvmWriteBackGuest (Vmcb, Guest);
    return 0;
  }

  Result->OtherExits++;
  if (Result->OtherExits == 1) {
    Result->OtherExitCode = ExitCode;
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

  ZeroMem (&mSvmM2[CpuIndex], sizeof (SVM_M2_RESULT));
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
  Result->Exits      = mSvmM2[CpuIndex].Exits;
  Result->UdExits    = mSvmM2[CpuIndex].UdExits;
  Result->HltExits   = mSvmM2[CpuIndex].HltExits;
  Result->OtherExits = mSvmM2[CpuIndex].OtherExits;
  Result->Emulated   = mSvmM2[CpuIndex].Emulated;
  Result->FirstUdExitCode  = mSvmM2[CpuIndex].FirstUdExitCode;
  Result->FirstUdRip       = mSvmM2[CpuIndex].FirstUdRip;
  Result->SecondUdExitCode = mSvmM2[CpuIndex].SecondUdExitCode;
  Result->SecondUdRip      = mSvmM2[CpuIndex].SecondUdRip;
  Result->OtherExitCode    = mSvmM2[CpuIndex].OtherExitCode;
  Result->Status           = mSvmM2[CpuIndex].Status;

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

#endif // SSE42HV_SVM_LAUNCH
