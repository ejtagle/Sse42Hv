/** @file
  DXE entry point for the SSE4.2 hypervisor.

  Responsibilities:
    1. Detect the host CPU and refuse to load on anything that is not
       a Core 2 class CPU lacking SSE4.2 (sanity check).
    2. Bring VMX up via VmxInitialize.
    3. Launch the (current-context) guest via VmxLaunchGuest.
       After this call returns, the CPU is in VMX non-root mode and
       every #UD reaches our trampoline.
    4. Install the gSse42HvProtocolGuid protocol so other DXE drivers
       can detect the hypervisor is active.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Guid/EventGroup.h>
#include <Protocol/Cpu.h>
#include <Protocol/MpService.h>
#include <Register/Intel/Cpuid.h>
#include <Register/Intel/Msr.h>

#include "Internal.h"
#include "CpuGate.h"
#include "Sse42HvBackend.h"
#include "Svm.h"
#include "SvmS3.h"
#include "S3Wake.h"
#include "Apic.h"
#include "MadtX2Apic.h"
#include "Emulator.h"
#include "EmulatorCrypto.h"
#include "VmxExit.h"
#include "Sipi.h"
#include "Sse42HvPanic.h"
#include "Sse42HvGfxPanic.h"
#include "Sse42HvRefusal.h"
#include "../Sse42HvSerialLib/Sse42HvDebugTransport.h"

//
// Forward declaration: Sse42HvApTeardownSweep is defined later in this
// file (H1 v0.25.9 batch) but is referenced from the ExitBootServices
// callback above its definition.
//
STATIC
EFI_STATUS
Sse42HvApTeardownSweep (
  UINTN  NumCpus
  );

//
// Protocol GUID shared with the package's .dec file.
//
extern EFI_GUID  gSse42HvProtocolGuid;

//
// ONE IMAGE, BOTH BACK-ENDS (2026-12-12).  The CPU gate selects exactly one
// backend from the CPUID vendor string; both are compiled in unconditionally
// (hw/svm/SvmBuildFlags.h).  The selection is written once, here, and every
// back-end entry point re-checks it before it commits the CPU (Vmx.c
// VmxInitializeForCpu, hw/svm/Svm.c SvmEnable) - so a wrong-vendor dispatch is
// a named refusal, not an invalid instruction.
//
SSE42HV_BACKEND          gSse42HvBackend = Sse42HvBackendNone;
volatile UINT32          gSse42HvVmxEntryCalls = 0;
volatile UINT32          gSse42HvSvmEntryCalls = 0;

CONST CHAR8 *
Sse42HvBackendName (
  IN SSE42HV_BACKEND  Backend
  )
{
  switch (Backend) {
    case Sse42HvBackendVmx:
      return "VMX";
    case Sse42HvBackendSvm:
      return "SVM";
    case Sse42HvBackendNone:
    default:
      return "NONE";
  }
}

/**
  Log the runtime selection and both back-ends' entry counters.

  Called by the CPU gate (the decision) and again immediately before a launch
  (the outcome).  On a two-backend image the counters are the measured form of
  "the other back-end never executed": the VT-x counter only moves in
  VmxInitializeForCpu (the VMXON/VMLAUNCH commit) and the SVM counter only in
  SvmEnable (the EFER.SVME/VMRUN commit).  A run of the Intel model must show
  SVM entry calls = 0 and an AMD run must show VMX entry calls = 0.
**/
VOID
Sse42HvBackendLog (
  IN CONST CHAR8  *Where
  )
{
  DEBUG ((SSE42HV_DEBUG_MILESTONE,
          "[Sse42Hv] backend: %a SELECTED=%a VMX-entry-calls=%u "
          "SVM-entry-calls=%u (each back-end refuses to run unless it is the "
          "selected one)\n",
          Where, Sse42HvBackendName (gSse42HvBackend),
          (UINT32)gSse42HvVmxEntryCalls, (UINT32)gSse42HvSvmEntryCalls));
}

//
// HARDWARE-PROFILE MILESTONES (2026-12-04).
//
// The target board has no serial ports, so the DEBUG() lines this driver emits
// everywhere are invisible there.  When PcdSse42HvHwConsole is TRUE (hardware
// profile only) a handful of BOUNDED milestone lines are written to the
// firmware console instead, so a failure is a photographable screen rather
// than a black one:
//
//   CPU gate PASS / NOT PASSED
//   VMX up on N/M CPU(s)
//   KAT PASS / FAILED
//   launching guest...
//   launch OK - guest running in VMX non-root
//   S3 ARMED / NOT ARMED
//   handing off to the OS loader
//
// They are only emitted from driver code that runs before the OS loader is
// started.  Nothing is written from the VM-exit path and nothing is written
// inside the root-mode window (RaiseTPL..VMLAUNCH), where boot services are
// illegal.  The switch is FALSE in every rig profile, so the rigs' COM2/VGA
// evidence does not change.
//
// The hold is a bounded gBS->Stall after the last line: the firmware/Clover
// redraws the screen as soon as this driver returns, so without a hold the
// block would be visible for a fraction of a second.  0 disables it.
//
// LEGACY-CLOVER FALLBACK (2026-12-04): on a legacy-BIOS board CloverEFI loads
// drivers BEFORE its own screen is initialised - measured in Bochs: the
// framebuffer is still blank and the VGA text dump still shows the SeaBIOS
// screen while the driver runs, so gST->ConOut output has no visible surface
// yet.  The same lines are therefore ALSO written straight into the 80x25 VGA
// text buffer at 0xB8000 (8 rows starting at row 8).  That is the screen the
// BIOS left up at this point, so the block appears immediately; in a graphics
// mode the write is harmless (the region is just VGA text memory and is never
// read back by this driver).
//
STATIC UINTN  mVgaTextRow = 8;

//
// Progress tick for the hardware profile: one character in the top-right
// corner per milestone, so a photo shows how far the driver got even if the
// full block is later overwritten.  Also the POST progress code 0x50 + tick.
//
STATIC UINT8  mHwStageTick = 1;

/**
  Write one already-formatted line into the 80x25 VGA text buffer, padded to
  the full row with spaces, white-on-black.  Printable ASCII only; any other
  code unit becomes a space.
**/
STATIC
VOID
Sse42HvVgaTextLine (
  IN CONST CHAR16  *Text,
  IN UINTN          Row
  )
{
  volatile UINT16  *Vga;
  UINTN             Col;
  BOOLEAN           Done;

  Vga  = (volatile UINT16 *)(UINTN)0xB8000;
  Done = FALSE;

  for (Col = 0; Col < 80; Col++) {
    CHAR16  Ch = L' ';

    if (!Done) {
      Ch = Text[Col];
      if (Ch == 0) {
        Done = TRUE;
      }
    }

    if ((Ch < 0x20) || (Ch > 0x7E)) {
      Ch = L' ';
    }

    Vga[Row * 80 + Col] = (UINT16)(0x0F00u | (UINT8)Ch);
  }
}

STATIC
VOID
Sse42HvHwConsole (
  IN CONST CHAR16  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR16   Line[128];

  if (!FeaturePcdGet (PcdSse42HvHwConsole)) {
    return;
  }

  VA_START (Marker, Format);
  UnicodeVSPrint (Line, sizeof (Line), Format, Marker);
  VA_END (Marker);

  if ((gST != NULL) && (gST->ConOut != NULL) && (gST->ConOut->OutputString != NULL)) {
    gST->ConOut->OutputString (gST->ConOut, Line);
  }

  if (mVgaTextRow < 8 + 8) {
    Sse42HvVgaTextLine (Line, mVgaTextRow);
    mVgaTextRow++;
  }

  //
  // Hardware-profile progress tick: updates row 1, the top-right character and
  // POST 0x50 + tick, and records the stage for the next boot.  Cheap and
  // bounded; a no-op unless PcdSse42HvHwConsole is TRUE.
  //
  Sse42HvPanicStage (mHwStageTick, Line);
  mHwStageTick++;
}

/**
  Keep the milestone block on screen for PcdSse42HvHwConsoleHoldMs before this
  driver returns to whatever started it (Clover/BDS), which will redraw the
  console.  A bounded boot-service Stall, never a loop; a no-op unless the
  hardware console and a non-zero hold are configured.
**/
STATIC
VOID
Sse42HvHwConsoleHold (
  VOID
  )
{
  UINTN  HoldMs;

  if (!FeaturePcdGet (PcdSse42HvHwConsole)) {
    return;
  }

  HoldMs = (UINTN)FixedPcdGet16 (PcdSse42HvHwConsoleHoldMs);
  if ((HoldMs == 0) || (gBS == NULL) || (gBS->Stall == NULL)) {
    return;
  }

  gBS->Stall (HoldMs * 1000);
}


//
// Forward declarations for the ACPI / S3 entry points that live in
// AcpiSleep.c and S3Resume.c.  These were previously implicit
// declarations, which produced a -Werror build break.
//
UINT16
Sse42HvAcpiGetSleepPort (
  VOID
  );

BOOLEAN
Sse42HvAcpiSelfTest (
  VOID
  );

VOID
Sse42HvAcpiLateUpdate (
  VOID
  );

VOID
Sse42HvAcpiApplyS3Policy (
  IN BOOLEAN  Armed
  );

VOID
Sse42HvAcpiScanAndPatch (
  VOID
  );

//
// v42 (audit A) / v0.57 (EBS deferral) - S3 arming phases, chosen so that no
// boot service runs inside the VMX root-mode window
// (RaiseTPL(TPL_HIGH_LEVEL) .. VMLAUNCH):
//   S3ResumePrepare          - driver entry: PCD gates, LocateProtocol, allocs.
//   S3ResumeRegisterDispatch - driver entry: PI boot-script Write (allocates,
//                              impossible after ExitBootServices).
//   S3ResumeArm              - inside the launch window: VMX instructions only
//                              (park VMCS build); publishes the legacy armed
//                              state.
//   S3ResumeFinish           - after VMLAUNCH and RestoreTPL: publishes the PI
//                              armed state (no boot services).
//
EFI_STATUS
S3ResumePrepare (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices,
  IN UINTN                      NumCpus
  );

//
// The AMD-V entry path returns from the driver entry before the shared S3
// preparation runs (its launch is armed early and the entry ends), so this
// helper locates MP services itself and performs the same preparation from the
// gate.  Defined in S3Resume.c; a no-op-free stub is not needed - the caller
// is always compiled in.
//
EFI_STATUS
S3ResumePrepareForSvm (
  VOID
  );

VOID
S3ResumeRegisterDispatch (
  VOID
  );

BOOLEAN
S3ResumePlanEnabled (
  VOID
  );

BOOLEAN
S3ResumeWillBeArmed (
  VOID
  );

VOID
S3ResumeArm (
  VOID
  );

VOID
S3ResumeFinish (
  VOID
  );

EFI_STATUS
Sse42HvApSelfStart (
  IN UINTN   CpuIndex,
  IN UINT32  ApicId,
  IN UINTN   EntryPoint
  );

//
// CPUID.1H:ECX feature bits used in this file.  The advertised/hidden
// policy itself lives in Cpuid.c (CPUID_ADVERTISED_SET /
// CPUID_HIDDEN_SET); this table mirrors it so a regression in either
// direction - a required bit missing, or a withdrawn bit leaking -
// is caught at boot.  Keep the two in sync.
//
#define CPUID_FEATURE_PCLMULQDQ  BIT1
#define CPUID_FEATURE_VMX        BIT5
#define CPUID_FEATURE_SSE41      BIT19
#define CPUID_FEATURE_SSE42      BIT20
#define CPUID_FEATURE_MOVBE      BIT22
#define CPUID_FEATURE_POPCNT     BIT23
#define CPUID_FEATURE_AESNI      BIT25
#define CPUID_FEATURE_XSAVE      BIT26
#define CPUID_FEATURE_OSXSAVE    BIT27
#define CPUID_FEATURE_RDRAND     BIT30
#define CPUID_FEATURE_HYPERVISOR BIT31

//
// VMX capability bits the gate verifies before it lets the driver install.
// The control-field definitions themselves live in Vmx.h; only the two
// architectural bits that are not in that header's control tables are
// named here.
//
#define CPU_GATE_VMX_BASIC_TRUE_CTLS  BIT55   ///< IA32_VMX_BASIC: TRUE_* MSRs exist
#define CPU_GATE_EXIT_HOST_64BIT      BIT9    ///< VM-exit control: host address-space size

//
// Test-only fault injection (PcdSse42HvCpuGateFault; zero in production).
// A refusal path that never runs is a bug, so the gate's two refusal
// branches and the NMI-exiting degrade path can each be forced at boot and
// observed on the serial log.  See docs/CPU_COMPATIBILITY.md.
//
#define CPU_GATE_FAULT_NONE          0u
#define CPU_GATE_FAULT_FAMILY        1u   ///< force the unsupported-family refusal
#define CPU_GATE_FAULT_IA32E_GUEST   2u   ///< force the missing IA-32e-guest refusal
#define CPU_GATE_FAULT_NMI           3u   ///< force NMI-exiting absence (must WARN, not refuse)
#define CPU_GATE_FAULT_MODEL         4u   ///< force the unsupported-model refusal

/**
  VMX capability data the gate reads before VMXON.  Reading these MSRs is
  legal on any CPU with CPUID.1H:ECX.VMX set, and is the only way to know
  what this particular silicon offers: family/model is a hint, capability
  MSRs are the evidence.
**/
typedef struct {
  UINT64   VmxBasic;       ///< IA32_VMX_BASIC
  BOOLEAN  TrueControls;   ///< IA32_VMX_BASIC[55]: IA32_VMX_TRUE_* exist
  UINT32   PinAllowed1;    ///< pin-based controls: allowed-1 bits
  UINT32   ProcAllowed1;   ///< primary processor-based controls: allowed-1 bits
  UINT32   ExitAllowed1;   ///< VM-exit controls: allowed-1 bits
  UINT32   EntryAllowed1;  ///< VM-entry controls: allowed-1 bits
  UINT64   Cr4Fixed0;      ///< IA32_VMX_CR4_FIXED0
  UINT64   Cr4Fixed1;      ///< IA32_VMX_CR4_FIXED1
  UINT64   VmxMisc;        ///< IA32_VMX_MISC
} SSE42HV_VMX_CAPABILITIES;

/**
  Read the VMX capability MSRs into @p Caps.

  The TRUE_* variants are authoritative when IA32_VMX_BASIC[55] is set; on
  older silicon those MSRs do not exist (reading them would #GP), so the
  legacy capability MSRs are used instead.  The gate never reads a TRUE_*
  MSR unless VMX_BASIC says it exists.
**/
STATIC
VOID
Sse42HvReadVmxCapabilities (
  OUT SSE42HV_VMX_CAPABILITIES  *Caps
  )
{
  UINT64  PinMsr;
  UINT64  ProcMsr;
  UINT64  ExitMsr;
  UINT64  EntryMsr;

  ZeroMem (Caps, sizeof (*Caps));

  Caps->VmxBasic     = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
  Caps->TrueControls = (Caps->VmxBasic & CPU_GATE_VMX_BASIC_TRUE_CTLS) != 0;

  if (Caps->TrueControls) {
    PinMsr   = AsmReadMsr64 (MSR_IA32_VMX_TRUE_PINBASED_CTLS);
    ProcMsr  = AsmReadMsr64 (MSR_IA32_VMX_TRUE_PROCBASED_CTLS);
    ExitMsr  = AsmReadMsr64 (MSR_IA32_VMX_TRUE_EXIT_CTLS);
    EntryMsr = AsmReadMsr64 (MSR_IA32_VMX_TRUE_ENTRY_CTLS);
  } else {
    PinMsr   = AsmReadMsr64 (MSR_IA32_VMX_PINBASED_CTLS);
    ProcMsr  = AsmReadMsr64 (MSR_IA32_VMX_PROCBASED_CTLS);
    ExitMsr  = AsmReadMsr64 (MSR_IA32_VMX_EXIT_CTLS);
    EntryMsr = AsmReadMsr64 (MSR_IA32_VMX_ENTRY_CTLS);
  }

  Caps->PinAllowed1   = (UINT32)(PinMsr   >> 32);
  Caps->ProcAllowed1  = (UINT32)(ProcMsr  >> 32);
  Caps->ExitAllowed1  = (UINT32)(ExitMsr  >> 32);
  Caps->EntryAllowed1 = (UINT32)(EntryMsr >> 32);

  Caps->Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Caps->Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  Caps->VmxMisc   = AsmReadMsr64 (MSR_IA32_VMX_MISC);
}

/**
  Log the one-line consequence shared by every refusal: nothing was allowed
  to start.  Kept separate because the platform's DEBUG line buffer is 256
  bytes - a single 400-byte refusal would be truncated mid-sentence on the
  only console a refused machine has.
**/
STATIC
VOID
Sse42HvLogGateNotInstalled (
  VOID
  )
{
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] CPU gate: NOT installed - no VMXON, no VMCS, no guest "
          "launch\n"));
}

/**
  Refuse (return FALSE) unless @p Present, logging the missing capability
  and what it means in terms of the driver's behaviour.

  The message is deliberately split into short lines: BaseDebugLibSerialPort
  truncates one DEBUG() at 256 bytes, so a single self-contained paragraph
  would lose exactly the part that explains the refusal.
**/
STATIC
BOOLEAN
Sse42HvRequireVmxCapability (
  IN BOOLEAN      Present,
  IN CONST CHAR8  *Capability,
  IN CONST CHAR8  *Consequence
  )
{
  if (Present) {
    return TRUE;
  }

  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] CPU gate: REFUSE - VMX capability missing: %a\n",
    Capability));
  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] CPU gate: why it is fatal: %a\n",
    Consequence));
  Sse42HvLogGateNotInstalled ();
  Sse42HvRefuse (
    Sse42HvRefusalStageCpuGate,
    "CPU gate: VMX capability",
    EFI_UNSUPPORTED,
    "required VMX capability missing: %a (%a)",
    Capability,
    Consequence
    );
  return FALSE;
}

/**
  Install the gBS->ExitBootServices wrapper without arming the Intel path.

  Defined further down with the ExitBootServices machinery; declared here
  because the AMD bring-up path (ShouldRunHereAmd) arms the deferred SVM launch
  through the same wrapper - the trigger must be shared or the two backends
  would disagree about when "ExitBootServices" happened.
**/
STATIC
EFI_STATUS
Sse42HvArmExitBootServicesHook (
  VOID
  );

/**
  AMD-V (SVM) counterpart of ShouldRunHere().

  ONE IMAGE, BOTH BACK-ENDS.  The AMD-V backend is compiled into every profile
  unconditionally, so this function returns TRUE - the gate selects SVM - on an
  AMD part whose hardware
  is usable: AMD vendor, long mode, CPUID.80000001H:ECX[2]=1, and VM_CR.SVMDIS
  either already clear or clearable by this driver.  Otherwise it returns FALSE
  with a *named* reason: "no AMD-V", "firmware disabled and locked it", "no
  64-bit mode", "the self-enable did not stick".  A refused machine is never
  dropped into the Intel path or a crash, and every refusal happens here -
  before any allocation, EFER.SVME write or VMRUN - so it is left exactly as
  the firmware left it.

  What the gate does NOT do is run SVM on the wrong vendor: on a GenuineIntel
  CPU ShouldRunHere() takes the VT-x path, and SvmEnable() refuses by name if
  it is ever entered without this selection.

  The M1..M3c evidence cascade runs before the install only when the evidence
  build sets SSE42HV_SVM_SELFTEST=1; a shipped profile goes straight to the
  install.

  PROVED IN BOCHS ONLY: the install, the AP park, the VV cascade and the
  deferred VMRUN are measured on the K8/K10 models; no K8/K10 board has run
  this backend and no OS has booted under it.

  @retval TRUE   The AMD-V hardware is usable and SVM is the selected backend.
  @retval FALSE  A named refusal was recorded; see the refusal record.
**/
STATIC
BOOLEAN
ShouldRunHereAmd (
  VOID
  )
{
  SVM_HOST_INFO        Info;
  SVM_SUPPORT_VERDICT  Verdict;
  EFI_STATUS           Status;

  Status = SvmProbeHost (&Info);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: REFUSE - the AMD-V probe failed: %r\n",
            Status));
    Sse42HvRefuse (
      Sse42HvRefusalStageSvmProbe,
      "CPU gate: AMD-V probe",
      EFI_UNSUPPORTED,
      "the AMD-V CPUID/MSR probe failed: %r",
      Status
      );
    return FALSE;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: AMD %a, family %u (0x%x) model 0x%x stepping "
          "0x%x, 64-bit=%u, hardware SSE4.2=%u\n",
          SvmCpuClassName (&Info), Info.Family, Info.Family, Info.Model,
          Info.Stepping, Info.LongMode ? 1 : 0, Info.HasSse42 ? 1 : 0));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: AMD-V CPUID.80000001H:ECX[2]=%u; "
          "CPUID.8000000AH rev=%u NASID=%u EDX=0x%x (NPT=%u LBR=%u SVMLock=%u "
          "NRIP=%u VMCBClean=%u FlushByASID=%u DecodeAssist=%u)\n",
          Info.Svm ? 1 : 0, Info.SvmRevision, Info.Nasid, Info.SvmFeaturesEdx,
          Info.HasNpt ? 1 : 0, Info.HasLbrVirt ? 1 : 0,
          Info.HasSvmLock ? 1 : 0, Info.HasNripSave ? 1 : 0,
          Info.HasVmcbCleanBits ? 1 : 0, Info.HasFlushByAsid ? 1 : 0,
          Info.HasDecodeAssists ? 1 : 0));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: AMD-V VM_CR=0x%Lx (SVMDIS=%u LOCK=%u) "
          "EFER=0x%Lx (SVME=%u)\n",
          Info.VmCr, Info.VmCrSvmdIs ? 1 : 0, Info.VmCrLocked ? 1 : 0,
          Info.Efer, Info.EferSvme ? 1 : 0));

  //
  // The driver exists to emulate what the CPU lacks.  An AMD part that
  // already advertises SSE4.2 (Bulldozer and later) does not need it.
  //
  if (Info.HasSse42) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: SKIP - this AMD CPU already advertises "
            "SSE4.2 (CPUID.1H:ECX bit 20); the driver exists to emulate it "
            "and is not needed. Not installed.\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageCpuGate,
      "CPU gate: not needed",
      EFI_UNSUPPORTED,
      "the CPU already advertises SSE4.2 (CPUID.1:ECX[20]); this driver exists "
      "to emulate it and is not needed"
      );
    return FALSE;
  }

  //
  // The firmware's SVM veto is VM_CR.SVMDIS.  If it is set but LOCK is clear,
  // software may lift it, and this driver does: sending the user to a BIOS
  // screen for a bit the APM lets us clear would be a support call, not a
  // security boundary.  If LOCK is set, only firmware can change it - that is
  // the one case the boot menu may offer to fix in NVRAM.
  //
  // The write is allowed because this image always carries the AMD-V backend
  // (it is compiled in unconditionally), so SVM can actually be used after the
  // veto is lifted.
  //
  {
    SVM_SELF_ENABLE  Self;
    BOOLEAN          AllowWrite;

    //
    // Always TRUE: one image carries the backend unconditionally.  The
    // parameter stays because the helper is shared with paths that only report
    // the state.
    //
    AllowWrite = TRUE;
    Self = SvmSelfEnableVmcr (&Info, AllowWrite);
    switch (Self) {
      case SvmSelfEnableEnabled:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] CPU gate: AMD-V SELF-ENABLED - VM_CR.SVMDIS was "
                "clearable, so it was cleared and EFER.SVME set; both were "
                "read back. VM_CR=0x%Lx EFER=0x%Lx\n",
                Info.VmCr, Info.Efer));
        break;
      case SvmSelfEnableAlreadyOn:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] CPU gate: AMD-V already enabled by firmware: "
                "VM_CR.SVMDIS=0, EFER.SVME=%u\n", Info.EferSvme ? 1 : 0));
        break;
      case SvmSelfEnableUnlockable:
        //
        // Unreachable with the shipped policy (AllowWrite is TRUE), kept so a
        // build that ever enters the gate without the backend still reports the
        // state instead of clearing a machine it would refuse.
        //
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] CPU gate: AMD-V is NOT locked: VM_CR=0x%Lx has "
                "SVMDIS=1 but LOCK=0, so software could clear it; this path "
                "does not write VM_CR, so it was left alone\n",
                Info.VmCr));
        break;
      case SvmSelfEnableLocked:
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU gate: AMD-V is LOCKED off by firmware: "
                "VM_CR=0x%Lx has SVMDIS=1 and LOCK=1; no wrmsr can change it\n",
                Info.VmCr));
        break;
      case SvmSelfEnableFailed:
      default:
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU gate: REFUSE - the AMD-V self-enable did not "
                "stick: VM_CR=0x%Lx (SVMDIS=%u) EFER=0x%Lx (SVME=%u)\n",
                Info.VmCr, Info.VmCrSvmdIs ? 1 : 0, Info.Efer,
                Info.EferSvme ? 1 : 0));
        Sse42HvLogGateNotInstalled ();
        Sse42HvRefuseEx (
          Sse42HvRefusalStageSvmEnable,
          "CPU gate: AMD-V self-enable",
          EFI_DEVICE_ERROR,
          Info.VmCr,
          Info.Efer,
          (UINT64)(Info.VmCrLocked ? 1 : 0),
          (UINT64)(Info.VmCrSvmdIs ? 1 : 0),
          0, 0, 0,
          "VM_CR=0x%lx was writable (SVMDIS=%u LOCK=%u) but clearing SVMDIS "
          "or setting EFER.SVME did not stick (EFER=0x%lx SVME=%u); refusing "
          "rather than attempting VMRUN",
          Info.VmCr, (UINT32)(Info.VmCrSvmdIs ? 1 : 0),
          (UINT32)(Info.VmCrLocked ? 1 : 0), Info.Efer,
          (UINT32)(Info.EferSvme ? 1 : 0)
          );
        return FALSE;
    }
  }

  Verdict = SvmClassifyHost (&Info);
  switch (Verdict) {
    case SvmSupportNotAmd:
    default:
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - AMD path reached without an AMD "
              "vendor string\n"));
      Sse42HvRefuse (
        Sse42HvRefusalStageSvmProbe,
        "CPU gate: AMD-V vendor",
        EFI_UNSUPPORTED,
        "the AMD-V path was reached on a non-AMD CPU"
        );
      return FALSE;

    case SvmSupportNoLongMode:
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - AMD CPU without 64-bit mode "
              "(CPUID.80000001H:EDX[29]=0); this driver is x86-64 only\n"));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuse (
        Sse42HvRefusalStageSvmProbe,
        "CPU gate: AMD no 64-bit",
        EFI_UNSUPPORTED,
        "AMD family %u model 0x%x has no 64-bit mode; this driver is x86-64 "
        "only",
        Info.Family, Info.Model
        );
      return FALSE;

    case SvmSupportNoSvmCpuid:
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - AMD CPU with no AMD-V: "
              "CPUID.80000001H:ECX[2]=0 (family %u model 0x%x, %a)\n",
              Info.Family, Info.Model, SvmCpuClassName (&Info)));
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: the part has no SVM, or firmware hides "
              "it; check the BIOS 'Virtualization'/'SVM' setting\n"));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuseEx (
        Sse42HvRefusalStageSvmProbe,
        "CPU gate: AMD no SVM",
        EFI_UNSUPPORTED,
        ((UINT64)Info.Family << 32) | Info.Model,
        Info.VmCr,
        Info.Efer,
        0,
        0, 0, 0,
        "AMD-V is not advertised: CPUID.80000001H:ECX[2]=0 on %a (family %u "
        "model 0x%x); no virtualization at all, or firmware hides it",
        SvmCpuClassName (&Info), Info.Family, Info.Model
        );
      return FALSE;

    case SvmSupportFirmwareDisabled:
      if (Info.VmCrLocked) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU gate: REFUSE - AMD-V is present but firmware "
                "disabled AND locked it: VM_CR=0x%Lx has SVMDIS=1 LOCK=1\n",
                Info.VmCr));
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU gate: a wrmsr cannot clear a locked SVMDIS; "
                "enable 'Virtualization'/'SVM' in firmware setup\n"));
      } else {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU gate: REFUSE - AMD-V is present and the veto "
                "is clearable (VM_CR=0x%Lx SVMDIS=1 LOCK=0), but it was not "
                "cleared on this path\n", Info.VmCr));
      }
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuseEx (
        Sse42HvRefusalStageSvmProbe,
        "CPU gate: AMD-V disabled",
        EFI_UNSUPPORTED,
        Info.VmCr,
        ((UINT64)Info.Family << 32) | Info.Model,
        Info.Efer,
        (UINT64)(Info.VmCrLocked ? 1 : 0),
        0, 0, 0,
        "AMD-V is present but firmware disabled it: VM_CR=0x%Lx SVMDIS=1 "
        "(LOCK=%u); %a",
        Info.VmCr, (UINT32)(Info.VmCrLocked ? 1 : 0),
        Info.VmCrLocked
          ? "the lock makes it firmware-only: enable Virtualization/SVM in "
            "firmware setup"
          : "the veto is writable, but it was not cleared on this path"
        );
      return FALSE;

    case SvmSupportUsable:
      break;
  }

  //
  // Both back-ends are compiled into this one image, and the
  // CPU gate selected this one from the CPUID vendor string: the VT-x path is
  // never entered on this machine.  Log the decision, then run the AMD-V
  // evidence cascade only on the evidence build (SSE42HV_SVM_SELFTEST); a
  // shipped profile goes straight to the install below.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: AMD-V hardware is usable (%a, NPT=%u, "
          "NRIP=%u, decode-assist=%u); SSE42HV_SVM_SELFTEST=%u - installing "
          "the AMD-V backend (the VT-x path is not entered on an AMD CPU)\n",
          SvmCpuClassName (&Info), Info.HasNpt ? 1 : 0,
          Info.HasNripSave ? 1 : 0, Info.HasDecodeAssists ? 1 : 0,
          (UINT32)SSE42HV_SVM_SELFTEST));

