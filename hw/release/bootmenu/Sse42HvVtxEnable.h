/** @file
  The boot manager's "enable virtualization" flow: decision tree, ROM-derived
  NVRAM plan, verify-before-write, and the exact user-facing text.

  WHAT THIS MODULE IS
  -------------------
  The hypervisor normally enables VT-x / AMD-V itself when the firmware left
  the feature unlocked (DxeMain.c: the CPU gate writes IA32_FEATURE_CONTROL or
  clears VM_CR.SVMDIS, reads it back, and proceeds).  This module is the
  FALLBACK for the one state software cannot fix: the firmware has *locked*
  the feature off (IA32_FEATURE_CONTROL = LOCK=1, VMXON=0; VM_CR = SVMDIS=1,
  LOCK=1).  There the only path is the board's NVRAM setup bit, and the plan
  for touching it must be derived from the ROM and verified against the live
  CMOS before a single byte is written (docs/CMOS_TOGGLE_DESIGN.md).

  The decision is deliberately *not* "hypervisor inactive -> offer a write":

    1. hypervisor active                    -> no action
    2. CPU has no hardware virtualization    -> no action, say so (no firmware
                                                change can help)
    3. feature present, firmware did NOT lock -> no action: software can enable
                                                it (and the driver does), so the
                                                right message is "no BIOS change
                                                needed"
    4. feature present, firmware DID lock     -> read the ROM, derive the bit,
                                                verify the checksum, explain,
                                                confirm, write, cold reset,
                                                report after the reboot

  The three outcomes of the ROM read are kept distinct:

    * a derived bit  -> the offer;
    * NO_GATE        -> "this BIOS does not lock the feature; no NVRAM change
                        is needed" (on AMD that is genuinely actionable: we can
                        enable SVM ourselves);
    * a refusal      -> show the reason, offer nothing, say what would be
                        needed (a BIOS update or a manual setting).

  WHAT IS PURE AND WHAT IS NOT
  ----------------------------
  This file and Sse42HvVtxEnable.c are freestanding: no UEFI headers, no
  libc, no allocation, no I/O of their own.  The caller injects the CMOS
  access through VTX_ENABLE_CMOS_IO, so the same code is compiled by the
  firmware and by tools/bios/test_vtx_enable.py with a mock.  The UEFI
  adapter (file dump, ROM read, reset, screen) lives in Sse42HvBootMenu.c.

  READ-ONLY UNTIL THE CONFIRMATION
  --------------------------------
  VtxEnableDecide() reads no device; it consumes values the caller read.  The
  only functions that write are VtxEnableApplyPlan() (through the injected
  CMOS I/O) and the UEFI adapter's dump/reset, and they are only called after
  the checksum verify and the explicit confirmation.

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_VTX_ENABLE_H_
#define SSE42HV_VTX_ENABLE_H_

#include "vtx_types.h"
#include "vtx_rom_analyse.h"

//
// The logical CMOS image is 256 bytes on every board this flow supports.
//
#define VTX_ENABLE_CMOS_BYTES  256u

//
// A plan writes at most three bytes: the data byte, then the checksum high
// byte, then the low byte.  The order is deliberate (docs/CMOS_TOGGLE_DESIGN
// section 4.4): an interrupted write leaves a detectable bad checksum, not a
// silent wrong setting.
//
#define VTX_ENABLE_MAX_WRITES  3u

//
// Version of the plan/result vocabulary.  A test that reads it can tell two
// builds apart; a field that changes meaning bumps this.
//
#define VTX_ENABLE_VERSION  1u

typedef enum {
  VtxCpuVendorIntel = 0,
  VtxCpuVendorAmd,
  VtxCpuVendorOther
} VTX_ENABLE_CPU_VENDOR;

/**
  The CPU facts the decision needs.  Read by the caller (AsmCpuid /
  AsmReadMsr64 in firmware), never by the pure module.

  HypervisorActive is the boot menu's existing gate result: it is the FIRST
  condition, so an inactive hypervisor is never masked by this flow.
**/
typedef struct {
  VTX_ENABLE_CPU_VENDOR  Vendor;
  BOOLEAN                CpuHasFeature;   ///< Intel CPUID.1:ECX[5]; AMD CPUID.80000001H:ECX[2]
  BOOLEAN                HypervisorActive;

  //
  // Intel: IA32_FEATURE_CONTROL (MSR 0x3A).  Bit 0 LOCK, bit 2 VMXON outside
  // SMX.  AMD: VM_CR (MSR 0xC0010114), bit 3 LOCK, bit 4 SVMDIS; EFER (MSR
  // 0xC0000080) bit 12 SVME.
  //
  UINT64                 FeatureControl;
  UINT64                 VmCr;
  UINT64                 Efer;

  //
  // Identity for the explanation and the log ("CMOS 0xAA bit 7" must name
  // this machine's derived value, so the caller passes the analysis).
  //
  CONST CHAR8            *CpuName;
} VTX_ENABLE_CPU;

