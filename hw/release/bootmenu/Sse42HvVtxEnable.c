/** @file
  The boot manager's "enable virtualization" decision, plan and text.
  See Sse42HvVtxEnable.h for the contract and docs/CMOS_TOGGLE_DESIGN.md for
  the write rules this implements.

  Freestanding: no libc, no allocation, no UEFI headers.  The only I/O is the
  caller-injected VTX_ENABLE_CMOS_IO, and only VtxEnableApplyPlan() uses it.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Sse42HvVtxEnable.h"

//
// VM_CR (MSR 0xC0010114) and EFER bits, repeated here so the pure module does
// not depend on the firmware's Svm.h (which pulls in an EFI header chain).
//
#define VTX_BIT(N)          ((UINT64)1 << (N))
#define VTX_VM_CR_LOCK      VTX_BIT (3)
#define VTX_VM_CR_SVMDIS    VTX_BIT (4)
#define VTX_EFER_SVME       VTX_BIT (12)

//
// IA32_FEATURE_CONTROL (MSR 0x3A).
//
#define VTX_FC_LOCK         VTX_BIT (0)
#define VTX_FC_VMXON_SMX    VTX_BIT (2)

//
// The RTC/CMOS valid-RAM bit the design's P0 gate requires (section 4.6).
//
#define VTX_CMOS_DIAGNOSTIC 0x0Du
#define VTX_CMOS_VALID_RAM  0x80u

// ---------------------------------------------------------------------------
// Small freestanding helpers (the firmware's PrintLib is not available in the
// host build, and the module avoids libc entirely).
// ---------------------------------------------------------------------------

STATIC VOID
StrCat (
  IN OUT CHAR8        *Dst,
  IN     UINTN         Cap,
  IN OUT UINTN        *Pos,
  IN     CONST CHAR8  *S
  )
{
  UINTN  At;
  UINTN  I;

  (VOID)Pos;
  if ((Dst == NULL) || (Cap == 0) || (S == NULL)) {
    return;
  }
  //
  // Append at the current end of Dst, not at a caller-held cursor: the
  // headline and the explanation are two different buffers written by one
  // function, and a shared cursor would start the second one mid-buffer (the
  // first version of this helper did exactly that).
  //
  At = 0;
  while ((At < Cap) && (Dst[At] != 0)) {
    At++;
  }
  for (I = 0; (S[I] != 0) && (At + 1 < Cap); I++) {
    Dst[At++] = S[I];
  }
  if (At < Cap) {
    Dst[At] = 0;
  } else {
    Dst[Cap - 1] = 0;
  }
}

STATIC VOID
StrCatDec (
  IN OUT CHAR8   *Dst,
  IN     UINTN    Cap,
  IN OUT UINTN   *Pos,
  IN     UINT32   Value
  )
{
  CHAR8  Buf[12];
  UINTN  N;
  UINTN  At;

  (VOID)Pos;
  At = 0;
  while ((Dst != NULL) && (At < Cap) && (Dst[At] != 0)) {
    At++;
  }
  N = 0;
  if (Value == 0) {
    Buf[N++] = '0';
  } else {
    while ((Value != 0) && (N < sizeof (Buf))) {
      Buf[N++] = (CHAR8)('0' + (Value % 10));
      Value /= 10;
    }
  }
  while (N > 0) {
    CHAR8  C;

    C = Buf[--N];
    if ((Dst != NULL) && (At + 1 < Cap)) {
      Dst[At++] = C;
    }
  }
  if ((Dst != NULL) && (At < Cap)) {
    Dst[At] = 0;
  }
}

STATIC VOID
StrCatHex (
  IN OUT CHAR8   *Dst,
  IN     UINTN    Cap,
  IN OUT UINTN   *Pos,
  IN     UINT32   Value,
  IN     UINTN    Digits
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789ABCDEF";
  UINTN               I;
  UINTN               At;

  (VOID)Pos;
  At = 0;
  while ((Dst != NULL) && (At < Cap) && (Dst[At] != 0)) {
    At++;
  }
  for (I = 0; I < Digits; I++) {
    UINTN  Shift;

    Shift = (Digits - 1 - I) * 4;
    if ((Dst != NULL) && (At + 1 < Cap)) {
      Dst[At++] = Hex[(Value >> Shift) & 0xFu];
    }
  }
  if ((Dst != NULL) && (At < Cap)) {
    Dst[At] = 0;
  }
}

STATIC VOID
StrInit (
  OUT CHAR8  *Dst,
  IN  UINTN   Cap
  )
{
  if ((Dst != NULL) && (Cap > 0)) {
    Dst[0] = 0;
  }
}

// ---------------------------------------------------------------------------
// Checksum arithmetic
// ---------------------------------------------------------------------------
STATIC BOOLEAN
SumIsUsable (
  IN CONST VTX_CHECKSUM  *Sum,
  IN UINTN                CmosSize
  )
{
  if (Sum == NULL) {
    return FALSE;
  }
  if (Sum->Kind == VTX_CHECKSUM_NONE) {
    return FALSE;
  }
  if ((Sum->Start > Sum->End) || (Sum->End >= CmosSize)) {
    return FALSE;
  }
  if ((Sum->StorageHi >= CmosSize) || (Sum->StorageLo >= CmosSize)) {
    return FALSE;
  }
  //
  // A storage byte must not be inside the range it authenticates unless the
  // image itself excludes it (AMI's 0x3E/0x3F are excluded; Award's 0x2E/0x2F
  // are outside 0x10-0x2D).  A shape that summed its own checksum would pass
  // on a synthetic image and fail on silicon, so refuse it up front.
  //
  {
    UINT32  I;
    UINT32  E;
    BOOLEAN InRange;

    for (I = 0; I < 2; I++) {
      UINT8  Byte;

      Byte = (I == 0) ? Sum->StorageHi : Sum->StorageLo;
      if ((Byte < Sum->Start) || (Byte > Sum->End)) {
        continue;
      }
      InRange = TRUE;
      for (E = 0; (E < Sum->ExclusionCount) && (E < VTX_MAX_EXCLUSION_BYTES); E++) {
        if (Sum->Exclusions[E] == Byte) {
          InRange = FALSE;
          break;
        }
      }
      if (InRange) {
        return FALSE;
      }
    }
  }
  return TRUE;
}

STATIC UINT16
SumOver (
  IN CONST UINT8         *Cmos,
  IN CONST VTX_CHECKSUM  *Sum,
  IN UINT32               OverrideIndex,
  IN UINT8                OverrideValue
  )
{
  UINT32  I;
  UINT32  E;
  UINT32  Total;
  BOOLEAN Skip;

  Total = 0;
  for (I = Sum->Start; I <= Sum->End; I++) {
    Skip = FALSE;
    for (E = 0; (E < Sum->ExclusionCount) && (E < VTX_MAX_EXCLUSION_BYTES); E++) {
      if (Sum->Exclusions[E] == (UINT8)I) {
        Skip = TRUE;
        break;
      }
    }
    if (Skip) {
      continue;
    }
    Total += (I == OverrideIndex) ? OverrideValue : Cmos[I];
  }
  return (UINT16)(Total & 0xFFFFu);
}

BOOLEAN
VtxEnableCheckChecksum (
  IN  CONST UINT8         *Cmos,
  IN  UINTN                CmosSize,
  IN  CONST VTX_CHECKSUM  *Sum,
  OUT UINT16              *Computed
  )
{
  UINT16  Total;

  if ((Cmos == NULL) || (Sum == NULL) || !SumIsUsable (Sum, CmosSize)) {
    return FALSE;
  }
  Total = SumOver (Cmos, Sum, 0xFFFFFFFFu, 0);
  if (Computed != NULL) {
    *Computed = Total;
  }
  return (BOOLEAN)((Cmos[Sum->StorageHi] == (UINT8)(Total >> 8)) &&
                   (Cmos[Sum->StorageLo] == (UINT8)(Total & 0xFFu)));
}

// ---------------------------------------------------------------------------
// The decision
// ---------------------------------------------------------------------------
CONST CHAR8 *
VtxEnableDecisionName (
  IN VTX_ENABLE_DECISION  Decision
  )
{
  STATIC CONST CHAR8  *Names[VtxEnableCount] = {
    "HYPERVISOR_ACTIVE",
    "NO_CAPABILITY",
    "ALREADY_ENABLED",
    "NOT_LOCKED",
    "OFFER",
    "NO_GATE",
    "REFUSED",
    "ALREADY_ATTEMPTED"
  };

  if ((UINT32)Decision >= VtxEnableCount) {
    return "UNKNOWN";
  }
  return Names[Decision];
}

CONST CHAR8 *
VtxEnableReasonName (
  IN VTX_ENABLE_REASON  Reason
  )
{
  STATIC CONST CHAR8  *Names[VtxEnableReasonCount] = {
    "NONE",
    "REFUSED_CHECKSUM",
    "REFUSED_BATTERY",
    "REFUSED_ROM_READ",
    "REFUSED_CMOS",
    "REFUSED_ROM",
    "REFUSED_NO_TARGET",
    "REFUSED_NO_CHECKSUM",
    "REFUSED_PLAN",
    "ALREADY_ATTEMPTED",
    "WRITE_VERIFY_FAILED"
  };

  if ((UINT32)Reason >= VtxEnableReasonCount) {
    return "UNKNOWN";
  }
  return Names[Reason];
}

STATIC CONST CHAR8 *
CoreNameFor (
  IN CONST VTX_ROM_ANALYSIS  *Analysis
  )
{
  if (Analysis == NULL) {
    return "unknown";
  }
  switch (Analysis->Target) {
    case VTX_TARGET_AMI_CMOS:
      return "AMI AMIBIOS8";
    case VTX_TARGET_AWARD_CMOS:
      return "Phoenix-Award 6.00PG";
    case VTX_TARGET_AMD_SVM:
      return "AMD SVM (VM_CR)";
    default:
      break;
  }
  switch (Analysis->Core) {
    case VTX_CORE_AMI95:
      return "AMI AMIBIOS8";
    case VTX_CORE_PHOENIX_AWARD_600PG:
      return "Phoenix-Award 6.00PG";
    default:
      return "unknown";
  }
}

STATIC VOID
Refuse (
  OUT VTX_ENABLE_RESULT  *Result,
  IN  VTX_ENABLE_REASON   Reason,
  IN  CONST CHAR8        *Detail
  )
{
  Result->Decision   = VtxEnableRefused;
  Result->Reason     = Reason;
  Result->ReasonCode = VtxEnableReasonName (Reason);
  Result->Detail     = Detail;
}

STATIC BOOLEAN
BuildPlan (
  IN OUT VTX_ENABLE_RESULT  *Result,
  IN CONST UINT8            *Cmos
  )
{
  UINT8   Logical;
  UINT8   Old;
  UINT8   New;
  UINT8   Delta;
  UINTN   I;
  UINT32  Cover;
  UINT16  Recomputed;

  Logical = (UINT8)Result->CmosLogical;
  Old     = Cmos[Logical];
  New     = (UINT8)(Old | (UINT8)Result->CmosMask);
  if (New == Old) {
    //
    // The bit is already set: the caller checks this before BuildPlan, so
    // reaching it is a logic error, not a write.
    //
    return FALSE;
  }

  Delta = (UINT8)(New - Old);
  Result->OldValue = Old;
  Result->NewValue = New;

  Result->Plan.Count    = 0;
  Result->Plan.Index[0] = Logical;
  Result->Plan.Old[0]   = Old;
  Result->Plan.New[0]   = New;
  Result->Plan.Count    = 1;

  Cover = 0xFFFFFFFFu;
  for (I = 0; I < Result->ChecksumCount; I++) {
    if (Result->Checksums[I].CoversTarget) {
      Cover = (UINT32)I;
      break;
    }
  }

  Result->CoversTarget = (BOOLEAN)(Cover != 0xFFFFFFFFu);
  if (!Result->CoversTarget) {
    //
    // The Award/Dell case: the setup byte is outside the checksum's coverage.
    // The checksums that do exist were still verified (they prove the bank is
    // understood), but no checksum byte changes.  Writing the data byte alone
    // is the whole plan.
    //
    return TRUE;
  }

  {
    CONST VTX_CHECKSUM  *Sum;
    UINT16               NewSum;

    Sum    = &Result->Checksums[Cover];
    NewSum = (UINT16)((Result->Computed[Cover] + Delta) & 0xFFFFu);
    //
    // The delta must agree with a full recomputation with the new byte in
    // place.  If it does not, the model is wrong and nothing is written.
    //
    Recomputed = SumOver (Cmos, Sum, Logical, New);
    if (Recomputed != NewSum) {
      return FALSE;
    }

    Result->OldChecksum = Result->Computed[Cover];
    Result->NewChecksum = NewSum;
    Result->Plan.Index[1] = Sum->StorageHi;
    Result->Plan.Old[1]   = Cmos[Sum->StorageHi];
    Result->Plan.New[1]   = (UINT8)(NewSum >> 8);
    Result->Plan.Index[2] = Sum->StorageLo;
    Result->Plan.Old[2]   = Cmos[Sum->StorageLo];
    Result->Plan.New[2]   = (UINT8)(NewSum & 0xFFu);
    Result->Plan.Count    = 3;
  }

  return TRUE;
}

BOOLEAN
VtxEnableDecide (
  IN  CONST VTX_ENABLE_CPU    *Cpu,
  IN  CONST VTX_ROM_ANALYSIS  *Analysis,
  IN  CONST CHAR8             *RomReason,
  IN  CONST UINT8             *Cmos,
  IN  BOOLEAN                  CmosValid,
  OUT VTX_ENABLE_RESULT       *Result
  )
{
  BOOLEAN  Locked;

  if ((Cpu == NULL) || (Result == NULL)) {
    return FALSE;
  }

  for (UINTN Z = 0; Z < sizeof (*Result); Z++) {
    ((UINT8 *)Result)[Z] = 0;
  }
  Result->Version = VTX_ENABLE_VERSION;
  Result->Reason  = VtxEnableReasonNone;
  Result->ReasonCode = "NONE";

  //
  // 1. The gate comes first.  This flow is not an alternate boot path and
  //    never runs beside an active hypervisor.
  //
  if (Cpu->HypervisorActive) {
    Result->Decision   = VtxEnableHypervisorActive;
    Result->ReasonCode = "HYPERVISOR_ACTIVE";
    return FALSE;
  }

  //
  // 2. Branch C: no hardware feature.  No firmware change can create it.
  //
  if (!Cpu->CpuHasFeature) {
    Result->Decision   = VtxEnableNoCapability;
    Result->ReasonCode = "NO_CAPABILITY";
    return FALSE;
  }

  Locked = FALSE;
  switch (Cpu->Vendor) {
    case VtxCpuVendorIntel:
      if ((Cpu->FeatureControl & VTX_FC_VMXON_SMX) != 0) {
        //
        // Either the firmware enabled it, or it was unlocked and software
        // enabled it before this menu ran.  In both cases there is no NVRAM
        // bit to write.
        //
        Result->Decision   = VtxEnableAlreadyEnabled;
        Result->ReasonCode = "ALREADY_ENABLED";
        Result->OldValue   = (UINT8)Cpu->FeatureControl;
        return FALSE;
      }
      if ((Cpu->FeatureControl & VTX_FC_LOCK) == 0) {
        //
        // Branch A: software can enable it.  The driver does exactly that in
        // its CPU gate; if the hypervisor is still inactive the failure is
        // later in the boot and [D] names it.
        //
        Result->Decision   = VtxEnableNotLocked;
        Result->ReasonCode = "NOT_LOCKED";
        Result->OldValue   = (UINT8)Cpu->FeatureControl;
        return FALSE;
      }
      Locked = TRUE;
      break;

    case VtxCpuVendorAmd:
      if ((Cpu->VmCr & VTX_VM_CR_SVMDIS) == 0) {
        Result->Decision   = VtxEnableAlreadyEnabled;
        Result->ReasonCode = "ALREADY_ENABLED";
        return FALSE;
      }
      if ((Cpu->VmCr & VTX_VM_CR_LOCK) == 0) {
        Result->Decision   = VtxEnableNotLocked;
        Result->ReasonCode = "NOT_LOCKED";
        return FALSE;
      }
      Locked = TRUE;
      break;

    default:
      Result->Decision   = VtxEnableNoCapability;
      Result->ReasonCode = "NO_CAPABILITY";
      return FALSE;
  }

  if (!Locked) {
    return FALSE;
  }

  //
  // 3. Branch B: locked off.  The ROM is now the only source of a bit.
  //
  if (Analysis == NULL) {
    Refuse (Result, VtxEnableReasonRomRead,
            (RomReason != NULL) ? RomReason : "the ROM read did not produce an image");
    return FALSE;
  }

  if (Analysis->Refused) {
    Refuse (Result, VtxEnableReasonRomRefused,
            (Analysis->ReasonDetail[0] != 0) ? Analysis->ReasonDetail
                                             : Analysis->Reason);
    return FALSE;
  }

  //
  // NO_GATE is a positive answer, not a refusal: the firmware does not use
  // the NVRAM bit to gate the feature, so there is nothing to write.
  //
  if ((Cpu->Vendor == VtxCpuVendorAmd) && Analysis->SvmNoGate) {
    Result->Decision   = VtxEnableNoGate;
    Result->ReasonCode = "NO_GATE";
    Result->CoreName   = CoreNameFor (Analysis);
    return FALSE;
  }

  if ((Analysis->Target == VTX_TARGET_NONE) || (Analysis->CmosMask == 0)) {
    Refuse (Result, VtxEnableReasonNoTarget,
            "the analyser found no CMOS bit that gates this feature");
    return FALSE;
  }

  Result->HasTarget   = TRUE;
  Result->Target      = Analysis->Target;
  Result->Bank        = Analysis->Bank;
  Result->CmosBit     = Analysis->CmosBit;
  Result->CmosMask    = Analysis->CmosMask;
  Result->SetupToken  = Analysis->SetupToken;
  Result->CoreName    = CoreNameFor (Analysis);
  Result->BiosVersion = Analysis->BiosVersion;
  Result->CmosLogical = (UINT32)Analysis->CmosIndex +
                        ((Analysis->Bank == VTX_BANK_EXTENDED) ? 0x80u : 0u);

  if (Result->CmosLogical >= VTX_ENABLE_CMOS_BYTES) {
    Refuse (Result, VtxEnableReasonNoTarget,
            "the derived CMOS index is outside the 256-byte logical image");
    return FALSE;
  }

  {
    UINT32  I;

    for (I = 0; (I < Analysis->ChecksumCount) && (I < VTX_MAX_CHECKSUMS); I++) {
      if (SumIsUsable (&Analysis->Checksums[I], VTX_ENABLE_CMOS_BYTES)) {
        Result->Checksums[Result->ChecksumCount] = Analysis->Checksums[I];
        Result->ChecksumCount++;
      }
    }
  }
  if (Result->ChecksumCount == 0) {
    Refuse (Result, VtxEnableReasonNoChecksum,
            "no checksum covering the setup bytes was derived, so a write "
            "could not be verified");
    return FALSE;
  }

  if (!CmosValid || (Cmos == NULL)) {
    Refuse (Result, VtxEnableReasonCmos,
            "the live CMOS could not be read");
    return FALSE;
  }

  //
  // P0: recompute every derived checksum over the unmodified image and
  // require an exact match.  This is what proves the algorithm on this
  // machine, this boot; a mismatch is a hard refusal.
  //
  {
    UINT32  I;

    Result->ChecksumVerified = TRUE;
    for (I = 0; I < Result->ChecksumCount; I++) {
      Result->Computed[I] = 0;
      Result->Stored[I]   = (UINT16)(((UINT16)Cmos[Result->Checksums[I].StorageHi] << 8) |
                                     Cmos[Result->Checksums[I].StorageLo]);
      if (!VtxEnableCheckChecksum (Cmos, VTX_ENABLE_CMOS_BYTES,
                                   &Result->Checksums[I], &Result->Computed[I]))
      {
        Result->ChecksumVerified = FALSE;
        Refuse (Result, VtxEnableReasonChecksum,
                "the NVRAM checksum does not match the stored value");
        return FALSE;
      }
    }
  }

  //
  // The battery bit: settings that may not persist are not written.
  //
  if ((Cmos[VTX_CMOS_DIAGNOSTIC] & VTX_CMOS_VALID_RAM) == 0) {
    Refuse (Result, VtxEnableReasonBattery,
            "the CMOS valid-RAM bit (0x0D bit 7) is clear: the battery may be "
            "failing and the setting may not persist");
    return FALSE;
  }

  //
  // Already attempted: the bit this flow would set is already 1, but the
  // feature is still locked.  That is a firmware that reverted or ignores
  // the byte.  Do not offer the same write in a loop - report it.
  //
  if ((Cmos[Result->CmosLogical] & (UINT8)Result->CmosMask) != 0) {
    Result->Decision   = VtxEnableAlreadyAttempted;
    Result->Reason     = VtxEnableReasonAlreadyBit;
    Result->ReasonCode = "ALREADY_ATTEMPTED";
    Result->OldValue   = Cmos[Result->CmosLogical];
    return FALSE;
  }

  if (!BuildPlan (Result, Cmos)) {
    Refuse (Result, VtxEnableReasonPlan,
            "the checksum delta and a full recomputation disagree for this "
            "image; the model is wrong and nothing is written");
    return FALSE;
  }

  Result->Decision   = VtxEnableOffer;
  Result->ReasonCode = "OFFER";
  return TRUE;
}

BOOLEAN
VtxEnablePlanIsSingleBit (
  IN CONST VTX_ENABLE_RESULT  *Result
  )
{
  UINT8  Changed;

  if ((Result == NULL) || (Result->Plan.Count < 1)) {
    return FALSE;
  }
  Changed = (UINT8)(Result->Plan.Old[0] ^ Result->Plan.New[0]);
  return (BOOLEAN)((Changed != 0) && ((Changed & (Changed - 1)) == 0) &&
                   ((Changed & (UINT8)Result->CmosMask) == Changed));
}

BOOLEAN
VtxEnableApplyPlan (
  IN  CONST VTX_ENABLE_CMOS_IO  *Io,
  IN  CONST VTX_ENABLE_RESULT   *Result,
  OUT UINT8                     *ReadBack,
  IN  UINTN                      ReadBackSize
  )
{
  UINTN   I;
  UINT8   Got;
  UINT32  C;

  if ((Io == NULL) || (Result == NULL) || (Result->Decision != VtxEnableOffer)) {
    return FALSE;
  }
  if ((Io->WriteByte == NULL) || (Io->ReadByte == NULL) || (Io->ReadAll == NULL)) {
    return FALSE;
  }
  if (ReadBackSize < VTX_ENABLE_CMOS_BYTES) {
    return FALSE;
  }

  //
  // Data byte first, then the checksum bytes: an interrupted sequence leaves
  // a detectable bad checksum, not a silently wrong setting.
  //
  for (I = 0; I < Result->Plan.Count; I++) {
    if (!Io->WriteByte (Io->Context, Result->Plan.Index[I], Result->Plan.New[I])) {
      return FALSE;
    }
    Got = Io->ReadByte (Io->Context, Result->Plan.Index[I]);
    if (Got != Result->Plan.New[I]) {
      return FALSE;
    }
  }

  if (!Io->ReadAll (Io->Context, ReadBack, VTX_ENABLE_CMOS_BYTES)) {
    return FALSE;
  }
  for (I = 0; I < Result->Plan.Count; I++) {
    if (ReadBack[Result->Plan.Index[I]] != Result->Plan.New[I]) {
      return FALSE;
    }
  }
  for (C = 0; C < Result->ChecksumCount; C++) {
    UINT16  Ignored;

    if (!VtxEnableCheckChecksum (ReadBack, VTX_ENABLE_CMOS_BYTES,
                                 &Result->Checksums[C], &Ignored))
    {
      return FALSE;
    }
  }
  return TRUE;
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------
STATIC VOID
AppendCmosTarget (
  IN OUT CHAR8   *Dst,
  IN     UINTN    Cap,
  IN OUT UINTN   *Pos,
  IN CONST VTX_ENABLE_RESULT  *Result
  )
{
  StrCat (Dst, Cap, Pos, "CMOS 0x");
  StrCatHex (Dst, Cap, Pos, Result->CmosLogical, 2);
  StrCat (Dst, Cap, Pos, " bit ");
  StrCatDec (Dst, Cap, Pos, Result->CmosBit);
  StrCat (Dst, Cap, Pos, " (mask 0x");
  StrCatHex (Dst, Cap, Pos, Result->CmosMask, 2);
  StrCat (Dst, Cap, Pos, ")");
}

VOID
VtxEnableDescribe (
  IN  CONST VTX_ENABLE_RESULT  *Result,
  OUT CHAR8                    *Headline,
  IN  UINTN                     HeadlineSize,
  OUT CHAR8                    *Explain,
  IN  UINTN                     ExplainSize
  )
{
  UINTN  Pos;

  StrInit (Headline, HeadlineSize);
  StrInit (Explain, ExplainSize);
  if (Result == NULL) {
    return;
  }

  Pos = 0;
  switch (Result->Decision) {
    case VtxEnableHypervisorActive:
      StrCat (Headline, HeadlineSize, &Pos,
              "The hypervisor is active - nothing to enable.");
      StrCat (Explain, ExplainSize, &Pos,
              "The gate is satisfied (KAT passed, VMXON/VMRUN done), so this "
              "flow does not run.");
      return;

    case VtxEnableNoCapability:
      StrCat (Headline, HeadlineSize, &Pos,
              "This CPU has no hardware virtualization.");
      if (Result->ReasonCode != NULL) {
        StrCat (Explain, ExplainSize, &Pos,
                "The feature bit is clear on this CPU (Intel CPUID.1:ECX[5], "
                "AMD CPUID.80000001H:ECX[2]). No firmware setting can create "
                "it, so no NVRAM change is offered. A CPU with the feature is "
                "the only path.");
      }
      return;

    case VtxEnableAlreadyEnabled:
      StrCat (Headline, HeadlineSize, &Pos,
              "The firmware already enabled virtualization - no BIOS change is needed.");
      StrCat (Explain, ExplainSize, &Pos,
              "The feature is enabled at the CPU level (Intel "
              "IA32_FEATURE_CONTROL has LOCK=1 and VMXON-outside-SMX=1; AMD "
              "VM_CR.SVMDIS=0). This is not an NVRAM problem: the hypervisor "
              "must have failed later in the boot. [D] names the driver's "
              "stage and its own refusal record.");
      return;

    case VtxEnableNotLocked:
      StrCat (Headline, HeadlineSize, &Pos,
              "Virtualization is not locked off - no BIOS change is needed.");
      if (Result->HasTarget || (Result->OldValue != 0)) {
        StrCat (Explain, ExplainSize, &Pos,
                "The firmware left the feature writable (Intel "
                "IA32_FEATURE_CONTROL LOCK=0, or AMD VM_CR.SVMDIS=1 with "
                "LOCK=0), so software can enable it - and this project's "
                "driver does exactly that at startup, reading the MSR back. "
                "If the hypervisor is still inactive, the cause is later in "
                "the boot, not this setting; [D] names the stage. No NVRAM "
                "change is offered.");
      }
      return;

    case VtxEnableNoGate:
      StrCat (Headline, HeadlineSize, &Pos,
              "This BIOS does not lock the feature - no NVRAM change is needed.");
      StrCat (Explain, ExplainSize, &Pos,
              "This BIOS does not lock the feature: the ROM read for this "
              "board never writes the firmware veto (VM_CR for AMD-V), so no "
              "NVRAM change is needed; software can enable the feature "
              "itself. ");
      if (Result->CoreName != NULL) {
        StrCat (Explain, ExplainSize, &Pos, "Core: ");
        StrCat (Explain, ExplainSize, &Pos, Result->CoreName);
        StrCat (Explain, ExplainSize, &Pos, ". ");
      }
      StrCat (Explain, ExplainSize, &Pos,
              "If the live MSR still reports the feature locked, the lock is "
              "applied somewhere outside this ROM image (SMM or a later "
              "firmware stage); a BIOS update is then the path, and no NVRAM "
              "write is offered here.");
      return;

    case VtxEnableAlreadyAttempted:
      StrCat (Headline, HeadlineSize, &Pos,
              "The NVRAM bit is already set, but the firmware still locked the feature off.");
      StrCat (Explain, ExplainSize, &Pos,
              "The byte this flow would write (");
      AppendCmosTarget (Explain, ExplainSize, &Pos, Result);
      StrCat (Explain, ExplainSize, &Pos,
              ") is already 1, yet the CPU still reports the feature locked "
              "off. That is the signature of a firmware that reverted the "
              "change, or that does not use this byte for this lock. "
              "Repeating the same write would not help, so the offer is not "
              "repeated. The firmware's own defaults will have been loaded; a "
              "BIOS update or the vendor's setup menu is the path.");
      return;

    case VtxEnableRefused:
      StrCat (Headline, HeadlineSize, &Pos,
              "No change is offered for this firmware.");
      if (Result->Reason == VtxEnableReasonChecksum) {
        StrCat (Explain, ExplainSize, &Pos,
                "The firmware's NVRAM checksum does not match the stored "
                "value: recomputed 0x");
        if (Result->ChecksumCount > 0) {
          StrCatHex (Explain, ExplainSize, &Pos, Result->Computed[0], 4);
          StrCat (Explain, ExplainSize, &Pos, ", stored 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->Stored[0], 4);
        } else {
          StrCat (Explain, ExplainSize, &Pos, "?");
        }
        StrCat (Explain, ExplainSize, &Pos,
                ". That means this flow does not understand this machine's "
                "NVRAM, and a write could be discarded or take the defaults "
                "path. Nothing was written. A second machine or a battery "
                "problem can cause this; it is a refusal by design.");
      } else if (Result->Reason == VtxEnableReasonPlan) {
        StrCat (Explain, ExplainSize, &Pos,
                "The checksum arithmetic and a full recomputation over the "
                "image with the new byte disagree. That means the derived "
                "model is not this image's model, so nothing is written. This "
                "is a refusal by design; a BIOS update is the safe path.");
      } else if (Result->Reason == VtxEnableReasonBattery) {
        StrCat (Explain, ExplainSize, &Pos,
                "The CMOS valid-RAM bit (0x0D bit 7) is clear: the battery may "
                "be failing, so a setting written now may not persist. No "
                "write is offered until the battery/RTC is repaired.");
      } else {
        StrCat (Explain, ExplainSize, &Pos,
                "The ROM analysis refused with ");
        StrCat (Explain, ExplainSize, &Pos, Result->ReasonCode);
        StrCat (Explain, ExplainSize, &Pos, ": ");
        if (Result->Detail != NULL) {
          StrCat (Explain, ExplainSize, &Pos, (CHAR8 *)Result->Detail);
        } else {
          StrCat (Explain, ExplainSize, &Pos,
                  "no safe write plan could be derived from this image");
        }
        StrCat (Explain, ExplainSize, &Pos,
                ". Without a derived bit and a verified checksum, nothing is "
                "written. What would help: a BIOS update from the board "
                "vendor, or the virtualization option in the firmware's own "
                "setup menu.");
      }
      return;

    case VtxEnableOffer:
    default:
      StrCat (Headline, HeadlineSize, &Pos,
              "This firmware has locked virtualization off - [V] for the one-bit change");
      StrCat (Explain, ExplainSize, &Pos,
              "This firmware has locked virtualization off. The CPU supports "
              "it. The setting is one bit in the board's NVRAM (");
      AppendCmosTarget (Explain, ExplainSize, &Pos, Result);
      StrCat (Explain, ExplainSize, &Pos,
              "). ");
      if (Result->ChecksumCount > 0) {
        StrCat (Explain, ExplainSize, &Pos,
                "The firmware checks this NVRAM with a 16-bit sum stored at "
                "CMOS 0x");
        StrCatHex (Explain, ExplainSize, &Pos,
                   Result->Checksums[0].StorageHi, 2);
        StrCat (Explain, ExplainSize, &Pos, "/0x");
        StrCatHex (Explain, ExplainSize, &Pos,
                   Result->Checksums[0].StorageLo, 2);
        StrCat (Explain, ExplainSize, &Pos,
                "; it was recomputed over the unmodified image and matches "
                "(0x");
        StrCatHex (Explain, ExplainSize, &Pos, Result->Computed[0], 4);
        StrCat (Explain, ExplainSize, &Pos,
                "), so the write can be checksummed correctly. ");
        if (Result->CoversTarget) {
          StrCat (Explain, ExplainSize, &Pos,
                  "The plan is: byte 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->Plan.Index[0], 2);
          StrCat (Explain, ExplainSize, &Pos, " 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->OldValue, 2);
          StrCat (Explain, ExplainSize, &Pos, " -> 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->NewValue, 2);
          StrCat (Explain, ExplainSize, &Pos, ", then the checksum bytes 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->Plan.Index[1], 2);
          StrCat (Explain, ExplainSize, &Pos, "/0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->Plan.Index[2], 2);
          StrCat (Explain, ExplainSize, &Pos, " to 0x");
          StrCatHex (Explain, ExplainSize, &Pos, Result->NewChecksum, 4);
          StrCat (Explain, ExplainSize, &Pos, ". ");
        } else {
          StrCat (Explain, ExplainSize, &Pos,
                  "This byte is outside the checksum's coverage, so only the "
                  "data bit is written. ");
        }
      }
      StrCat (Explain, ExplainSize, &Pos,
              "After this change the system will reboot, and hopefully "
              "virtualization will be enabled. This is best-effort: if the "
              "firmware rejects the change it will load its defaults and the "
              "setting will revert - no harm to your data.");
      return;
  }
}