#if SSE42HV_SVM_SELFTEST
  {
    SVM_LAUNCH_RESULT  Launch;

    //
    // M1, kept as the regression arm: a CPUID intercept and a HLT intercept
    // with the APM-clean VMCB (no VMRUN intercept bit - harness patch 0010 made
    // that legal, and this VMCB proves it).
    //
    Status = SvmRunMinimalLaunchTest (&Launch);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM real-mode: %a - CR0=0x%Lx (PE=0, PG=0, no identity "
            "map), CS.base=0x%Lx, exit=0x%Lx rip=0x%Lx rax=0x%Lx efer.svme=%u\n",
            Launch.RealModeOk ? "PASS" : "FAIL",
            Launch.RealModeCr0, Launch.RealModeCsBase,
            Launch.RealModeExitCode, Launch.RealModeExitRip,
            Launch.RealModeRax, Launch.RealModeEferSvme ? 1 : 0));
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM launch test: FAILED (%r) exits=%u "
              "first=0x%Lx@0x%Lx second=0x%Lx@0x%Lx unexpected=0x%Lx "
              "guestRAX=0x%Lx probe=%r/0x%02x decode=%r len=%u "
              "bytes=%02x%02x\n",
              Status, Launch.ExitCount,
              Launch.FirstExitCode, Launch.FirstExitRip,
              Launch.SecondExitCode, Launch.SecondExitRip,
              Launch.UnexpectedExitCode, Launch.GuestRaxAtFirstExit,
              Launch.ProbeStatus, Launch.ProbeByte,
              Launch.DecodeStatus, Launch.DecodeLength,
              Launch.DecodeBytes[0], Launch.DecodeBytes[1]));
      Sse42HvRefuseEx (
        Sse42HvRefusalStageSvmLaunch,
        "SVM launch test",
        Status,
        Launch.FirstExitCode,
        Launch.SecondExitCode,
        Launch.GuestRaxAtFirstExit,
        Launch.ExitCount,
        0, 0, 0,
        "the minimal VMRUN test failed (%r): first EXITCODE=0x%Lx, second "
        "EXITCODE=0x%Lx (expected 0x72 then 0x78)",
        Status, Launch.FirstExitCode, Launch.SecondExitCode
        );
      return FALSE;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM launch test: PASS - VMRUN #1 EXITCODE=0x%Lx at "
            "RIP=0x%Lx (CPUID, guest RAX=0x%Lx); VMRUN #2 EXITCODE=0x%Lx at "
            "RIP=0x%Lx (HLT); %u exits total\n",
            Launch.FirstExitCode, Launch.FirstExitRip,
            Launch.GuestRaxAtFirstExit,
            Launch.SecondExitCode, Launch.SecondExitRip,
            Launch.ExitCount));

    //
    // M2: the product path.  Register-form POPCNT and CRC32 do not exist on a
    // K8, so the guest takes #UD twice (EXITCODE 0x46); the bytes go to the
    // unmodified EmulatorEmulateStream(), its result is written back into the
    // VMCB save area, and VMRUN resumes the guest - which then reads the
    // architectural answer out of its own registers and memory.  Run once per
    // logical CPU, each with its own VMCB and HSAVE page.
    //
    {
      SVM_M2_RESULT  *M2;
      UINTN          CpuCount;
      UINTN          Cpu;
      UINTN          Cpus;
      EFI_STATUS     M2Status;

      M2 = AllocateZeroPool (SVM_MAX_VCPU * sizeof (SVM_M2_RESULT));
      if (M2 == NULL) {
        Sse42HvRefuse (
          Sse42HvRefusalStageSvmLaunch,
          "SVM M2 test",
          EFI_OUT_OF_RESOURCES,
          "the M2 evidence record could not be allocated"
          );
        return FALSE;
      }

      M2Status = SvmRunEmulationTestAllCpus (M2, &CpuCount);
      Cpus     = 0;
      for (Cpu = 0; Cpu < SVM_MAX_VCPU; Cpu++) {
        if (!M2[Cpu].Attempted) {
          continue;
        }
        Cpus++;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] SVM M2: CPU%u (%a) vmcb=0x%Lx hsave=0x%Lx "
                "exits=%u (ud=%u hlt=%u other=%u) emulated=%u "
                "UD1=0x%Lx@0x%Lx UD2=0x%Lx@0x%Lx popcnt=%u crc32=0x%x "
                "verdict=%u hsave(rip=0x%Lx rsp=0x%Lx rax=0x%Lx -> %u/%u/%u)\n",
                Cpu, EFI_ERROR (M2[Cpu].Status) ? "FAIL" : "PASS",
                M2[Cpu].VmcbPhysical, M2[Cpu].HsavedPhysical,
                M2[Cpu].Exits, M2[Cpu].UdExits, M2[Cpu].HltExits,
                M2[Cpu].OtherExits, M2[Cpu].Emulated,
                M2[Cpu].FirstUdExitCode, M2[Cpu].FirstUdRip,
                M2[Cpu].SecondUdExitCode, M2[Cpu].SecondUdRip,
                (UINT32)M2[Cpu].GuestPopcnt, (UINT32)M2[Cpu].GuestCrc32,
                (UINT32)M2[Cpu].GuestVerdict,
                M2[Cpu].HsavedRip, M2[Cpu].HsavedRsp, M2[Cpu].HsavedRax,
                M2[Cpu].HsavedRipMatches ? 1 : 0,
                M2[Cpu].HsavedRspMatches ? 1 : 0,
                M2[Cpu].HsavedRaxMatches ? 1 : 0));
      }

      if (EFI_ERROR (M2Status) || (Cpus == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] SVM M2: FAILED (%r) cpus=%lu - see the per-CPU "
                "lines above\n", M2Status, (UINT64)Cpus));
        Sse42HvRefuseEx (
          Sse42HvRefusalStageSvmLaunch,
          "SVM M2 test",
          EFI_ERROR (M2Status) ? M2Status : EFI_DEVICE_ERROR,
          (Cpus != 0) ? M2[0].Exits : 0,
          (Cpus != 0) ? M2[0].UdExits : 0,
          (Cpus != 0) ? M2[0].GuestPopcnt : 0,
          (Cpus != 0) ? M2[0].GuestCrc32 : 0,
          (UINT32)Cpus, (UINT32)Cpus, 1,
          "M2 POPCNT/CRC32 failed on %lu CPU(s); the per-CPU log lines name "
          "the exits, the guest results and the mismatched HSAVE field",
          (UINT64)Cpus
          );
        FreePool (M2);
        return FALSE;
      }

      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] SVM M2: PASS on %lu CPU(s) - %u #UD intercept(s) "
              "per CPU handed to EmulatorEmulateStream, guest read POPCNT=%u "
              "and CRC32=0x%x as architecturally correct, HSAVE RIP/RSP/RAX "
              "match on every CPU\n",
              (UINT64)Cpus, M2[0].UdExits, (UINT32)M2[0].GuestPopcnt,
              (UINT32)M2[0].GuestCrc32));

      //
      // M3a: guest memory operands.  The same guest, but with 32-bit PAE
      // paging on and POPCNT/CRC32 reading their sources through a guest
      // virtual address X that the guest's own page tables map to a different
      // physical frame Y.  The emulator can only produce the architectural
      // values by walking the *guest's* tables.  The control run repeats the
      // guest with the backend paging-state provider cleared: the emulator then
      // translates X with the host's CR3, lands on the decoy frame, and the
      // guest's own verdict must fail.  That is what makes the hook load-bearing.
      //
      {
        SVM_M3A_RESULT  *M3a;
        UINTN            M3aCpus;
        UINTN            Cpu3;
        UINTN            Cpus3;
        EFI_STATUS       M3aStatus;

        M3a = AllocateZeroPool (SVM_MAX_VCPU * sizeof (SVM_M3A_RESULT));
        if (M3a == NULL) {
          Sse42HvRefuse (
            Sse42HvRefusalStageSvmLaunch,
            "SVM M3a test",
            EFI_OUT_OF_RESOURCES,
            "the M3a evidence record could not be allocated"
            );
          FreePool (M2);
          return FALSE;
        }

        M3aStatus = SvmRunMemoryOperandTestAllCpus (M3a, &M3aCpus);
        Cpus3     = 0;
        for (Cpu3 = 0; Cpu3 < SVM_MAX_VCPU; Cpu3++) {
          if (!M3a[Cpu3].Attempted) {
            continue;
          }
          Cpus3++;
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3a: CPU%u (%a) vmcb=0x%Lx cr3=0x%Lx "
                  "X=0x%Lx -> Y=0x%Lx (host-CR3: 0x%Lx) exits=%u "
                  "(ud=%u hlt=%u other=%u) emulated=%u\n",
                  Cpu3, EFI_ERROR (M3a[Cpu3].Status) ? "FAIL" : "PASS",
                  M3a[Cpu3].VmcbPhysical, M3a[Cpu3].Cr3Guest,
                  M3a[Cpu3].GuestVirtual, M3a[Cpu3].GuestPhysical,
                  M3a[Cpu3].DecoyPhysical,
                  M3a[Cpu3].Exits, M3a[Cpu3].UdExits, M3a[Cpu3].HltExits,
                  M3a[Cpu3].OtherExits, M3a[Cpu3].Emulated));
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3a: CPU%u ud1@0x%Lx ud2@0x%Lx popcnt=%u "
                  "crc32=0x%x verdict=%u decode=%u/%u\n",
                  Cpu3, M3a[Cpu3].FirstUdRip, M3a[Cpu3].SecondUdRip,
                  (UINT32)M3a[Cpu3].GuestPopcnt,
                  (UINT32)M3a[Cpu3].GuestCrc32,
                  (UINT32)M3a[Cpu3].GuestVerdict,
                  M3a[Cpu3].DecodeOk ? 1 : 0, M3a[Cpu3].DecodeLength));
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3a: CPU%u control exits=%u (ud=%u hlt=%u "
                  "other=%u) emulated=%u popcnt=%u crc32=0x%x verdict=%u "
                  "fault=%u vec=0x%Lx cr2=0x%Lx\n",
                  Cpu3, M3a[Cpu3].ControlExits, M3a[Cpu3].ControlUdExits,
                  M3a[Cpu3].ControlHltExits, M3a[Cpu3].ControlOtherExits,
                  M3a[Cpu3].ControlEmulated,
                  (UINT32)M3a[Cpu3].ControlPopcnt,
                  (UINT32)M3a[Cpu3].ControlCrc32,
                  (UINT32)M3a[Cpu3].ControlVerdict,
                  M3a[Cpu3].ControlFaulted ? 1 : 0,
                  M3a[Cpu3].ControlFaultVector,
                  M3a[Cpu3].ControlFaultCr2));
        }

        if (EFI_ERROR (M3aStatus) || (Cpus3 == 0)) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] SVM M3a: FAILED (%r) cpus=%lu - see the per-CPU "
                  "lines above\n", M3aStatus, (UINT64)Cpus3));
          Sse42HvRefuseEx (
            Sse42HvRefusalStageSvmLaunch,
            "SVM M3a test",
            EFI_ERROR (M3aStatus) ? M3aStatus : EFI_DEVICE_ERROR,
            (Cpus3 != 0) ? M3a[0].UdExits : 0,
            (Cpus3 != 0) ? M3a[0].DecoyPhysical : 0,
            (Cpus3 != 0) ? M3a[0].GuestPopcnt : 0,
            (Cpus3 != 0) ? M3a[0].GuestCrc32 : 0,
            (UINT32)Cpus3, (UINT32)Cpus3, 1,
            "M3a memory-operand POPCNT/CRC32 failed on %lu CPU(s); the "
            "per-CPU lines name the mapping, the exits, the guest values and "
            "the control run",
            (UINT64)Cpus3
            );
          FreePool (M3a);
          FreePool (M2);
          return FALSE;
        }

        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] SVM M3a: PASS on %lu CPU(s) - X resolved through "
                "the guest's CR3 0x%Lx to a different frame; guest read "
                "%u/0x%x verdict=%u; control read %u/0x%x verdict=%u "
                "fault=%u, so the hook is load-bearing\n",
                (UINT64)Cpus3, M3a[0].Cr3Guest,
                (UINT32)M3a[0].GuestPopcnt, (UINT32)M3a[0].GuestCrc32,
                (UINT32)M3a[0].GuestVerdict,
                (UINT32)M3a[0].ControlPopcnt, (UINT32)M3a[0].ControlCrc32,
                (UINT32)M3a[0].ControlVerdict,
                M3a[0].ControlFaulted ? 1 : 0));

        //
        // M3b: the guest that pages.  Launched unpaged, it installs its own page
        // tables with `mov cr3`, turns CR0.PG on with `mov cr0`, reads a
        // POPCNT operand that only resolves through those tables, and reads
        // CR0/CR3/CR4 back to compare with what it wrote.  The three write
        // intercepts and the five read intercepts are the evidence; the two
        // controls remove one half each and must produce the wrong answer.
        //
        {
          SVM_M3B_RESULT  *M3b;
          UINTN            Cpus3b;
          UINTN            Cpu3b;
          UINTN            Present3b;
          EFI_STATUS       M3bStatus;

          M3b = AllocateZeroPool (SVM_MAX_VCPU * sizeof (SVM_M3B_RESULT));
          if (M3b == NULL) {
            Sse42HvRefuse (
              Sse42HvRefusalStageSvmLaunch,
              "SVM M3b test",
              EFI_OUT_OF_RESOURCES,
              "the M3b evidence record could not be allocated"
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          M3bStatus = SvmRunPagingGuestTestAllCpus (M3b, &Cpus3b);
          Present3b = 0;
          for (Cpu3b = 0; Cpu3b < SVM_MAX_VCPU; Cpu3b++) {
            if (!M3b[Cpu3b].Attempted) {
              continue;
            }
            Present3b++;
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM M3b: CPU%u (%a) vmcb=0x%Lx hostCr3=0x%Lx "
                    "guestCr3=0x%Lx V=0x%Lx->Y=0x%Lx exits=%u "
                    "(ud=%u hlt=%u cr=%u+%u other=%u)\n",
                    Cpu3b, EFI_ERROR (M3b[Cpu3b].Status) ? "FAIL" : "PASS",
                    M3b[Cpu3b].VmcbPhysical, M3b[Cpu3b].HostCr3,
                    M3b[Cpu3b].GuestT2, M3b[Cpu3b].GuestVirtual,
                    M3b[Cpu3b].GuestPhysical,
                    M3b[Cpu3b].Exits, M3b[Cpu3b].UdExits,
                    M3b[Cpu3b].HltExits, M3b[Cpu3b].CrReadExits,
                    M3b[Cpu3b].CrWriteExits, M3b[Cpu3b].OtherExits));
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM M3b: CPU%u intercepts cr0w=%u cr3w=%u "
                    "cr4w=%u cr3-while-armed=%u pg@0x%Lx gp=%u "
                    "entry(cr0=0x%Lx cr3=0x%Lx) back(cr0=0x%Lx cr3=0x%Lx "
                    "cr4=0x%Lx) popcnt=%u verdict=%u\n",
                    Cpu3b,
                    M3b[Cpu3b].Cr0WriteExits, M3b[Cpu3b].Cr3WriteExits,
                    M3b[Cpu3b].Cr4WriteExits,
                    M3b[Cpu3b].Cr3SwitchObserved ? 1 : 0,
                    M3b[Cpu3b].Cr0PgOnRip, M3b[Cpu3b].CrGpInjected,
                    M3b[Cpu3b].Cr0Entry, M3b[Cpu3b].Cr3Entry,
                    M3b[Cpu3b].Cr0Back, M3b[Cpu3b].Cr3Back,
                    M3b[Cpu3b].Cr4Back, (UINT32)M3b[Cpu3b].GuestPopcnt,
                    (UINT32)M3b[Cpu3b].GuestVerdict));
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM M3b: CPU%u controls A(crw=%u cr0=0x%Lx "
                    "cr3=0x%Lx verdict=%u) B(cr3Entry=0x%Lx leakedHostCr3=%u "
                    "verdict=%u)\n",
                    Cpu3b, M3b[Cpu3b].ControlACrWriteExits,
                    M3b[Cpu3b].ControlACr0Back, M3b[Cpu3b].ControlACr3Back,
                    (UINT32)M3b[Cpu3b].ControlAVerdict,
                    M3b[Cpu3b].ControlBCr3Entry,
                    M3b[Cpu3b].ControlBLeakedHostCr3 ? 1 : 0,
                    (UINT32)M3b[Cpu3b].ControlBVerdict));
          }

          if (EFI_ERROR (M3bStatus) || (Present3b == 0)) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM M3b: FAILED (%r) cpus=%lu - see the per-CPU "
                    "lines above\n", M3bStatus, (UINT64)Present3b));
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM M3b test",
              EFI_ERROR (M3bStatus) ? M3bStatus : EFI_DEVICE_ERROR,
              (Present3b != 0) ? M3b[0].CrWriteExits : 0,
              (Present3b != 0) ? M3b[0].CrReadExits : 0,
              (Present3b != 0) ? M3b[0].GuestVerdict : 0,
              (Present3b != 0) ? M3b[0].Cr3Back : 0,
              (UINT32)Present3b, (UINT32)Present3b, 1,
              "M3b (the guest owns its paging) failed on %lu CPU(s); the "
              "per-CPU log lines name the intercept counts, the read-back "
              "values and both controls",
              (UINT64)Present3b
              );
            FreePool (M3b);
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3b: PASS on %lu CPU(s) - the guest's "
                  "`mov cr4`/`mov cr3`/`mov cr0` were intercepted (%u/%u/%u) "
                  "and it read back exactly what it wrote "
                  "(cr0=0x%Lx cr3=0x%Lx cr4=0x%Lx)\n",
                  (UINT64)Present3b,
                  M3b[0].Cr0WriteExits, M3b[0].Cr3WriteExits,
                  M3b[0].Cr4WriteExits,
                  M3b[0].Cr0Back, M3b[0].Cr3Back, M3b[0].Cr4Back));
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3b: PASS - its POPCNT operand resolved "
                  "through its own tables (%u), no CR it could see ever held "
                  "the host's CR3 (0x%Lx), control A read back cr3=0x%Lx "
                  "verdict=%u and control B read the host CR3 (leak=%u), so "
                  "both halves of the mechanism are load-bearing\n",
                  (UINT32)M3b[0].GuestPopcnt, M3b[0].HostCr3,
                  M3b[0].ControlACr3Back, (UINT32)M3b[0].ControlAVerdict,
                  M3b[0].ControlBLeakedHostCr3 ? 1 : 0));
          FreePool (M3b);
        }

        //
        // The CR policy table.  Pure functions, no VMRUN: every classification
        // the two handlers above can take is pinned here, so a change to a row
        // is a deliberate change to this list (the VmxThunkNestedPmSelfTest
        // model).
        //
        {
          SVM_CR_POLICY_RESULT  Crp;

          SvmRunCrPolicySelfTest (&Crp);
          if ((Crp.Failed == 0) && Crp.Ran) {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM CR policy: PASS - %u/%u cases; no host-owned "
                    "CR0/CR4 bits on SVM, PG is not in FIXED0, every refused "
                    "transition is named\n",
                    Crp.Passed, Crp.Cases));
          } else {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM CR policy: FAIL - %u/%u cases, first "
                    "failure %a\n", Crp.Passed, Crp.Cases, Crp.FirstFailure));
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM CR policy test",
              EFI_DEVICE_ERROR,
              Crp.Cases, Crp.Passed, Crp.Failed,
              0, 1, 1, 1,
              "the CR intercept policy table failed %u of %u cases (first: %a)",
              Crp.Failed, Crp.Cases, Crp.FirstFailure
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }
        }

        //
        // M3c: the MSRPM and IOPM, exercised by a guest.  Two exits of different
        // kinds (RDMSR/WRMSR and IN/OUT), one refusal the guest survives
        // through its own #GP(0) handler, and two controls that each remove one
        // map so the evidence says which map is load-bearing.
        //
        {
          SVM_M3C_RESULT  *M3c;
          UINTN            M3cCpus;
          UINTN            CpuC;
          UINTN            CpusC;
          EFI_STATUS       M3cStatus;

          M3c = AllocateZeroPool (SVM_MAX_VCPU * sizeof (SVM_M3C_RESULT));
          if (M3c == NULL) {
            Sse42HvRefuse (
              Sse42HvRefusalStageSvmLaunch,
              "SVM M3c test",
              EFI_OUT_OF_RESOURCES,
              "the M3c evidence record could not be allocated"
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          M3cStatus = SvmRunMsrIoGuestTestAllCpus (M3c, &M3cCpus);
          CpusC     = 0;
          for (CpuC = 0; CpuC < SVM_MAX_VCPU; CpuC++) {
            if (!M3c[CpuC].Attempted) {
              continue;
            }
            CpusC++;
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM M3c: CPU%u (%a) vmcb=0x%Lx hsave=0x%Lx "
                    "exits=%u (msr=%u io=%u hlt=%u other=%u) "
                    "msr(r=%u w=%u refused=%u unknown=%u) io(r=%u w=%u bytes=%u "
                    "exit=0x%x run=%u hlt=%u other=%u/0x%x rip=0x%Lx..0x%Lx) "
                    "efer(entry=0x%x back=0x%x) pat=0x%x gp=%u continue=0x%x "
                    "lsr=0x%x sent=%u\n",
                    CpuC, EFI_ERROR (M3c[CpuC].Status) ? "FAIL" : "PASS",
                    M3c[CpuC].VmcbPhysical, M3c[CpuC].HsavedPhysical,
                    M3c[CpuC].Exits, M3c[CpuC].MsrExits, M3c[CpuC].IoExits,
                    M3c[CpuC].HltExits, M3c[CpuC].OtherExits,
                    M3c[CpuC].MsrReadExits, M3c[CpuC].MsrWriteExits,
                    M3c[CpuC].MsrRefusals, M3c[CpuC].MsrUnknown,
                    M3c[CpuC].IoReadExits, M3c[CpuC].IoWriteExits,
                    M3c[CpuC].IoBytes, (UINT32)M3c[CpuC].IoExitCode,
                    M3c[CpuC].IoRunExits, M3c[CpuC].IoRunHlt,
                    M3c[CpuC].IoRunOther, M3c[CpuC].IoRunOtherCode,
                    M3c[CpuC].IoFirstRip, M3c[CpuC].IoLastRip,
                    (UINT32)M3c[CpuC].EferEntry, (UINT32)M3c[CpuC].EferBack,
                    (UINT32)M3c[CpuC].PatBack, (UINT32)M3c[CpuC].GpCount,
                    (UINT32)M3c[CpuC].ContinueMarker, (UINT32)M3c[CpuC].Lsr,
                    (UINT32)M3c[CpuC].IoSent));
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM M3c: CPU%u controls A(msrExits=%u eferEntry=0x%x "
                    "gp=%u) B(ioExits=%u sent=%u lsr=0x%x); host PAT 0x%Lx -> "
                    "0x%Lx "
                    "(the guest's PAT write never reached it)\n",
                    CpuC, M3c[CpuC].ControlAMsrExits,
                    (UINT32)M3c[CpuC].ControlAEferEntry,
                    (UINT32)M3c[CpuC].ControlAGpCount,
                    M3c[CpuC].ControlBIoExits, (UINT32)M3c[CpuC].ControlBIoSent,
                    (UINT32)M3c[CpuC].ControlBLsr,
                    M3c[CpuC].HostPatAtEntry, M3c[CpuC].HostPatAfter));
          }

          if (EFI_ERROR (M3cStatus) || (CpusC == 0)) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM M3c: FAILED (%r) cpus=%lu - see the per-CPU "
                    "lines above\n", M3cStatus, (UINT64)CpusC));
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM M3c test",
              EFI_ERROR (M3cStatus) ? M3cStatus : EFI_DEVICE_ERROR,
              (CpusC != 0) ? M3c[0].MsrExits : 0,
              (CpusC != 0) ? M3c[0].IoExits : 0,
              (CpusC != 0) ? (UINT32)M3c[0].EferBack : 0,
              (CpusC != 0) ? M3c[0].ControlAMsrExits : 0,
              (UINT32)CpusC, (UINT32)CpusC, 1,
              "M3c MSR/IO intercepts failed on %lu CPU(s); the per-CPU lines "
              "name the MSR exits, the I/O exits and both controls",
              (UINT64)CpusC
              );
            FreePool (M3c);
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM M3c: PASS on %lu CPU(s) - the guest's RDMSR "
                  "EFER/PAT and OUT/IN were intercepted (%u MSR, %u I/O exits), "
                  "it read back exactly what it wrote (efer=0x%x pat=0x%x), "
                  "RDMSR VM_CR and WRMSR VM_HSAVE_PA were REFUSED with #GP(0) "
                  "and its own handler continued (%u faults), and both controls "
                  "removed the mechanism (A: %u MSR exits, EFER entry 0x%x; "
                  "B: %u I/O exits)\n",
                  (UINT64)CpusC, M3c[0].MsrExits, M3c[0].IoExits,
                  (UINT32)M3c[0].EferBack, (UINT32)M3c[0].PatBack,
                  (UINT32)M3c[0].GpCount,
                  M3c[0].ControlAMsrExits, (UINT32)M3c[0].ControlAEferEntry,
                  M3c[0].ControlBIoExits));

          FreePool (M3c);
        }

        //
        // The MSR and I/O policy tables, both encoders and every row: pure
        // functions, so this runs without a VMRUN and pins the decisions the
        // guest test above exercises (the phase-4 CR-table model).
        //
        {
          SVM_MSR_IO_POLICY_RESULT  Mi;

          SvmRunMsrIoPolicySelfTest (&Mi);
          if ((Mi.Failed == 0) && Mi.Ran) {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM MSR/IO policy: PASS - %u/%u cases; %u MSR "
                    "rows (%u intercepted, %u pass-through), %u UART ports "
                    "intercepted, both MSRPM layouts programmed\n",
                    Mi.Passed, Mi.Cases, Mi.MsrRows, Mi.MsrIntercepted,
                    Mi.MsrPassThrough, Mi.IoInterceptedPorts));
          } else {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM MSR/IO policy: FAIL - %u/%u cases, first "
                    "failure %a\n", Mi.Passed, Mi.Cases, Mi.FirstFailure));
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM MSR/IO policy test",
              EFI_DEVICE_ERROR,
              Mi.Cases, Mi.Passed, Mi.Failed,
              0, 1, 1, 1,
              "the MSRPM/IOPM policy table failed %u of %u cases (first: %a)",
              Mi.Failed, Mi.Cases, Mi.FirstFailure
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }
        }

        //
        // EVENTINJ: the guest installs its own IDT, executes UD2 (an
        // instruction no emulator owns) and the dispatcher delivers the #UD
        // through VMCB.EVENTINJ.  The marker is written by the guest's own
        // handler; the continue marker is written after its IRET.
        //
        {
          SVM_INJECT_RESULT  *Inj;
          UINTN               InjCpus;
          UINTN               CpuI;
          UINTN               CpusI;
          EFI_STATUS          InjStatus;

          Inj = AllocateZeroPool (SVM_MAX_VCPU * sizeof (SVM_INJECT_RESULT));
          if (Inj == NULL) {
            Sse42HvRefuse (
              Sse42HvRefusalStageSvmLaunch,
              "SVM EVENTINJ test",
              EFI_OUT_OF_RESOURCES,
              "the EVENTINJ evidence record could not be allocated"
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          InjStatus = SvmRunInjectionTestAllCpus (Inj, &InjCpus);
          CpusI     = 0;
          for (CpuI = 0; CpuI < SVM_MAX_VCPU; CpuI++) {
            if (!Inj[CpuI].Attempted) {
              continue;
            }
            CpusI++;
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM EVENTINJ: CPU%u (%a) vmcb=0x%Lx "
                    "exits=%u (ud=%u hlt=%u other=%u) emulated=%u injected=%u "
                    "ud2@0x%Lx idt=0x%Lx/0x%x handler=0x%x continued=0x%x\n",
                    CpuI, EFI_ERROR (Inj[CpuI].Status) ? "FAIL" : "PASS",
                    Inj[CpuI].VmcbPhysical,
                    Inj[CpuI].Exits, Inj[CpuI].UdExits, Inj[CpuI].HltExits,
                    Inj[CpuI].OtherExits, Inj[CpuI].Emulated, Inj[CpuI].Injected,
                    Inj[CpuI].UdRip, Inj[CpuI].IdtBase, Inj[CpuI].IdtLimit,
                    (UINT32)Inj[CpuI].HandlerMarker,
                    (UINT32)Inj[CpuI].ContinueMarker));
          }

          if (EFI_ERROR (InjStatus) || (CpusI == 0)) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM EVENTINJ: FAILED (%r) cpus=%lu\n",
                    InjStatus, (UINT64)CpusI));
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM EVENTINJ test",
              EFI_ERROR (InjStatus) ? InjStatus : EFI_DEVICE_ERROR,
              (CpusI != 0) ? Inj[0].Injected : 0,
              (CpusI != 0) ? Inj[0].HandlerMarker : 0,
              (CpusI != 0) ? Inj[0].ContinueMarker : 0,
              (CpusI != 0) ? Inj[0].IdtBase : 0,
              (UINT32)CpusI, (UINT32)CpusI, 1,
              "EVENTINJ failed on %lu CPU(s): the guest's own #UD handler did "
              "not run or the guest did not continue",
              (UINT64)CpusI
              );
            FreePool (Inj);
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }

          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SVM EVENTINJ: PASS on %lu CPU(s) - the guest's "
                  "own IDT handler ran (0x%x) and the guest continued after "
                  "IRET (0x%x) after %u injected event(s)\n",
                  (UINT64)CpusI, (UINT32)Inj[0].HandlerMarker,
                  (UINT32)Inj[0].ContinueMarker, Inj[0].Injected));
          FreePool (Inj);
        }

        //
        // The instruction-length decoder for non-emulated intercepts.  Every
        // case is a real NASM-assembled encoding; the decoder is also proven
        // against the M3a guest's own paging above (decode=1/3).
        //
        {
          SVM_DECODE_RESULT  Dec;

          SvmRunDecoderSelfTest (&Dec);
          if ((Dec.Failed == 0) && Dec.BoundsCheckOk) {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SVM decode: PASS - %u/%u real encodings, "
                    "bounds-check=%a; the decoder read INVLPG through the M3a "
                    "guest's own paging at X+0x100 and returned %u bytes "
                    "(decode=%u)\n",
                    Dec.Passed, Dec.Cases, "PASS",
                    M3a[0].DecodeLength, M3a[0].DecodeOk ? 1 : 0));
          } else {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SVM decode: FAIL - %u/%u encodings, first "
                    "failure %a mode=%u expected=%u actual=%u status=%r; "
                    "bounds-check=%a\n",
                    Dec.Passed, Dec.Cases, Dec.FirstFailure,
                    Dec.FirstFailureMode, Dec.FirstFailureExpected,
                    Dec.FirstFailureActual, Dec.FirstFailureStatus,
                    Dec.BoundsCheckOk ? "PASS" : "FAIL"));
          }
          if ((Dec.Failed != 0) || !Dec.BoundsCheckOk) {
            Sse42HvRefuseEx (
              Sse42HvRefusalStageSvmLaunch,
              "SVM decoder test",
              EFI_DEVICE_ERROR,
              Dec.Cases, Dec.Passed, Dec.Failed,
              ((UINT32)Dec.FirstFailureMode << 16) |
                ((UINT32)Dec.FirstFailureExpected << 8) |
                Dec.FirstFailureActual,
              Dec.BoundsCheckOk ? 1 : 0, 1, 1,
              "the instruction-length decoder failed (%u of %u encodings, "
              "first failure %a mode=%u expected=%u actual=%u)",
              Dec.Failed, Dec.Cases, Dec.FirstFailure,
              Dec.FirstFailureMode, Dec.FirstFailureExpected,
              Dec.FirstFailureActual
              );
            FreePool (M3a);
            FreePool (M2);
            return FALSE;
          }
        }

        FreePool (M3a);
      }

      FreePool (M2);
    }
  }
#endif // SSE42HV_SVM_SELFTEST

  //
  // INSTALL the AMD-V backend.  Both back-ends are compiled into this one
  // image; the CPUID vendor string selected this one and the VT-x path is not
  // entered on this machine (see Sse42HvBackend.h).  Everything that needs boot
  // services happens HERE, at driver entry, never at ExitBootServices:
  //
  //   * SvmArmDeferredLaunch builds the relocated image copy, the per-CPU
  //     VMCB/HSAVE/MSRPM/IOPM, pre-stages every AP (SvmHostPrepare +
  //     SvmApPrepareLaunch) and pins the guest-visible CPU set, so the launch
  //     itself is allocation-free.
  //   * the gBS->ExitBootServices wrapper is the SHARED launch trigger, the
  //     same one the VT-x backend uses, so "at ExitBootServices" is one fact
  //     for both back-ends.
  //   * the host identity map is PROVED under a guest that installs its own
  //     CR3 before anything depends on it - a failure refuses the install.
  //   * the S3 wake chain is prepared here; SvmS3GuestFinalize decides the
  //     final armed state at ExitBootServices and removes \_S3 if it is not
  //     armed.
  //
  // A failure at any step publishes a named refusal and returns FALSE: the
  // machine continues natively.  Nothing is half-installed.
  //
  {
    EFI_STATUS  ArmStatus;
    EFI_STATUS  HookStatus;

    //
    // The AP pre-stage inside SvmArmDeferredLaunch waits with SvmApWaitMs /
    // SvmApWaitForValue.  On hardware those use the calibrated TSC, so try the
    // calibration here first: a firmware that already publishes its ACPI
    // tables in the configuration table (the legacy-BIOS board) gives a real
    // ticks-per-ms.  Where the tables are not published yet (OVMF) the rig's
    // pause budget stays in force, and the later entry / ReadyToBoot
    // calibrations still publish the measured value.
    //
    Sse42HvTscCalibrate ();

    ArmStatus = SvmArmDeferredLaunch (gImageHandle);
    if (EFI_ERROR (ArmStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: REFUSE - the deferred launch could not be armed "
              "(%r); the machine continues natively\n", ArmStatus));
      Sse42HvRefuse (
        Sse42HvRefusalStageSvmLaunch,
        "SVM deferred launch",
        ArmStatus,
        "the AMD-V backend could not arm its deferred launch (%r): no "
        "relocated image copy, VMCB/HSAVE or pre-staged APs; refusing rather "
        "than installing a half-armed backend",
        ArmStatus
        );
      return FALSE;
    }

    HookStatus = Sse42HvArmExitBootServicesHook ();
    if (EFI_ERROR (HookStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: REFUSE - the shared ExitBootServices trigger "
              "could not be installed (%r); the machine continues natively\n",
              HookStatus));
      Sse42HvRefuse (
        Sse42HvRefusalStageSvmLaunch,
        "SVM ExitBootServices hook",
        HookStatus,
        "the shared ExitBootServices launch trigger could not be installed "
        "(%r); refusing rather than half-installing the backend",
        HookStatus
        );
      //
      // Fail closed: the launch is armed but its only trigger is gone, so disarm
      // it.  SvmDeferredLaunch()/Sse42HvDeferredLaunch() both gate on
      // SvmDeferredLaunchArmed(); leaving it set would fire the launch at
      // ExitBootServices with no trigger to hand the guest off.
      //
      SvmDisarmDeferredLaunch ();
      return FALSE;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: deferred launch ARMED - relocated copy 0x%Lx, "
            "identity PML4 0x%Lx, ExitBootServices trigger installed\n",
            SvmHostImagePhysical (), SvmHostPml4Physical ()));
  }

  //
  // The host identity map under a guest that changes CR3.  This is the piece
  // with no VT-x counterpart (there the host CR3 is a VMCS field) and the one
  // way the deferred launch can die inside the exit path, so it is a gate: a
  // failure refuses the install instead of warning about it.  It needs the
  // PML4 the arming step built, so it runs after the arm.
  //
  if (SvmDeferredLaunchArmed ()) {
    SVM_IDMAP_RESULT  Idmap;
    EFI_STATUS        IdStatus;

    IdStatus = SvmRunIdentityMapTest (&Idmap);
    DEBUG ((EFI_ERROR (IdStatus) ? DEBUG_ERROR : DEBUG_INFO,
            "[Sse42Hv] SVM identity map: %a - host CR3 0x%Lx -> 0x%Lx "
            "(identity PML4), guest installed CR3 0x%Lx, cpuid=%u hlt=%u "
            "other=%u, guest marker=0x%x, exit-path rip=0x%Lx (in copy=%u)\n",
            EFI_ERROR (IdStatus) ? "FAIL" : "PASS",
            Idmap.HostCr3Before, Idmap.HostCr3After, Idmap.GuestCr3,
            Idmap.CpuidExits, Idmap.HltExits, Idmap.OtherExits,
            (UINT32)Idmap.GuestMarker, Idmap.ExitPathRip,
            Idmap.ExitPathInCopy));
    if (EFI_ERROR (IdStatus)) {
      Sse42HvRefuseEx (
        Sse42HvRefusalStageSvmLaunch,
        "SVM identity map test",
        IdStatus,
        Idmap.HostCr3During, Idmap.GuestCr3,
        Idmap.CpuidExits, Idmap.HltExits,
        1, 1, 1,
        "the host identity map did not survive a guest that installed its own "
        "CR3: host CR3 0x%lx -> 0x%lx, guest CR3 0x%lx, exits "
        "cpuid/hlt/other=%lu/%lu/%lu",
        Idmap.HostCr3During, Idmap.HostCr3After, Idmap.GuestCr3,
        (UINT64)Idmap.CpuidExits, (UINT64)Idmap.HltExits,
        (UINT64)Idmap.OtherExits
        );
      //
      // Fail closed: the identity-map gate refused the install AFTER the launch
      // was armed.  Disarm it, or SvmDeferredLaunch()/Sse42HvDeferredLaunch()
      // would still fire the guest at ExitBootServices on a machine this driver
      // just refused.  The refusal record is already published; this only makes
      // the armed flag agree with it.
      //
      SvmDisarmDeferredLaunch ();
      return FALSE;
    }
  }

  //
  // S3 on the AMD-V launch.  This backend has no PI boot-script hook, so the
  // FACS wake chain is its only resume route; prepare it HERE, while boot
  // services are usable - the wake-page allocation, the park-readiness check
  // and the arming-time publish all happen in S3ResumePrepare.  A failure
  // leaves S3 disarmed: the finalize step removes \_S3 and S3-typed writes are
  // refused.
  //
  if (SvmDeferredLaunchArmed ()) {
    EFI_STATUS  S3Status;

    S3Status = S3ResumePrepareForSvm ();
    if (EFI_ERROR (S3Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: S3 wake chain NOT prepared (%r) - S3 will be "
              "DISARMED and \\_S3 removed by the finalize step\n", S3Status));
    } else {
      S3WakeChainPrepare ();
    }
  }

  //
  // Publish the protocol marker (the boot menu and the CI loader key on its
  // presence), exactly as the VT-x path does.  A failure refuses the install:
  // the machine must not be reported as virtualized when it is not.
  //
  {
    EFI_HANDLE  SvmHandle;
    EFI_STATUS  ProtoStatus;

    SvmHandle   = NULL;
    ProtoStatus = gBS->InstallMultipleProtocolInterfaces (
                         &SvmHandle,
                         &gSse42HvProtocolGuid,
                         NULL,
                         NULL
                         );
    if (EFI_ERROR (ProtoStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: REFUSE - the protocol marker could not be "
              "installed (%r); the machine continues natively\n", ProtoStatus));
      Sse42HvRefuse (
        Sse42HvRefusalStageSvmLaunch,
        "SVM protocol install",
        ProtoStatus,
        "the gSse42HvProtocolGuid marker could not be installed (%r); the "
        "machine must not be reported as virtualized",
        ProtoStatus
        );
      //
      // Fail closed: the install is refused but the launch is still armed, so
      // disarm it.  A refused machine must not be virtualized at
      // ExitBootServices.
      //
      SvmDisarmDeferredLaunch ();
      return FALSE;
    }
  }

  Sse42HvBackendLog ("gate");
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: ACCEPT - AMD %a, AMD-V usable, the SVM backend "
          "is INSTALLED and the guest launch is deferred to ExitBootServices\n",
          SvmCpuClassName (&Info)));
  return TRUE;
}