/**
  What the boot menu should do.  Each value maps to exactly one user-visible
  sentence; a test asserts the mapping by value, not by string matching.
**/
typedef enum {
  VtxEnableHypervisorActive = 0,   ///< the gate is satisfied: no flow at all
  VtxEnableNoCapability,           ///< CPU lacks VT-x/SVM (branch C)
  VtxEnableAlreadyEnabled,         ///< firmware enabled it; a later stage failed
  VtxEnableNotLocked,              ///< software can enable it: no BIOS change (branch A)
  VtxEnableOffer,                  ///< locked off + derived bit: the offer (branch B)
  VtxEnableNoGate,                 ///< ROM says firmware does not gate it
  VtxEnableRefused,                ///< named refusal; nothing offered
  VtxEnableAlreadyAttempted,       ///< NVRAM bit already 1 but still locked: reverted
  VtxEnableCount
} VTX_ENABLE_DECISION;

/**
  The refusal/short-circuit reason.  Codes are stable ASCII, used by the log
  and by tests; the human sentence is built from Reserved + the derived
  values so it can never drift from what was checked.
**/
typedef enum {
  VtxEnableReasonNone = 0,
  VtxEnableReasonChecksum,         ///< NVRAM checksum does not match
  VtxEnableReasonBattery,          ///< CMOS valid-RAM bit clear
  VtxEnableReasonRomRead,          ///< VtxReadRom failed
  VtxEnableReasonCmos,             ///< the live CMOS could not be read
  VtxEnableReasonRomRefused,       ///< VtxRomAnalyse refused
  VtxEnableReasonNoTarget,         ///< analysis produced no CMOS target
  VtxEnableReasonNoChecksum,       ///< no checksum covers the target
  VtxEnableReasonAlreadyBit,       ///< target bit already set, still locked
  VtxEnableReasonPlan,             ///< the delta and the full recomputation disagree
  VtxEnableReasonWriteFailed,      ///< read-back did not match the plan
  VtxEnableReasonCount
} VTX_ENABLE_REASON;

/**
  The bytes a confirmed write will touch, in order.
**/
typedef struct {
  UINT8  Count;
  UINT8  Index[VTX_ENABLE_MAX_WRITES];   ///< logical CMOS indices (0..0xFF)
  UINT8  Old[VTX_ENABLE_MAX_WRITES];
  UINT8  New[VTX_ENABLE_MAX_WRITES];
} VTX_ENABLE_PLAN;

/**
  The full result of one decision.  Everything the screen and the log need is
  here, derived; nothing is re-read when the user later presses [Y].
**/
typedef struct {
  UINT32                 Version;
  VTX_ENABLE_DECISION    Decision;
  VTX_ENABLE_REASON      Reason;
  CONST CHAR8            *ReasonCode;    ///< stable ASCII, e.g. "REFUSED_CHECKSUM"
  CONST CHAR8            *Detail;        ///< static refusal detail, when one exists

  //
  // The derived target, verbatim from VtxRomAnalyse: never a constant.
  //
  BOOLEAN                HasTarget;
  VTX_TARGET             Target;         ///< AMI_CMOS / AWARD_CMOS / AMD_SVM
  VTX_CMOS_BANK          Bank;           ///< standard / extended
  UINT32                 CmosLogical;    ///< 0xAA, or 0x2A+0x80, from the analysis
  UINT8                  CmosBit;        ///< 0..7
  UINT16                 CmosMask;
  UINT32                 SetupToken;
  CONST CHAR8            *CoreName;      ///< "AMI95", "Phoenix-Award 6.00PG", "AMD SVM"
  CONST CHAR8            *BiosVersion;  ///< the image's own version string

  //
  // The checksum(s) that make the write safe.  Verified is only TRUE when
  // every recorded checksum recomputed over the unmodified image equals its
  // stored big-endian word.
  //
  UINT8                  ChecksumCount;
  VTX_CHECKSUM           Checksums[VTX_MAX_CHECKSUMS];
  BOOLEAN                ChecksumVerified;
  UINT16                 Computed[VTX_MAX_CHECKSUMS];
  UINT16                 Stored[VTX_MAX_CHECKSUMS];
  BOOLEAN                CoversTarget;

  //
  // The plan: empty unless Decision == VtxEnableOffer and the checksum
  // verified.  Data byte first, then the covered checksum bytes.
  //
  VTX_ENABLE_PLAN        Plan;

  //
  // The old/new value and checksum for the dry-run screen and the log.
  //
  UINT8                  OldValue;
  UINT8                  NewValue;
  UINT16                 OldChecksum;
  UINT16                 NewChecksum;
} VTX_ENABLE_RESULT;

