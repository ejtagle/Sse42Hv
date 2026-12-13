/** @file
  The hypervisor's refusal record: WHY the driver did not install.

  The driver refuses on a CPU it cannot virtualize, and it refuses for a dozen
  different reasons - the CPU gate (not Intel, no VT-x, IA32_FEATURE_CONTROL
  locked), a failed boot KAT (the emulator KAT, crypto, the x2APIC forwarding
  test, the AP lifecycle table, ...), VmxHostPrepare, VmxInitialize/VMXON, the
  ACPI/MADT work, the protocol install or the deferred launch gate.  Before
  this file existed, the only channel for those reasons was DEBUG() on a serial
  port the target board does not have; the boot menu could see nothing but the
  entry point's status.

  So the driver fills one of these records at the point of refusal and
  installs it as gSse42HvRefusalProtocolGuid, on a handle of its own, from
  memory that outlives the image.  That matters: EDK II's StartImage() UNLOADS
  a driver image whose entry point returned an error, so a record living in the
  driver's .data would be freed under the menu.  The record is therefore
  allocated from runtime pool before the decision, and the protocol is
  installed on a dedicated handle - neither is torn down by the image unload -
  and the boot menu reads it after StartImage() returns.

  The contract is: the record is READ-ONLY for every consumer; the driver
  writes it once, before returning the error.  Stage, Step/StepCount and the
  two raw values exist so one photograph of the menu's `D` screen names the
  failing step, not just the subsystem.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_REFUSAL_H_
#define SSE42HV_REFUSAL_H_

#include <Uefi.h>

//
// 'S42R' - cheap sanity check for a record that crossed a protocol boundary.
//
#define SSE42HV_REFUSAL_SIGNATURE  SIGNATURE_32 ('S', '4', '2', 'R')
#define SSE42HV_REFUSAL_VERSION    1u

//
// Where the refusal happened.  The order is the driver's own order: a later
// stage means more of the machine had already been set up, which is a
// different bug from an early refusal.
//
typedef enum {
  Sse42HvRefusalStageNone = 0,
  Sse42HvRefusalStageCpuGate,       ///< ShouldRunHere(): vendor, family, VT-x, FEATURE_CONTROL, caps
  Sse42HvRefusalStageHostPrepare,   ///< VmxHostPrepare(): relocated image, GDT/TSS/IDT, page tables, arena
  Sse42HvRefusalStageKat,           ///< a named boot self-test / KAT
  Sse42HvRefusalStageVmxCaps,       ///< the VMX capability MSRs (pin/proc/exit/entry controls)
  Sse42HvRefusalStageVmxEnable,     ///< CR4.VMXE and the VMXON region's revision/alignment
  Sse42HvRefusalStageVmxOn,         ///< the VMXON instruction itself
  Sse42HvRefusalStageVmcs,          ///< VMCS allocation, controls, host/guest state
  Sse42HvRefusalStageApBringup,     ///< AP start, park VMCS, SIPI probe
  Sse42HvRefusalStageAcpi,          ///< MADT rewrite / S3 policy / ACPI scanner
  Sse42HvRefusalStageDeferred,      ///< the ExitBootServices launch gate
  Sse42HvRefusalStageProtocol,      ///< the presence protocol install
  Sse42HvRefusalStageSvmProbe,      ///< AMD-V detection: vendor, CPUID.80000001H, VM_CR
  Sse42HvRefusalStageSvmEnable,     ///< clearing VM_CR.SVMDIS / setting EFER.SVME
  Sse42HvRefusalStageSvmLaunch,     ///< the AMD-V minimal VMRUN bring-up test
  Sse42HvRefusalStageMax
} SSE42HV_REFUSAL_STAGE;

#define SSE42HV_REFUSAL_NAME_MAX    32
#define SSE42HV_REFUSAL_DETAIL_MAX  160

typedef struct {
  //
  // Identity: Signature must be SSE42HV_REFUSAL_SIGNATURE and Version
  // SSE42HV_REFUSAL_VERSION, or the consumer must ignore the record.
  //
  UINT32      Signature;
  UINT32      Version;

  //
  // Where: Stage is the SSE42HV_REFUSAL_STAGE, StageName is the driver's own
  // subsystem name ("CPU gate", "Emulator KAT", "VmxInitialize", ...).
  //
  UINT32      Stage;
  UINT32      Step;          ///< 0-based failing check inside the stage; 0 = not a step
  UINT32      StepCount;     ///< checks the stage contains; 0 = unknown
  UINT32      Failed;        ///< failing checks, when the stage counts them

  //
  // What: the status the entry point returns, the raw facts that classify the
  // failure, and the verbatim sentence (ASCII; the menu prints it as-is).
  //
  // VMXON failures use all four values (v60, E7500/E7300 class boards):
  //   Value0 = IA32_VMX_BASIC as read
  //   Value1 = the revision ID written into the VMXON region (bits 30:0)
  //   Value2 = CR4 before CR4.VMXE was set
  //   Value3 = CR4 after  CR4.VMXE was set
  // The VMXON instruction's own error code (0 = success) is in Detail.
  //
  EFI_STATUS  Status;
  UINT64      Value0;
  UINT64      Value1;
  UINT64      Value2;
  UINT64      Value3;

  CHAR8       StageName[SSE42HV_REFUSAL_NAME_MAX];
  CHAR8       Detail[SSE42HV_REFUSAL_DETAIL_MAX];
} SSE42HV_REFUSAL;

//
// Driver-side producers (Sse42HvRefusal.c).  There is one record per boot; the
// first refusal wins.  Sse42HvRefusalInit() is called at driver entry, before
// the CPU gate, so the refusal path never allocates.
//
VOID
Sse42HvRefusalInit (
  VOID
  );

//
// Stop publishing records: called when the driver reaches the deferred launch,
// where boot services may already be unusable (the launch itself is
// allocation-free on purpose).  The record is still filled and logged after
// this; only the InstallProtocolInterface is suppressed.
//
VOID
Sse42HvRefusalDisarm (
  VOID
  );

VOID
Sse42HvRefuse (
  IN UINT32       Stage,
  IN CONST CHAR8  *StageName,
  IN EFI_STATUS   Status,
  IN CONST CHAR8  *Format,
  ...
  );

VOID
Sse42HvRefuseEx (
  IN UINT32       Stage,
  IN CONST CHAR8  *StageName,
  IN EFI_STATUS   Status,
  IN UINT64       Value0,
  IN UINT64       Value1,
  IN UINT64       Value2,
  IN UINT64       Value3,
  IN UINT32       Step,
  IN UINT32       StepCount,
  IN UINT32       Failed,
  IN CONST CHAR8  *Format,
  ...
  );

#endif // SSE42HV_REFUSAL_H_