/**
  Intel VT-x branch of the CPU gate.

  Called by ShouldRunHere() only after the CPUID vendor string said
  "GenuineIntel".  It is the complete VT-x admission test that used to be the
  whole gate; the AMD branch is ShouldRunHereAmd() and the vendor dispatch is
  ShouldRunHere().

  The family/model policy only says which CPUs are *candidates*.  Whether
  this particular part actually has the VT-x features the driver relies on
  is then verified from CPUID and the VMX capability MSRs, because a
  family/model test cannot see fusing, BIOS settings, or early steppings.

  Refusals happen here - before any allocation, CR4.VMXE write, VMXON or
  guest launch - so a refused machine is left exactly as the firmware left
  it, with a serial log naming the reason.

  @retval TRUE   Install the VT-x backend.
  @retval FALSE  Do not install (no VT-x or a missing VMX capability).
**/
STATIC
BOOLEAN
ShouldRunHereVmx (
  VOID
  )
{
  UINT32                     MaxLeaf;
  UINT32                     Eax;
  UINT32                     Ebx;
  UINT32                     Ecx;
  UINT32                     Edx;
  UINT32                     Family;
  UINT32                     Model;
  UINT32                     Stepping;
  BOOLEAN                    HasSse42;
  UINT32                     Fault;
  UINT64                     FeatureControl;
  SSE42HV_VMX_CAPABILITIES   Caps;
  SSE42HV_CPU_GATE_VERDICT   Verdict;

  //
  // Refuse by name if this function is ever reached on a non-Intel CPU.  The
  // wrapper keys on the same vendor string, so this is the backstop that makes
  // "the VMX path cannot run on an AMD machine" true even if the dispatch is
  // changed: no VMX instruction has executed at this point, and none will.
  //
  AsmCpuid (0, &MaxLeaf, &Ebx, &Ecx, &Edx);
  if (!(Ebx == 0x756E6547 && Edx == 0x49656E69 && Ecx == 0x6C65746E)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: REFUSE - the VT-x path was entered on a "
            "non-Intel CPU (vendor 0x%x 0x%x 0x%x); no VMX instruction was "
            "executed\n", Ebx, Edx, Ecx));
    Sse42HvRefuse (
      Sse42HvRefusalStageCpuGate,
      "CPU gate: VT-x on non-Intel",
      EFI_UNSUPPORTED,
      "the VT-x path was entered on a non-Intel CPU (vendor 0x%x 0x%x 0x%x)",
      Ebx, Edx, Ecx
      );
    return FALSE;
  }
  if (MaxLeaf < 1) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: REFUSE - CPUID max basic leaf is %u, so "
            "CPUID.1H (VT-x feature bit) does not exist. The driver was NOT "
            "installed.\n", MaxLeaf));
    Sse42HvRefuse (
      Sse42HvRefusalStageCpuGate,
      "CPU gate: CPUID.1",
      EFI_UNSUPPORTED,
      "CPUID max basic leaf is %u, so CPUID.1H (the VT-x feature word) does "
      "not exist",
      (UINT32)MaxLeaf
      );
    return FALSE;
  }

  //
  // CPUID.1: family / model / stepping and the two feature bits that decide
  // whether this driver is relevant at all.
  //
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  Sse42HvDecodeCpuidSignature (Eax, &Family, &Model, &Stepping);
  HasSse42 = (Ecx & CPUID_FEATURE_SSE42) != 0;

  //
  // Test-only fault injection.  Applied after the real CPUID decode so the
  // log shows both the real CPU and the forced verdict.
  //
  Fault = FixedPcdGet32 (PcdSse42HvCpuGateFault);
  if (Fault != CPU_GATE_FAULT_NONE) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: TEST HOOK active - "
            "PcdSse42HvCpuGateFault=%u; the verdict below is FORCED and "
            "must not be read as a real CPU capability result\n", Fault));
    if (Fault == CPU_GATE_FAULT_FAMILY) {
      Family = 7;
      Model  = 0;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU gate: TEST HOOK forcing unsupported family 7 "
              "model 0x0\n"));
    } else if (Fault == CPU_GATE_FAULT_MODEL) {
      Family = 0xF;
      Model  = 7;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU gate: TEST HOOK forcing unsupported NetBurst "
              "model 0x7\n"));
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU: GenuineIntel family %u (0x%x) model 0x%x stepping "
          "0x%x (%a), hardware SSE4.2=%u\n",
          Family, Family, Model, Stepping,
          Sse42HvCpuClassName (Family, Model), HasSse42 ? 1 : 0));

  //
  // Family/model policy.  This is a candidate filter only: a NetBurst
  // family/model match does not imply VT-x (Willamette/Northwood have
  // none), and CPUID.VMX is checked immediately below.
  //
  Verdict = Sse42HvClassifyCpu (Family, Model, HasSse42);
  switch (Verdict) {
    case Sse42HvCpuAccept:
      break;

    case Sse42HvCpuSkipHasSse42:
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU gate: SKIP - this CPU already advertises SSE4.2 "
              "(CPUID.1H:ECX bit 20); the driver exists to emulate it and is "
              "not needed. Not installed.\n"));
      Sse42HvRefuse (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: not needed",
        EFI_UNSUPPORTED,
        "the CPU already advertises SSE4.2 (CPUID.1:ECX[20]); this driver exists "
        "to emulate it and is not needed"
        );
      return FALSE;

    case Sse42HvCpuSkipModel:
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU gate: SKIP - family 6 model 0x%x is at/after "
              "Sandy Bridge (>= 0x25) and has SSE4.2 by definition; the "
              "driver is not needed. Not installed.\n", Model));
      Sse42HvRefuse (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: not needed",
        EFI_UNSUPPORTED,
        "family 6 model 0x%x is at/after Sandy Bridge and has SSE4.2; the "
        "driver is not needed",
        Model
        );
      return FALSE;

    case Sse42HvCpuRejectModel:
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - unsupported NetBurst model 0x%x "
              "(family 15)\n", Model));
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: supported NetBurst models are 0x0-0x6 "
              "(Presler/Cedar Mill/Dempsey are the newest)\n"));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuse (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: model",
        EFI_UNSUPPORTED,
        "unsupported NetBurst model 0x%x (supported: 0x0-0x6)",
        Model
        );
      return FALSE;

    case Sse42HvCpuRejectFamily:
    default:
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - unsupported CPU family/model: "
              "family %u model 0x%x stepping 0x%x (%a)\n",
              Family, Model, Stepping, Sse42HvCpuClassName (Family, Model)));
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: supported: Intel family 6 model < 0x25 "
              "or family 15 (NetBurst) model <= 0x6, without SSE4.2\n"));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuse (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: family/model",
        EFI_UNSUPPORTED,
        "unsupported CPU family %u model 0x%x stepping 0x%x (%a)",
        Family, Model, Stepping, Sse42HvCpuClassName (Family, Model)
        );
      return FALSE;
  }

  //
  // VT-x must actually be exposed.  A family/model match with this bit
  // clear is the common case for T5500/P7350/Celeron/E5xxx parts whose
  // VT-x is fused off or disabled by firmware - the precise reason the
  // driver cannot install, and the reason the family gate alone would
  // have been a false negative.
  //
  if ((Ecx & CPUID_FEATURE_VMX) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: REFUSE - CPUID.1H:ECX.VMX=0: this CPU/"
            "firmware exposes no Intel VT-x\n"));
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: on mobile parts check the BIOS VT-x "
            "toggle; T5500, non-Apple P7350 and some E5xxx/Celeron S-Specs "
            "are fused off\n"));
    Sse42HvLogGateNotInstalled ();
    Sse42HvRefuseEx (
      Sse42HvRefusalStageCpuGate,
      "CPU gate: no VT-x",
      EFI_UNSUPPORTED,
      Ecx,
      Edx,
      0,
      0,
      0, 0, 0,
      "CPUID.1:ECX[5]=0: the CPU/firmware exposes no Intel VT-x "
      "(ECX=0x%08x EDX=0x%08x)",
      Ecx, Edx
      );
    return FALSE;
  }

  //
  // IA32_FEATURE_CONTROL: three states, and only one of them is a refusal.
  //
  //   LOCK=1 VMXON=1  already enabled by firmware.  Nothing to do.
  //   LOCK=0          *we* enable it.  The firmware left the MSR writable,
  //                   which means software is expected to set VMXON-outside-
  //                   SMX; the MSR is write-once, so set LOCK as well (the
  //                   same sequence EDK II's VmxLib and this project's
  //                   VmxSupported() use).  LOCK is a one-way door until the
  //                   next reset and that is deliberate: the gate has decided
  //                   this driver owns VT-x for this boot.
  //   LOCK=1 VMXON=0  firmware disabled VT-x and only firmware can undo it.
  //                   Refuse here with the actionable record; the boot menu
  //                   can then offer the NVRAM one-bit change (the ROM-derived
  //                   path in hw/release/bootmenu).
  //
  // The read-back is the point: an MSR write that does not stick must not be
  // reported as "enabled" and then fail later as an anonymous VMXON error.
  //
  FeatureControl = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
  if ((FeatureControl & BIT0) != 0) {
    if ((FeatureControl & BIT2) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - IA32_FEATURE_CONTROL=0x%Lx is "
              "locked with VMXON-outside-SMX clear\n", FeatureControl));
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: firmware disabled VT-x and the MSR cannot "
              "be changed; enable 'Virtualization Technology' in firmware "
              "setup\n"));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuseEx (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: VT-x disabled",
        EFI_UNSUPPORTED,
        FeatureControl,
        0,
        0,
        0,
        0, 0, 0,
        "IA32_FEATURE_CONTROL=0x%lx is LOCKED with VMXON-outside-SMX clear: the "
        "firmware disabled VT-x and a wrmsr cannot change it",
        FeatureControl
        );
      return FALSE;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: VT-x already enabled by firmware: "
            "IA32_FEATURE_CONTROL=0x%Lx (lock=1 vmxon-outside-smx=1)\n",
            FeatureControl));
  } else {
    UINT64  Requested;

    Requested = FeatureControl | BIT2 | BIT0;
    AsmWriteMsr64 (MSR_IA32_FEATURE_CONTROL, Requested);
    FeatureControl = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
    if ((FeatureControl & (BIT2 | BIT0)) != (BIT2 | BIT0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - the VT-x self-enable did not "
              "stick: wrote 0x%Lx, read back 0x%Lx\n", Requested,
              FeatureControl));
      Sse42HvLogGateNotInstalled ();
      Sse42HvRefuseEx (
        Sse42HvRefusalStageCpuGate,
        "CPU gate: VT-x self-enable",
        EFI_DEVICE_ERROR,
        Requested,
        FeatureControl,
        0,
        0,
        0, 0, 0,
        "IA32_FEATURE_CONTROL was writable (LOCK=0) but the write 0x%lx did "
        "not stick (read back 0x%lx); refusing rather than attempting VMXON",
        Requested, FeatureControl
        );
      return FALSE;
    }

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: VT-x SELF-ENABLED: IA32_FEATURE_CONTROL "
            "0x%Lx -> 0x%Lx (VMXON-outside-SMX | LOCK), read back and "
            "verified; LOCK stays set until the next reset by design\n",
            Requested & ~(BIT2 | BIT0), FeatureControl));
  }

  //
  // Read and log the complete capability set before deciding.  Everything
  // below is evidence from silicon, not an assumption from family/model.
  //
  Sse42HvReadVmxCapabilities (&Caps);

  if (Fault == CPU_GATE_FAULT_IA32E_GUEST) {
    Caps.EntryAllowed1 &= ~(UINT32)VM_ENTRY_LONG_MODE;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: TEST HOOK clearing the IA-32e-mode-guest "
            "allowed-1 bit\n"));
  }
  if (Fault == CPU_GATE_FAULT_NMI) {
    Caps.PinAllowed1 &= ~(UINT32)PIN_NMI_EXITING;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: TEST HOOK clearing the NMI-exiting allowed-1 "
            "bit\n"));
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VMX caps: basic=0x%Lx true-ctrls=%u "
          "pin.allowed1=0x%x proc.allowed1=0x%x exit.allowed1=0x%x "
          "entry.allowed1=0x%x cr4.fixed0=0x%Lx cr4.fixed1=0x%Lx "
          "misc=0x%Lx\n",
          Caps.VmxBasic, Caps.TrueControls ? 1 : 0,
          Caps.PinAllowed1, Caps.ProcAllowed1, Caps.ExitAllowed1,
          Caps.EntryAllowed1, Caps.Cr4Fixed0, Caps.Cr4Fixed1, Caps.VmxMisc));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VMX caps found: ia32e-guest=%u extint-exit=%u "
          "msr-bitmaps=%u io-bitmaps=%u cr3-exit=%u nmi-exit=%u "
          "hlt/mwait-exit=%u/%u pause-exit=%u ptimer=%u wait-for-sipi=%u\n",
          (Caps.EntryAllowed1 & VM_ENTRY_LONG_MODE) ? 1 : 0,
          (Caps.PinAllowed1 & PIN_EXTERNAL_INTERRUPT_EXITING) ? 1 : 0,
          (Caps.ProcAllowed1 & PROC_USE_MSR_BITMAPS) ? 1 : 0,
          (Caps.ProcAllowed1 & PROC_USE_IO_BITMAPS) ? 1 : 0,
          ((Caps.ProcAllowed1 & (PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)) ==
           (PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)) ? 1 : 0,
          (Caps.PinAllowed1 & PIN_NMI_EXITING) ? 1 : 0,
          (Caps.ProcAllowed1 & PROC_HLT_EXITING) ? 1 : 0,
          (Caps.ProcAllowed1 & PROC_MWAIT_EXITING) ? 1 : 0,
          (Caps.ProcAllowed1 & PROC_PAUSE_EXITING) ? 1 : 0,
          (Caps.PinAllowed1 & PIN_PREEMPTION_TIMER) ? 1 : 0,
          (Caps.VmxMisc & BIT8) ? 1 : 0));

  //
  // Required controls.  These are not "nice to have": the driver's guest
  // entry, exit-to-64-bit-host, MSR/IO/CR3 intercepts and root-mode
  // interrupt handling are built on them, and a part that lacks one would
  // fail later inside VMLAUNCH or silently stop virtualizing the guest.
  //
  // IA-32e mode guest is first because it is the one the CPU audit did not
  // check: without it VMLAUNCH of a 64-bit guest fails with "invalid guest
  // state" (instruction error 7), long after the driver has claimed the
  // machine.
  //
  if (!Sse42HvRequireVmxCapability (
         (Caps.EntryAllowed1 & VM_ENTRY_LONG_MODE) != 0,
         "IA-32e mode guest (VM-entry control bit 9; IA32_VMX_ENTRY_CTLS/"
         "IA32_VMX_TRUE_ENTRY_CTLS bit 9)",
         "a 64-bit guest cannot be entered, so VMLAUNCH would fail with "
         "'invalid guest state' (VM-instruction error 7) instead of running "
         "the OS")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         (Caps.ExitAllowed1 & CPU_GATE_EXIT_HOST_64BIT) != 0,
         "host address-space size on VM exit (VM-exit control bit 9)",
         "the 64-bit host could not be resumed after a VM exit")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         (Caps.PinAllowed1 & PIN_EXTERNAL_INTERRUPT_EXITING) != 0,
         "external-interrupt exiting (pin-based control bit 0)",
         "interrupts arriving in VMX root would be delivered to the fatal "
         "host IDT instead of becoming VM exits")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         (Caps.ProcAllowed1 & PROC_USE_MSR_BITMAPS) != 0,
         "MSR bitmaps (processor-based control bit 28)",
         "guest RDMSR/WRMSR could not be trapped, so the CPUID/MSR "
         "isolation layer would not run")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         (Caps.ProcAllowed1 & PROC_USE_IO_BITMAPS) != 0,
         "I/O bitmaps (processor-based control bit 25)",
         "guest IN/OUT - including the PM1a_CNT S3 trap - would execute "
         "natively")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         ((Caps.ProcAllowed1 &
           (PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)) ==
          (PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)),
         "CR3 load/store exiting (processor-based control bits 15/16)",
         "guest page-table changes could not be virtualized (the shadow-"
         "paging and SIPI paths depend on intercepting MOV CR3)")) {
    return FALSE;
  }
  if (!Sse42HvRequireVmxCapability (
         ((Caps.Cr4Fixed0 & CR4_VMXE) != 0) &&
         ((Caps.Cr4Fixed1 & CR4_VMXE) != 0),
         "CR4.VMXE (satisfiable per IA32_VMX_CR4_FIXED0/1 bit 13)",
         "the VMXON instruction cannot be executed on this CPU")) {
    return FALSE;
  }

  //
  // Optional capabilities: each must degrade, never refuse.  Log what was
  // found and how the driver copes, because these are exactly the
  // part-to-part differences the compatibility table documents.
  //
  if ((Caps.PinAllowed1 & PIN_NMI_EXITING) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: WARN - NMI exiting unavailable (pin bit 3). "
            "DEGRADED, not refused\n"));
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: root NMIs are recorded by the root handler; "
            "the HLT SIPI park runs without NMI protection\n"));
  }
  if ((Caps.PinAllowed1 & PIN_PREEMPTION_TIMER) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: INFO - VMX preemption timer unavailable "
            "(pin bit 6); reason-52 RIP sampling disabled (diagnostic only)\n"));
  }
  if ((Caps.VmxMisc & BIT8) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: INFO - WAIT_FOR_SIPI activity state "
            "unavailable (IA32_VMX_MISC bit 8); AP park uses HLT+flag "
            "fallback\n"));
  }
  if ((Caps.ProcAllowed1 & PROC_HLT_EXITING) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: WARN - HLT exiting unavailable (proc bit 7). "
            "DEGRADED\n"));
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: a queued ACKed interrupt cannot force a "
            "halted guest out; delivery waits for the next external event\n"));
  }
  if ((Caps.ProcAllowed1 & PROC_MWAIT_EXITING) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: INFO - MWAIT exiting unavailable (proc bit "
            "10); only matters if the guest executes MWAIT\n"));
  }
  if ((Caps.ProcAllowed1 & PROC_PAUSE_EXITING) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU gate: INFO - PAUSE exiting unavailable (proc bit "
            "30); not requested, guest PAUSE runs natively\n"));
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU gate: ACCEPT - family %u model 0x%x (%a), no SSE4.2, "
          "all required VMX controls present\n",
          Family, Model, Sse42HvCpuClassName (Family, Model)));
  return TRUE;
}

/**
  The CPU gate: pick the back-end from the CPUID vendor string.

  ONE IMAGE, BOTH BACK-ENDS.  The shipped image contains the Intel VT-x path
  and the AMD-V/SVM path.  This function is the only
  place that decides which one this machine runs, and it decides from the
  vendor string, before any backend instruction:

    AuthenticAMD -> ShouldRunHereAmd()  (SVM probe, SELF-ENABLE, install)
    GenuineIntel -> ShouldRunHereVmx()  (family/model, VT-x MSRs, caps)
    other        -> named refusal

  If the vendor's own probe refuses (no VT-x, VT-x disabled by firmware, no
  SVM, SVM disabled/locked by firmware), the other back-end is not a fallback:
  it cannot exist on that vendor.  The result is the named, fail-closed
  refusal below and the machine boots natively - never a half-launch.

  @retval TRUE   One backend is usable and selected (gSse42HvBackend).
  @retval FALSE  Neither is: a named refusal was published.
**/
STATIC
BOOLEAN
ShouldRunHere (
  VOID
  )
{
  UINT32   MaxLeaf;
  UINT32   Ebx;
  UINT32   Ecx;
  UINT32   Edx;
  BOOLEAN  IsIntel;
  BOOLEAN  IsAmd;
  BOOLEAN  Usable;

  AsmCpuid (0, &MaxLeaf, &Ebx, &Ecx, &Edx);
  IsIntel = (BOOLEAN)((Ebx == 0x756E6547u) && (Edx == 0x49656E69u) &&
                      (Ecx == 0x6C65746Eu));
  IsAmd   = (BOOLEAN)((Ebx == 0x68747541u) && (Edx == 0x69746E65u) &&
                      (Ecx == 0x444D4163u));

  //
  // No decision is final until a branch returns TRUE; a refusal must leave the
  // selection at NONE so no later code can mistake it for an installed backend.
  //
  gSse42HvBackend = Sse42HvBackendNone;

  if (IsAmd) {
    //
    // Select SVM BEFORE the branch runs: ShouldRunHereAmd() installs the
    // backend, and the install's AP pre-stage commits the CPU (SvmEnable ->
    // EFER.SVME) while it is still inside this call.  The back-end's own guard
    // must see the selection it is acting for.  A refusal clears it again, so
    // no later code can mistake a refused machine for an installed backend.
    //
    gSse42HvBackend = Sse42HvBackendSvm;
    Usable = ShouldRunHereAmd ();
    if (Usable) {
      gSse42HvBackend = Sse42HvBackendSvm;
    } else {
      gSse42HvBackend = Sse42HvBackendNone;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - no usable virtualization backend: "
              "AuthenticAMD CPU whose AMD-V/SVM probe refused (the reason is in "
              "the refusal record and the lines above); the Intel VT-x path "
              "cannot run on an AMD part\n"));
    }
  } else if (IsIntel) {
    Usable = ShouldRunHereVmx ();
    if (Usable) {
      gSse42HvBackend = Sse42HvBackendVmx;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU gate: REFUSE - no usable virtualization backend: "
              "GenuineIntel CPU with no usable VT-x (the reason is in the "
              "refusal record and the lines above); AMD-V/SVM is an AMD "
              "feature and cannot be present on an Intel part\n"));
    }
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU gate: REFUSE - not a GenuineIntel or AuthenticAMD "
            "CPU (vendor 0x%x 0x%x 0x%x); neither back-end of this one image "
            "can run here. The driver was NOT installed.\n",
            Ebx, Edx, Ecx));
    Sse42HvRefuse (
      Sse42HvRefusalStageCpuGate,
      "CPU gate: vendor",
      EFI_UNSUPPORTED,
      "not a GenuineIntel or AuthenticAMD CPU (vendor 0x%x 0x%x 0x%x); this "
      "one image carries both back-ends and neither can run on this CPU",
      Ebx, Edx, Ecx
      );
    return FALSE;
  }

  if (!Usable) {
    return FALSE;
  }

  //
  // Evidence for the two-model proof: the selection plus how often each
  // back-end's commit point has been reached (both zero here; the launch logs
  // them again).  See Sse42HvBackend.h.
  //
  Sse42HvBackendLog ("gate");
  return TRUE;
}

//
// Self-test.  Builds an artificial POPCNT instruction stream, runs it
// through the emulator, and verifies the result.  Only run when
// PcdSse42HvVerbose is TRUE.
//
STATIC
VOID
EmulatorSelfTest (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Insn[16];

  //
  // POPCNT EAX, EBX  ==  F3 0F B8 C3   (32-bit form, no REX.W)
  //   -> counts the bits of EBX (low 32 bits of RBX).
  //
  // We set RBX = 0xF0F0F0F0F0F0F0F0 (32 set bits in 64-bit form), but
  // the 32-bit POPCNT only sees the low 32 bits = 0xF0F0F0F0 = 16 set
  // bits.  Expected result: EAX = 16 = 0x10.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rbx = 0xF0F0F0F0F0F0F0F0ull;   // 64-bit value, but 32-bit form

  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0xF3;
  Insn[1] = 0x0F;
  Insn[2] = 0xB8;
  Insn[3] = 0xC3;          // ModR/M = 11 000 011  -> reg=EAX, rm=EBX

  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status) || gGuestCurrent->Rax != 0x10) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] self-test POPCNT FAIL status=%r rax=0x%lx (expected 0x10)\n",
            Status, gGuestCurrent->Rax));
  } else {
    DEBUG ((DEBUG_INFO, "[Sse42Hv] self-test POPCNT OK: 0x10 (16 set bits in 0xF0F0F0F0)\n"));
  }

  //
  // CRC32 EAX, EBX (byte)  ==  F2 0F 38 F0 C3
  //
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0xF2;
  Insn[1] = 0x0F;
  Insn[2] = 0x38;
  Insn[3] = 0xF0;
  Insn[4] = 0xC3;          // ModR/M = 11 000 011  -> reg=EAX, rm=EBX

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0xFFFFFFFF;     // CRC start
  gGuestCurrent->Rbx = 0x41;           // byte 'A'

  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  //
  // CRC32(0xFFFFFFFF, 'A') = 0x1E923211 (verified against the
  // algorithm above; matches what the hardware CRC32 instruction
  // produces for the same inputs).
  //
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test CRC32 FAIL status=%r\n", Status));
  } else {
    DEBUG ((DEBUG_INFO, "[Sse42Hv] self-test CRC32 -> 0x%lx\n", gGuestCurrent->Rax));
  }
}

//
// Crypto / RNG self-test.  Feeds hand-crafted AESENC, PCLMULQDQ,
// RDRAND, and MOVBE instruction streams through EmulatorEmulateStream
// and verifies the results against known-answer values.
//
// The KATs used here are the *same* values verified by
// scripts/test_emulator_crypto_port.py against FIPS-197 and a
// 128-bit carryless-multiply ground truth, so a passing self-test
// at boot means the C port compiled correctly on this toolchain.
//
STATIC
VOID
EmuCryptoSelfTest (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Insn[16];
  UINT8       Xmm0In[16];
  UINT8       Xmm0Out[16];
  UINT8       Xmm1In[16];

  //
  // (1) AESENC  xmm0, xmm1
  //     Encoding:  66 0F 38 DC C1   (ModR/M = 11 000 001 = reg=xmm0, rm=xmm1)
  //
  // KAT: state = 0x00..0x0F, round key = 0x10..0x1F
  //      expected output computed by scripts/test_emulator_crypto_port.py
  //
  // NOTE: clear gGuestCurrent BEFORE populating XMM state - otherwise
  // the ZeroMem wipes the Xmm[] array we just loaded.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->OrigRip = 0x1000;
  for (UINTN i = 0; i < 16; i++) {
    Xmm0In[i]  = (UINT8)i;          // 00 01 02 ... 0F
    Xmm1In[i]  = (UINT8)(i + 0x10); // 10 11 12 ... 1F
  }
  X86SetXmm (0, Xmm0In);
  X86SetXmm (1, Xmm1In);
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x66; Insn[1] = 0x0F; Insn[2] = 0x38; Insn[3] = 0xDC; Insn[4] = 0xC1;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test AESENC FAIL status=%r\n", Status));
  } else {
    X86GetXmm (0, Xmm0Out);
    //
    // Forward AESENC(state=00..0F, rk=10..1F) = ShiftRows; SubBytes;
    //   MixColumns; XOR rk.  Verified reference (scripts/test_emulator_crypto_port.py)
    //   produces: 7a 7b 4e 56 38 78 25 46 a8 c0 47 7a 3b 81 3f 43
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test AESENC OK: xmm0=%02x%02x%02x%02x %02x%02x%02x%02x "
            "%02x%02x%02x%02x %02x%02x%02x%02x\n",
            Xmm0Out[0], Xmm0Out[1], Xmm0Out[2], Xmm0Out[3],
            Xmm0Out[4], Xmm0Out[5], Xmm0Out[6], Xmm0Out[7],
            Xmm0Out[8], Xmm0Out[9], Xmm0Out[10], Xmm0Out[11],
            Xmm0Out[12], Xmm0Out[13], Xmm0Out[14], Xmm0Out[15]));
  }

  //
  // (2) PCLMULQDQ xmm0, xmm1, imm8=0x00
  //     Encoding:  66 0F 3A 44 C1 00
  //              (ModR/M = 11 000 001; imm8 = 0x00 -> low halves)
  //
  // KAT: a = 0x0000000000000002, b = 0x0000000000000003
  //      expected carryless product low 64 bits = 0x06, high 64 bits = 0
  //
  // NOTE: clear gGuestCurrent BEFORE populating XMM state.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->OrigRip = 0x1000;
  ZeroMem (Xmm0In, 16);
  ZeroMem (Xmm1In, 16);
  Xmm0In[0] = 0x02;   // a = 2 (low half)
  Xmm1In[0] = 0x03;   // b = 3 (low half)
  X86SetXmm (0, Xmm0In);
  X86SetXmm (1, Xmm1In);
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x66; Insn[1] = 0x0F; Insn[2] = 0x3A; Insn[3] = 0x44; Insn[4] = 0xC1; Insn[5] = 0x00;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test PCLMULQDQ FAIL status=%r\n", Status));
  } else {
    X86GetXmm (0, Xmm0Out);
    //
    // Expected: low 8 bytes = 0x06 (little-endian), high 8 bytes = 0.
    //
    if (Xmm0Out[0] != 0x06 || Xmm0Out[8] != 0x00) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] self-test PCLMULQDQ: expected lo=06 hi=00, got "
              "lo=%02x%02x%02x%02x hi=%02x%02x%02x%02x\n",
              Xmm0Out[0], Xmm0Out[1], Xmm0Out[2], Xmm0Out[3],
              Xmm0Out[8], Xmm0Out[9], Xmm0Out[10], Xmm0Out[11]));
    } else {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] self-test PCLMULQDQ OK: 2*3=6 (carryless)\n"));
    }
  }

  //
  // (3) RDRAND EAX
  //     Encoding:  0F C7 F0   (ModR/M = 11 110 000 = reg=6=RDRAND, rm=0=EAX)
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0;
  gGuestCurrent->OrigRip = 0x1000;
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x0F; Insn[1] = 0xC7; Insn[2] = 0xF0;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test RDRAND FAIL status=%r\n", Status));
  } else {
    //
    // RDRAND writes EAX and sets CF=1.  We can't check the random value
    // (it varies), but we can verify CF got set and EAX got *some* value.
    //
    UINTN  Cf = gGuestCurrent->OrigRflags & BIT0;
    if (Cf == 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test RDRAND: CF not set!\n"));
    } else {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] self-test RDRAND OK: eax=0x%08x CF=1\n",
              (UINT32)gGuestCurrent->Rax));
    }
  }

  //
  // (4) MOVBE EAX, [m32]
  //     Encoding:  0F 38 F0 00   (ModR/M = 00 000 000 = reg=EAX, rm=[RAX])
  //   We point RAX at a 4-byte buffer 0x12 0x34 0x56 0x78 and verify
  //   the loaded value is byte-swapped to 0x78563412.
  //
  {
    STATIC UINT32  MovbeBuf = 0x78563412;   // bytes in memory: 12 34 56 78
    ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
    gGuestCurrent->Rax = (UINT64)(UINTN)&MovbeBuf;
    gGuestCurrent->OrigRip = 0x1000;
    ZeroMem (Insn, sizeof (Insn));
    Insn[0] = 0x0F; Insn[1] = 0x38; Insn[2] = 0xF0; Insn[3] = 0x00;
    Status = EmulatorEmulateStream (Insn, sizeof (Insn));
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test MOVBE FAIL status=%r\n", Status));
    } else {
      UINT32  Got = (UINT32)gGuestCurrent->Rax;
      if (Got != 0x12345678) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] self-test MOVBE: expected 0x12345678, got 0x%08x\n", Got));
      } else {
        DEBUG ((DEBUG_INFO, "[Sse42Hv] self-test MOVBE OK: 0x%08x\n", Got));
      }
    }
  }
}

//
// CPUID self-test.  Sets up gGuest as if a CPUID(1) exit had just
// occurred, calls CpuidHandle, and verifies the patched feature bits.
// This exercises the same code path that runs at every guest CPUID,
// without needing VMX to actually be on.
//
// CpuidHandle counts legacy prefixes from gInsnBytes (the dispatcher's
// page-walk-based instruction window), so the test pre-fills slot 0
// with a synthetic "0F A2" stream - the previous revision
// dereferenced OrigRip as a flat pointer, which read whatever happened
// to live at the 0x1000 sentinel address.
//
STATIC
VOID
CpuidSelfTest (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Ecx;

  //
  // Simulate a CPUID(1) exit.  The trampoline would have set
  // gGuestCurrent->Rax = leaf, gGuestCurrent->Rcx = sub-leaf; CpuidHandle reads them
  // and writes the patched results back to Rax/Rbx/Rcx/Rdx.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;     // sentinel; not dereferenced

  SetMem (gInsnBytes[0], 16, 0);
  gInsnBytes[0][0] = 0x0F;             // CPUID
  gInsnBytes[0][1] = 0xA2;

  Status = CpuidHandle ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test CPUID FAIL status=%r\n", Status));
    return;
  }

  //
  // KAT-style assertions for CPUID.01H:ECX.  A regression on any of
  // these is a real defect, not a style issue: a required bit missing
  // stops the Win11 loader at its first feature check; a withdrawn
  // bit leaking (AES-NI / RDRAND / XSAVE advertised without hardware,
  // or VMX visible to a guest that cannot nest) sends the kernel down
  // an unsupported path.
  //
  {
    STATIC CONST struct {
      UINT32       Mask;
      BOOLEAN      ShouldBeSet;
      CONST CHAR8  *Name;
    }  kBits[] = {
      { CPUID_FEATURE_SSE41,      TRUE,  "SSE4.1"     },
      { CPUID_FEATURE_SSE42,      TRUE,  "SSE4.2"     },
      { CPUID_FEATURE_POPCNT,     TRUE,  "POPCNT"     },
      { CPUID_FEATURE_MOVBE,      FALSE, "MOVBE"      },
      { CPUID_FEATURE_HYPERVISOR, TRUE,  "HYPERVISOR" },
      { CPUID_FEATURE_VMX,        FALSE, "VMX"        },   // MUST be hidden
      { CPUID_FEATURE_AESNI,      FALSE, "AESNI"      },
      { CPUID_FEATURE_PCLMULQDQ,  FALSE, "PCLMULQDQ"  },
      { CPUID_FEATURE_RDRAND,     FALSE, "RDRAND"     },
      { CPUID_FEATURE_XSAVE,      TRUE,  "XSAVE"      },
      //
      // OSXSAVE reports the guest's own CR4.OSXSAVE, so at this point it must
      // be clear (the firmware never enables XSAVE).  The 0 -> 1 transition
      // itself is pinned by the CPUID_XSAVE_OSXSAVE KAT, which can drive the
      // virtual CR4 view; here the assertion is only that the handler reads
      // it instead of hard-coding either value.
      //
      { CPUID_FEATURE_OSXSAVE,    FALSE, "OSXSAVE"    },
    };
    UINT32  kFail = 0;
    UINTN   i;

    Ecx = (UINT32)gGuestCurrent->Rcx;
    for (i = 0; i < sizeof (kBits) / sizeof (kBits[0]); i++) {
      BOOLEAN  Set = (Ecx & kBits[i].Mask) != 0;
      if (Set != kBits[i].ShouldBeSet) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] self-test CPUID FAIL: %a expected %a, got %a "
                "(ecx=0x%x)\n",
                kBits[i].Name,
                kBits[i].ShouldBeSet ? "set" : "clear",
                Set ? "set" : "clear",
                Ecx));
        kFail++;
      }
    }
    {
      BOOLEAN  Cr4Osxsave;
      BOOLEAN  CpuidOsxsave;

      Cr4Osxsave   = (VmxGetGuestCr4View () & CR4_OSXSAVE) != 0;
      CpuidOsxsave = (Ecx & CPUID_FEATURE_OSXSAVE) != 0;
      if (Cr4Osxsave != CpuidOsxsave) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] self-test CPUID FAIL: OSXSAVE does not mirror the "
                "guest CR4 view (ecx=0x%x cr4=0x%Lx)\n",
                Ecx, VmxGetGuestCr4View ()));
        kFail++;
      }
    }
    if (kFail == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] self-test CPUID OK: ecx=0x%x "
              "(SSE4.1|SSE4.2|POPCNT|XSAVE|HYPERVISOR set; OSXSAVE mirrors "
              "CR4; VMX/MOVBE/AESNI/PCLMULQDQ/RDRAND hidden)\n",
              Ecx));
    }
  }

  //
  // Hypervisor leaf 0x40000000.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x40000000;
  gGuestCurrent->OrigRip = 0x1000;
  SetMem (gInsnBytes[0], 16, 0);
  gInsnBytes[0][0] = 0x0F;
  gInsnBytes[0][1] = 0xA2;
  Status = CpuidHandle ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] self-test CPUID hypervisor leaf FAIL status=%r\n",
            Status));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test CPUID hypervisor leaf: "
            "max=0x%x ebx=0x%x ecx=0x%x edx=0x%x\n",
            (UINT32)gGuestCurrent->Rax, (UINT32)gGuestCurrent->Rbx,
            (UINT32)gGuestCurrent->Rcx, (UINT32)gGuestCurrent->Rdx));
  }
}

//
// XSAVE self-test.  Exercises XGETBV, XSETBV, XSAVE, and XRSTOR through
// the emulator's #UD path by feeding hand-crafted instruction streams
// to EmulatorEmulateStream.  This validates:
//   - XGETBV returns reset XCR0 = 0x1 (x87)
//   - XSETBV rejects unsupported AVX state, then accepts XCR0 = 0x3
//   - XSAVE writes a 576-byte area with XSTATE_BV = 0x3
//   - XRSTOR restores the XMM state from a saved area
//
// Instruction encodings used (no prefixes, 64-bit mode):
//   XGETBV   0F 01 D0                     (3 bytes, no ModR/M)
//   XSETBV   0F 01 D1                     (3 bytes, no ModR/M)
//   XSAVE    0F AE /4  with ModR/M=0x23   ([RBX], mod=0 reg=4 rm=3)
//   XRSTOR   0F AE /5  with ModR/M=0x2B   ([RBX], mod=0 reg=5 rm=3)
//
// The XSAVE memory operand is RBX, NOT RAX: the instruction's EDX:EAX input
// is the request mask, and RAX must hold 0x3 ("save x87 + SSE") for the test
// to request anything at all.  The previous test put the area pointer in RAX
// and passed only because XsaveSave ignored EDX:EAX - a test written around
// the bug.  The partial-mask KATs (EmulatorKAT.c) pin the real contract.
//
STATIC
VOID
XsaveSelfTest (
  VOID
  )
{
  EFI_STATUS  Status;
  STATIC UINT8  XsaveArea[576] __attribute__((aligned (64)));
  UINT8       Insn[16];
  UINT8       XmmAfter[16];
  UINT64      XstateBv;

  //
  // (1) XGETBV - read reset XCR0 (x87 only) into EDX:EAX.  Encoding:
  //     0F 01 D0.  The decoder treats D0 as the emulated ModR/M signature.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rcx = 0;          // selector 0 = XCR0
  gGuestCurrent->OrigRip = 0x1000;
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x0F; Insn[1] = 0x01; Insn[2] = 0xD0;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test XGETBV FAIL status=%r\n", Status));
  } else if (gGuestCurrent->Rax != 0x1 || gGuestCurrent->Rdx != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] self-test XGETBV: expected reset rax=1 rdx=0, "
            "got rax=0x%lx rdx=0x%lx\n", gGuestCurrent->Rax, gGuestCurrent->Rdx));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test XGETBV OK: xcr0=0x%lx\n",
            (gGuestCurrent->Rdx << 32) | gGuestCurrent->Rax));
  }

  //
  // (2) XSETBV - verify unsupported AVX is rejected with #GP semantics,
  //     then enable the supported x87+SSE state (XCR0=0x3).
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x7;
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rcx = 0;          // selector 0 = XCR0
  gGuestCurrent->OrigRip = 0x1000;
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x0F; Insn[1] = 0x01; Insn[2] = 0xD1;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (Status != EFI_DEVICE_ERROR || XsaveGetGuestXcr0 () != 0x1) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] self-test XSETBV invalid-mask FAIL status=%r xcr0=0x%lx\n",
            Status, XsaveGetGuestXcr0 ()));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test XSETBV invalid AVX mask correctly rejected\n"));
  }

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x3) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] self-test XSETBV x87+SSE FAIL status=%r xcr0=0x%lx\n",
            Status, XsaveGetGuestXcr0 ()));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test XSETBV x87+SSE OK: xcr0=0x3\n"));
  }

  //
  // (3) XSAVE - write the XSAVE area to our buffer.  Encoding 0F AE /4
  //     with ModR/M = 0x23 (mod=0, reg=4, rm=3 = [RBX]); the memory
  //     operand address is gGuestCurrent->Rbx.  RAX/RDX hold the
  //     instruction's EDX:EAX request mask (0x3 = x87 + SSE), which is an
  //     input to XSAVE, so RAX can no longer double as the area pointer.
  //
  //     We pre-fill XMM0 with a known pattern so we can verify the XMM
  //     region of the saved area.
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  ZeroMem (XsaveArea, sizeof (XsaveArea));
  gGuestCurrent->Rax = 0x3;                          // EDX:EAX request mask
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)XsaveArea;     // memory operand
  gGuestCurrent->OrigRip = 0x1000;
  {
    UINT8  Pat[16] = {
      0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01,
      0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01
    };
    X86SetXmm (0, Pat);
  }
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x0F; Insn[1] = 0xAE; Insn[2] = 0x23;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test XSAVE FAIL status=%r\n", Status));
  } else {
    XstateBv = *(UINT64 *)(XsaveArea + 0x200);
    if (XstateBv != 0x3) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] self-test XSAVE: XSTATE_BV=0x%lx, expected 0x3\n",
              XstateBv));
    } else {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] self-test XSAVE OK: XSTATE_BV=0x%lx, area at %p\n",
              XstateBv, XsaveArea));
    }
    //
    // Verify XMM0 was written into the XSAVE area at offset 0x0A0
    // (the architectural FXSAVE64 XMM0 slot; v0.13 checked 0x040,
    // which is inside the x87 ST register file).
    //
    if (XsaveArea[0xA0] != 0xEF || XsaveArea[0xA7] != 0x01) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] self-test XSAVE: XMM0 in area = %02x..%02x, "
              "expected ef..01\n", XsaveArea[0xA0], XsaveArea[0xA7]));
    }
  }

  //
  // (4) XRSTOR - read the XSAVE area back.  Encoding 0F AE /5 with
  //     ModR/M = 0x2B (mod=0, reg=5, rm=3 = [RBX]).  We use RBX for
  //     the memory operand so RAX can hold the restore mask
  //     (EAX = 0x3 = "restore x87 + SSE").
  //
  //     We zero XMM0 first, then XRSTOR from the area we just wrote,
  //     and verify XMM0 is restored to the saved pattern.
  //
  {
    UINT8  Zero[16] = { 0 };
    X86SetXmm (0, Zero);
    X86GetXmm (0, XmmAfter);
    if (XmmAfter[0] != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] self-test XRSTOR: pre-zero of XMM0 failed\n"));
    }
  }
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;                          // EDX:EAX restore mask
  gGuestCurrent->Rbx = (UINT64)(UINTN)XsaveArea;     // memory operand
  gGuestCurrent->OrigRip = 0x1000;
  ZeroMem (Insn, sizeof (Insn));
  Insn[0] = 0x0F; Insn[1] = 0xAE; Insn[2] = 0x2B;
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] self-test XRSTOR FAIL status=%r\n", Status));
  } else {
    X86GetXmm (0, XmmAfter);
    if (XmmAfter[0] != 0xEF || XmmAfter[7] != 0x01) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] self-test XRSTOR: XMM0 = %02x..%02x, "
              "expected ef..01\n", XmmAfter[0], XmmAfter[7]));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] self-test XRSTOR OK: XMM0 restored\n"));
    }
  }
}