/**
  The CMOS access the flow needs.  Implemented over IoLib in firmware and over
  an array in the host test.  ReadAll fills 256 logical bytes (both banks);
  WriteByte/ReadByte take a LOGICAL index 0..0xFF, so the bank split is the
  implementation's job (ports 0x70/0x71 for < 0x80, 0x72/0x73 for >= 0x80).
**/
typedef struct {
  VOID      *Context;
  BOOLEAN  (*ReadAll)  (VOID *Context, UINT8 *Cmos, UINTN Size);
  UINT8    (*ReadByte) (VOID *Context, UINT8 LogicalIndex);
  BOOLEAN  (*WriteByte)(VOID *Context, UINT8 LogicalIndex, UINT8 Value);
} VTX_ENABLE_CMOS_IO;

/**
  Run the decision tree.  Pure: it reads no device, writes nothing, and never
  looks at a database.  The caller passes the analysis (or NULL when the ROM
  read or analysis failed, with @p RomReason naming that failure).

  @param[in]  Cpu        The CPU facts and the gate result.
  @param[in]  Analysis   VtxRomAnalyse() output, or NULL.
  @param[in]  RomReason  Static reason when Analysis is NULL (may be NULL).
  @param[in]  Cmos       The live 256-byte CMOS image.
  @param[in]  CmosValid  FALSE when the CMOS could not be read.
  @param[out] Result     Filled on return; zeroed first.

  @retval TRUE   Result->Decision is VtxEnableOffer and the plan is verified.
  @retval FALSE  No write is offered; Result explains why.
**/
BOOLEAN
VtxEnableDecide (
  IN  CONST VTX_ENABLE_CPU      *Cpu,
  IN  CONST VTX_ROM_ANALYSIS    *Analysis,
  IN  CONST CHAR8               *RomReason,
  IN  CONST UINT8               *Cmos,
  IN  BOOLEAN                    CmosValid,
  OUT VTX_ENABLE_RESULT         *Result
  );

/**
  Recompute one derived checksum over a CMOS image and compare it with the
  stored big-endian word.  Exposed so the test can prove the arithmetic on
  synthetic images with and without each exclusion.

  @retval TRUE   computed == stored; @p Computed receives the computed word.
**/
BOOLEAN
VtxEnableCheckChecksum (
  IN  CONST UINT8         *Cmos,
  IN  UINTN                CmosSize,
  IN  CONST VTX_CHECKSUM  *Sum,
  OUT UINT16              *Computed
  );

/**
  Execute a verified plan through the injected CMOS I/O, in plan order, then
  read the whole image back and recompute every checksum.  A read-back that
  differs from the plan, or a checksum that no longer matches, is a failure;
  the caller must report it and must not retry with another value.

  @retval TRUE   every planned byte read back exactly and the checksums verify.
**/
BOOLEAN
VtxEnableApplyPlan (
  IN  CONST VTX_ENABLE_CMOS_IO  *Io,
  IN  CONST VTX_ENABLE_RESULT   *Result,
  OUT UINT8                     *ReadBack,
  IN  UINTN                      ReadBackSize
  );

/**
  True when the plan only changes bits inside @p Mask (the one derived bit):
  the write cannot disturb a neighbour even if the image has other settings in
  the same byte.  A test asserts this for every derived mask.
**/
BOOLEAN
VtxEnablePlanIsSingleBit (
  IN CONST VTX_ENABLE_RESULT  *Result
  );

/**
  Build the user-visible text for a result.  Two buffers:

    Headline  one short line for the status row / the [D] page;
    Explain   the full paragraph shown before the confirmation.  It uses the
              derived index, bit, checksum storage and old/new values verbatim
              - never a generic sentence.

  The formatter is the module's own (no PrintLib), so the same text is
  asserted by the host test that drives the firmware code.
**/
VOID
VtxEnableDescribe (
  IN  CONST VTX_ENABLE_RESULT  *Result,
  OUT CHAR8                    *Headline,
  IN  UINTN                     HeadlineSize,
  OUT CHAR8                    *Explain,
  IN  UINTN                     ExplainSize
  );

/**
  The stable ASCII name of a decision/reason, for the log and for assertions.
**/
CONST CHAR8 *
VtxEnableDecisionName (
  IN VTX_ENABLE_DECISION  Decision
  );

CONST CHAR8 *
VtxEnableReasonName (
  IN VTX_ENABLE_REASON  Reason
  );

#endif // SSE42HV_VTX_ENABLE_H_