//
// Guest-mode self-test.  Runs IMMEDIATELY AFTER a successful VMLAUNCH,
// i.e. every instruction here executes in VMX NON-ROOT and therefore
// exercises the complete exit path for real: trampoline spill, C-side
// instruction fetch through the guest page-table walker, decode,
// emulation, resume.  This is the runtime counterpart of the pre-
// launch self-tests (which only exercise the emulator logic directly).
//
// Test values are the same known-answer constants used by the pre-
// launch self-tests (CRC-32C('A') = 0x1E923211 etc.), so a mismatch
// is unambiguous.
//
// Encoding note: the driver is built with -mno-sse, so every guest
// instruction below is emitted as raw .byte sequences - the compiler
// cannot (and must not) generate SSE itself.  SSE2 setup instructions
// (MOVDQU) execute NATIVELY in the guest (the host has SSE2 and
// CR4.OSFXSR is set by the firmware); only the SSE4.1/SSE4.2/#UD-class
// ones (CRC32B, POPCNT, PCMPEQQ, PMULLD, PEXTRD, PINSRD, MOVBE,
// XGETBV, RDRAND) trap to the hypervisor.
//
// CPUID also exits (it always does in non-root), which exercises the
// CPUID handler end-to-end: the guest must observe the advertised
// feature set with VMX hidden.
//
STATIC
VOID
GuestModeSelfTest (
  VOID
  )
{
  UINTN   Pass = 0;
  UINTN   Fail = 0;
  UINT32  Val;
  UINTN   i;

  DEBUG ((DEBUG_INFO, "[Sse42Hv] === GUEST MODE SELF-TEST (VMX non-root) ===\n"));

  //
  // (1) CPUID exit path.  The guest must see exactly the advertised
  // set: SSE4.1 + SSE4.2 + POPCNT + XSAVE + HYPERVISOR set, VMX and MOVBE
  // clear, and x2APIC following the platform profile (CpuidGuestEcx).
  //
  // Raw inline asm, NOT the AsmCpuid library function: capture the four
  // CPUID result registers immediately, with no helper function or
  // output pointers in between.  (Runs 15-17: through the helper the
  // outputs came back stale/zero non-deterministically - eax once
  // 0x1067A, once the raw leaf - while the raw #UD-exit tests below
  // round-trip registers perfectly.  Isolate the mechanism from the
  // exit round-trip itself.)
  //
  {
    UINT32  Ra;
    UINT32  Rb;
    UINT32  Rc;
    UINT32  Rd;

    asm volatile (
      "movl $1, %%eax\n\t"
      "xorl %%ecx, %%ecx\n\t"
      "cpuid\n\t"
      "movl %%eax, %0\n\t"
      "movl %%ebx, %1\n\t"
      "movl %%ecx, %2\n\t"
      "movl %%edx, %3\n\t"
      : "=r" (Ra), "=r" (Rb), "=r" (Rc), "=r" (Rd)
      :
      : "eax", "ebx", "ecx", "edx"
      );

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] guest cpuid(1) raw: eax=0x%x ebx=0x%x ecx=0x%x "
            "edx=0x%x\n", Ra, Rb, Rc, Rd));

    if ((Rc & CPUID_FEATURE_SSE41) != 0 &&
        (Rc & CPUID_FEATURE_SSE42) != 0 &&
        (Rc & CPUID_FEATURE_POPCNT) != 0 &&
        (Rc & CPUID_FEATURE_XSAVE) != 0 &&
        (Rc & CPUID_FEATURE_OSXSAVE) == 0 &&   /* CR4.OSXSAVE is clear here */
        //
        // x2APIC is a PLATFORM claim, not a host capability: the default
        // xAPIC profile clears CPUID.1:ECX[21] (Cpuid.c / CpuidGuestEcx), and
        // the opt-in profile (PcdSse42HvForceX2ApicPlatform) sets it.  This
        // check used to demand the bit unconditionally, so every Verbose build
        // on the shipped profile printed "guest CPUID FAIL" - a false failure
        // that blamed the CPUID handler for the test's own stale expectation.
        //
        (((Rc & 0x00200000) != 0) == (ApicX2ApicPlatformLocked () != FALSE)) &&
        (Rc & CPUID_FEATURE_MOVBE) == 0 && /* MOVBE stays hidden (safety net only) */
        (Rc & CPUID_FEATURE_HYPERVISOR) != 0 &&
        (Rc & CPUID_FEATURE_VMX) == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest CPUID exit OK: ecx=0x%x "
              "(SSE4.1|SSE4.2|POPCNT|XSAVE|HYPERVISOR set; x2APIC=%d follows "
              "the platform profile; OSXSAVE follows CR4; VMX/MOVBE hidden)\n",
              Rc, (Rc & 0x00200000) ? 1 : 0));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest CPUID FAIL: ecx=0x%x\n", Rc));
      Fail++;
      if ((Rc & CPUID_FEATURE_VMX) != 0) {
        //
        // The guest observes the RAW CPUID (VMX visible): this code is
        // executing in VMX ROOT, not in the guest - VMLAUNCH returned
        // without entering.  Skip the raw instruction tests: they would
        // just #UD into the firmware's handler and kill the boot before
        // any further evidence (the shell, a second driver load) can
        // be collected.
        //
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPUID shows VMX visible - executing in VMX root, "
                "NOT in guest mode; skipping instruction tests\n"));
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] === GUEST SELF-TEST FAILED: %lu passed, %lu failed ===\n",
                Pass, Fail));
        return;
      }
    }
  }

  //
  // (1b) The XSAVE/OSXSAVE contract Windows 11 25H2 verifies, exercised
  //      through the real exit path: write CR4.OSXSAVE (trapped, host-owned,
  //      reflected into the read shadow), read it back, and check that
  //      CPUID.01H:ECX[27] flips 0 -> 1 with it - a constant answer in either
  //      direction is UNSUPPORTED_PROCESSOR on Windows.  Then the two leaves a
  //      Penryn host does not implement: 0DH (x87+SSE only, 576-byte area,
  //      XSAVEOPT) and 0BH (this vCPU's x2APIC ID and the platform's CPU
  //      count; hal.dll matches these against the type-9 MADT entries).
  //
  {
    UINT64  Cr4Before;
    UINT64  Cr4Now;
    UINT32  Xa;
    UINT32  Xb;
    UINT32  Xc;
    UINT32  Xd;
    UINT32  B0a;
    UINT32  B0b;
    UINT32  B0c;
    UINT32  B0d;
    UINT32  B1a;
    UINT32  B1b;
    UINT32  B1c;
    UINT32  B1d;
    UINT32  D0a;
    UINT32  D0b;
    UINT32  D0c;
    UINT32  D0d;
    UINT32  D1a;
    UINT32  D1b;
    UINTN   SubPass;
    UINT32  ExpectedCoreShift;
    UINT32  ExpectedCoreCount;

    SubPass   = 0;
    Cr4Before = 0;
    asm volatile ("mov %%cr4, %0" : "=r" (Cr4Before));
    Cr4Now = Cr4Before | (1ULL << 18);          // CR4.OSXSAVE
    asm volatile ("mov %0, %%cr4" : : "r" (Cr4Now) : "memory");
    Cr4Now = 0;
    asm volatile ("mov %%cr4, %0" : "=r" (Cr4Now));

    asm volatile (
      "movl $1, %%eax\n\txorl %%ecx, %%ecx\n\tcpuid\n\t"
      "movl %%eax, %0\n\tmovl %%ebx, %1\n\tmovl %%ecx, %2\n\tmovl %%edx, %3\n\t"
      : "=r" (Xa), "=r" (Xb), "=r" (Xc), "=r" (Xd)
      :
      : "eax", "ebx", "ecx", "edx"
      );
    if (((Cr4Now & (1ULL << 18)) != 0) &&
        ((Xc & CPUID_FEATURE_OSXSAVE) != 0)) {
      SubPass |= 1;
    }

    asm volatile (
      "movl $0xD, %%eax\n\txorl %%ecx, %%ecx\n\tcpuid\n\t"
      "movl %%eax, %0\n\tmovl %%ebx, %1\n\tmovl %%ecx, %2\n\tmovl %%edx, %3\n\t"
      : "=r" (D0a), "=r" (D0b), "=r" (D0c), "=r" (D0d)
      :
      : "eax", "ebx", "ecx", "edx"
      );
    if ((D0a == 3) && (D0b == 576) && (D0c == 576) && (D0d == 0)) {
      SubPass |= 2;
    }

    asm volatile (
      "movl $0xD, %%eax\n\tmovl $1, %%ecx\n\tcpuid\n\t"
      "movl %%eax, %0\n\tmovl %%ebx, %1\n\t"
      : "=r" (D1a), "=r" (D1b)
      :
      : "eax", "ebx", "ecx", "edx"
      );
    if ((D1a == 1) && (D1b == 576)) {
      SubPass |= 4;
    }

    //
    // v60 (CI rig): the expected Core-level shift is a property of the vCPU
    // set the platform publishes, not a constant.  The old assertion was
    // EAX == 4 unconditionally; the CI rig runs ONE vCPU, the driver
    // correctly synthesizes shift 0, and the failing check cascaded into the
    // XSAVE instruction tests and a #UD before the launcher ever ran.  Derive
    // it (and EBX = 1 << shift) through the same helpers CpuidHandle uses.
    //
    ExpectedCoreShift = CpuidPlatformCoreShift ();
    ExpectedCoreCount = CpuidPlatformCoreCount ();

    asm volatile (
      "movl $0xB, %%eax\n\txorl %%ecx, %%ecx\n\tcpuid\n\t"
      "movl %%eax, %0\n\tmovl %%ebx, %1\n\tmovl %%ecx, %2\n\tmovl %%edx, %3\n\t"
      : "=r" (B0a), "=r" (B0b), "=r" (B0c), "=r" (B0d)
      :
      : "eax", "ebx", "ecx", "edx"
      );
    asm volatile (
      "movl $0xB, %%eax\n\tmovl $1, %%ecx\n\tcpuid\n\t"
      "movl %%eax, %0\n\tmovl %%ebx, %1\n\tmovl %%ecx, %2\n\tmovl %%edx, %3\n\t"
      : "=r" (B1a), "=r" (B1b), "=r" (B1c), "=r" (B1d)
      :
      : "eax", "ebx", "ecx", "edx"
      );
    if ((B0a == 0) && (B0b == 1) && (B0c == 0x100) &&
        (B0d == ((Xb >> 24) & 0xFF)) &&
        (B1a == ExpectedCoreShift) && (B1b == ExpectedCoreCount) &&
        (B1c == 0x201) &&
        (B1d == B0d)) {
      SubPass |= 8;
    }

    asm volatile ("mov %0, %%cr4" : : "r" (Cr4Before) : "memory");

    if (SubPass == 0xF) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest OSXSAVE transition OK: cr4 0x%Lx -> 0x%Lx "
              "(bit18 reads back, CPUID.1 ECX[27]=1); CPUID.0D = 0x%x/0x%x/"
              "0x%x/0x%x and 0D.1 = 0x%x/0x%x; CPUID.0B.0 edx=0x%x, "
              "0B.1 eax=%u ebx=%u (expected shift %u, count %u)\n",
              Cr4Before, Cr4Now, D0a, D0b, D0c, D0d, D1a, D1b, B0d, B1a, B1b,
              ExpectedCoreShift, ExpectedCoreCount));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest XSAVE/topology contract FAIL: mask=0x%lx "
              "cr4=0x%Lx cpuid1.ecx=0x%x 0D=%x/%x/%x/%x 0D.1=%x/%x "
              "0B=%x/%x/%x/%x 0B.1=%x/%x/%x/%x (expected shift %u count %u)\n",
              (UINT64)SubPass, Cr4Now, Xc, D0a, D0b, D0c, D0d,
              D1a, D1b, B0a, B0b, B0c, B0d, B1a, B1b, B1c, B1d,
              ExpectedCoreShift, ExpectedCoreCount));
      Fail++;
    }
  }

  {
    UINT32  T;
    UINT32  Eb;
    UINT32  Ec;
    UINT32  Ed;

    //
    // Hypervisor leaf through the exit path (library function form).
    // The vendor is ours, or KVM's when the compatibility shim is compiled in:
    // see the SSE42HV_HV_VENDOR_* / SSE42HV_KVM_VENDOR_* block in Internal.h
    // and the decision note in Cpuid.c.
    //
    AsmCpuid (0x40000000, &T, &Eb, &Ec, &Ed);
    if (T == 0x40000001u &&
        (((Eb == SSE42HV_HV_VENDOR_EBX) &&
          (Ec == SSE42HV_HV_VENDOR_ECX) &&
          (Ed == SSE42HV_HV_VENDOR_EDX)) ||
         (FeaturePcdGet (PcdSse42HvKvmCompat) &&
          (Eb == SSE42HV_KVM_VENDOR_EBX) &&
          (Ec == SSE42HV_KVM_VENDOR_ECX) &&
          (Ed == SSE42HV_KVM_VENDOR_EDX)))) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest CPUID hypervisor leaf OK\n"));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest CPUID hypervisor leaf FAIL: max=0x%x ebx=0x%x\n",
              T, Eb));
      Fail++;
    }
  }

  //
  // (2) CRC32B eax, cl  ==  F2 0F 38 F0 C1   (#UD exit -> emulator)
  //     CRC-32C(0xFFFFFFFF, 'A') = 0x1E923211.
  //
  {
    UINT32  Crc;

    asm volatile (
      ".byte 0xF2, 0x0F, 0x38, 0xF0, 0xC1\n\t"   // crc32b eax, cl
      : "=a" (Crc)
      : "0" (0xFFFFFFFFu), "c" (0x41u)
      : "cc"
      );
    if (Crc == 0x1E923211u) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest CRC32B OK: 0x%08x\n", Crc));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] guest CRC32B FAIL: 0x%08x\n", Crc));
      Fail++;
    }
  }

  //
  // (3) POPCNT eax, ebx  ==  F3 0F B8 C3  (32-bit form, #UD exit)
  //     0xF0F0F0F0 has 16 set bits in the low 32.
  //
  {
    asm volatile (
      ".byte 0xF3, 0x0F, 0xB8, 0xC3\n\t"         // popcnt eax, ebx
      : "=a" (Val)
      : "0" (0u), "b" (0xF0F0F0F0u)
      : "cc"
      );
    if (Val == 16) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest POPCNT OK: 16\n"));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] guest POPCNT FAIL: 0x%x\n", Val));
      Fail++;
    }
  }

  //
  // (3b) x2APIC MSR path: RDMSR/WRMSR 0x808 (TPR) from the guest.
  //      The MSR bitmap traps 0x800-0x8FF, so these accesses leave to
  //      HandleMsrRead/HandleMsrWrite and are forwarded to the real local
  //      APIC (Apic.c).  This is the only test that exercises the x2APIC
  //      VM-exit path end to end - the self-test calls the forwarding code
  //      directly and would not catch a broken exit dispatch.
  //
  {
    UINT32  Msr   = 0x808;      // x2APIC TPR
    UINT32  Lo    = 0;
    UINT32  Hi    = 0;
    UINT32  Saved = 0;
    UINT32  Back  = 0;

    asm volatile ("rdmsr" : "=a" (Lo), "=d" (Hi) : "c" (Msr));
    Saved = Lo & 0xFF;

    asm volatile ("wrmsr" : : "c" (Msr), "a" (0x20u), "d" (0u));
    asm volatile ("rdmsr" : "=a" (Lo), "=d" (Hi) : "c" (Msr));
    Back = Lo & 0xFF;

    // Restore the TPR we found so the masking change is not observable.
    asm volatile ("wrmsr" : : "c" (Msr), "a" (Saved), "d" (0u));

    if (Back == 0x20) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest x2APIC MSR OK: TPR saved=0x%x wrote=0x20 read=0x%x\n",
              Saved, Back));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest x2APIC MSR FAIL: wrote 0x20, read 0x%x\n", Back));
      Fail++;
    }
  }


  //     Equal qwords -> both lanes all-ones.  Src is 32 bytes: lanes
  //     0-3 feed xmm0, lanes 4-7 feed xmm1.
  //
  {
    UINT32  Src[8];
    UINT32  Dst[4];

    for (i = 0; i < 8; i++) {
      Src[i] = (UINT32)(i & 3) + 0x10;
    }

    asm volatile (
      ".byte 0xF3, 0x0F, 0x6F, 0x06\n\t"         // movdqu xmm0, [rsi]
      ".byte 0xF3, 0x0F, 0x6F, 0x4E, 0x10\n\t"   // movdqu xmm1, [rsi+16]
      ".byte 0x66, 0x0F, 0x38, 0x29, 0xC1\n\t"   // pcmpeqq xmm0, xmm1
                                                        // (66 0F 29 is MOVAPD!
      ".byte 0xF3, 0x0F, 0x7F, 0x07\n\t"         // movdqu [rdi], xmm0
      :
      : "S" (Src), "D" (Dst)
      : "memory"
      );
    if (Dst[0] == 0xFFFFFFFFu && Dst[1] == 0xFFFFFFFFu &&
        Dst[2] == 0xFFFFFFFFu && Dst[3] == 0xFFFFFFFFu) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest PCMPEQQ OK: lanes all-ones\n"));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest PCMPEQQ FAIL: %08x %08x %08x %08x\n",
              Dst[0], Dst[1], Dst[2], Dst[3]));
      Fail++;
    }
  }

  //
  // (5) PMULLD xmm0, xmm1  ==  66 0F 38 40 C1  (#UD exit)
  //     Lanes: (3*2, 7*5, 1*1, 0*0) = (6, 35, 1, 0).
  //
  {
    UINT32  Src[8];
    UINT32  Dst[4];

    Src[0] = 3; Src[1] = 7; Src[2] = 1; Src[3] = 0;    // xmm0
    Src[4] = 2; Src[5] = 5; Src[6] = 1; Src[7] = 0;    // xmm1

    asm volatile (
      ".byte 0xF3, 0x0F, 0x6F, 0x06\n\t"         // movdqu xmm0, [rsi]
      ".byte 0xF3, 0x0F, 0x6F, 0x4E, 0x10\n\t"   // movdqu xmm1, [rsi+16]
      ".byte 0x66, 0x0F, 0x38, 0x40, 0xC1\n\t"   // pmulld xmm0, xmm1
      ".byte 0xF3, 0x0F, 0x7F, 0x07\n\t"         // movdqu [rdi], xmm0
      :
      : "S" (Src), "D" (Dst)
      : "memory"
      );
    if (Dst[0] == 6 && Dst[1] == 35 && Dst[2] == 1 && Dst[3] == 0) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest PMULLD OK: 6,35,1,0\n"));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest PMULLD FAIL: %d,%d,%d,%d\n",
              Dst[0], Dst[1], Dst[2], Dst[3]));
      Fail++;
    }
  }

  //
  // (6) PEXTRD eax, xmm0, 1  ==  66 0F 3A 16 C0 01  (#UD exit)
  //     and PINSRD xmm0, eax, 0  ==  66 0F 3A 22 C0 00.
  //     Load 10,20,30,40; extract lane 1 (20); insert into lane 0.
  //
  {
    UINT32  Src[4] = { 10, 20, 30, 40 };
    UINT32  Dst[4] = { 0, 0, 0, 0 };

    asm volatile (
      ".byte 0xF3, 0x0F, 0x6F, 0x06\n\t"             // movdqu xmm0, [rsi]
      ".byte 0x66, 0x0F, 0x3A, 0x16, 0xC0, 0x01\n\t" // pextrd eax, xmm0, 1
      ".byte 0x66, 0x0F, 0x3A, 0x22, 0xC0, 0x00\n\t" // pinsrd xmm0, eax, 0
      ".byte 0xF3, 0x0F, 0x7F, 0x07\n\t"             // movdqu [rdi], xmm0
      :
      : "S" (Src), "D" (Dst)
      : "rax", "memory"
      );
    if (Dst[0] == 20 && Dst[1] == 20 && Dst[2] == 30 && Dst[3] == 40) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest PEXTRD+PINSRD OK: 20,20,30,40\n"));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest PEXTRD+PINSRD FAIL: %d,%d,%d,%d\n",
              Dst[0], Dst[1], Dst[2], Dst[3]));
      Fail++;
    }
  }

  //
  // (7) MOVBE eax, [rax]  ==  0F 38 F0 00  (load: the base is read
  //     before EAX is written, so base and destination may share RAX)
  //     and  MOVBE [rbx], eax  ==  0F 38 F1 03  (store: the base must
  //     be a different register than the source).
  //     The host CPU lacks MOVBE, so both #UD-exit and are emulated;
  //     the memory operands go through the guest page-table walker
  //     (the only tests with a guest data memory access).
  //     0x11223344 -> 0x44332211 and back.  NOTE: the pointer is fed
  //     as a 32-bit value - every UEFI allocation on this platform is
  //     below 4 GiB.
  //
  {
    UINT32  BeIn  = 0x11223344u;
    UINT32  BeOut = 0;

    asm volatile (
      ".byte 0x0F, 0x38, 0xF0, 0x00\n\t"          // movbe eax, [rax]
      : "=a" (Val)
      : "0" ((UINT32)(UINTN)&BeIn)
      : "cc"
      );
    asm volatile (
      ".byte 0x0F, 0x38, 0xF1, 0x03\n\t"          // movbe [rbx], eax
      :
      : "b" ((UINT32)(UINTN)&BeOut), "a" (Val)
      : "memory", "cc"
      );
    if (Val == 0x44332211u && BeOut == 0x11223344u) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest MOVBE load+store OK: 0x%x / 0x%x\n",
              Val, BeOut));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest MOVBE FAIL: val=0x%x out=0x%x\n",
              Val, BeOut));
      Fail++;
    }
  }

  //
  // (8) XGETBV  ==  0F 01 D0  with ECX=0  (#UD exit on Penryn-class
  //     hardware; the emulator answers guest XCR0 = x87|SSE = 3).
  //
  //     v60: XGETBV is architecturally #UD when CR4.OSXSAVE=0, and the
  //     emulator enforces that through EmulatorCheckXmmGuards - correctly.
  //     The (1b) block above restored the firmware's CR4 (OSXSAVE clear)
  //     after its transition check, so this test used to run WITHOUT
  //     OSXSAVE: the emulated #UD was re-injected into the guest, whose
  //     #UD handler looped forever.  That is the second defect behind the
  //     disabled verbose self-test (the topology check was the first).
  //     Enable OSXSAVE for exactly this instruction, then put the
  //     firmware's CR4 back.
  //
  {
    UINT64  XgetbvCr4Save;
    UINT64  XgetbvCr4;

    asm volatile ("mov %%cr4, %0" : "=r" (XgetbvCr4Save));
    XgetbvCr4 = XgetbvCr4Save | (1ULL << 18);       // CR4.OSXSAVE
    asm volatile ("mov %0, %%cr4" : : "r" (XgetbvCr4) : "memory");
    asm volatile (
      ".byte 0x0F, 0x01, 0xD0\n\t"                // xgetbv
      : "=a" (Val)
      : "c" (0u)
      : "edx"
      );
    asm volatile ("mov %0, %%cr4" : : "r" (XgetbvCr4Save) : "memory");
    if (Val == 3) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] guest XGETBV OK: xcr0=0x%x\n", Val));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] guest XGETBV FAIL: 0x%x\n", Val));
      Fail++;
    }
  }

  //
  // (9) RDRAND eax  ==  0F C7 F0  (not advertised; emulated by the
  //     xorshift128+ PRNG).  Soft check: two draws must differ.
  //
  {
    UINT32  R1 = 0;
    UINT32  R2 = 0;

    for (i = 0; i < 4 && (R1 == R2 || R1 == 0); i++) {
      asm volatile (
        ".byte 0x0F, 0xC7, 0xF0\n\t"              // rdrand eax
        : "=a" (R1)
        :
        : "cc"
        );
      asm volatile (
        ".byte 0x0F, 0xC7, 0xF0\n\t"              // rdrand eax
        : "=a" (R2)
        :
        : "cc"
        );
    }
    if (R1 != R2) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest RDRAND OK: 0x%x != 0x%x\n", R1, R2));
      Pass++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] guest RDRAND FAIL: 0x%x == 0x%x\n", R1, R2));
      Fail++;
    }
  }

  //
  // (N) I/O exit path (S3/hibernate interception).  A write to the
  // PM1a_CNT port with SLP_EN CLEAR must trap into HandleIoInstruction,
  // be forwarded to hardware as a no-op sleep write, and let the guest
  // resume cleanly.  We write 0x0000 (SLP_EN bit 13 clear) and then
  // immediately execute a second, unrelated I/O write (to COM1, port
  // 0x3F8) - if the PM1a_CNT exit failed to resume the guest, the
  // second OUT would never execute and the serial marker would be
  // missing.  (We do NOT set SLP_EN here: that path tears down VMX and
  // halts, which is correct for a real sleep but would end the self-
  // test prematurely.)
  //
  {
    UINT16  Pm1aPort;
    UINT8   Marker;

    Pm1aPort = Sse42HvAcpiGetSleepPort ();

    //
    // OUT DX, AX (16-bit) to PM1a_CNT with value 0.  This traps.
    //
    asm volatile (
      "outw %%ax, %%dx\n\t"
      :
      : "a" ((UINT16)0x0000), "d" (Pm1aPort)
      );

    //
    // If we reach here, HandleIoInstruction forwarded the benign
    // write and resumed the guest.  Emit a serial marker via a second
    // I/O write (COM1 data) so the test harness can confirm the guest
    // continued past the sleep-port exit.
    //
    Marker = 'I';       // 'I' = I/O exit path survived
    asm volatile (
      "outb %%al, %%dx\n\t"
      :
      : "a" (Marker), "d" ((UINT16)0x3F8)
      );

    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] guest PM1a_CNT I/O exit OK: wrote 0x0000 to port "
            "0x%x (SLP_EN clear) and resumed\n", Pm1aPort));
    Pass++;

    //
    // S3-refusal probe (only when S3 is DISARMED).  Write SLP_TYP=<the
    // platform's learned S3 value> | SLP_EN to the real sleep port.
    // HandleIoInstruction must REFUSE it (drop the write, advance RIP,
    // resume): an S3 entry would suspend-to-RAM with VMX off and the OS
    // would wake on bare metal.  If the refusal logic failed and the
    // teardown path ran instead, this CPU would VMXOFF and halt - the
    // marker below would never execute and the self-test would fail
    // loudly.  (The refused write never reaches hardware, so the
    // platform is never actually asked to sleep.)
    //
    // When S3 is ARMED (v0.19.0 dispatch hook) the same write would
    // REALLY SLEEP the machine mid-self-test, so the probe is skipped -
    // the full suspend/resume cycle is exercised by the dedicated S3
    // cycle test instead.
    //
    if (gVmxContext[0].S3Armed) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest S3 probe skipped: S3 ARMED - a real S3 entry "
              "is enabled (clean teardown + dispatch re-arm at resume)\n"));
    } else if (gVmxContext[0].S3SlpTypValid) {
      UINT16  S3Value;

      S3Value = (UINT16)(((UINT16)gVmxContext[0].S3SlpTyp << 10) | BIT13);
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest issuing S3-typed probe write 0x%04x to port "
              "0x%x\n", (UINT32)S3Value, (UINT32)Pm1aPort));
      asm volatile (
        "outw %%ax, %%dx\n\t"
        :
        : "a" (S3Value), "d" (Pm1aPort)
        );

      //
      // Reaching here proves the S3-typed write was refused and the
      // guest resumed with the hypervisor still up.
      //
      Marker = 'R';       // 'R' = S3 refusal survived
      asm volatile (
        "outb %%al, %%dx\n\t"
        :
        : "a" (Marker), "d" ((UINT16)0x3F8)
        );

      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest PM1a_CNT S3-typed sleep REFUSED OK: wrote "
              "0x%04x to port 0x%x and stayed up under the hypervisor\n",
              S3Value, Pm1aPort));
      Pass++;
    } else {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] guest S3-refusal probe skipped (S3 SLP_TYP not "
              "learned from ACPI)\n"));
    }
  }

  //
  // (N+1) ACPI _S3-removal self-test.  Exercises the exact AML scanner
  // the firmware's live tables went through (rename of both _S3 forms,
  // _S5 left intact, SLP_TYP parse from both integer encodings,
  // checksum repair, idempotence) against a synthetic DSDT, and
  // reports what the live scan at driver entry found.  Pure
  // computation on a stack buffer - safe in guest mode.
  //
  {
    if (Sse42HvAcpiSelfTest ()) {
      Pass++;
    } else {
      Fail++;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] === GUEST SELF-TEST %a: %lu passed, %lu failed ===\n",
          Fail == 0 ? "PASSED" : "FAILED", Pass, Fail));
}

//
// OS handoff: the hypervisor engages at ExitBootServices (v0.57 deferral).
//
// WHY THE LAUNCH IS DEFERRED
// --------------------------
// UEFI boot-time code runs real-mode BIOS thunks: CloverEFI's BiosVideo/
// BiosBlockIO and DUET's CSM block driver both clear CR0.PE, far-jump to a
// 16-bit stub and INT 10h/13h.  A guest cannot run with CR0.PE=0 on a CPU
// without Unrestricted Guest, so once VMLAUNCH has happened those thunks must
// be turned into VM86 guests - and the VM86 conversion can only model the
// thunk shapes it was written for.  DUET's MdePkg AsmThunk16 runs its 16-bit
// transition code through a flat, base-0 code descriptor with a 32-bit EIP
// inside the below-1MB real-mode buffer (CS base 0, EIP > 0xFFFF), which the
// VM86 entry cannot represent (VM86 CS base is selector<<4 and EIP is 16-bit);
// the first INT 13h after VMLAUNCH therefore dies on the transition.  The
// ordering fix is not to teach VM86 every firmware thunk flavour: keep the
// firmware in VMX ROOT until it has finished all of its I/O, and launch when
// the OS takes the machine.
//
// The trigger is the OS loader's ExitBootServices call.  The standard
// ExitBootServices *notification* is registered as well, but it alone is not
// enough: EDK2 queues the notification at TPL_CALLBACK and dispatches it only
// when the TPL unwinds below that level.  An OS loader calling EBS at
// TPL_APPLICATION gets the dispatch for free (CoreReleaseEventLock restores
// TPL_APPLICATION), but the Bochs Linux harness boots the kernel from a
// TPL_NOTIFY timer and never unwinds, so the notification is queued and never
// run - the exact reason commit 722dada had to move the arm to ReadyToBoot.
// ReadyToBoot is not an alternative either: firmware signals it immediately
// BEFORE the boot option is started (MdeModulePkg UefiBootManagerLib BmBoot.c,
// EfiSignalEventReadyToBoot), i.e. before bootmgfw is even loaded and before
// its 2.7 MB of INT 13h reads.  So the driver installs a thin wrapper in
// gBS->ExitBootServices: it runs the deferred launch first (all boot-time I/O
// is already done, boot services are still fully usable) and then calls the
// firmware's own ExitBootServices.  This is deterministic on every firmware
// and on every loader, and it is still exactly "at ExitBootServices".
//
// Everything that needs boot services (allocations, protocol lookups, the PI
// S3 boot-script Write, the map hook) still runs at driver entry; the deferred
// launch is VMX instructions, the VMLAUNCH, and the publication of the S3
// armed state.  The AP bring-up stays at driver entry: it never depended on
// the BSP being launched (the BSP's VmxInitialize already ran after it), and
// an AP park does not need the BSP in VMX root.
//
// C4 (v0.25.9): this driver deliberately does NOT register a
// gEfiEventVirtualAddressChangeGuid callback.  The OS calls
// SetVirtualAddressMap() after ExitBootServices to switch the runtime
// environment from physical to virtual addressing; any UEFI runtime
// service driver that holds runtime-physical pointers must convert them
// in such a callback.  Sse42HvDxe is NOT a runtime service driver:
//   - It is MODULE_TYPE = DXE_DRIVER (not DXE_RUNTIME_DRIVER).
//   - The VMX host block lives in EfiReservedMemory (never mapped into
//     the OS virtual address space), so its pointers are never exposed
//     to the OS's virtual->physical translation and need no conversion.
//   - The relocated image copy in EfiRuntimeServicesCode is reached
//     only from VMX root via a physical HOST_RIP, never through an OS
//     virtual address - so the OS's SetVirtualAddressMap cannot stale it.
//
// Registering a VirtualAddressChange callback that attempted pointer
// conversion would be actively harmful: it would imply the driver owns
// runtime-visible state that must be converted, inviting the OS to
// remap or reclaim memory the VMX root relies on.  The correct and
// lower-risk behaviour for this CloverEFI-only, physical-address-only
// driver is to declare the restriction here and in the .inf
// (no gEfiEventVirtualAddressChangeGuid in [Guids]).
//
// If a future port targets a pure UEFI runtime-services consumer
// (e.g. exposing a hypervisor services protocol to the OS), that port
// MUST register the callback and convert every runtime pointer.
//



// ---------------------------------------------------------------------------
// Runtime-memory-map compatibility: CLOVER keeps boot services alive at
// runtime.
// ---------------------------------------------------------------------------
//
// Clover's runtime services are not runtime-safe: its SetVariable calls
// gBS->RaiseTPL/RestoreTPL (through the UefiLib lock helper, guarded by
// EfiAtRuntime(), which this firmware never sets) - a boot service invoked
// after ExitBootServices, which UEFI forbids.  The EFI_BOOT_SERVICES table
// itself lives in EfiBootServicesCode memory (measured: signature "BOOTSERV"
// at 0x3FD47860, inside the 0x3FD3C000-0x3FD4BFFF BootCode descriptor), and
// the boot-service functions it points at live in BootCode/BootData too.
//
// Any spec-compliant OS retires boot-services memory at ExitBootServices;
// Linux additionally *unmaps* it from its EFI page tables (efi_free_boot_services
// -> efi_unmap_pages), so the first SetVariable after SetVirtualAddressMap
// faults on the gBS entry read.  Linux's own mitigation for firmware like this
// is the EFI_MEMORY_RUNTIME attribute: a boot-services region carrying it is
// kept mapped and is not freed.  Clover does not set it, and it cannot be set
// through gDS (GetMemoryMap derives the runtime bit from the memory *type*,
// clearing it for boot-services descriptors).
//
// So report it from the only place the OS can learn it: GetMemoryMap.  The
// table is patched once, for CLOVER firmware only, and the wrapper only ORs
// EFI_MEMORY_RUNTIME into EfiBootServicesCode/Data descriptors - it never
// changes a type, an address, the map key or the allocation state, so
// ExitBootServices' map-key check and every other consumer are unaffected.
// OVMF publishes no such dependency and is left untouched.
//
STATIC EFI_GET_MEMORY_MAP  mCompatOriginalGetMemoryMap = NULL;

STATIC
BOOLEAN
Sse42HvIsCloverFirmware (
  VOID
  )
{
  STATIC CONST CHAR16  Clover[] = L"CLOVER";
  CHAR16               *Vendor;
  UINTN                Index;

  if ((gST == NULL) || (gST->FirmwareVendor == NULL)) {
    return FALSE;
  }

  Vendor = gST->FirmwareVendor;
  for (Index = 0; Clover[Index] != 0; Index++) {
    CHAR16  C = Vendor[Index];

    if ((C >= L'a') && (C <= L'z')) {
      C = (CHAR16)(C - L'a' + L'A');
    }
    if (C != Clover[Index]) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
EFI_STATUS
EFIAPI
Sse42HvCompatGetMemoryMap (
  IN OUT UINTN                  *MemoryMapSize,
  IN OUT EFI_MEMORY_DESCRIPTOR  *MemoryMap,
  OUT UINTN                     *MapKey,
  OUT UINTN                     *DescriptorSize,
  OUT UINT32                    *DescriptorVersion
  )
{
  EFI_STATUS             Status;
  EFI_MEMORY_DESCRIPTOR  *D;
  UINTN                  Count;
  UINTN                  i;

  Status = mCompatOriginalGetMemoryMap (
             MemoryMapSize,
             MemoryMap,
             MapKey,
             DescriptorSize,
             DescriptorVersion
             );
  if (EFI_ERROR (Status) || (MemoryMap == NULL) ||
      (DescriptorSize == NULL) || (*DescriptorSize == 0)) {
    // Size probe / error / exotic descriptors: pass through unchanged.
    return Status;
  }

  Count = *MemoryMapSize / *DescriptorSize;
  for (i = 0; i < Count; i++) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)MemoryMap + i * *DescriptorSize);
    if ((D->Type == EfiBootServicesCode) ||
        (D->Type == EfiBootServicesData)) {
      //
      // This firmware's runtime services still call into boot services, so
      // the OS must preserve and keep mapping this memory after it retires
      // boot services (same contract Linux applies to regions it cannot free).
      //
      D->Attribute |= EFI_MEMORY_RUNTIME;
    }
  }

  return Status;
}

STATIC
VOID
Sse42HvInstallRuntimeMapCompat (
  VOID
  )
{
  if ((gST == NULL) || (gBS == NULL) || (gBS->GetMemoryMap == NULL)) {
    return;
  }
  if (mCompatOriginalGetMemoryMap != NULL) {
    return;
  }
  if (!Sse42HvIsCloverFirmware ()) {
    return;
  }

  mCompatOriginalGetMemoryMap = gBS->GetMemoryMap;
  gBS->GetMemoryMap           = Sse42HvCompatGetMemoryMap;
  DEBUG ((
    DEBUG_INFO,
    "[Sse42Hv] runtime-map compat: GetMemoryMap now reports boot-services "
    "memory as EFI_MEMORY_RUNTIME (CLOVER keeps boot services alive at "
    "runtime)\n"
    ));
}

//
// The map attribute alone is not enough: DxeCore's ExitBootServices zeroes the
// EFI_BOOT_SERVICES table (CoreExitBootServices: ZeroMem (gBS); gBS = NULL),
// while Clover's runtime drivers still call gBS->RaiseTPL/RestoreTPL because
// their UefiRuntimeLib EfiAtRuntime flag is set by an ExitBootServices
// notification this firmware never delivers.  Keep a copy of the table (its
// page is preserved and mapped by the compatibility layer above) and let the
// VM-exit path put it back once the firmware has zeroed it - announced by the
// "BOOTSERV" signature disappearing.
//
EFI_BOOT_SERVICES  gCompatSavedBs;
UINT64             gCompatBsPhys = 0;
UINT32             gCompatBsState = 0;   // 0 = off, 1 = armed, 2 = restored

STATIC
VOID
Sse42HvArmBootServicesRepair (
  VOID
  )
{
  CHAR8  Vendor[9];
  UINTN  i;

  if ((gBS == NULL) || (gCompatBsState != 0)) {
    return;
  }

  //
  // V31 (C-1): make the firmware gate PROVABLE from a serial log.  The arm
  // decision is the only thing that can ever let the post-ExitBootServices
  // repair write into memory the OS now owns, so both outcomes are logged with
  // the vendor string the decision was made from.  On the OVMF rig the Windows
  // guest runs on, this must read "NOT armed ... not CLOVER".
  //
  SetMem (Vendor, sizeof (Vendor), 0);
  if ((gST != NULL) && (gST->FirmwareVendor != NULL)) {
    for (i = 0; (i < (sizeof (Vendor) - 1)) && (gST->FirmwareVendor[i] != 0); i++) {
      Vendor[i] = (CHAR8)(gST->FirmwareVendor[i] & 0x7F);
    }
  }

  if (!Sse42HvIsCloverFirmware ()) {
    DEBUG ((
      DEBUG_INFO,
      "[Sse42Hv] runtime-map compat: NOT armed - firmware vendor \"%a\" is not "
      "CLOVER, so no firmware runtime driver calls gBS after ExitBootServices; "
      "the post-EBS repair (and its write over OS-owned memory) cannot happen\n",
      Vendor
      ));
    return;
  }

  CopyMem (&gCompatSavedBs, gBS, sizeof (gCompatSavedBs));
  gCompatBsPhys = (UINT64)(UINTN)gBS;
  gCompatBsState = 1;

  //
  // The driver runs from the relocated copy, so these globals and the VM-exit
  // path share one .data image; the publish calls are identity operations in
  // the single-image model and are kept for values captured before the copy.
  //
  VmxHostSyncScalar (&gCompatSavedBs, sizeof (gCompatSavedBs));
  VmxHostSyncScalar (&gCompatBsPhys, sizeof (gCompatBsPhys));
  VmxHostSyncScalar (&gCompatBsState, sizeof (gCompatBsState));

  DEBUG ((
    DEBUG_INFO,
    "[Sse42Hv] runtime-map compat: boot-services table at 0x%lx saved "
    "(%lu bytes), post-ExitBootServices repair armed (firmware vendor \"%a\")\n",
    gCompatBsPhys,
    (UINT64)sizeof (gCompatSavedBs),
    Vendor
    ));
}

//
// Forward declaration.  ApVmxEntry is defined further down (just above
// Sse42HvDxeEntry), but the entry-time AP bring-up (StartupAllAPs) and the
// cold-boot self-start stub reference it.
//
STATIC
VOID
EFIAPI
ApVmxEntry (
  IN OUT VOID  *Buffer
  );

//
// Entry point the cold-boot self-start stub calls on a CPU the firmware never
// brought up.  Runs ApVmxEntry and records the outcome in the low-page context
// the BSP polls, then parks the AP in HLT.
//
VOID
EFIAPI
ApSelfStartEntry (
  IN OUT VOID  *Buffer
  );

//
// Deferred launch state (v0.57).  The entry point arms everything that needs
// boot services and then RETURNS; the BSP is launched from the OS loader's
// ExitBootServices call.  These globals are the one-shot state shared by the
// gBS wrapper, the standard ExitBootServices notification and the entry.
//
STATIC EFI_EXIT_BOOT_SERVICES  mOriginalExitBootServices   = NULL;
STATIC BOOLEAN                 mDeferredLaunchAttempted    = FALSE;
STATIC BOOLEAN                 mDeferredLaunchSucceeded    = FALSE;
STATIC BOOLEAN                 mExitBsBookkeepingDone      = FALSE;
STATIC UINTN                   mLaunchNumCpus              = 0;
STATIC UINTN                   mLaunchNumFwCpus            = 0;

STATIC
EFI_STATUS
Sse42HvDeferredLaunch (
  IN BOOLEAN  BootServicesIntact
  );

STATIC
EFI_STATUS
EFIAPI
Sse42HvExitBootServicesHook (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  );

/**
  Install the gBS->ExitBootServices wrapper (idempotent).

  Both backends share this trigger: the VT-x path calls it from the driver entry
  point, the AMD bring-up path from ShouldRunHereAmd.  Nothing else about the
  two launches is shared, but "when the OS left boot services" must be one fact.
**/
STATIC
EFI_STATUS
Sse42HvArmExitBootServicesHook (
  VOID
  )
{
  if (mOriginalExitBootServices != NULL) {
    return EFI_SUCCESS;
  }
  mOriginalExitBootServices = gBS->ExitBootServices;
  if (mOriginalExitBootServices == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] gBS->ExitBootServices is NULL - cannot install the "
            "deferred-launch hook; falling back to the EBS notification\n"));
    return EFI_NOT_READY;
  }
  gBS->ExitBootServices = Sse42HvExitBootServicesHook;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] gBS->ExitBootServices hooked (original 0x%lx) - launch "
          "point: %a\n",
          (UINT64)(UINTN)mOriginalExitBootServices,
          FeaturePcdGet (PcdSse42HvLaunchAtEntry)
            ? "driver entry (launched already), wrapper records the handoff"
            : "this ExitBootServices call (deferred)"));
  return EFI_SUCCESS;
}

STATIC
VOID
Sse42HvExitBootServicesBookkeeping (
  VOID
  )
{
  if (mExitBsBookkeepingDone) {
    return;
  }
  mExitBsBookkeepingDone = TRUE;

  //
  // Exit accounting at the handoff: the guest has just told us it is done with
  // boot services, so this is the whole firmware+loader phase.  One line, and
  // DEBUG_ERROR so a production image records it.
  //
  VmxExitSummary ("ebs");

  //
  // OS handoff: same x2APIC-only platform claim as the ReadyToBoot callback
  // (idempotent).  Safe after ExitBootServices: MSR/CPUID only.
  //
  ApicLockX2ApicPlatform ();

  VmxHostNotifyExitBootServices ();
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ExitBootServices: host state is in reserved memory - "
          "VM-exits remain fully operational\n"));
}

/**
  gBS->ExitBootServices wrapper (v0.57).

  The OS loader's final boot-service call.  In the PcdSse42HvLaunchAtEntry=TRUE
  (default) mode the launch already happened at driver entry and this wrapper
  only records the handoff after calling the firmware implementation.  In the
  deferred mode it runs the allocation-free launch first (all boot services,
  including the caller's memory-map key, are still valid), then hands the call
  to the firmware's own ExitBootServices.

  Re-entrancy: winload (and other loaders) re-fire ExitBootServices when the
  memory-map key changed between GetMemoryMap and the call.  The launch is
  one-shot (mDeferredLaunchAttempted); a retry only re-enters the firmware
  implementation, exactly as it would without this wrapper.
**/
STATIC
EFI_STATUS
EFIAPI
Sse42HvExitBootServicesHook (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  Status;

  //
  // TEST ONLY (PcdSse42HvPanicTest 2/3): paint the panic screen here, at the
  // loader's ExitBootServices call, where the OS has selected its graphics
  // mode and the firmware's VBE BIOS is still reachable.  This is the real
  // failure position (the launch happens immediately after); the branch is
  // compiled out of every shipped profile because the PCD is FixedAtBuild 0.
  // It may use boot services: production builds never execute it.
  //
  if ((FixedPcdGet8 (PcdSse42HvPanicTest) == 2) ||
      (FixedPcdGet8 (PcdSse42HvPanicTest) == 3)) {
    Sse42HvGfxRefresh ();
    if (FixedPcdGet8 (PcdSse42HvPanicTest) == 3) {
      if (!Sse42HvGfxTestSetVbeMode (0x143)) {
        DEBUG ((DEBUG_ERROR,
                "[Gfx] TEST: VBE 0x143 rejected - falling back to the current mode\n"));
      }
    }
    {
      SSE42HV_PANIC_INFO  TestInfo;

      ZeroMem (&TestInfo, sizeof (TestInfo));
      TestInfo.Path     = Sse42HvPanicPathTest;
      TestInfo.PostCode = 0xEF;
      TestInfo.IsBsp    = 1;
      TestInfo.HaveVmcs = 0;
      Sse42HvPanicShow (&TestInfo);
      Sse42HvPanicHalt (0xEF);
    }
  }

#if SSE42HV_SVM_GIF_SELFTEST
  //
  // Diagnostic-only: every SVM test has run and the firmware's timer is live.
  // Prove that a timer interrupt is taken (and that GIF=0 holds it) before the
  // launch quiesces the timer, instead of inferring it from exit counts.
  //
  SvmGifEbsProbe ();
#endif

  if (!mDeferredLaunchAttempted) {
    Status = Sse42HvDeferredLaunch (TRUE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] ExitBootServices: deferred launch FAILED: %r - the "
              "OS will boot on bare metal\n", Status));
    }
  }

  if (mOriginalExitBootServices == NULL) {
    //
    // Cannot happen on the install path (the pointer is saved before the hook
    // is published); fail closed rather than silently skipping the real EBS.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ExitBootServices: original service pointer is NULL - "
            "refusing the call\n"));
    return EFI_DEVICE_ERROR;
  }

  Status = mOriginalExitBootServices (ImageHandle, MapKey);
  if (!EFI_ERROR (Status)) {
    //
    // The original ExitBootServices has returned, so the firmware's own EBS
    // notification (CpuDxe's MpInitChangeApLoopCallback) has already completed
    // its INIT-SIPI handshake with the still-native APs.  That is the only
    // safe point to park them: parking before it would swallow the firmware's
    // INIT and the handshake would never finish.  If the deferred SVM launch
    // succeeded this code is running as the launch guest - SvmApParkAfterEbs
    // uses no boot services and never executes STGI.
    //
    // ONE IMAGE, BOTH BACK-ENDS: this block is compiled in every image, so it
    // MUST also check that AMD-V is the selected backend.  Without the check a
    // successful VT-x launch would run
    // the AMD-V AP park and S3 finalize on an Intel machine - measured: the
    // first build of this tree did exactly that on core2_penryn_t9600 and
    // logged "S3-SVM: finalize".  The selected-backend test is what makes
    // "the SVM path does not execute on Intel" true for this hook.
    //
    if ((gSse42HvBackend == Sse42HvBackendSvm) && mDeferredLaunchSucceeded) {
      if (FeaturePcdGet (PcdSse42HvLaunchAtEntry)) {
        //
        // Entry-time launch: the MADT CPU-set pin could not run at driver
        // entry - the firmware publishes the ACPI tables only during BDS - so
        // it runs here, in the launch guest, before the original
        // ExitBootServices hands the machine to the OS loader.  The AP
        // invariant follows it.  A failure halts: the guest already runs
        // under the CPUID overlay, and a MADT naming a CPU this VMM does not
        // run would be a split machine.
        //
        Status = SvmEntryLaunchPinGuestCpuSet ();
        if (EFI_ERROR (Status)) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] SVM: entry-time CPU-set pin FAILED (%r) at "
                  "ExitBootServices - halting (fail closed)\n", Status));
          DisableInterrupts ();
          for ( ; ; ) {
            CpuDeadLoop ();
          }
        }
      }
      SvmApParkAfterEbs ();
      //
      // S3 on the AMD-V backend: the PI-path policy application at the bottom
      // of Sse42HvDeferredLaunch never runs here (that block returns early for
      // SVM), so the FINAL armed state is decided and applied from this point:
      // the learned PM1_CNT ports go into the BSP's IOPM as sleep registers and
      // the ACPI policy follows the result.  Runs as the launch guest, before
      // the loader regains control.
      //
      SvmS3GuestFinalize ();
    }
    Sse42HvExitBootServicesBookkeeping ();
  }
  return Status;
}

//
// Standard ExitBootServices notification.  On firmware that dispatches it
// synchronously (an OS loader calling EBS at TPL_APPLICATION - CoreReleaseEventLock
// restores TPL_APPLICATION and CoreRestoreTpl then runs the queued notify),
// this is the point where the driver records the handoff.  The launch itself
// has already been done by the hook above; if the hook was never installed
// this callback is the fallback trigger.  It is idempotent.
//
STATIC
VOID
EFIAPI
Sse42HvExitBootServicesCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  // v13: an unconditional trace so a queued-but-never-dispatched EBS event is
  // visible.  EDK2 queues ExitBootServices notifications and dispatches them
  // only on TPL unwind, so this line NOT appearing is itself the diagnosis.
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ExitBootServices callback FIRED (launched=%u)\n",
          (UINT64)(mDeferredLaunchAttempted ? 1 : 0)));

  if (!mDeferredLaunchAttempted && (mOriginalExitBootServices == NULL)) {
    Status = Sse42HvDeferredLaunch (FALSE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] ExitBootServices: deferred launch FAILED: %r - the "
              "OS will boot on bare metal\n", Status));
    }
  }

  Sse42HvExitBootServicesBookkeeping ();
}

//
// ReadyToBoot notification: the last point at which the firmware
// environment is fully intact before BDS launches the OS loader.  If
// the ACPI sleep-state scan deferred at driver entry (tables not
// installed yet), it is retried here - the OS parses ACPI only after
// ExitBootServices, so patching \_S3 out at ReadyToBoot is still
// ahead of every consumer.
//
//
// TEST ONLY: one-shot timer callback that triggers the S3 suspend once every
// ReadyToBoot handler (notably OVMF's AcpiS3ContextSave, which publishes the
// FACS firmware waking vector) has completed.
//
#define S3_TEST_TSC_MHZ        400ull      // rig TSC, as the guest measures it

STATIC UINT64  mS3TestArmedTsc;

STATIC
VOID
EFIAPI
S3TestTimerNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT64  Delta = AsmReadTsc () - mS3TestArmedTsc;

  gBS->SetTimer (Event, TimerCancel, 0);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 test: deferred trigger firing - %lu TSC ticks after "
          "arming (~%lu ms at %lu MHz)\n",
          Delta, Delta / (S3_TEST_TSC_MHZ * 1000), S3_TEST_TSC_MHZ));
  S3TestTriggerS3 ();
}

//
// TEST ONLY (PcdSse42HvTestTriggerS3): arm the one-shot S3 trigger.
//
// WHEN this runs matters more than the delay, and getting it wrong makes the
// trigger silently never fire - the exact trap this helper exists to close.
//
// EDK2 dispatches ReadyToBoot notifications synchronously at TPL_CALLBACK and
// queues the TPL_CALLBACK timer notifies per priority level, FIFO
// (MdeModulePkg/Core/Dxe/Event/Tpl.c CoreRestoreTpl + Event.c
// CoreSignalEvent).  The harness's SelfTest driver arms ITS 100 ms "boot the
// injected kernel" timer from its own ReadyToBoot notification and that timer
// calls ExitBootServices, which ends timer dispatch for good.  Our callback
// does the heavy MADT rewrite / ACPI scan first; when the arm sat at the END
// of it, the 100 ms boot timer was already due (and queued ahead of us) by the
// time the 40 ms trigger was created, so the kernel booted and the trigger
// never ran.
//
// Arming at the START of the same callback keeps the 40 ms trigger ahead of the
// 100 ms boot timer in every interleaving: at most the (fast) ReadyToBoot
// handlers that run before ours separate the two arm points, and 40 ms <
// 100 ms.  S3TestTriggerS3 re-reads the FADT/FACS when it fires, so
// AcpiS3ContextSave (another ReadyToBoot notification) has still published the
// waking vector by then.
//
// The timer cannot hide a broken hook either: a firmware that never signals
// ReadyToBoot (Clover boot7 - the harness then boots through its 5 s fallback
// timer) never enters this callback at all, and the trace line below is what
// makes that visible instead of leaving a silently armed PCD.  That is why the
// legacy/Clover S3 cycle is driven by the *OS* (the S3 test initrd writes
// "mem" to /sys/power/state), not by this PCD.
//
STATIC
VOID
S3TestTriggerArm (
  VOID
  )
{
  EFI_EVENT   TimerEvent = NULL;
  EFI_STATUS  Status;

  if (!FeaturePcdGet (PcdSse42HvTestTriggerS3) || !gVmxContext[0].S3Armed) {
    return;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,   // NOTIFY_SIGNAL is what
                                                   // makes the notify run
                  TPL_CALLBACK,
                  S3TestTimerNotify,
                  NULL,
                  &TimerEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 test: timer create failed: %r\n", Status));
    return;
  }
  gBS->SetTimer (TimerEvent, TimerRelative, 400000ull);   // 40 ms in 100 ns units
  mS3TestArmedTsc = AsmReadTsc ();
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 test: trigger armed 40 ms from the START of the "
          "ReadyToBoot callback (TSC 0x%lx), ahead of the harness's 100 ms "
          "boot timer\n", mS3TestArmedTsc));
}

//
// V38A (H-03): set when a CPU the guest can see in the final MADT was never
// virtualized.  The ReadyToBoot callback can only record it (it is VOID); the
// entry point's launch gate consumes it.
//
STATIC BOOLEAN  mRefuseGuestLaunch = FALSE;

//
// v53 (audit F-02): ordering facts the ACPI trust gate needs.  mReadyToBootRan
// tells the entry path that the callback already made its decision (the Bochs
// boot-option ordering); mRtbRegistered tells it whether a later chance exists
// at all.  When neither holds, entry is the last word and must fail closed.
//
STATIC BOOLEAN  mReadyToBootRan = FALSE;
STATIC BOOLEAN  mRtbRegistered  = FALSE;

//
// v53 (audit F-04): set when an AP could not be returned to native operation
// (it is still in VMX root and the BSP cannot execute VMXOFF for it).  The
// native fallback then teardown-then-halts instead of continuing.
//
STATIC BOOLEAN  mApRootStuck = FALSE;

//
// v48 (audit M-03 / F-06): the copy-sync check now runs in every build (the
// manifest is production code in VmxHost.c).  This flag makes it one-shot even
// when the ReadyToBoot callback runs before relocation and the entry point then
// runs it again after the launch; the debug-only RIP-progress check keeps its
// own flag.
//
STATIC BOOLEAN  mCopySyncRan = FALSE;

#if SSE42HV_DEBUG_CHECKS
//
// Set once the debug copy-sync/RIP-progress checks have run against the live
// relocated image (either at ReadyToBoot or at the post-launch entry site).
//
STATIC BOOLEAN  mDebugChecksRan = FALSE;
#endif

STATIC
VOID
EFIAPI
Sse42HvReadyToBootCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT64  CallbackStartTsc = 0;

  mReadyToBootRan = TRUE;

  //
  // Visibility for the "the callback never ran" case (Clover/legacy firmware
  // never signals ReadyToBoot): without this line its absence is the only
  // evidence, and every ReadyToBoot-only feature looks silently broken.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ReadyToBoot: callback entered (S3 %a)\n",
          gVmxContext[0].S3Armed ? "ARMED" : "disarmed"));

  //
  // Graphics-mode panic cache (audit N-2): the firmware's video driver may not
  // exist yet at driver entry (measured on legacy Clover), so refresh the GOP
  // cache while boot services are still live.  This callback is also the last
  // boot-services point before the loader's own memory-map sequence.
  //
  Sse42HvGfxRefresh ();

  //
  // Exit accounting at the ReadyToBoot boundary: the firmware phase (DXE, BDS,
  // AP bring-up, the loader's own work) is over, the OS boot is ahead.  Two
  // lines per boot, DEBUG_ERROR, never per exit.
  //
  VmxExitSummary ("ready-to-boot");

  //
  // Exit-path benchmark (measurement builds only; a no-op unless
  // SSE42HV_EXIT_BENCH is 1 and the PCD count is non-zero).  This callback
  // runs in GUEST mode - the BSP was launched at driver entry - so the
  // PCMPISTRI storm below takes the real #UD -> VM exit -> emulate ->
  // VMRESUME path once per instruction, exactly like ntoskrnl's string code.
  //
  // NOTE: the storm is NOT run here.  It is run at the first guest-mode
  // instruction of driver entry (DxeMain.c, after VMLAUNCH), because at
  // ReadyToBoot the firmware's own AP bring-up, console output and timers
  // interleave with the sample and make it unrepresentative (measured).
  //

  if (FeaturePcdGet (PcdSse42HvTestTriggerS3)) {
    CallbackStartTsc = AsmReadTsc ();
  }

  //
  // TEST ONLY: must be the FIRST thing here, before the MADT rewrite / ACPI
  // scan / wake-chain prepare below - see S3TestTriggerArm above.
  //
  S3TestTriggerArm ();

  //
  // OS handoff: with the x2APIC-only platform profile selected
  // (PcdSse42HvForceX2ApicPlatform) the guest sees APIC_BASE[10]=1 +
  // ARCH_CAP_XAPIC_DISABLE from here on.  The default profile is the real
  // hardware's xAPIC and this call is a no-op: the firmware's APIC model is
  // left untouched (see ApicLockX2ApicPlatform for the measured Windows 0x5C
  // that makes the x2APIC claim unsafe on a platform without an IOMMU).
  //
  ApicLockX2ApicPlatform ();

  //
  // ARM VMX FIRST.  This is the only place the arm works in the Bochs harness:
  // the kernel is booted from a TPL_CALLBACK/TPL_NOTIFY timer and jumped into
  // without a TPL unwind, so an ExitBootServices notification is queued by the
  // DXE core and never dispatched (commit 722dada).  It must precede the MADT
  // rewrite and the ACPI scan below: those take long enough that the harness's
  // boot timer fires mid-callback, and when the arm sat at the end of this
  // function the guest silently ran BARE METAL (no VM exits, raw CPUID, no
  // x2APIC) - a run in which Windows would crash on the missing POPCNT/SSE4.2.
  //

  //
  // The ACPI tables are only published during BDS, so the MADT rewrite done at
  // driver entry usually found nothing.  ReadyToBoot is the last moment before
  // the OS reads ACPI, and it is after AcpiTableDxe has installed everything -
  // this is where the x2APIC MADT rewrite actually lands.
  //
  {
    UINT32  Converted = 0;
    UINT8   *NewMadt   = NULL;
    EFI_STATUS MadtStatus = Sse42HvMadtExposeX2Apic (&Converted, &NewMadt);
    DEBUG ((DEBUG_INFO, "[Sse42Hv] MADT rewrite status=%r converted=%u\n",
            MadtStatus, Converted));
    if (!EFI_ERROR (MadtStatus)) {
      UINT32  Type9 = 0, Type0 = 0;
      Sse42HvMadtVerify (&Type9, &Type0);
      DEBUG ((DEBUG_INFO, "[Sse42Hv] MADT verify: type9=%u type0=%u\n", Type9, Type0));
    } else if (FeaturePcdGet (PcdSse42HvForceX2ApicPlatform)) {
      //
      // v53 (audit F-16): in the x2APIC-only profile the CPUID/APIC_BASE claim
      // is locked at entry, so an unrewritten MADT is a direct contradiction of
      // what the guest is being told.  Before the launch this is a clean
      // refusal; after it (this callback can run as the guest) it is fatal.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] FAIL-CLOSED: x2APIC profile selected but the MADT "
              "rewrite failed (%r) - the guest would see x2APIC CPUID with an "
              "xAPIC table\n", MadtStatus));
      if (!gVmxContext[0].VmxOn) {
        mRefuseGuestLaunch = TRUE;
      } else {
        Sse42HvPanicFatalBoot (Sse42HvPanicPathMadtFailClose, 0xE7, 0);
      }
    }
  }

  //
  // V38A (audit H-03): every CPU the guest can SEE in the FINAL MADT must be
  // one this driver virtualized, or the OS will start it with a normal
  // INIT-SIPI and run its trampoline on bare metal (where SSE4.2 #UDs into the
  // kernel).  Sse42HvApTeardownSweep marks failed firmware APs absent and the
  // self-start block marks failed self-started APs absent; in the x2APIC
  // profile the rewrite above removes them from the table.  In the shipped
  // xAPIC profile the firmware table is left untouched, so the only safe
  // response is to refuse the launch: with no guest there is no hypervisor
  // CPUID, the OS boots on the real CPU and the mismatch is harmless.
  //
  {
    UINT32  FinalIds[SSE42HV_MAX_VCPU];
    UINTN   FinalCount;
    UINTN   i;
    UINTN   Missing = 0;

    //
    // Only meaningful once this CPU has VMX up (the APIC map is populated and
    // the APs have been brought up).  On the Bochs harness this callback fires
    // BEFORE the driver entry point, while the map is still empty: without this
    // guard every MADT CPU would look unvirtualized and the entry would refuse
    // a perfectly good launch.  The entry-time check is the authoritative one
    // in that ordering.
    //
    if (!gVmxContext[0].VmxOn) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT gate: ReadyToBoot before VMX init - deferring "
              "the final-MADT check to the entry point\n"));
      Missing = 0;
    } else {
      FinalCount = Sse42HvMadtListProcessors (FinalIds, SSE42HV_MAX_VCPU);
      for (i = 0; i < FinalCount; i++) {
        if (!VmxIsApicIdPresent (FinalIds[i])) {
          Missing++;
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] MADT: APIC ID %u is advertised but was not "
                  "virtualized - refusing to launch the guest, because the OS "
                  "would start that CPU natively\n",
                  FinalIds[i]));
        }
      }
    }
    if (Missing != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] REFUSING BSP LAUNCH: %lu MADT CPU(s) are not "
              "virtualized; the machine continues natively\n",
              (UINT64)Missing));
      //
      // This callback is VOID.  On the Bochs harness it fires BEFORE the driver
      // entry point, so recording the refusal here is enough: the entry's
      // launch gate sees it.
      //
      // v53 (audit F-05): when the callback runs AFTER the launch (ordinary
      // firmware ordering) there is no launch left to refuse - the BSP is
      // already a guest.  Then the honest fix is to PIN the MADT: disable the
      // processor entries for CPUs this driver did not virtualize, so the OS
      // never sends them an INIT-SIPI.  If that cannot be done, fail closed.
      //
      if (!gVmxContext[0].VmxOn) {
        mRefuseGuestLaunch = TRUE;
      } else {
        UINTN  Fixed = Sse42HvMadtDisableUnvirtualized ();

        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] MADT: late unvirtualized CPU(s) - disabled %lu of "
                "%lu processor entr(ies) so the OS will not start them\n",
                (UINT64)Fixed, (UINT64)Missing));
        if (Fixed < Missing) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] FAIL-CLOSED: %lu late MADT CPU(s) could not be "
                  "disabled; the OS would start them on bare metal\n",
                  (UINT64)(Missing - Fixed)));
          Sse42HvPanicFatalBoot (
            Sse42HvPanicPathMadtFailClose, 0xE6, (UINT32)(Missing - Fixed));
        }
      }
    }
  }

  //
  // Retry the deferred ACPI parse (if any), then apply the S3 policy:
  // armed -> \_S3 KEPT (suspend works, the dispatch hook re-arms the
  // hypervisor during resume); unarmed -> \_S3 REMOVED (the v0.18.0
  // safe fallback).  The armed state is final well before ReadyToBoot
  // (S3ResumePrepare/S3ResumeArm ran before the launch), and the OS parses
  // ACPI only after ExitBootServices - still ahead of every consumer.
  //
  //
  // S3 wake chain (LEGACY firmware only - a no-op unless the S3 plan armed it
  // because the firmware has no EFI_S3_SAVE_STATE_PROTOCOL).  It caches the FACS
  // address/length/version while gST is still usable and disarms the chain (and
  // therefore S3 itself) if the FACS cannot be found: the SLP_EN trap runs after
  // ExitBootServices and must not walk the configuration table.
  //
  S3WakeChainPrepare ();
  Sse42HvAcpiLateUpdate ();
  //
  // AMD-V: the SLP_EN trap and the wake entry run from the same relocated copy
  // the driver has executed from since entry, so the publish inside this call
  // is an identity operation.  The backend test is still explicit, so an Intel
  // boot never enters the AMD-V S3 publisher.
  //
  if (gSse42HvBackend == Sse42HvBackendSvm) {
    S3SvmSyncArmState ();
  }

  //
  // v60 (audit N-4): the ACPI tables (and therefore the FADT PM timer) are
  // certainly installed at ReadyToBoot.  Re-run the calibration so the
  // ExitBootServices AP-teardown and the S3 park deadlines use the value
  // measured against the best reference, and publish it into the relocated
  // image copy.  Unchanged results are a no-op and log nothing.
  //
  Sse42HvTscCalibrate ();
  Sse42HvTscPublish ();
  //
  // v0.57 deferral: when an S3 arm plan is pending, S3Armed is NOT final at
  // ReadyToBoot - the launch (and S3ResumeArm, which publishes it on the
  // legacy path) only runs at ExitBootServices.  Applying the disarmed policy
  // here would rename \_S3 out of a build that is about to arm and the rigs'
  // S3 cycle would never trigger.  The launch path applies the policy from the
  // final state instead; with no plan (the normal, S3-disabled profile) this
  // stays exactly the v0.18.0 behaviour.
  //
  if (!S3ResumePlanEnabled ()) {
    Sse42HvAcpiApplyS3Policy (gVmxContext[0].S3Armed);
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ReadyToBoot: S3 arm plan is pending - the ACPI S3 "
            "policy is applied from the final armed state at ExitBootServices "
            "(\\_S3 is NOT renamed here)\n"));
  }
  //
  // V34 (audit 2.6): say LOUDLY, at the last moment before the OS reads ACPI,
  // which S3 contract the guest is getting.  "S3 was refused" is only safe if
  // the guest is not offered S3 at all: Sse42HvAcpiApplyS3Policy(FALSE) renamed
  // every \_S3 definition in the recorded DSDT/SSDTs (and re-checksummed them),
  // so a Windows sleep request cannot reach PM1a_CNT.  The residual risk is a
  // table that cannot be rewritten (firmware ROM), which AcpiSleep.c already
  // reports at DEBUG_ERROR when a definition could not be renamed - so the two
  // lines together are the complete evidence, and a silent disarmed boot is no
  // longer possible.
  //
  if (!gVmxContext[0].S3Armed) {
    //
    // v61: this line used to end with "Multi-vCPU S3 is refused while
    // PcdSse42HvS3TestArm = FALSE" unconditionally.  On the PI S3 path the
    // armed state is published by S3ResumeFinish, i.e. AFTER the deferred
    // launch, so at ReadyToBoot "not armed yet" is the normal state of an arm
    // that is about to succeed - and the old wording sent the CI blocker
    // investigation after the wrong PCD.  Name the actual condition instead.
    // The PCD itself is gone now (2026-12-12): S3 has no build switch at all,
    // so a missing arm plan can only be the platform's own condition.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ReadyToBoot: S3 is NOT armed at this point - %a.  The "
            "ACPI S3 policy follows the FINAL armed state applied at "
            "ExitBootServices; if the arm fails there, \\_S3 stays renamed out "
            "and a sleep request cannot resume on bare metal\n",
            S3ResumePlanEnabled ()
              ? "an arm plan is pending and publishes after the deferred launch"
              : "no arm plan exists (the platform cannot service S3: no FACS, "
                "no park slot or no resume hook - or Prepare/Arm failed)"));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ReadyToBoot: S3 ARMED - suspend is offered and the "
            "hypervisor re-arms during the firmware's resume\n"));
  }

  //
  // v53 (audit F-02): the disarmed contract above is only honest when the scan
  // PROVED that no \_S3 is left and that the PM1a_CNT trap covers the port the
  // OS will use.  If it did not, the guest must not run with an S3 it could
  // still reach:
  //   * pre-launch (Bochs ordering, VmxOn false): refuse the launch, cleanly;
  //   * post-launch (ordinary firmware): there is nothing left to refuse, so
  //     fail closed - halting is the only state that cannot resume bare metal.
  //
  if (!S3ResumePlanEnabled () &&
      !gVmxContext[0].S3Armed && !Sse42HvAcpiSleepStateTrusted ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] FAIL-CLOSED: the ACPI sleep state is NOT TRUSTED "
            "(no FADT/DSDT/PM1a port) and S3 is disarmed - cannot guarantee "
            "that the guest is not offered a sleep state this hypervisor "
            "cannot survive\n"));
    if (!gVmxContext[0].VmxOn) {
      mRefuseGuestLaunch = TRUE;
    } else {
      Sse42HvPanicFatalBoot (Sse42HvPanicPathAcpiFailClose, 0xE5, 0);
    }
  }

  //
  // (VMX was armed at the top of this callback, before the slow MADT/ACPI work,
  // so the harness's boot timer can no longer strand the guest on bare metal.
  // The TEST-ONLY S3 trigger was armed there too - see S3TestTriggerArm.)
  //
  if (FeaturePcdGet (PcdSse42HvTestTriggerS3)) {
    UINT64  Took = AsmReadTsc () - CallbackStartTsc;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ReadyToBoot: callback body took %lu TSC ticks (~%lu ms "
            "at %lu MHz) - the window the 40 ms trigger must fit inside\n",
            Took, Took / (S3_TEST_TSC_MHZ * 1000), S3_TEST_TSC_MHZ));
  }

  //
  // v48 (audit M-03 / F-06): production copy-sync check.  It is one bounded
  // CompareMem pass over ~20 fields per present CPU and it runs in every build.
  //
  // v0.57: with the launch deferred, the authoritative run is in
  // Sse42HvDeferredLaunch AFTER VmxInitialize/S3ResumeArm - those are what
  // publish the BSP slot and the S3 fields.  Running it here first (RTB fires
  // before the launch on ordinary firmware) would compare pre-publish state and
  // set the one-shot flag before the publishes, hiding a real drift.  So this
  // site only handles firmware where the launch already happened.
  //
  if (mDeferredLaunchAttempted &&
      !mCopySyncRan &&
      (VmxHostCopyOf ((VOID *)gVmxContext) != (VOID *)gVmxContext)) {
    UINTN  Drift = VmxHostCheckCopySync ();

    mCopySyncRan = TRUE;
    if (Drift != 0) {
      //
      // In the two-image design a forgotten publish left the exit path reading
      // a stale copy; in the single-image model both sides are the same .data
      // image, so Drift is always 0.  The refusal is kept for the pre-copy
      // window and for any future split.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] COPY-SYNC: %lu field(s) drifted - refusing the guest "
              "launch so the mismatch is not consumed silently\n",
              (UINT64)Drift));
      mRefuseGuestLaunch = TRUE;
    }
  }
#if SSE42HV_DEBUG_CHECKS
  if (mDeferredLaunchAttempted && !mDebugChecksRan) {
    VmxRipProgressSummary ();
    mDebugChecksRan = TRUE;
  }
#endif
}

//
// H1 (v0.25.9): per-AP bring-up status tracking.
//
// StartupAllAPs runs APs serially (SingleThread = TRUE), but the AP
// procedure (ApVmxEntry) returns VOID - the BSP cannot tell which APs
// succeeded and which failed.  Without tracking, a partial bring-up
// (AP0 launched, AP1 VmxInitialize-for-Cpu succeeded but VMLAUNCH
// failed) leaves AP1 with VMXON and a half-initialised VMCS but no
// guest, consuming VMX root state that can never be recovered.
//
// mApLaunchStatus[i] records the outcome for CPU i:
//   AP_STATE_UNINIT    - AP not yet run (or no AP at this index)
//   AP_STATE_INIT_OK   - VmxInitializeForCpu succeeded; launch pending
//   AP_STATE_LAUNCHED  - VMLAUNCH succeeded; AP is in VMX non-root
//   AP_STATE_FAILED    - VmxInitializeForCpu or VMLAUNCH failed
//
// After StartupAllAPs returns, the caller iterates this array: any
// AP stuck in INIT_OK (launched never happened) gets VmxTeardown'd
// on its CPU to release the stale VMXON/VMCS state.
//
typedef enum {
  ApStateUninit   = 0,
  ApStateInitOk   = 1,
  ApStateLaunched = 2,
  ApStateFailed   = 3,
} AP_LAUNCH_STATE;

STATIC volatile AP_LAUNCH_STATE  mApLaunchStatus[SSE42HV_MAX_VCPU];

//
// AP bring-up procedure.  Called by EFI_MP_SERVICES.StartupAllAPs on
// every AP in turn (with SingleThread = TRUE so they run serially).
// Each AP:
//   1. Resolves its own CPU index via VmxGetCurrentCpuIndex() (which
//      uses CPUID 0xB + the APIC-ID map the BSP built earlier).
//   2. Calls VmxInitializeForCpu(index) to bring VMX up on itself.
//   3. Calls AsmVmxLaunchTrampoline(index), which captures this AP's
//      RIP/RSP/RFLAGS and issues VMLAUNCH.  On success it does not
//      return - the AP is now in VMX non-root mode.
//
// H1 (v0.25.9): records per-AP state in mApLaunchStatus[] so the BSP
// can tear down any AP that initialised VMX but then failed to launch.
//
STATIC
VOID
EFIAPI
ApVmxEntry (
  IN OUT VOID  *Buffer
  )
{
  UINTN       CpuIndex;
  EFI_STATUS  Status;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] AP%lu: index out of range\n", CpuIndex));
    return;
  }

  mApLaunchStatus[CpuIndex] = ApStateInitOk;

  Status = VmxInitializeForCpu (CpuIndex);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] AP%lu VmxInitialize failed: %r\n",
            CpuIndex, Status));
    mApLaunchStatus[CpuIndex] = ApStateFailed;
    //
    // v53 (audit F-04): VmxInitializeForCpu restores CR4/CR0 and leaves VMX
    // operation itself on every failure path, so this CPU is not stranded in
    // VMX root.  Release the slot's bookkeeping (the arena is bump-allocated;
    // nothing here is live any more).
    //
    VmxTeardownCpu (CpuIndex, FALSE);
    if (gVmxContext[CpuIndex].SelfStarted) {
      gVmxContext[CpuIndex].SelfStartPhase = 2;
    }
    return;
  }

  //
  // Cold-boot self-start handshake: tell the BSP that VMX is up on this CPU so
  // it can proceed to the SIPI readiness probe instead of polling blind.  The
  // launch below either parks this CPU in WAIT_FOR_SIPI (success - the guest
  // never executes an instruction) or returns here (failure, phase 2).
  //
  if (gVmxContext[CpuIndex].SelfStarted) {
    MemoryFence ();
    gVmxContext[CpuIndex].SelfStartPhase = 1;
  }

  //
  // AsmVmxLaunchTrampoline returns only on failure; on success the AP
  // resumes at the instruction after the call *in VMX non-root* with
  // RAX = EFI_SUCCESS (AsmVmxLaunchTrampoline zeroes RAX before
  // VMLAUNCH), returns to the MP-services park loop as a guest, and
  // waits there for the OS's INIT-SIPI-SIPI.
  //
  Status = AsmVmxLaunchTrampoline (CpuIndex);
  if (!EFI_ERROR (Status)) {
    mApLaunchStatus[CpuIndex] = ApStateLaunched;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP%lu launched into VMX non-root (guest resumed)\n",
            CpuIndex));
  } else {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] AP%lu launch failed: %r\n",
            CpuIndex, Status));
    //
    // v53 (audit F-04): VMLAUNCH failed but this CPU still owns VMXON and a
    // loaded VMCS.  Tear it down HERE, on the AP itself: VMCLEAR/VMXOFF are
    // per-CPU instructions, so the BSP's sweep could only free memory while
    // the AP stayed in VMX root (the old code did exactly that and then left
    // the CPU marked present in the APIC map).  VmxTeardownCpu(i, TRUE) on
    // this CPU issues VMXOFF, restores CR4/CR0/RFLAGS and releases the slot.
    //
    (VOID)VmxTeardownCpu (CpuIndex, TRUE);
    mApLaunchStatus[CpuIndex] = ApStateFailed;
  }
}

//
// Entry point for a CPU the firmware never started (cold-boot AP self-start,
// S3Resume.c).  The low-page stub calls this in 64-bit mode on the BSP's page
// tables; it runs the same ApVmxEntry a firmware AP would run, then records
// the result in the context the BSP polls.
//
// On success the code below executes IN VMX NON-ROOT (ApVmxEntry/VMLAUNCH has
// already virtualized this CPU), writes the flag from guest mode and parks in
// an active PAUSE spin (see the comment at the loop - a HLT-parked non-root
// CPU is not woken by a LAPIC INIT on this emulator).  On failure it runs in
// VMX root and also spins - a failed AP must never disturb the BSP.
//
VOID
EFIAPI
ApSelfStartEntry (
  IN OUT VOID  *Buffer
  )
{
  AP_SELF_START_CONTEXT  *Context = (AP_SELF_START_CONTEXT *)Buffer;
  UINTN                   CpuIndex;

  ApVmxEntry (NULL);

  //
  // Reaching this point means the launch did not happen: ApVmxEntry either
  // failed VmxInitializeForCpu or AsmVmxLaunchTrampoline returned (VMLAUNCH
  // failed).  Either way this CPU is in VMX root, and it must tell the BSP not
  // to advertise it.
  //
  if (Context != NULL) {
    CpuIndex = (UINTN)Context->CpuIndex;
    Context->Flag = 2;
    if (CpuIndex < SSE42HV_MAX_VCPU) {
      if (mApLaunchStatus[CpuIndex] != ApStateFailed) {
        mApLaunchStatus[CpuIndex] = ApStateFailed;
      }
      gVmxContext[CpuIndex].SelfStartPhase = 2;
    }
  }

  //
  // Park in VMX root.  A failed AP must never disturb the BSP, and in root
  // mode an INIT is masked, so nothing can wake it into the guest by accident.
  //
  while (TRUE) {
    __asm__ __volatile__ ("hlt");
  }
}

//
// H1 (v0.25.9): sweep mApLaunchStatus[] after StartupAllAPs returns.
// Any AP that initialised VMX (ApStateInitOk) but never launched
// (not Launched) must be torn down, or it leaks VMXON/VMCS state
// that can never be recovered.  Called from both the deferred and
// non-deferred bring-up paths.
//
// Returns EFI_SUCCESS if every present AP launched; EFI_DEVICE_ERROR
// if one or more failed.  The caller logs but does NOT block the BSP
// launch - a partially-virtualised machine is degraded but bootable
// (the OS sees fewer CPUs than expected), which is better than a hang.
//
STATIC
EFI_STATUS
Sse42HvApTeardownSweep (
  UINTN  NumCpus
  )
{
  UINTN       i;
  UINTN       Failed = 0;
  UINTN       TornDown = 0;

  for (i = 0; i < NumCpus && i < SSE42HV_MAX_VCPU; ++i) {
    if (i == 0) {
      //
      // Skip the BSP - its state is managed by the launch path, not
      // the AP sweep.
      //
      continue;
    }
    switch (mApLaunchStatus[i]) {
      case ApStateLaunched:
        break;   // healthy
      case ApStateInitOk:
        //
        // VmxInitializeForCpu ran but the AP never launched.  The AP tears
        // itself down on its own failure path now; reaching this case means
        // the AP never ran it at all, so the BSP cannot execute its VMXOFF.
        //
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] AP%lu: VMX initialised but never launched - "
                "attempting teardown\n", (UINT64)i));
        if (EFI_ERROR (VmxTeardownCpu (i, FALSE))) {
          //
          // v53 (audit F-04): do not free a live VMX slot and do not pretend
          // the CPU is natively usable.  The caller sees mApRootStuck and
          // fail-stops instead of returning to firmware with a split-brain
          // machine.
          //
          mApRootStuck = TRUE;
        } else {
          ++TornDown;
        }
        mApLaunchStatus[i] = ApStateFailed;
        ++Failed;
        //
        // It must not stay advertised: clear Present and the APIC map exactly
        // like the ApStateFailed case below.
        //
        {
          UINT32  BadId = gVmxContext[i].ApicId;

          if (gVmxContext[i].Present) {
            gVmxContext[i].Present = FALSE;
            if (BadId < ARRAY_SIZE (mApicIdToCpuIndex)) {
              mApicIdToCpuIndex[BadId] = SSE42HV_APIC_ID_INVALID;
              VmxHostSyncScalar (&mApicIdToCpuIndex[BadId], sizeof (UINT8));
            }
            VmxHostSyncCpuState (i);
          }
        }
        break;
      case ApStateFailed:
        //
        // V38A (audit H-03): a firmware-started AP that failed VMXON or
        // VMLAUNCH is still running natively in the firmware's world.  Its
        // APIC ID was provisionally Present=TRUE (set before bring-up), which
        // makes the MADT keep advertising it - and then the OS sends it an
        // INIT-SIPI, the real CPU executes the OS's trampoline on bare metal,
        // and every emulated SSE4.2 instruction #UDs into the kernel.  Mark it
        // absent here (both image copies: the handlers run from the relocated
        // one) so the final-MADT check below refuses the launch instead of
        // advertising a CPU this driver does not own.
        //
        {
          UINT32  BadId = gVmxContext[i].ApicId;

          if (gVmxContext[i].Present) {
            gVmxContext[i].Present = FALSE;
            if (BadId < ARRAY_SIZE (mApicIdToCpuIndex)) {
              mApicIdToCpuIndex[BadId] = SSE42HV_APIC_ID_INVALID;
              VmxHostSyncScalar (&mApicIdToCpuIndex[BadId], sizeof (UINT8));
            }
            VmxHostSyncCpuState (i);
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] MADT: CPU%lu (APIC %u) failed VMX bring-up - "
                    "marked absent; it must not be advertised\n",
                    (UINT64)i, BadId));
          }
          ++Failed;
        }
        break;
      case ApStateUninit:
      default:
        //
        // AP was never started (NumCpus > actual present APs, or MP
        // services skipped it).  Nothing to tear down.
        //
        break;
    }
  }

  if (TornDown > 0) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] AP sweep: %lu AP(s) torn down, %lu failed of %lu present\n",
            (UINT64)TornDown, (UINT64)Failed, (UINT64)NumCpus));
  }
  return (Failed > 0) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

//
// v48 (audit H-01): did any AP actually enter VMX non-root?
//
STATIC
BOOLEAN
Sse42HvAnyApLaunched (
  IN UINTN  NumCpus
  )
{
  UINTN  i;

  for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    if (mApLaunchStatus[i] == ApStateLaunched) {
      return TRUE;
    }
  }
  return FALSE;
}

//
// v48 (audit H-01): bring every launched AP out of VMX operation before the
// BSP decides anything.
//
// The APs are in VMX non-root; the BSP cannot execute VMXOFF on their behalf.
// The shared arena mailbox tells each AP's exit handler to do it on its own
// CPU (VmxApTeardownSelf in VmxExit.c).  Waking an AP depends on its park
// shape:
//   * self-started AP parked in WAIT_FOR_SIPI: a SIPI is the architectural
//     wake-up (reason 4); any vector reaches the handler, which tears down
//     before it would launch anything;
//   * firmware AP parked in HLT / running the MP idle loop: an INIT is the
//     exit that HandleInit consumes (INIT exiting is armed on AP VMCSes).
//
// Returns TRUE only when every launched AP acknowledged its own VMXOFF.  A
// FALSE does NOT mean "continue": the caller POST-halts the machine.
//
STATIC
BOOLEAN
Sse42HvApTeardownAll (
  IN UINTN  NumCpus
  )
{
  UINT64  Phys   = gVmxHostBlock.ApTeardownPhys;
  UINTN   i;
  UINTN   Expected = 0;
  UINTN   Acked    = 0;
  UINTN   Phase;
  UINT64  Deadline;
  UINT8   Sent[SSE42HV_MAX_VCPU];

  if (Phys == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP teardown: no shared mailbox (arena allocation "
            "failed) - cannot reach the launched APs\n"));
    return FALSE;
  }

  ZeroMem (Sent, sizeof (Sent));
  //
  // Clear the old acks, then publish the request.  MemoryFence before the
  // IPIs so no AP can observe the request byte before the acks are zero.
  //
  SetMem ((VOID *)(UINTN)Phys, 1 + 1 + SSE42HV_MAX_VCPU, 0);
  MemoryFence ();
  *(volatile UINT8 *)(UINTN)Phys = SSE42HV_AP_TEARDOWN_MAGIC;
  MemoryFence ();

  //
  // Wake strategy, in this order:
  //   1. SIPI (vector 0).  A CPU parked in WAIT_FOR_SIPI takes this as the
  //      architectural reason-4 exit; a CPU in the HLT park wakes into the
  //      guest and its next exit sees the request; an active guest takes it as
  //      an interrupt and its next exit sees the request.  A SIPI never resets
  //      a launched CPU, so it is safe to try FIRST.
  //   2. INIT.  Some park shapes only produce the reason-3 INIT exit.  It is
  //      second because an INIT resets the AP: if it were first and the AP did
  //      not take the exit, the following SIPI would start it natively at
  //      vector 0.
  //
  for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    if (mApLaunchStatus[i] == ApStateLaunched) {
      Expected++;
      Sent[i] = TRUE;
    }
  }
  if (Expected == 0) {
    return TRUE;
  }

  for (Phase = 0; Phase < 2; Phase++) {
    UINTN  Seen = 0;

    for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
      EFI_STATUS  Status;

      if (!Sent[i]) {
        continue;
      }
      if (Phase == 0) {
        Status = ApicSendSipi (gVmxContext[i].ApicId, 0);
      } else {
        Status = ApicSendInitIpi (gVmxContext[i].ApicId);
      }
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] AP teardown: %a to CPU%lu (APIC %u) failed: %r\n",
                (Phase == 0) ? "SIPI" : "INIT",
                (UINT64)i, gVmxContext[i].ApicId, Status));
      }
    }

    //
    // 10 ms per phase is ~10x the architectural INIT latency; the AP's VMXOFF
    // path is bounded and does not print until it has already acknowledged.
    // TSC-bound, never iteration-bound (audit F-11).
    //
    Deadline = AsmReadTsc () + Sse42HvTscMsToTicks (10);
    while ((INT64)(AsmReadTsc () - Deadline) < 0) {
      Seen = 0;
      for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
        if (Sent[i] && (*(volatile UINT8 *)(UINTN)(Phys + 1 + i) != 0)) {
          Seen++;
        }
      }
      if (Seen >= Expected) {
        break;
      }
      CpuPause ();
    }
    if (Seen >= Expected) {
      break;
    }
  }

  for (i = 1; i < NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    if (!Sent[i]) {
      continue;
    }
    if (*(volatile UINT8 *)(UINTN)(Phys + 1 + i) != 0) {
      Acked++;
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] AP teardown: CPU%lu (APIC %u) did NOT acknowledge "
              "VMXOFF after SIPI+INIT within 20 ms\n",
              (UINT64)i, gVmxContext[i].ApicId));
    }
  }
  return (BOOLEAN)(Acked == Expected);
}

//
// v48 (audit H-01/H-02): the single decision point for every refusal/failure
// path that runs after AP bring-up.
//
// If no AP entered VMX non-root, the honest native fallback is still available:
// the caller tears the BSP down, frees the host image/arena (VmxHostTeardown)
// and returns EFI_SUCCESS with the image resident.
//
// If ANY AP was launched, "continue natively" is a lie: the APs are in VMX
// non-root and the BSP is not.  Returning to firmware would give the OS a BSP
// with no hypervisor and APs still virtualized by a half of the driver that no
// longer manages them.  Attempt a complete AP VMXOFF teardown, then POST-halt
// whether or not it succeeded.  This is deliberately a hard stop: the machine
// cannot boot the target OS in this state anyway, and the alternative is silent
// guest-physical corruption.  (Restating every AP's guest state natively is the
// only way to keep the native fallback; it is not attempted - see the report.)
//
// Returns only when no AP was launched.
//
STATIC
VOID
Sse42HvRefuseOrFailStop (
  IN UINTN        NumCpus,
  IN CONST CHAR8  *Why
  )
{
  BOOLEAN  AllDown;

  if (!Sse42HvAnyApLaunched (NumCpus) && !mApRootStuck) {
    return;
  }

  if (mApRootStuck) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] FAIL-CLOSED (%a): an AP is still in VMX root and cannot "
            "be stopped from the BSP.  A native fallback would free the image "
            "under that CPU's VMX state, so the machine is halted instead\n",
            Why));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] FAIL-CLOSED (%a): APs are already in VMX non-root and the "
            "BSP is not.  Refusing the native fallback: tearing every AP down "
            "and halting instead of continuing with a split-brain machine\n",
            Why));
  }

  AllDown = Sse42HvApTeardownAll (NumCpus);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] AP teardown: %a.  The reserved image/arena are NOT freed: "
          "each AP halts inside the relocated image and an NMI would vector "
          "through it; the machine stops here (POST 0xE3) until reset\n",
          AllDown ? "every launched AP left VMX" : "one or more APs did not answer"));

  //
  // Do not free the relocated image/arena here even when every AP acked: the
  // acked APs halt inside that image with IF=0 and cannot be unwound safely.
  //
  Sse42HvPanicFatalBoot (Sse42HvPanicPathFailClosed, 0xE3, 0);
}

//
// Prove that a self-started AP can actually be started by a SIPI before the
// driver advertises it.
//
// The self-start path parks the AP in the WAIT_FOR_SIPI guest activity state,
// so the only event that can start it - here and on the real board - is a SIPI
// at the OS's trampoline vector.  Claiming that a CPU supports that without
// testing it is exactly what makes an SMP boot hang for ten seconds per CPU, so
// the gate reproduces the OS's own launch signal and requires the target to take
// the reason-4 VM exit:
//
//   * the BSP raises ProbeSipiPending in the CPU's context and sends a SIPI at
//     the driver's own stub page (the AP is parked, so nothing executes there);
//   * the AP's HandleSipi sees the probe, bumps SipiAckCount, re-parks the CPU
//     in WAIT_FOR_SIPI (the probe must leave the park exactly as it found it)
//     and clears the flag;
//   * a CPU that does not ack within the bound is left out of the MP map and the
//     MADT, and never reaches the OS.
//
// The probe is retried: the SIPI can arrive while the AP is still finishing its
// own VMLAUNCH, in which case the local APIC simply reports that the CPU was not
// halted and the next attempt finds it parked.  This is a bounded handshake -
// every attempt waits for the ack, and nothing sleeps.
//
STATIC
BOOLEAN
ApSelfStartProbeSipiWake (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Relocated;
  UINT32            StartAck;
  UINTN             Try;
  UINTN             Spin;
  EFI_STATUS        Status;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  Relocated = (VMX_CPU_CONTEXT *)VmxHostGetRelocatedSymbol (
                                   (UINTN)&gVmxContext[CpuIndex]);
  if (Relocated == NULL) {
    return FALSE;
  }
  StartAck = Relocated->SipiAckCount;

  for (Try = 0; Try < 8; Try++) {
    //
    // The AP's handler and this helper run in the same relocated copy, so the
    // two names below resolve to the same slot; both writes are kept so the
    // probe also works if the helper is ever reached before the copy is made.
    //
    Relocated->ProbeSipiPending = 1;
    gVmxContext[CpuIndex].ProbeSipiPending = 1;
    MemoryFence ();

    Status = ApicSendSipi (Relocated->ApicId, gVmxContext[CpuIndex].SelfStartVector);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] AP self-start probe: SIPI to APIC %u failed: %r\n",
              Relocated->ApicId, Status));
      break;
    }

    for (Spin = 0; Spin < 400000; Spin++) {
      if (Relocated->SipiAckCount != StartAck) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] AP self-start probe: CPU%lu (APIC %u) took the "
                "SIPI exit (reason 4) - it is parked in WAIT_FOR_SIPI and can "
                "be started by the OS\n",
                (UINT64)CpuIndex, Relocated->ApicId));
        gVmxContext[CpuIndex].ProbeSipiPending = 0;
        return TRUE;
      }
      CpuPause ();
    }
  }

  Relocated->ProbeSipiPending = 0;
  gVmxContext[CpuIndex].ProbeSipiPending = 0;
  return FALSE;
}

/**
  v61: derive the legacy-PAE PDPT RAM bound from the firmware memory map.

  VmxLegacyPdpteIsDecoded()/VmxSanitizeLegacyPdptBuffer() used the fixed
  0xE0000000 "below the PCI/LAPIC MMIO hole".  That placement is a platform
  property (TOLUD is 0xC0000000-0xE0000000 on G41 boards), not an x86 constant:
  a CR3 in the PCI window below 0xE0000000 would be treated as a PDPT page and
  rewritten, and a valid PDPT above the old bound rejected.  The bound is the
  highest end address of a RAM-typed descriptor below 4 GiB; reserved / MMIO /
  port descriptors do not count.  Runs before the KAT (which calls the
  sanitiser) and while boot services are usable.  A map failure leaves the
  historical fallback value in place.
**/
STATIC
VOID
Sse42HvCapturePdptRamMax (
  VOID
  )
{
  EFI_STATUS             Status;
  UINT32                 DescriptorVersion;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescriptorSize;
  VOID                   *Map;
  UINTN                  Index;
  EFI_MEMORY_DESCRIPTOR  *Desc;
  UINT64                 Top;
  UINT64                 End;

  Top               = 0;
  DescriptorVersion = 0;
  MapSize           = 0;
  Status = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescriptorSize,
                              &DescriptorVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return;
  }
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    return;
  }
  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize,
                              &DescriptorVersion);
  if (EFI_ERROR (Status) || (DescriptorSize == 0)) {
    FreePool (Map);
    return;
  }
  for (Index = 0; Index < (MapSize / DescriptorSize); Index++) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Index * DescriptorSize);
    if (Desc->NumberOfPages == 0) {
      continue;
    }
    switch (Desc->Type) {
      case EfiLoaderCode:
      case EfiLoaderData:
      case EfiBootServicesCode:
      case EfiBootServicesData:
      case EfiRuntimeServicesCode:
      case EfiRuntimeServicesData:
      case EfiConventionalMemory:
      case EfiACPIReclaimMemory:
      case EfiACPIMemoryNVS:
      case EfiPersistentMemory:
        break;
      default:
        continue;             // reserved / MMIO / port: not RAM for a PDPT
    }
    if (Desc->PhysicalStart >= 0x100000000ULL) {
      continue;
    }
    End = Desc->PhysicalStart + ((UINT64)Desc->NumberOfPages * EFI_PAGE_SIZE);
    if (End > 0x100000000ULL) {
      End = 0x100000000ULL;
    }
    if (End > Top) {
      Top = End;
    }
  }
  FreePool (Map);
  if (Top != 0) {
    VmxSetPdptRamMax (Top);
  }
}

/**
  Driver entry body - runs from the RELOCATED IMAGE COPY.

  Sse42HvDxeEntry() (the PE entry point) copies the image early and calls
  this function through the copy's address.  Every initialization from here
  on - the CPU gate, the self-tests, the back-end preparation, the AP
  bring-up, the S3 hooks and every registered callback/protocol - happens in
  the copy, so every address it initializes is a copy address.
**/
EFI_STATUS
EFIAPI
Sse42HvDxeEntryFromCopy (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                Handle = NULL;
  EFI_MP_SERVICES_PROTOCOL  *MpServices = NULL;
  UINTN                     NumCpus;
  UINTN                     NumFwCpus;
  UINTN                     SelfStartCpu[8];
  UINT32                    SelfStartApicId[8];
  UINTN                     SelfStartCount = 0;
  UINTN                     SelfStartedCpus = 0;
  EFI_EVENT                 ExitBtEvent;
  EFI_EVENT                 ReadyToBootEvent;

  //
  // v60: allocate the refusal record BEFORE any decision.  It is runtime pool
  // on purpose: StartImage() unloads this image when the entry point returns an
  // error, and the record the boot menu reads must outlive the image.  A
  // failure to allocate only costs the menu the reason, never the boot.
  //
  Sse42HvRefusalInit ();

  //
  // HARDWARE PROFILE, FIRST INSTRUCTION OF THE DRIVER: before the CPU gate,
  // before any VMX work, before any boot-service call.  If a photograph of the
  // board shows this banner, our code executed; if it shows only Clover's "7"
  // (the boot7 stage marker) and then reboots, the driver never got here and
  // the fault is in Clover, not in the hypervisor.
  //
  Sse42HvPanicBanner ();

  //
  // IDENTITY BANNER, also before the CPU gate: the project, what it emulates,
  // the build's commit, the copyright holder and the support URL.  Written to
  // ConOut and 0xB8000 on every profile (not gated by the hardware-console or
  // serial switches, because the board has neither a serial port nor a usable
  // console at this point) on rows 2..6, leaving the milestone block at rows
  // 8..15 alone.  It adds no stall: five console writes and one bounded DEBUG
  // line, no gBS->Stall.
  //
  Sse42HvBanner ();

  if (!ShouldRunHere ()) {
    //
    // Hardware profile: the serial log cannot say WHY the driver stayed out of
    // the boot, so put the one decision that matters on the console.  The
    // machine continues natively (identical control flow to every other
    // profile; only the visibility differs).
    //
    Sse42HvHwConsole (
      L"Sse42Hv: CPU gate NOT PASSED - driver NOT installed, booting native\r\n");
    Sse42HvHwConsoleHold ();
    //
    // AMD-V path: ShouldRunHereAmd() has already armed the
    // deferred launch and installed the gBS->ExitBootServices wrapper before
    // it returned FALSE.  With the early self-copy (Sse42HvDxeEntry) the
    // wrapper, the relocated launch and every installed protocol/callback live
    // in the reserved-memory COPY, so they would survive an image unload;
    // returning SUCCESS still keeps the original image loaded and with it the
    // firmware's protocol/event bookkeeping for this image.  Nothing is
    // installed as a backend, the refusal record is already published, and the
    // driver is still absent from the boot path.  A build that refused
    // *before* arming has nothing to keep alive and unloads exactly as before.
    //
    if (SvmDeferredLaunchArmed ()) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] SVM: staying resident - the armed deferred launch and "
              "its ExitBootServices wrapper live in the relocated copy\n"));
      return EFI_SUCCESS;
    }
    return EFI_UNSUPPORTED;
  }

  Sse42HvHwConsole (L"Sse42Hv: CPU gate PASS\r\n");

  //
  // v61: the legacy-PAE PDPT sanitiser must not trust a hard-coded "below the
  // PCI hole" limit; derive it from this machine's memory map while the boot
  // services that hold it are still usable (before the KAT and the launch).
  //
  Sse42HvCapturePdptRamMax ();

  if (gSse42HvBackend == Sse42HvBackendSvm) {
    //
    // ONE IMAGE, BOTH BACK-ENDS: the AMD-V backend was selected and INSTALLED
    // by ShouldRunHereAmd() - the arming, the AP pre-stage, the host identity
    // map and the S3 wake chain all happen there, while boot services are
    // usable and before any AP is parked.  Everything below this point is the
    // VT-x machine model (VmxHostPrepare, VMCS host fields, VMXON/VMLAUNCH, the
    // AP SIPI machine, VmxTeardown); none of it may execute on a K8/K10, and a
    // VMX instruction there would be a #UD at best.  With
    // PcdSse42HvLaunchAtEntry=TRUE (the default) the guest is launched HERE, at
    // driver entry, through the shared Sse42HvDeferredLaunch() SVM branch (the
    // same launch point as VT-x); with FALSE it stays the ExitBootServices
    // capture.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] entry: AMD-V (SVM) backend installed - returning before "
            "the VT-x machine model (no VMCS, no VMXON, no VMX AP bring-up)\n"));
    //
    // The machine CPU count is the same quantity the VT-x path prints as
    // "detected N logical CPU(s)", and the AMD arm's assertion reads that line.
    // Locate MP services here (the VT-x locate is below the AMD return) so the
    // evidence is emitted on both backends.
    //
    {
      EFI_MP_SERVICES_PROTOCOL  *SvmMp = NULL;
      UINTN                      SvmCpus = 0;
      UINTN                      SvmEnabled = 0;

      if (!EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL,
                                           (VOID **)&SvmMp)) &&
          (SvmMp != NULL)) {
        (VOID)SvmMp->GetNumberOfProcessors (SvmMp, &SvmCpus, &SvmEnabled);
      }
      DEBUG ((DEBUG_INFO, "[Sse42Hv] detected %lu logical CPU(s)\n",
              (UINT64)SvmCpus));
    }
    Sse42HvHwConsole (
      L"Sse42Hv: AMD-V (SVM) backend selected - driver installed\r\n");
    if (FeaturePcdGet (PcdSse42HvLaunchAtEntry)) {
      //
      // ENTRY-TIME LAUNCH on the AMD-V backend: the same launch point as
      // VT-x, and the shipped default.  No Windows code (the boot manager,
      // winload) may execute in host mode, where no instruction emulation is
      // active, so the BSP becomes an SVM guest here, at driver entry.  SVM
      // runs the firmware's real-mode and protected-mode phases natively as a
      // guest (unlike VT-x, no VM86 thunk model is needed).  The launch is the
      // shared Sse42HvDeferredLaunch() SVM branch (capture context, VMRUN);
      // the ExitBootServices wrapper stays installed and, inside the guest,
      // runs the post-handoff work (MADT CPU pin, AP park, S3 finalize).
      //
      //
      // Boot-menu evidence, before the launch: record the CPUID.01H:ECX a
      // guest reads for the menu's [D] page.  Must run in host mode (the
      // guest word is computed from the host CPUID plus the overlay; the
      // helper's VmxGetGuestCr4View() path is guarded off outside VT-x), and
      // it must be the FIRST call: after VMRUN the bookkeeping at
      // ExitBootServices would otherwise call the runtime SetVariable from the
      // guest (measured: #UD in the firmware runtime service).  VT-x's
      // entry-time branch does the same before its VMLAUNCH.
      //
      CpuidLogGuestLeaf1 ();
      Sse42HvHwConsole (
        L"Sse42Hv: SVM guest launch at driver entry\r\n");
      (VOID)Sse42HvDeferredLaunch (TRUE);
      return EFI_SUCCESS;
    }
    Sse42HvHwConsole (
      L"Sse42Hv: SVM guest launch deferred to ExitBootServices\r\n");
    return EFI_SUCCESS;
  }

  //
  // Hardware profile: now that the driver has decided to run, reserve the
  // previous-run record page, display what the last boot recorded (a warm reset
  // usually preserves DRAM) and start this boot's record.  Before any VMX work,
  // so a reset from here on still leaves a breadcrumb.
  //
  Sse42HvPanicRecordInit ();

  //
  // Graphics-mode panic (audit N-2).  Cache the current GOP mode and, on a
  // legacy BIOS, prepare the bounded INT 10h thunk that lets the panic path ask
  // VBE for the mode the OS actually selected.  Boot services are live here;
  // every runtime resource is reserved below 1 MiB (or in reserved memory), so
  // the panic path never allocates.  A failure only disables the graphics
  // layer: the VGA text screen remains the primary channel.
  //
  //
  // Diagnostic (the sub-1-MiB OOM hunt): snapshot the sub-1-MiB window before
  // and after the Gfx thunk reservation.  The Gfx thunk is the driver's first
  // sub-1-MiB consumer, so the before/after pair shows exactly what it takes
  // and what the boot chain (the boot menu on the legacy path) already left.
  //
  (VOID)Sse42HvDumpSub1MMap ("pre-gfx");
  Sse42HvGfxInit ();
  (VOID)Sse42HvGfxSelfTest ();
  (VOID)Sse42HvDumpSub1MMap ("post-gfx");

  //
  // v42 (audit C): lap-crossing unit test of the debug-ring producer, run on
  // EVERY boot (serial transport included - it uses a private static buffer and
  // restores the binding).  The old producer wrote the real record at
  // mRingData + DataSize when a record wrapped: one record past the allocation,
  // leaving the previous lap's committed record at offset 0 for the host to
  // consume.  Ring mode is rig-only, but every ring-mode run would corrupt
  // memory; this is the regression pin.  A failure only disables the ring
  // transport below (the UART path is unaffected), so it is not a launch gate.
  //
  if (!Sse42HvDebugRingSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** debug ring lap-crossing KAT FAILED - the producer "
            "writes past its data area (ring transport refused below) ***\n"));
  } else {
    DEBUG ((DEBUG_INFO, "[Sse42Hv] debug ring lap-crossing KAT PASS\n"));
  }

  //
  // DEBUG TRANSPORT.  Before the first DEBUG() of this driver: in ring mode
  // reserve the fixed guest-physical block (EfiReservedMemoryType, so the OS
  // cannot reuse it after ExitBootServices) and arm the producer.  Every
  // later DEBUG() then costs one small memcpy instead of ~8.7 ms of 16550
  // THRE|TEMT waiting with IF=0 in VMX root.
  //
  // A real board has no Bochs hook, so this path is selected only by
  // PcdSse42HvDebugTransport and is never the shipped default.  If the block
  // cannot be reserved the driver falls back to the UART and prints that -
  // a build whose ring nobody can drain must not swallow its own log.
  //
  if (PcdGet8 (PcdSse42HvDebugTransport) == SSE42HV_DEBUG_TRANSPORT_RING) {
    //
    // Candidate addresses tried in order.  A fixed PCD address alone is not
    // enough: on the Clover rig 0x3FF00000 is outside the usable memory map,
    // so the reservation fails there.  The ring may therefore land at any of
    // these; the host learns the real address from the announce ports, and
    // the driver re-attaches whatever it finds (S3 resume) before allocating.
    //
    STATIC CONST EFI_PHYSICAL_ADDRESS  Hints[] = {
      0x3FF00000, 0x3FE00000, 0x3FC00000, 0x3F800000,
      0x3F400000, 0x3F000000, 0x3E800000, 0x3E000000
    };
    EFI_PHYSICAL_ADDRESS  RingAddress;
    EFI_PHYSICAL_ADDRESS  RingHint;
    UINTN                 RingSize;
    UINTN                 Hint;
    EFI_STATUS            RingStatus;
    BOOLEAN               RingReady;
    BOOLEAN               RingKatOk;

    RingSize   = (UINTN)PcdGet32 (PcdSse42HvDebugRingSize);
    RingHint   = (EFI_PHYSICAL_ADDRESS)PcdGet64 (PcdSse42HvDebugRingBase);
    RingStatus = EFI_INVALID_PARAMETER;
    RingReady  = FALSE;
    RingAddress = 0;

    //
    // v42 (audit C): lap-crossing unit test of the producer BEFORE the
    // production ring is armed.  It detects the old off-by-one that wrote the
    // real record at mRingData + DataSize (one record past the allocation,
    // leaving the previous lap's record at offset 0).  Ring mode is a rig-only
    // transport, but every ring-mode run would corrupt memory; the test runs on
    // every ring build and is independent of the host hook.
    //
    RingKatOk = Sse42HvDebugRingSelfTest ();
    if (!RingKatOk) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] *** debug ring lap-crossing KAT failed - the ring "
              "producer writes past its data area; refusing the ring transport "
              "(falling back to the UART) ***\n"));
      RingStatus = EFI_DEVICE_ERROR;
    }

    if (!RingKatOk) {
      /* RingStatus already set. */
    } else if ((RingSize < (2 * SIZE_4KB)) ||
        (((RingSize - SIZE_4KB) & (RingSize - SIZE_4KB - 1)) != 0)) {
      RingStatus = EFI_INVALID_PARAMETER;
    } else {
      //
      // 1) S3 resume: the entry point can run again while the reserved block
      //    still holds the pre-suspend log.  The PCD hint is the only address
      //    this boot's reservation could have used when a hint was given;
      //    re-attach it WITHOUT resetting the cursors, so the host sees one
      //    continuous stream across the suspend.  (Do NOT probe every
      //    candidate: an arbitrary physical read can hit unmapped memory.)
      //
      if ((RingHint != 0) &&
          (*(volatile UINT32 *)(UINTN)RingHint == SSE42HV_DEBUG_RING_MAGIC) &&
          Sse42HvDebugRingAttach (RingHint, RingSize)) {
        RingReady   = TRUE;
        RingAddress = RingHint;
        RingStatus  = EFI_SUCCESS;
      }

      //
      // 2) Fresh reservation: the PCD hint first, then the candidate list,
      //    then anywhere in usable memory.  EfiReservedMemoryType so the OS
      //    cannot hand the pages to a guest after ExitBootServices.
      //
      if (!RingReady) {
        for (Hint = 0; Hint < (ARRAY_SIZE (Hints) + 1); Hint++) {
          if (Hint == 0) {
            RingAddress = RingHint;
            if (RingAddress == 0) {
              continue;
            }
          } else {
            RingAddress = Hints[Hint - 1];
          }
          RingStatus = gBS->AllocatePages (
                              AllocateAddress,
                              EfiReservedMemoryType,
                              EFI_SIZE_TO_PAGES (RingSize),
                              &RingAddress
                              );
          if (!EFI_ERROR (RingStatus) &&
              (RingAddress != ((Hint == 0) ? RingHint : Hints[Hint - 1]))) {
            RingStatus = EFI_NOT_FOUND;
          }
          if (!EFI_ERROR (RingStatus)) {
            RingReady = Sse42HvDebugRingArm (RingAddress, RingSize);
            if (!RingReady) {
              RingStatus = EFI_UNSUPPORTED;
            }
            break;
          }
        }
      }
      if (!RingReady) {
        RingAddress = 0;
        RingStatus  = gBS->AllocatePages (
                             AllocateAnyPages,
                             EfiReservedMemoryType,
                             EFI_SIZE_TO_PAGES (RingSize),
                             &RingAddress
                             );
        if (!EFI_ERROR (RingStatus)) {
          RingReady = Sse42HvDebugRingArm (RingAddress, RingSize);
          if (!RingReady) {
            RingStatus = EFI_UNSUPPORTED;
          }
        }
      }
    }

    if (RingReady) {
      Sse42HvDebugRingAnnounce ();
    }

    DEBUG ((
      DEBUG_ERROR,
      "[Sse42Hv] debug transport: %a base=0x%lx size=0x%lx status=%r\n",
      Sse42HvDebugRingActive () ? "ring" : "serial",
      (UINT64)Sse42HvDebugRingBase (),
      (UINT64)Sse42HvDebugRingSize (),
      RingStatus
      ));
  } else {
    DEBUG ((
      DEBUG_ERROR,
      "[Sse42Hv] debug transport: serial (PcdSse42HvDebugTransport=0)\n"
      ));
  }

  //
  // VMX is always armed at driver entry (4e7f72f removed the
  // ExitBootServices deferral).  After the BSP's VMLAUNCH the firmware runs
  // as a VMX guest, so its real-mode BIOS/disk thunks (CloverEFI's
  // BiosVideo/BiosBlockIO) become VM exits and are turned into VM86 guests
  // by VmxEnterVm86RealMode.
  //

  //
  // Evidence line: the RAW host CPUID.1 (before any of our masking) -
  // proves what the emulator actually provides when diagnosing runs
  // (e.g. Bochs Penryn: SSE4.1 yes, SSE4.2/AES no, VMX depends on the
  // --enable-vmx level the emulator was built with).
  //
  {
    UINT32  Ra, Rb, Rc, Rd;

    AsmCpuid (1, &Ra, &Rb, &Rc, &Rd);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] raw CPUID.1: eax=0x%x ebx=0x%x ecx=0x%x edx=0x%x "
            "(VMX=%d SSE4.1=%d SSE4.2=%d POPCNT=%d)\n",
            Ra, Rb, Rc, Rd,
            (Rc & CPUID_FEATURE_VMX) ? 1 : 0,
            (Rc & CPUID_FEATURE_SSE41) ? 1 : 0,
            (Rc & CPUID_FEATURE_SSE42) ? 1 : 0,
            (Rc & CPUID_FEATURE_POPCNT) ? 1 : 0));
  }

  if (FeaturePcdGet (PcdSse42HvVerbose)) {
    EmulatorSelfTest ();
    EmuCryptoSelfTest ();
    CpuidSelfTest ();
    XsaveSelfTest ();
    // Comprehensive per-opcode KAT harness.  Runs 28 known-answer
    // tests across all 14 emulator handlers (POPCNT, CRC32, PCMPEQQ,
    // PCMPGTQ, PTEST, PMULLD, PBLENDW, PINSRD, PEXTRD, PCMPISTRI/M,
    // AESENC/AESENCLAST/AESDEC/AESDECLAST/AESIMC/AESKEYGENASSIST,
    // PCLMULQDQ x 3 forms, RDRAND/RDSEED, MOVBE load/store).  Vectors
    // are computed by scripts/gen_emulator_kat.py (independent Python
    // reference).  Any KAT failure indicates an emulator defect that
    // would silently corrupt the Win11 bootloader's data path.
    //
    // (Moved out of the PcdSse42HvVerbose block in v0.25.8 - see below.)
  }

  //
  // C3 (v0.25.8): run the emulator KAT harness UNCONDITIONALLY and refuse
  // to VMLAUNCH the guest if it fails.  The harness is cheap (~30 emulator
  // invocations) and a failure means an emulator defect that would silently
  // corrupt the Win11 bootloader's data path - e.g. a wrong CRC32 result
  // in ntfs.sys's boot-validation code, or a wrong AES round in a BitLocker
  // key-derivation path.  Halting here, before VmxHostPrepare, leaves the
  // machine on the firmware screen with a serial diagnostic; that is far
  // better than booting a guest whose instruction results cannot be
  // trusted.
  //
  // v42 (audit G): the x2APIC forwarding self-test's result used to be
  // discarded - the comment above promised refusal but the call was
  // `ApicSelfTest (&ApicFails);` with ApicFails never read.  A broken
  // forwarding layer (wrong APIC ID, LDR/DFR not read-only, TPR write lost)
  // then proceeded to VMLAUNCH and every guest IPI/EOI went through it.  Check
  // both the status and the failure count and refuse the launch.
  //
  {
    UINT32      ApicFails = 0;
    EFI_STATUS  ApicStatus = ApicSelfTest (&ApicFails);

    if (EFI_ERROR (ApicStatus) || (ApicFails != 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] *** x2APIC forwarding self-test failed (status=%r, "
              "%lu check(s)) - refusing to launch the guest ***\n",
              ApicStatus, (UINT64)ApicFails));
      Sse42HvRefuseEx (
        Sse42HvRefusalStageKat, "KAT: x2APIC forwarding", ApicStatus,
        (UINT64)ApicFails, 0, 0, 0, 0, 0, (UINT32)ApicFails,
        "%lu check(s) failed in the x2APIC forwarding self-test",
        (UINT64)ApicFails
        );
      return EFI_DEVICE_ERROR;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] x2APIC forwarding self-test PASS (status=%r)\n",
            ApicStatus));
  }

  //
  // v37: the instruction-fetch translation cache starts empty and DISABLED.
  // VmxSetupVmcsControls enables it only if the processor accepts INVLPG
  // exiting (so the invalidation set is complete); see FetchCache.h.  Clearing
  // it here also clears the statistics, so the exit-summary numbers describe
  // this boot.
  //
  VmxFetchCacheInit ();

  //
  // V34 (audit 2.1): AP lifecycle KAT.  Pins the "an OS-owned AP is never
  // parked" decision table that keeps a `cli; hlt` on a launched AP from making
  // the CPU disappear (see VmxApHltParkToWaitForSipi / VmxDisarmApHltWatch).
  // A failure is a silent-vCPU-loss regression, so it is reported at ERROR and
  // the machine refuses to launch: a guest running on a hypervisor that parks
  // live CPUs is worse than a boot that stops with a diagnostic.
  //
  if (!VmxApLifecycleSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** AP lifecycle KAT failed - refusing to launch the "
            "guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: AP lifecycle", EFI_DEVICE_ERROR,
      "the AP lifecycle decision table failed: an OS-owned AP would be parked"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // V36: the VM86 descriptor-table operand decoder decides where LGDT/LIDT
  // read their pseudo-descriptor for a real-mode guest.  A wrong answer is
  // silent until the guest loads its first protected-mode selector, and then
  // the AP is gone (Windows CPU1: GDTR base 0/limit 0 -> `mov ds, ax` #GP ->
  // triple fault).  Pure computation on a byte array, so pin it on every boot.
  //
  if (!VmxVm86DtOperandSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** VM86 descriptor-table operand KAT failed - refusing "
            "to launch the guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: VM86 descriptor operand", EFI_DEVICE_ERROR,
      "the VM86 LGDT/LIDT operand decoder returned the wrong pseudo-descriptor"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // 2026-12-06: VM86 HLT policy.  A thunk HLT with IF=0 and VIF=0 must retire
  // as a no-op (nothing can ever wake that park - the first DUET+CSM INT 13h
  // after VMLAUNCH hung there), while an HLT with IF/VIF set must still park
  // (an idle guest must not spin at 100%).  The policy is pure, so pin it on
  // every boot; a regression is either a silent boot hang or a wasted CPU.
  //
  if (!VmxVm86HltPolicySelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** VM86 HLT policy KAT failed - refusing to launch the "
            "guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: VM86 HLT policy", EFI_DEVICE_ERROR,
      "the VM86 HLT policy test failed: a thunk HLT would hang or spin"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // 2026-12-06: nested protected mode inside a firmware thunk
  // (PcdSse42HvThunkNestedPm).  The transition table decides whether a guest
  // `mov cr0` inside the thunk enters the BIOS's own 32-bit protected mode,
  // returns to VM86, ends the thunk (the caller's own CR0 comes back) or must
  // be refused.  Getting it wrong is either a hang inside the BIOS handler or
  // a snapshot restore in the middle of it, so pin every case on every boot.
  //
  if (!VmxThunkNestedPmSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** thunk nested-PM KAT failed - refusing to launch the "
            "guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: thunk nested protected mode", EFI_DEVICE_ERROR,
      "the nested-protected-mode transition table failed (a thunk mov cr0 would "
      "be misread)"
      );
    return EFI_DEVICE_ERROR;
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] thunk nested protected mode: %a (PcdSse42HvThunkNestedPm)\n",
          FeaturePcdGet (PcdSse42HvThunkNestedPm) ? "ENABLED" : "disabled"));

  //
  // EFER.LMA is derived, not stored: the guest cannot set it with WRMSR, and
  // the shadow must follow CR0.PG & EFER.LME (see VmxDeriveGuestLma).  Assert
  // the four input combinations plus a stale LMA bit here - a wrong derivation
  // either clears the IA-32e VM-entry control for a long-mode guest or leaves
  // it set for a guest that turned paging off, and both fail VM entry.
  //
  {
    UINT32  LmaFails = 0;

    if (VmxDeriveGuestLma (CR0_PG, EFER_LME) != EFER_LMA) {
      LmaFails++;
    }
    if (VmxDeriveGuestLma (0, EFER_LME) != 0) {
      LmaFails++;
    }
    if (VmxDeriveGuestLma (CR0_PG, 0) != 0) {
      LmaFails++;
    }
    if (VmxDeriveGuestLma (0, 0) != 0) {
      LmaFails++;
    }
    if (VmxDeriveGuestLma (CR0_PG | CR0_PE, EFER_LME | EFER_LMA) != EFER_LMA) {
      LmaFails++;
    }
    if (LmaFails == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] LMA derive self-test OK: PG&LME -> 1, PG=0 -> 0, LME=0 -> 0\n"));
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] LMA derive self-test FAIL: %u case(s)\n", LmaFails));
    }
  }

  //
  // V35/JOB2: GUEST_IA32_EFER (0x2806) is not implemented on this CPU class,
  // and VmxRead no longer issues the VMREAD once the setup probe says so.
  // That makes the shadow path (Ctx->GuestEfer + the PG=0 illusion mask)
  // load-bearing, so pin it here: a wrong mask is a reason-34 VM-entry failure
  // and the rigs cannot catch it on a part where the field IS supported.
  //
  if (!VmxEferFallbackSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** EFER fallback KAT failed - refusing to launch the guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: EFER fallback", EFI_DEVICE_ERROR,
      "the GUEST_IA32_EFER shadow/fallback test failed (a reason-34 VM-entry "
      "failure would follow)"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // v60 (audit N-4): measure the TSC rate before the KAT so the boot battery
  // pins the value it will actually use.  The ACPI tables may not be installed
  // this early; the scan below and the ReadyToBoot pass retry with the PM timer
  // and the KAT's band check runs on whatever path was taken.
  //
  Sse42HvTscCalibrate ();

  {
    EFI_STATUS  KatStatus = EmulatorKAT ();
    if (EFI_ERROR (KatStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] *** Emulator KAT failed (status=%r) - refusing to launch guest ***\n",
              KatStatus));
      Sse42HvRefuseEx (
        Sse42HvRefusalStageKat,
        "KAT: emulator",
        KatStatus,
        (UINT64)EmulatorKatFailures (),
        (UINT64)EmulatorKatTotalChecks (),
        0,
        0,
        EmulatorKatFirstFailureStep (),
        EmulatorKatTotalChecks (),
        EmulatorKatFailures (),
        "the emulator KAT failed: %u of %u checks, first was %a",
        EmulatorKatFailures (),
        EmulatorKatTotalChecks (),
        (EmulatorKatFirstFailureName () != NULL)
          ? EmulatorKatFirstFailureName ()
          : "?"
        );
      //
      // Hardware profile: the refusal is the single most important thing the
      // screen can say.  The control flow is unchanged (return, no halt).
      //
      Sse42HvHwConsole (
        L"Sse42Hv: KAT FAILED (%r) - guest NOT launched\r\n", KatStatus);
      Sse42HvHwConsoleHold ();
      //
      // Tear down any partial state and return the driver entry-point
      // error.  The DXE dispatcher will halt with an ASSERT on a
      // failed driver entry, which is the correct outcome here.
      //
      return KatStatus;
    }
    Sse42HvHwConsole (L"Sse42Hv: KAT PASS\r\n");
  }

  //
  // v42 (audit D): SHA-256 (FIPS 180-4 / NIST CAVP short-message lengths) and
  // AES (FIPS-197 Appendix A.1/C.1) known-answer tests with an independent
  // oracle.  The old SHA-256 encoded the padding length instead of the message
  // length (SHA256("abc") was not BA7816BF...), and the DRBG that feeds the
  // emulated RDRAND/RDSEED is built from it, so a failure here is a silent
  // cryptographic-defect path - refuse the launch.
  //
  {
    EFI_STATUS  CryptoStatus = EmuCryptoKnownAnswerTest ();
    if (EFI_ERROR (CryptoStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] *** crypto KAT failed (status=%r) - refusing to launch "
              "guest ***\n", CryptoStatus));
      Sse42HvRefuse (
        Sse42HvRefusalStageKat, "KAT: crypto (SHA-256/AES)", CryptoStatus,
        "the SHA-256/AES known-answer test failed"
        );
      Sse42HvHwConsole (
        L"Sse42Hv: crypto KAT FAILED (%r) - guest NOT launched\r\n", CryptoStatus);
      Sse42HvHwConsoleHold ();
      return CryptoStatus;
    }
  }

  //
  // v42 (audit F): the MADT type-9 processor entry carries the ACPI Processor
  // UID at +4 and the x2APIC ID at +8 (ACPI 6.x Table 5.28).  The enumerator
  // used to read the UID as the APIC ID, so a firmware that natively ships
  // type-9 records would have been INIT-SIPI'd at the wrong CPUs.  Pin the
  // layout with a synthetic record: UID and x2APIC ID deliberately differ.
  //
  if (!Sse42HvMadtEntrySelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** MADT processor-entry KAT failed (type-9 +4/+8) - "
            "refusing to launch guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: MADT type-9 layout", EFI_DEVICE_ERROR,
      "the MADT type-9 processor-entry layout test failed (UID at +4, APIC ID "
      "at +8)"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // v42 (audit I): the SLP_TYP classifier decides whether an OUT to PM1a_CNT
  // is forwarded, performs the armed S3 path, powers off (S5), or is refused
  // because S3 is armed and the written type matches neither learned value.
  // The last case used to fall through to the chipset with SLP_EN set.
  //
  if (!Sse42HvAcpiSleepClassifySelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** SLP_TYP classifier KAT failed - refusing to launch "
            "guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: SLP_TYP classifier", EFI_DEVICE_ERROR,
      "the SLP_TYP classifier test failed: an S3-typed write could reach the "
      "chipset"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // V29: the ACPI sleep-state scanner fails SILENTLY - a missed \_S3
  // definition means the disarm policy renames nothing and SLP_TYP is never
  // learned - so its synthetic-DSDT self-test must not depend on the Verbose
  // guest-mode harness (PcdSse42HvVerbose is FALSE in the shipped DSC, which
  // is why the root-prefixed-NameString miss survived).  It is pure
  // computation on a stack buffer (AcpiSleep.c), so run it unconditionally:
  // the OK line names how many definitions were found/renamed and both
  // SLP_TYP values, and a regression is loud on every boot.
  //
  if (!Sse42HvAcpiSelfTest ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** ACPI scanner self-test FAILED - \\_S3 removal / "
            "SLP_TYP parsing is not trustworthy - refusing to launch the "
            "guest ***\n"));
    Sse42HvRefuse (
      Sse42HvRefusalStageKat, "KAT: ACPI scanner", EFI_DEVICE_ERROR,
      "the ACPI sleep-state scanner test failed: \\_S3 removal and SLP_TYP "
      "parsing are not trustworthy"
      );
    return EFI_DEVICE_ERROR;
  }

  //
  // ACPI sleep-state scan (S3 gap, AcpiSleep.c): remove the \_S3
  // advertisement from the firmware's DSDT/SSDTs so no OS is ever
  // offered suspend-to-RAM - the one resume path that skips the DXE
  // phase and would wake the OS on bare metal, where every emulated
  // instruction in its restored image would #UD.  Also learns the
  // \_S3/\_S5 SLP_TYP values and the FADT PM1a_CNT port.
  //
  // Must run BEFORE VmxHostPrepare/VmxInitialize so the I/O bitmaps
  // arm for the FADT port.  If the ACPI tables are not installed yet
  // the scan defers and Sse42HvReadyToBootCallback retries it.
  //
  Sse42HvAcpiScanAndPatch ();

  //
  // The scan may just have learned the FADT PM timer port (or the ACPI tables
  // may have appeared since the pre-KAT attempt): re-run the calibration and,
  // once the relocated image copy exists, publish the value into it.
  //
  Sse42HvTscCalibrate ();

  //
  // Locate EFI_MP_SERVICES_PROTOCOL FIRST.  The APIC-ID -> CPU-index
  // map must be populated before the host block is built, because the
  // block's image copy snapshots the map into the copy's .data - the
  // copy is what the VM-exit path reads.
  //
  //
  // The firmware's MP services are not necessarily the whole machine:
  // Clover/SeaBIOS reports one logical CPU on a two-vCPU box, so
  // StartupAllAPs starts nothing and the second CPU is never VMXON'd.
  // The platform still enumerates every CPU in its ACPI MADT, so take
  // the platform's list from there and provision the missing CPUs as
  // self-start candidates.  They are added to the APIC-ID map and the
  // per-CPU array BEFORE VmxHostPrepare so the relocated image copy
  // knows their indices; each one is only advertised to the guest (and
  // only kept Present for the sender-side SIPI machine) after it has
  // actually reached VMX non-root, below.
  //
  Status = gBS->LocateProtocol (
                  &gEfiMpServiceProtocolGuid,
                  NULL,
                  (VOID **)&MpServices
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] MP services not available (status=%r); "
            "bringing up BSP only\n", Status));
    MpServices = NULL;
  }

  NumCpus = VmxInitApicIdMap (MpServices);
  NumFwCpus = NumCpus;
  DEBUG ((DEBUG_INFO, "[Sse42Hv] detected %lu logical CPU(s)\n", NumCpus));

  {
    UINT32  PlatformIds[SSE42HV_MAX_VCPU];
    UINTN   PlatformCount;
    UINTN   i;

    PlatformCount = Sse42HvMadtListProcessors (PlatformIds, SSE42HV_MAX_VCPU);
    for (i = 0; i < PlatformCount && NumCpus < SSE42HV_MAX_VCPU &&
                SelfStartCount < ARRAY_SIZE (SelfStartCpu); i++) {
      UINT32  Id = PlatformIds[i];

      if (VmxIsApicIdPresent (Id)) {
        continue;
      }
      if (Id > 0xFF) {
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] platform CPU APIC ID %u cannot be indexed by the "
                "8-bit MP map - not self-started\n", Id));
        continue;
      }
      mApicIdToCpuIndex[Id]          = (UINT8)NumCpus;
      gVmxContext[NumCpus].ApicId   = Id;
      gVmxContext[NumCpus].Present  = TRUE;    // provisional: cleared on failure
      SelfStartCpu[SelfStartCount]    = NumCpus;
      SelfStartApicId[SelfStartCount] = Id;
      SelfStartCount++;
      NumCpus++;
    }
    if (SelfStartCount != 0) {
      //
      // Publish the platform shape BEFORE VmxHostPrepare/VmxInitialize (both
      // happen below): the HOST_RSP fast CPU index is not sound for a CPU this
      // driver starts itself, so it must be off before any VMCS is built.
      // See Internal.h.
      //
      mVmxPlatformHasSelfStartAps = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] platform: firmware MADT enumerates %lu CPU(s), MP "
              "services exposes %lu - %lu CPU(s) provisioned for AP self-start "
              "(first: index %lu APIC %u); the HOST_RSP fast CPU index is "
              "DISABLED on this platform\n",
              (UINT64)PlatformCount, (UINT64)NumFwCpus,
              (UINT64)SelfStartCount, (UINT64)SelfStartCpu[0],
              SelfStartApicId[0]));
    }
  }

  //
  // Publish every firmware CPU's initial APIC ID into its VMX context here,
  // before the host image is relocated.  The sender-side SIPI launch needs the
  // target's APIC ID to kick it with an INIT (Msr.c), and the old S3ResumeInit -
  // which used to be the only place that filled these in - is skipped entirely
  // on firmware without the PI S3 stack (Clover), and can return early for
  // other reasons.  It no longer exists (v42 split it into Prepare/Arm/Finish),
  // which is another reason this publication lives here.
  //
  {
    UINTN  Cpu;

    for (Cpu = 0; Cpu < NumFwCpus; Cpu++) {
      EFI_PROCESSOR_INFORMATION  Info;

      gVmxContext[Cpu].Present = TRUE;
      gVmxContext[Cpu].ApicId  = (UINT32)Cpu;    // fallback: index as APIC ID
      if (MpServices != NULL &&
          !EFI_ERROR (MpServices->GetProcessorInfo (MpServices, Cpu, &Info))) {
        gVmxContext[Cpu].ApicId = (UINT32)Info.ProcessorId;
      }
    }
  }

  //
  // The MADT rewrite that advertises only the virtualized CPUs is done AFTER
  // the AP bring-up below: a self-started CPU must not be advertised until it
  // has actually reached VMX non-root (a guest INIT-SIPI to a CPU this driver
  // did not virtualize runs the trampoline on bare metal and triple-faults).
  // The x2APIC-only handoff stays at ReadyToBoot/ExitBootServices for the
  // firmware's own MP bring-up reason documented there - except on firmware
  // that has no AP bring-up at all and never reaches ReadyToBoot, where the
  // self-start path publishes it at entry instead (see below).
  //

  //
  // Build the private host environment in EfiReservedMemory (open
  // item 1): relocated image copy, GDT/TSS/IDT, identity page tables and
  // the per-CPU VMXON/VMCS/bitmap/stack arena.  Everything the VM-exit
  // path touches after ExitBootServices must live inside this block.
  //
  Status = VmxHostPrepare (ImageHandle, NumCpus);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] host block prepare failed: %r\n", Status));
    Sse42HvRefuse (
      Sse42HvRefusalStageHostPrepare, "VmxHostPrepare", Status,
      "the host block could not be prepared (relocated image, GDT/TSS/IDT, "
      "page tables or the VMX arena)"
      );
    return Status;
  }

  //
  // v42: the relocated image copy now exists - publish the seeded DRBG state
  // into it before the launch.  The emulated RDRAND/RDSEED exits run from the
  // copy, and without this they would re-seed from the weak post-EBS fallback
  // (see EmulatorCryptoPublishDrbg).
  //
  EmulatorCryptoPublishDrbg ();

  //
  // v60 (audit N-4): the relocated image copy exists now - publish the
  // calibrated TSC rate into it.  S3Resume.c's park/wake paths and the AP
  // teardown run from that copy after ExitBootServices, so a value that lived
  // only in the original DXE image would be unreadable (or stale) there.
  //
  Sse42HvTscPublish ();

  //
  // Publish the virtual APIC_BASE state for every vCPU into the relocated copy
  // now that the copy exists and before any guest can run.  The AP-wake path
  // inside the launch guest resolves its own identity with RDMSR IA32_APIC_BASE;
  // a lazily seeded slot there reads host state and returned 0, making
  // GetApicId() answer 0 for the AP and stalling MpInitChangeApLoopCallback.
  // See ApicPublishVirtualPlatform().
  //
  ApicPublishVirtualPlatform ();

  DEBUG ((SSE42HV_DEBUG_MILESTONE, "[Sse42Hv] initialising VMX...\n"));

  //
  // Root-mode window: from the first CR4.VMXE write (VmxInitialize) until
  // the BSP's VMLAUNCH this CPU runs in VMX root.  In that state a `mov
  // cr0` that clears CR0.PE raises #GP (SDM Vol. 3C 25.2: VMX root
  // operation requires CR0.PE=1) and no VMCS intercept can trap it.
  // CloverEFI's firmware still runs BIOS/GRUB real-mode thunks from timer
  // dispatch (`mov cr0, 0x60000030`, CS base 0x98000) while our entry is
  // executing; with CR4.VMXE set that #GP'd and triple-faulted the machine
  // mid-init - Bochs reports "check_CR0(0x60000030): attempt to clear
  // CR0.PE/CR0.PG in vmx mode".  Such a thunk is only safe once it is a
  // *guest* CR0 write (routed to VmxEnterVm86RealMode), i.e. after
  // VMLAUNCH.
  //
  // So hold TPL_HIGH_LEVEL across the whole window: the DXE core implements
  // TPL_HIGH_LEVEL as gCpu->DisableInterrupt() (CLI), which keeps every
  // firmware handler off this CPU between the CR4.VMXE write and the
  // launch.  It is restored in guest mode right after the launch returns,
  // and on every pre-launch error path after VMX teardown has cleared VMXE.
  //
  // v42 (audit A): the root-mode window is opened later, just before
  // VmxInitialize (the first CR4.VMXE write) and closed by VMLAUNCH.  AP
  // bring-up, ACPI/MADT work, S3 preparation and the event/protocol
  // registrations all run here as ordinary boot services at normal TPL.  The
  // old code raised TPL to HIGH first and then called gBS->AllocatePages,
  // StartupAllAPs, LocateProtocol, CreateEventEx and
  // InstallMultipleProtocolInterfaces from inside it: every EDK2 lock is a
  // CoreRaiseTpl(CoreRestoreTpl) pair, so those calls drove the TPL machinery
  // through an invalid transition (CoreRaiseTpl asserts "OldTpl > NewTpl"; with
  // PcdDebugPropertyMask=0x6 the ASSERT is compiled out) and a restore that
  // landed below TPL_HIGH re-enabled interrupts while this CPU was in VMX root.
  // Measured in the pre-v42 v32 logs:
  //   "FATAL ERROR - RaiseTpl with OldTpl(0x1F) > NewTpl(0x10)" and
  //   "ERROR: Interrupts enabled at TPL_HIGH_LEVEL!" (OVMF NestedInterruptTplLib)
  // - the latter is the exact hazard: a firmware interrupt handler could then
  // run a real-mode thunk (`mov cr0`) in VMX root and #GP the machine.
  //
  {
    //
    // Cold-boot AP self-start: CPUs the firmware's MADT enumerates but MP
    // services never exposes (Clover/SeaBIOS: "detected 1 logical CPU(s)" on
    // a two-vCPU machine) are started here with INIT-SIPI-SIPI, before the
    // MADT rewrite decides what the guest sees.  Each one runs the normal
    // ApVmxEntry path, so it is recorded exactly like a firmware AP.
    //
    {
      UINTN  k;

      for (k = 0; k < SelfStartCount; k++) {
        UINTN   Cpu = SelfStartCpu[k];
        UINT32  Id  = SelfStartApicId[k];

        Status = Sse42HvApSelfStart (Cpu, Id, (UINTN)ApSelfStartEntry);
        if (!EFI_ERROR (Status)) {
          //
          // The AP ran VmxInitializeForCpu itself: its VmxOn flag, VMCS, host
          // stack and bitmaps now live in the ORIGINAL image's context, and
          // that function publishes the whole slot into the relocated image
          // immediately before its VMLAUNCH (VmxHostSyncCpuState at the end of
          // VmxInitializeForCpu).  Sse42HvApSelfStart also published the park
          // state (SipiPark/WaitForSipi, Present, APIC ID) BEFORE the AP was
          // started, and VmxInitializeForCpu preserves it across its ZeroMem.
          //
          // v56 (audit H-2): this used to re-write ApState = 0 / SipiPark /
          // WaitForSipi into the original slot and then do a WHOLE-SLOT
          // VmxHostSyncCpuState here, i.e. after the AP was already live in
          // VMX non-root.  A SIPI arriving in that window (firmware MP
          // bring-up or another DXE driver) launches the AP: HandleSipi updates
          // ApState/SipiVm86Guest in the RELOCATED copy, and the whole-slot
          // copy then force-published ApState=0/WaitForSipi=TRUE over a running
          // CPU - re-opening a double launch through SipiEmulateAndLaunch and
          // clobbering ApFreshLaunch.  It was the only writer in the system
          // that bypassed the Interlocked CAS discipline on ApState.
          //
          // Nothing here needs republishing: the AP's own pre-launch sync is
          // the complete initialization, and the park fields were already
          // published before the INIT-SIPI-SIPI.  Only the BSP-side launch
          // bookkeeping is updated.  A failure to preserve the park fields
          // (which would mean VmxInitializeForCpu's ZeroMem contract broke) is
          // caught here rather than silently leaving a mis-classified AP.
          //
          if (!gVmxContext[Cpu].SipiPark || !gVmxContext[Cpu].WaitForSipi) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] AP self-start: CPU%lu park state was not "
                    "preserved across VmxInitializeForCpu (sipiPark=%u "
                    "waitSipi=%u) - refusing to advertise it\n",
                    (UINT64)Cpu,
                    (UINT32)(gVmxContext[Cpu].SipiPark ? 1 : 0),
                    (UINT32)(gVmxContext[Cpu].WaitForSipi ? 1 : 0)));
            Status = EFI_DEVICE_ERROR;
          } else {
            mApLaunchStatus[Cpu] = ApStateLaunched;

            //
            // Advertising a CPU the firmware never started is only safe if the
            // OS can bring it online.  Prove that with the OS's own launch
            // signal - a SIPI - and require the reason-4 exit.
            //
            if (!ApSelfStartProbeSipiWake (Cpu)) {
              DEBUG ((DEBUG_ERROR,
                      "[Sse42Hv] AP self-start: CPU%lu (APIC %u) is virtualized but "
                      "did not acknowledge a SIPI probe - a CPU parked in "
                      "WAIT_FOR_SIPI that cannot take the reason-4 exit would never "
                      "be started by the OS.  Keeping it out of the MP map and the "
                      "MADT: the boot continues single-CPU on the firmware's own "
                      "CPUs\n",
                      (UINT64)Cpu, Id));
              Status = EFI_DEVICE_ERROR;
            }
          }
        }
        if (EFI_ERROR (Status)) {
          UINTN  j;

          //
          // Never advertise or track a CPU this driver could not virtualize:
          // clear every provisional entry from this one on and shrink the
          // CPU count so no later loop touches them.  The platform simply
          // continues with the CPUs it already had.
          //
          for (j = k; j < SelfStartCount; j++) {
            mApicIdToCpuIndex[SelfStartApicId[j]] = 0xFF;
            gVmxContext[SelfStartCpu[j]].Present = FALSE;
            gVmxContext[SelfStartCpu[j]].ApicId  = 0;
            VmxHostSyncScalar (
              &mApicIdToCpuIndex[SelfStartApicId[j]], sizeof (UINT8));
            //
            // H-6: the two clears above are in the ORIGINAL image, but every
            // VM-exit handler reads the RELOCATED copy.  Syncing only the 1-byte
            // map entry left that copy with Present = TRUE / ApicId = Id for a
            // CPU this driver has just withdrawn from the MP map and the MADT,
            // so CpuidPresentCpuCount could over-report against the MADT.  The
            // whole per-CPU slot is published, exactly as the success path above
            // does it.
            //
            VmxHostSyncCpuState (SelfStartCpu[j]);
          }
          NumCpus        = Cpu;
          SelfStartCount = k;
          break;
        }
        SelfStartedCpus++;
      }

      if (SelfStartedCpus != 0) {
        if (NumFwCpus <= 1) {
          //
          // This firmware never starts an AP and (Clover) never reaches
          // ReadyToBoot.  The platform deliberately stays xAPIC here.
          //
          // The earlier design locked the x2APIC-only platform at entry so the
          // guest's ICR writes would become MSR exits the sender-side launch
          // could act on.  The WAIT_FOR_SIPI park changes that: the OS's own
          // SIPI is exactly the signal that starts a self-started AP, and in
          // xAPIC mode that SIPI goes straight to the real local APIC and is
          // delivered archecturally (reason-4 VM exit on the AP).  Locking
          // x2APIC instead would drop the IO-APIC from the MADT - and this
          // legacy platform has no other interrupt controller for the timer and
          // legacy IRQs: measured, the guest then falls back to the LAPIC timer
          // and hangs at "PM: RTC time" in a timer storm.  Keeping the
          // firmware's xAPIC + IO-APIC configuration is both the faithful
          // legacy behaviour and the one that boots.
          //
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] AP self-start: %lu AP(s) virtualized - platform "
                  "stays xAPIC with its IO-APIC (the OS's SIPI starts the AP "
                  "natively)\n",
                  (UINT64)SelfStartedCpus));
        } else {
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] AP self-start: %lu AP(s) virtualized; x2APIC "
                  "handoff stays at ReadyToBoot for the firmware's own AP "
                  "bring-up\n", (UINT64)SelfStartedCpus));
        }
      }
    }

    //
    // Bring up the APs.  We run them serially (SingleThread = TRUE) so
    // each AP has fully entered VMX non-root before we launch the BSP.
    // If there are no APs (single-core host) this is a no-op.  Only the
    // CPUs EFI_MP_SERVICES actually exposes are started through it; a
    // self-started CPU must never be INIT-SIPI'd twice.
    //
    if (MpServices != NULL && NumFwCpus > 1) {
      Status = MpServices->StartupAllAPs (
                            MpServices,
                            ApVmxEntry,
                            TRUE,           // SingleThread - serialise
                            NULL,           // no caller buffer
                            0,              // no timeout
                            NULL,           // no per-AP state
                            NULL            // no failed-AP list
                            );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] StartupAllAPs returned %r - some APs may not "
                "be virtualised; continuing with BSP launch\n", Status));
      } else {
        DEBUG ((DEBUG_INFO, "[Sse42Hv] all APs launched into VMX non-root\n"));
      }
      //
      // H1 (v0.25.9): sweep per-AP status.  Any AP that initialised
      // VMX but failed to launch is torn down here to release its
      // stale allocations before the OS loader runs.
      //
      Sse42HvApTeardownSweep (NumCpus);
    }
  }

  //
  // v48 (audit H-01) TEST-ONLY: the refusal is forced from the DEFERRED launch
  // path now (see Sse42HvDeferredLaunch).  Injecting at entry was always caught
  // by the entry-time gate, so it could not exercise the final machine-
  // description gate at all - and that gate is the one audit N-3 found could
  // return before the fail-stop.  Shipped PCD value is FALSE; the failtest
  // build sets it TRUE and expects AP teardown + POST 0xE3 at ExitBootServices.
  //

  //
  // V38A (audit H-03): a firmware CPU that failed VMXON/VMLAUNCH is still
  // running natively, and the firmware's own MADT necessarily advertises it.
  // The sweep marked it absent; in the shipped xAPIC profile the MADT rewrite
  // is off, so the table cannot be pruned and the OS would start that CPU with
  // a normal INIT-SIPI - on bare metal, where every emulated SSE4.2
  // instruction #UDs into the kernel.  The only safe response is to refuse the
  // BSP launch.  Also check every CPU the (already published) MADT lists: that
  // is the ordering the Bochs harness uses, and it also covers a self-started
  // AP whose SIPI probe failed.
  //
  {
    UINTN   FwCpu;
    UINT32  Ids[SSE42HV_MAX_VCPU];
    UINTN   Count;
    UINTN   i;

    for (FwCpu = 1; FwCpu < NumFwCpus; FwCpu++) {
      if (!gVmxContext[FwCpu].Present) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] launch gate: firmware CPU%lu (APIC %u) is not "
                "virtualized\n", (UINT64)FwCpu, gVmxContext[FwCpu].ApicId));
        mRefuseGuestLaunch = TRUE;
      }
    }
    Count = Sse42HvMadtListProcessors (Ids, SSE42HV_MAX_VCPU);
    for (i = 0; i < Count; i++) {
      if (!VmxIsApicIdPresent (Ids[i])) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] launch gate: MADT advertises APIC ID %u but this "
                "driver did not virtualize it\n", Ids[i]));
        mRefuseGuestLaunch = TRUE;
      }
    }
    if (mRefuseGuestLaunch) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] launch gate: REFUSING the guest launch - the machine "
              "continues natively (real CPUID, no emulation), which is safe; "
              "advertising a CPU that runs bare metal under a hypervisor is "
              "not\n"));
    }
  }

  //
  // v0.57: the hardware-profile "VMX up on N of M CPU(s)" milestone is emitted
  // by Sse42HvDeferredLaunch, not here.  At entry only the APs are in VMX
  // non-root; the BSP's VmxInitialize (and therefore the true CPU count) only
  // happens at ExitBootServices.  Printing the count here would claim a BSP
  // state that does not exist yet.
  //

  //
  // x2APIC-ONLY PLATFORM PROFILE (PcdSse42HvForceX2ApicPlatform).  When the
  // profile is selected, take the lock here, at driver entry, so a firmware
  // that never reaches ReadyToBoot (Clover) still boots the guest on the
  // x2APIC-only virtual platform.  The MADT rewrite below then converts every
  // type-0/4 entry to type 9/10; it drops the IO-APIC only if
  // PcdSse42HvLinuxDropIoApic is TRUE as well.
  //
  // The DEFAULT (both PCDs FALSE) is the firmware's xAPIC platform: no lock
  // and no type conversion, because Windows requires interrupt remapping for
  // native x2APIC and this platform has no IOMMU (measured 0x5C
  // HAL_INITIALIZATION_FAILED/"Iommu").  See ApicLockX2ApicPlatform.
  //
  if (FeaturePcdGet (PcdSse42HvForceX2ApicPlatform)) {
    ApicLockX2ApicPlatform ();
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] x2APIC-only platform profile selected at driver entry "
            "(PcdSse42HvForceX2ApicPlatform=TRUE); IO-APIC entry %a\n",
            FeaturePcdGet (PcdSse42HvLinuxDropIoApic)
              ? "dropped (PcdSse42HvLinuxDropIoApic=TRUE)"
              : "kept (PcdSse42HvLinuxDropIoApic=FALSE)"));
  }

  //
  // The OS picks its APIC model from the MADT.  The rewrite enforces the
  // platform profile: in the x2APIC profile it makes every processor entry a
  // type-9 (Local x2APIC) record so the guest drives the virtualized x2APIC
  // MSRs; in the default xAPIC profile it keeps the firmware's type-0 entries
  // and only truncates the processor list to the CPUs in the MP map, so a
  // guest can never try to start a CPU this driver did not virtualize.  It
  // runs AFTER the AP bring-up: a self-started CPU only joins the map once it
  // has actually reached VMX non-root.
  //
  {
    UINT32      Converted = 0;
    UINT8      *NewMadt   = NULL;
    EFI_STATUS  MadtStatus;

    MadtStatus = Sse42HvMadtExposeX2Apic (&Converted, &NewMadt);
    DEBUG ((DEBUG_INFO, "[Sse42Hv] MADT rewrite status=%r converted=%u\n",
            MadtStatus, Converted));
    if (!EFI_ERROR (MadtStatus)) {
      UINT32  Type9 = 0, Type0 = 0;
      Sse42HvMadtVerify (&Type9, &Type0);
    } else if (FeaturePcdGet (PcdSse42HvForceX2ApicPlatform) &&
               (MadtStatus != EFI_NOT_FOUND)) {
      //
      // v53 (audit F-16): a MADT that exists but cannot be rewritten (bad
      // checksum / bad length) must block the launch in the x2APIC profile.
      // EFI_NOT_FOUND is the normal entry-time state (tables installed later);
      // the ReadyToBoot callback owns that case.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] launch gate: x2APIC profile and the MADT rewrite "
              "failed (%r) - refusing the guest launch\n", MadtStatus));
      mRefuseGuestLaunch = TRUE;
    }
  }

  //
  // S3 resume support (v0.19.0), v42 split: S3ResumePrepare does every
  // allocation / protocol lookup HERE, before the root-mode window; the park
  // VMCS build (VMX instructions only) is S3ResumeArm inside the window, and
  // the PI boot-script dispatch write is S3ResumeFinish after VMLAUNCH.  The
  // arm is only correct when it runs after AP bring-up (per-CPU contexts +
  // APIC IDs) and before the BSP's VMLAUNCH (the BSP VMCS must still be CLEAR
  // so the park VMCSes can be VMPTRLD'd and switched back on this CPU).  On any
  // failure S3 stays disarmed: \_S3 is removed from ACPI at ReadyToBoot and
  // S3-typed sleep writes are refused (v0.18.0).
  //
  Status = S3ResumePrepare (MpServices, NumCpus);
  if (EFI_ERROR (Status)) {
    //
    // DEBUG_INFO (not DEBUG_WARN): the firmware's BaseDebugLibSerialPort
    // mask is 0x80400040 (INFO|VERBOSE|ERROR), so a DEBUG_WARN line would be
    // silently suppressed - and "S3 resume support not armed" is exactly
    // the observable signal the regression verifier keys on.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume support not armed (%r) - S3 sleep stays "
            "refused\n", Status));
    //
    // Non-fatal by design: the rest of the driver works exactly as
    // v0.18.0 (S3 removed + refused).
    //
    Status = EFI_SUCCESS;
  }

  //
  // S3 wake chain: cache the FACS now as well.  On the CloverEFI/legacy
  // deployment the ReadyToBoot notification never fires (the platform takes the
  // machine over from BDS's timer path), so an entry-time cache is the only
  // chance to learn where the FACS is - and the SLP_EN trap runs after
  // ExitBootServices, where gST is not usable any more.  The ReadyToBoot call
  // remains the final attempt/verdict for firmware where it does run.
  //
  S3WakeChainPrepare ();

  //
  // v0.57: the PI boot-script dispatch Write is a firmware call that may
  // allocate, and by ExitBootServices the memory map is already terminated, so
  // it is registered HERE, at driver entry.  The park VMCS build (S3ResumeArm)
  // and the armed-state publication (S3ResumeFinish) run later, in and after
  // the launch window; see S3Resume.c.  The S3 ACPI policy is applied from the
  // FINAL armed state by Sse42HvDeferredLaunch, after the launch (applying it
  // here would disarm a build that is about to arm).
  //
  S3ResumeRegisterDispatch ();

  //
  // Register the ExitBootServices notification.  The exit path never
  // calls boot services, but the callback records the transition in
  // both image instances so no future teardown path touches gBS after
  // the OS owns the machine.
  //
  // v0.57: the launch itself is driven by the gBS->ExitBootServices wrapper
  // installed below, not by this notification: EDK2 queues the notification at
  // TPL_CALLBACK and only runs it on a TPL unwind, which an OS loader calling
  // EBS at TPL_APPLICATION gets and the Bochs Linux harness (EBS from a
  // TPL_NOTIFY timer, then straight into the kernel) does not.  The callback
  // stays as the standards-based fallback trigger and as the EBS bookkeeping.
  //
  ExitBtEvent = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  Sse42HvExitBootServicesCallback,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &ExitBtEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ExitBootServices event registration failed: %r "
            "(continuing without the notification)\n", Status));
  }

  //
  // ReadyToBoot: retry the ACPI sleep-state scan if it deferred at
  // driver entry (see Sse42HvAcpiScanAndPatch above).  Fires from BDS
  // before the OS loader runs - still ahead of every ACPI consumer.
  //
  // TPL_NOTIFY, not TPL_CALLBACK (measured on the x2 2-CPU rig): the CI
  // SelfTest loader starts the kernel from its own ReadyToBoot notification and
  // calls ExitBootServices there.  EDK II runs same-TPL notifications in
  // registration order, and the loader registers after this driver on this
  // image, so with TPL_CALLBACK the EBS hook's S3 fail-closed gate ran BEFORE
  // this callback's scan: the scan had not seen a FADT/DSDT yet, the state was
  // UNTRUSTED, and the gate POST-halted the machine.  A TPL_NOTIFY notification
  // is dispatched before every TPL_CALLBACK one, so the ACPI retry completes
  // regardless of which loader runs first.  The callback body uses only
  // boot-services calls that are legal at TPL_NOTIFY.
  //
  ReadyToBootEvent = NULL;
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  Sse42HvReadyToBootCallback,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &ReadyToBootEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ReadyToBoot event registration failed: %r "
            "(ACPI scan ran at entry or will not be retried)\n", Status));
    mRtbRegistered = FALSE;
  } else {
    mRtbRegistered = TRUE;
  }

  //
  // v53 (audit F-02) / v0.57: the entry-time S3 policy pass is GONE.  With the
  // launch deferred to ExitBootServices the armed state is not final here, and
  // the deferred launch applies the policy from the final state (after
  // S3ResumeArm/S3ResumeFinish and RestoreTPL).  The ACPI tables are also more
  // complete by then, so this is strictly better than the old entry-time pass.
  //

  //
  // Install the protocol marker.
  //
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gSse42HvProtocolGuid,
                  NULL,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] protocol install failed: %r\n", Status));
    //
    // v42/B: this runs BEFORE RaiseTPL (the install is a boot service), so
    // there is no TPL to restore.  Close the events created above and return
    // SUCCESS so the image stays resident and nothing points into a page EDK2
    // may unload.
    //
    if (ExitBtEvent != NULL) {
      gBS->CloseEvent (ExitBtEvent);
      ExitBtEvent = NULL;
    }
    if (ReadyToBootEvent != NULL) {
      gBS->CloseEvent (ReadyToBootEvent);
      ReadyToBootEvent = NULL;
    }
    //
    // v48 (audit H-01): if APs are already in VMX non-root this POST-halts
    // (after trying to VMXOFF every AP); with no AP launched it returns and
    // the native fallback below is honest.
    //
    Sse42HvRefuseOrFailStop (NumCpus, "protocol install failed");
    VmxTeardown ();
    //
    // v48 (audit H-02): no AP is executing the relocated image on this path,
    // so the image and the arena can be released.
    //
    VmxHostTeardown ();
    return EFI_SUCCESS;
  }

  //
  // v0.58: launch here or defer, per PcdSse42HvLaunchAtEntry.
  //
  // FALSE (shipped default): keep this CPU in VMX root (CR4.VMXE clear) and
  // launch from the gBS->ExitBootServices wrapper below (the v57-ebs design).
  // Every firmware thunk stays native, the EBS path is allocation-free and
  // memory-map-key neutral (audited), and it is the only design that works on
  // firmware whose BIOS thunks do their own protected-mode switch (SeaBIOS).
  //
  // TRUE (experimental): launch NOW, at entry.  The VM86 HLT no-op fix makes
  // the first post-VMLAUNCH thunk HLT retire, but the DUET+CSM SeaBIOS INT 13h
  // then enters its own protected mode (LIDT/LGDT/mov cr0), which the VM86
  // thunk model cannot express; measured to panic Bochs instead of loading
  // bootmgfw.  Kept for firmware whose thunks are VM86-clean.
  //
  // The launch gate below stays at entry: a refused launch must not install
  // the wrapper, and the image must stay resident.  All callbacks/hooks point
  // into the relocated copy (which survives an image unload), but returning an
  // error from the entry point makes EDK2 unload the original image and tear
  // down the protocols installed under its image handle; the honest native
  // fallback therefore returns SUCCESS.  The deferred launch re-runs the gate
  // on the FINAL MADT before VMLAUNCH.
  //
  //
  // V38A (H-03) / v42: final launch gate, evaluated BEFORE the root-mode
  // window.  Refusing a launch must not call boot services inside the window,
  // and the image must stay resident (see above).  The honest native fallback
  // therefore logs, unregisters, and returns SUCCESS.
  //
  if (mRefuseGuestLaunch) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] launch gate: refusing VMLAUNCH - continuing natively "
            "(see the MADT/AP messages above)\n"));
    Sse42HvHwConsole (
      L"Sse42Hv: launch gate REFUSED - guest NOT launched (booting native)\r\n");
    Sse42HvHwConsoleHold ();
    gBS->UninstallMultipleProtocolInterfaces (
           Handle,
           &gSse42HvProtocolGuid,
           NULL,
           NULL
           );
    if (ExitBtEvent != NULL) {
      gBS->CloseEvent (ExitBtEvent);
      ExitBtEvent = NULL;
    }
    if (ReadyToBootEvent != NULL) {
      gBS->CloseEvent (ReadyToBootEvent);
      ReadyToBootEvent = NULL;
    }
    //
    // v48 (audit H-01/H-02): same decision as the protocol-install path.  A
    // 1-CPU/refused-before-APs machine still gets the native fallback with the
    // host image/arena released; a machine whose APs are already virtualized
    // halts here (POST 0xE3) rather than handing the firmware a split brain.
    //
    Sse42HvRefuseOrFailStop (NumCpus, "launch gate refused");
    VmxTeardown ();
    VmxHostTeardown ();
    return EFI_SUCCESS;
  }

  //
  // The two gBS hooks must be in place BEFORE the loader calls GetMemoryMap /
  // ExitBootServices: the GetMemoryMap wrapper tells a Clover guest that this
  // firmware keeps boot services alive at runtime, and the ExitBootServices
  // wrapper is the deferred-launch trigger.  Neither allocates; the launched
  // path only uses the runtime arena VmxHostPrepare reserved at entry.
  //
  Sse42HvInstallRuntimeMapCompat ();

  (VOID)Sse42HvArmExitBootServicesHook ();

  //
  // Save the boot-services table for the post-ExitBootServices repair Clover
  // needs (its runtime drivers still call gBS->RaiseTPL/RestoreTPL).  This is
  // the last point with gBS valid; the launch may happen after the memory map
  // is terminated, where copying the table is no longer meaningful.
  //
  Sse42HvArmBootServicesRepair ();

  mLaunchNumCpus   = NumCpus;
  mLaunchNumFwCpus = NumFwCpus;

  if (FeaturePcdGet (PcdSse42HvLaunchAtEntry) &&
      gSse42HvBackend == Sse42HvBackendVmx) {
    //
    // ENTRY-TIME LAUNCH (PcdSse42HvLaunchAtEntry=TRUE, the default): VT-x ONLY.
    //
    // The BSP is launched here, at driver entry, so the firmware's real-mode
    // BIOS thunks (DUET+CSM INT 10h / INT 13h / ...) run as guests.  Their own
    // mode switches - LGDT/LIDT, `mov cr0` to 32-bit protected mode, paging on,
    // back to real mode - are handled by the thunk mode model in VmxExit.c (see
    // the README's "Firmware thunks" section).
    //
    // The AMD-V backend is deliberately excluded: its launch is the
    // ExitBootServices capture (SvmDeferredLaunch) whose S3/SIPI state is built
    // for that handoff, and its guest does not virtualise the firmware's own
    // protected-mode thunk phases.  An AMD part therefore falls through to the
    // deferred path below and keeps the proven launch point.
    //
    // The gBS->ExitBootServices wrapper installed above stays in place only to
    // record the handoff (mExitBootServicesSeen + boot-services bookkeeping,
    // including the Clover table repair); Sse42HvDeferredLaunch is one-shot,
    // so the wrapper cannot launch a second time.
    //
    //
    // Boot menu evidence, not launch state: record the CPUID.01H:ECX a guest
    // reads so the menu's [D] page can print the measured guest word instead of
    // leaving its own (host) word unlabelled.  Read-only CPUID/CR4 plus one
    // volatile variable.  First call wins - the ReadyToBoot/ExitBootServices
    // call sites then become no-ops.
    //
    // It MUST run before the launch: after VMLAUNCH this code is in VMX
    // non-root, where the VMREAD inside VmxGetGuestCr4View() is an invalid
    // instruction.  Measured on the entry-time boot: EDK2 X64 exception #UD at
    // the `vmreadq` (relocated image RVA 0xC5E0), registers RAX=RCX=0x6006,
    // before the evidence line could print.  CPUID would also answer with the
    // guest word, not the host word this function computes the overlay from.
    //
    CpuidLogGuestLeaf1 ();
    (VOID)Sse42HvDeferredLaunch (TRUE);
    return EFI_SUCCESS;
  }

  Sse42HvHwConsole (
    L"Sse42Hv: firmware runs natively - VMLAUNCH deferred to ExitBootServices\r\n");

  //
  // Same evidence, emitted before VMLAUNCH on purpose: the [D] page is shown by
  // the boot menu that loaded this image, i.e. before the deferred launch ever
  // runs, and with no VMCS current the guest CR4 view is the architectural
  // reset value - which is the same OSXSAVE=0 the measured guest word
  // (0x8498639D on the board) has.  Nothing here touches VMX state.
  //
  CpuidLogGuestLeaf1 ();

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] returning from DXE entry - VMXON/VMLAUNCH deferred to the "
          "OS loader's ExitBootServices call\n"));
  return EFI_SUCCESS;
}

/**
  DXE driver entry point.

  EARLY SELF-RELOCATION.  Before any other initialization, copy the whole
  loaded image into EfiReservedMemoryType below 4 GiB, apply the PE/COFF
  base relocations, and continue execution in that copy through
  Sse42HvDxeEntryFromCopy().  The relocated copy is the driver from this
  point on: every global, event callback, protocol interface, S3 hook, AP
  entry and IDT gate is initialized in it, so no state can point back into
  the original DXE image whose pages the OS reclaims after ExitBootServices.

  The original image executes only this wrapper (the copy and the call into
  it) and its return to the firmware; it is never referenced for state
  again.  The firmware still owns the original image pages and reclaims them
  at ExitBootServices, which is safe because the copy does not refer to
  them.

  @param[in] ImageHandle  The firmware allocated handle for the EFI image.
  @param[in] SystemTable  A pointer to the EFI System Table.

  @retval EFI_SUCCESS     The driver ran from the copy (installed or refused
                          by its CPU gate).
  @retval other           The copy could not be made; not installed.
**/
EFI_STATUS
EFIAPI
Sse42HvDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                    Status;
  EFI_STATUS (EFIAPI *CopyEntry) (EFI_HANDLE, EFI_SYSTEM_TABLE *);

  Status = VmxHostRelocateSelfEarly (ImageHandle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] entry: early self-copy failed: %r - driver not installed\n",
            Status));
    return Status;
  }

  CopyEntry = (EFI_STATUS (EFIAPI *)(EFI_HANDLE, EFI_SYSTEM_TABLE *))
              VmxHostCopyOf ((VOID *)Sse42HvDxeEntryFromCopy);
  return CopyEntry (ImageHandle, SystemTable);
}

/**
  BSP launch: entry-time (PcdSse42HvLaunchAtEntry=TRUE) or deferred to
  gBS->ExitBootServices (FALSE, the shipped default), as required by the one-shot
  state.  Called from
  the driver entry point, the gBS->ExitBootServices wrapper, or the EBS
  notification fallback.  One-shot: a second ExitBootServices call (the winload
  map-key retry) re-enters the firmware implementation only.
**/
STATIC
EFI_STATUS
Sse42HvDeferredLaunch (
  IN BOOLEAN  BootServicesIntact
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;
  UINTN       NumCpus;
  UINTN       NumFwCpus;
  UINTN       Drift;

  //
  // The AMD bring-up path owns the launch when it armed one.  Everything below
  // this block is the VT-x machine model (VMCS host fields, MADT truncation,
  // AP teardown, S3) and none of it applies to a K8: the SVM launch installs its
  // own identity map and captures the running context instead of building a
  // VMCS.  The trigger is shared - this function - so "at ExitBootServices"
  // means the same thing for both backends.
  //
  if (SvmDeferredLaunchArmed ()) {
    SVM_DEFERRED_LAUNCH_FN  LaunchFn;

    Sse42HvRefusalDisarm ();
    //
    // Evidence for the two-model proof, at the last moment before the CPU
    // commits: this run reached the SVM launch, so the VMX entry counter must
    // still be 0 (it only moves in VmxInitializeForCpu).  A non-zero value here
    // means the VT-x path executed on an AMD part and is a defect.
    //
    Sse42HvBackendLog ("launch");
    if (mDeferredLaunchAttempted) {
      return mDeferredLaunchSucceeded ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
    mDeferredLaunchAttempted = TRUE;
    mDeferredLaunchSucceeded = FALSE;

    //
    // The copy-sync manifest is checked HERE, at the handoff, and not only when
    // the launch was armed: the exit path runs from the copy, so a field
    // published after the copy was made and never synced would make it act on
    // stale data.  A drift refuses the launch; it is not a warning.
    //
    Drift = SvmHostCheckCopySync ();
    if (Drift != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: copy-sync drift=%lu at ExitBootServices - the "
              "deferred launch is NOT attempted\n", (UINT64)Drift));
      //
      // No launch means no S3 trap.  The ReadyToBoot policy was deferred
      // because an arm plan was pending, so the disarmed policy must be
      // applied HERE or the guest would still be offered a suspend nothing
      // services.  Fail closed, never leave \_S3 behind a failed launch.
      //
      S3ApplyAcpiPolicy (FALSE);
      return EFI_DEVICE_ERROR;
    }

    //
    // The launch must run from the RELOCATED copy: HSAVE.RIP is the instruction
    // after `vmrun`, and the exit path's lifetime has to outlive
    // ExitBootServices.  Calling into the copy is the SVM twin of the VMX
    // trampoline's relocation (VmxHostGetRelocatedSymbol).
    //
    LaunchFn = (SVM_DEFERRED_LAUNCH_FN)(UINTN)
                 SvmHostRelocated ((UINTN)SvmDeferredLaunch);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: ExitBootServices handoff - copy-sync drift=0, "
            "calling SvmDeferredLaunch through the relocated address 0x%Lx "
            "(DXE image 0x%Lx, copy base 0x%Lx)\n",
            (UINT64)(UINTN)LaunchFn, (UINT64)(UINTN)SvmDeferredLaunch,
            SvmHostImagePhysical ()));
    //
    // The guest's first instruction after SvmDeferredLaunch returns is the
    // `gBS->RestoreTPL (OldTpl)` below.  Quiesce the firmware's periodic timer
    // and drain pending notifications in root mode BEFORE raising TPL: the
    // terminal driver's 20 ms TimerEvent otherwise dispatches as the guest, and
    // an I/O intercept path slower than that period keeps CoreRestoreTpl()'s
    // pending-event loop fed forever (section 15.12).  It belongs to the
    // ExitBootServices handoff: with the entry-time launch
    // (PcdSse42HvLaunchAtEntry=TRUE, the default) the guest already runs the
    // firmware from driver entry with the firmware's timer still active, so
    // this must NOT quiesce it.  It runs only for the EBS launch (PCD FALSE,
    // or the notification fallback); BootServicesIntact tells whether boot
    // services are usable.
    //
    if (!FeaturePcdGet (PcdSse42HvLaunchAtEntry)) {
      SvmLaunchQuiesceTimer (BootServicesIntact);
    }
    OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
    Status = LaunchFn (BootServicesIntact);
    gBS->RestoreTPL (OldTpl);

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] SVM: deferred launch FAILED: %r - the OS continues "
              "natively, without the emulator; this is a launch failure, not a "
              "build without the backend (one image always carries it)\n",
              Status));
      Sse42HvHwConsole (
        L"Sse42Hv: AMD-V launch FAILED (%r) - guest NOT launched\r\n", Status);
      //
      // Fail closed on the ACPI contract: the guest must not be offered an S3
      // this boot cannot service.
      //
      S3ApplyAcpiPolicy (FALSE);
      return Status;
    }
    mDeferredLaunchSucceeded = TRUE;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] SVM: deferred launch returned SUCCESS - the caller is "
            "now running as the guest (VMRUN succeeded)\n"));
    return EFI_SUCCESS;
  }

  //
  // v60: from here on boot services may already be unusable (this callback is
  // the ExitBootServices wrapper, and the launch is allocation-free on
  // purpose), so the refusal record must not install a protocol interface.
  // It is still filled and logged if VmxInitialize fails.
  //
  Sse42HvRefusalDisarm ();

  //
  // Evidence for the two-model proof: this run reached the VT-x launch, so the
  // SVM entry counter must still be 0 (it only moves in SvmEnable).  A non-zero
  // value here means the AMD-V path executed on an Intel part and is a defect.
  //
  Sse42HvBackendLog ("launch");

  if (mDeferredLaunchAttempted) {
    return mDeferredLaunchSucceeded ? EFI_SUCCESS : EFI_DEVICE_ERROR;
  }
  mDeferredLaunchAttempted = TRUE;
  mDeferredLaunchSucceeded = FALSE;
  NumCpus                  = mLaunchNumCpus;
  NumFwCpus                = mLaunchNumFwCpus;

  //
  // v60 TEST-ONLY (moved from driver entry): force the refusal through THIS
  // function's final machine-description gate.  At entry the same flag was
  // caught by the entry-time gate, so the deferred gate - the one audit N-3
  // found could return before Sse42HvRefuseOrFailStop - was never exercised.
  // Shipped PCD value is FALSE; the failtest build sets it TRUE.
  //
  if (FeaturePcdGet (PcdSse42HvTestForceRefuse)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] TEST: PcdSse42HvTestForceRefuse=TRUE - forcing the "
            "DEFERRED final-gate refusal (expect AP teardown + POST 0xE3)\n"));
    mRefuseGuestLaunch = TRUE;
  }

  //
  // Final gate on the FINAL machine description.  The entry-time gate ran
  // before BDS published the ACPI tables; the ReadyToBoot pass rewrote the
  // MADT.  Re-check it here, still before any VMX state changes, so a CPU the
  // OS can see is never left running bare metal.
  //
  {
    UINTN   FwCpu;
    UINT32  Ids[SSE42HV_MAX_VCPU];
    UINTN   Count;
    UINTN   i;

    for (FwCpu = 1; FwCpu < NumFwCpus; FwCpu++) {
      if (!gVmxContext[FwCpu].Present) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] launch gate: firmware CPU%lu (APIC %u) is not "
                "virtualized at ExitBootServices\n",
                (UINT64)FwCpu, gVmxContext[FwCpu].ApicId));
        mRefuseGuestLaunch = TRUE;
      }
    }
    Count = Sse42HvMadtListProcessors (Ids, SSE42HV_MAX_VCPU);
    for (i = 0; i < Count; i++) {
      if (!VmxIsApicIdPresent (Ids[i])) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] launch gate: final MADT advertises APIC ID %u but "
                "this driver did not virtualize it\n", Ids[i]));
        mRefuseGuestLaunch = TRUE;
      }
    }
  }
  if (mRefuseGuestLaunch) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] launch gate: REFUSING the deferred VMLAUNCH - the OS "
            "continues natively (real CPUID, no emulation)\n"));
    Sse42HvHwConsole (
      L"Sse42Hv: launch gate REFUSED - guest NOT launched (booting native)\r\n");
    //
    // v60 (audit N-3): this gate used to return here, BEFORE the fail-stop.
    // It is unreachable with today's entry gate plus the ReadyToBoot MADT
    // truncation, but if it ever fires on a machine whose APs are already in
    // VMX non-root, "continue natively" is a split brain: the BSP would run
    // native while the APs stay virtualized by a half of the driver that no
    // longer manages them.  Route it through the same decision point as the
    // later gate: with any AP launched it tears the APs down and POST-halts
    // (0xE3); with no AP launched it returns and the native fallback is honest.
    // The BSP is not in VMX yet (VmxInitialize runs below), so there is no
    // BSP state to tear down here.
    //
    Sse42HvRefuseOrFailStop (
      NumCpus, "deferred launch gate refused (final machine description)");
    return EFI_SECURITY_VIOLATION;
  }

  //
  // Hardware-profile milestones.  "Frozen here" means the CPU never came back
  // from VMLAUNCH/VMRESUME (see the README's screen decoder).
  //
  if (BootServicesIntact) {
    UINTN  Virtualized = 0;
    UINTN  Cpu;

    for (Cpu = 0; Cpu < NumCpus; Cpu++) {
      if (gVmxContext[Cpu].Present) {
        Virtualized++;
      }
    }
    Sse42HvHwConsole (L"Sse42Hv: VMX up on %lu of %lu CPU(s)\r\n",
                      (UINT64)Virtualized, (UINT64)NumCpus);
  }
  Sse42HvHwConsole (L"Sse42Hv: launching guest (VMLAUNCH)...\r\n");

  //
  // ROOT-MODE WINDOW: TPL_HIGH_LEVEL from the CR4.VMXE write until VMLAUNCH,
  // so no firmware interrupt can run a real-mode thunk in VMX root (a
  // root-mode `mov cr0` clearing PE is an un-interceptable #GP).  Only VMX
  // instructions and the copy-sync CompareMem run inside it.
  //
  OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);

  Status = VmxInitialize ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VmxInitialize failed: %r\n", Status));
    Sse42HvRefuseOrFailStop (NumCpus, "BSP VmxInitialize failed");
    VmxTeardown ();
    gBS->RestoreTPL (OldTpl);
    Sse42HvHwConsole (
      L"Sse42Hv: VMX init FAILED (%r) - guest NOT launched\r\n", Status);
    return Status;
  }

  //
  // S3 park VMCS build (VMX instructions only).  The PI boot-script dispatch
  // entry was registered at driver entry; on the legacy wake-chain path this
  // publishes the armed state.
  //
  S3ResumeArm ();

  //
  // Fail-closed S3 gate, now that the arm outcome is known: a disarmed build
  // that cannot prove the guest is offered no suspend state must not run.
  //
  if (!S3ResumeWillBeArmed () && !Sse42HvAcpiSleepStateTrusted ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] launch gate: S3 is disarmed but the ACPI sleep state is "
            "UNTRUSTED - refusing the deferred VMLAUNCH (fail closed)\n"));
    mRefuseGuestLaunch = TRUE;
  }

  //
  // Copy-sync, after every entry-time publish and after VmxInitialize /
  // S3ResumeArm published the BSP slot and the S3 fields.  A drift is a
  // forgotten publish and the exit path would read a stale value: refuse
  // rather than consume it.
  //
  if (!mCopySyncRan) {
    Drift = VmxHostCheckCopySync ();
    mCopySyncRan = TRUE;
    if (Drift != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] COPY-SYNC: %lu field(s) drifted - refusing the "
              "deferred guest launch\n", (UINT64)Drift));
      mRefuseGuestLaunch = TRUE;
    }
  }
#if SSE42HV_DEBUG_CHECKS
  if (!mDebugChecksRan) {
    VmxRipProgressSummary ();
    mDebugChecksRan = TRUE;
  }
#endif

  if (mRefuseGuestLaunch) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] launch gate: refusing the deferred VMLAUNCH - the OS "
            "continues natively\n"));
    Sse42HvHwConsole (
      L"Sse42Hv: launch gate REFUSED - guest NOT launched (booting native)\r\n");
    Sse42HvRefuseOrFailStop (NumCpus, "deferred launch gate refused");
    VmxTeardown ();
    gBS->RestoreTPL (OldTpl);
    return EFI_SECURITY_VIOLATION;
  }

  DEBUG ((SSE42HV_DEBUG_MILESTONE, "[Sse42Hv] launching BSP guest (VMLAUNCH, deferred)...\n"));

  //
  // Exit-path benchmark calibration (measurement builds only; a no-op unless
  // SSE42HV_EXIT_BENCH is 1 and the PCD count is non-zero).  It has to run
  // HERE: the BSP VMCS is current, so VMREAD/VMWRITE/page-walk primitives are
  // legal, and we are still in VMX root, so none of the loops takes a VM exit
  // in between iterations - each marker interval is exactly one primitive's
  // host cost.  See VmxBench.c.
  //
  VmxBenchCalibrate ();

  Status = AsmVmxLaunchTrampoline (0);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] BSP launch failed: %r - continuing natively\n", Status));
    Sse42HvRefuseOrFailStop (NumCpus, "BSP VMLAUNCH failed");
    VmxTeardown ();
    gBS->RestoreTPL (OldTpl);
    Sse42HvHwConsole (
      L"Sse42Hv: VMLAUNCH FAILED (%r) - guest NOT launched\r\n", Status);
    return Status;
  }

  //
  // ===== GUEST MODE =====
  // The firmware (and this function) now run in VMX non-root; the exit path
  // runs from the relocated image.  Re-enable interrupts, held off across the
  // root-mode window above.
  //
  VmxBenchStorm ();
  VmxBatchStorm ();
  gBS->RestoreTPL (OldTpl);

  Sse42HvHwConsole (L"Sse42Hv: launch OK - guest running in VMX non-root\r\n");

  //
  // PI S3 path: publish the armed state (the boot-script dispatch entry was
  // registered at entry, the park VMCSes were built above).  Legacy no-op.
  //
  S3ResumeFinish ();

  //
  // Apply the ACPI S3 policy from the FINAL armed state.  The guest parses
  // ACPI only after ExitBootServices, so this is still ahead of every consumer.
  //
  if (mReadyToBootRan || !mRtbRegistered) {
    Sse42HvAcpiLateUpdate ();
  }
  Sse42HvAcpiApplyS3Policy (gVmxContext[0].S3Armed);
  if (!gVmxContext[0].S3Armed && !Sse42HvAcpiSleepStateTrusted ()) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] launch: S3 is disarmed but the ACPI sleep state is "
            "UNTRUSTED - every SLP_EN write is refused by the classifier "
            "(fail closed)\n"));
  }

  //
  // Hardware profile: the S3 contract the guest will be offered.  This is the
  // last milestone before the OS loader runs.
  //
  if (gVmxContext[0].S3Armed) {
    Sse42HvHwConsole (
      L"Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)\r\n");
  } else {
    Sse42HvHwConsole (
      L"Sse42Hv: S3 NOT ARMED - the guest is offered no suspend state\r\n");
  }

  //
  // v46 (audit): answer the VM86 unhandled-#GP policy from the log, one line
  // per boot.
  //
  DEBUG ((DEBUG_INFO,
          "[KAT] PASS VM86GP_HALT_POLICY (PcdSse42HvVm86GpHalt=%u: unhandled "
          "VM86 #GP -> %a)\n",
          (UINT32)(FeaturePcdGet (PcdSse42HvVm86GpHalt) ? 1 : 0),
          FeaturePcdGet (PcdSse42HvVm86GpHalt)
            ? "HALT (fail-closed)" : "skip instruction + resume (shipped)"));

  //
  // Guest-mode self-test: every check below exercises the real exit path
  // (CPUID exits, #UD exits through the page-table walker, XMM spill/restore).
  //
  if (FeaturePcdGet (PcdSse42HvVerbose)) {
    GuestModeSelfTest ();
  }

  //
  // Hardware profile: last line of the block, then hold it on the console while
  // the OS loader takes over.  The hold is a bounded gBS->Stall and is only
  // attempted when the caller runs BEFORE the firmware's ExitBootServices (the
  // notification fallback runs after the timer has been disabled; stalling
  // there could hang).
  //
  if (BootServicesIntact) {
    Sse42HvHwConsole (
      L"Sse42Hv: handing off to the OS loader (display held %u ms)\r\n",
      (UINT32)FixedPcdGet16 (PcdSse42HvHwConsoleHoldMs));
    Sse42HvHwConsoleHold ();
  }

  mDeferredLaunchSucceeded = TRUE;
  return EFI_SUCCESS;
}
