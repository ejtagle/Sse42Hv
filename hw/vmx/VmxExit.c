/** @file
  VM-exit dispatcher.

  On every VM-exit, the trampoline in VmxExitAsm.S spills the guest GPR
  and XMM state into gGuest, fetches the 16 bytes at guest RIP, and
  calls VmxExitDispatch.  We read EXIT_REASON, dispatch on the basic
  exit reason, and either resume the guest or halt.

  In the SSE4.2 hypervisor the only exit we actually expect is
  EXIT_REASON_EXCEPTION_NMI with vector 6 (#UD).  We also tolerate a
  small set of benign exits (HLT, MWAIT, external interrupt) so a
  stray one does not bring the system down.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/SynchronizationLib.h>
#include <Register/Intel/Msr.h>
#include "VmxExit.h"
#include "Emulator.h"
#include "GuestMemory.h"
#include "Internal.h"
#include "Msr.h"
#include "Sipi.h"
#include "Apic.h"
#include "Sse42HvPanic.h"

//
// v48 (audit H-01): the AP teardown path restores the pre-VMX RFLAGS; the
// helper is emitted by VmxAsm_ms.S / VmxAsm_sysv.S and declared in Vmx.c only.
//
extern VOID  AsmSetRflags (UINTN  Rflags);

//
// Nested protected mode inside a firmware thunk (PcdSse42HvThunkNestedPm).
// Forward declarations: the VM86 #GP handler (HandleVm86Privileged) and
// HandleCrAccess use these, and they are defined with the rest of the
// nested-PM code further down (next to VmxLeaveVm86RealMode, whose snapshot it
// builds on).
//
STATIC UINT32  mThunkPmExitTrace;   // bounded nested-PM exit trace (bring-up)

STATIC
VOID
VmxThunkRejectLoud (
  IN UINTN         CpuIndex,
  IN CONST CHAR8  *Why,
  IN UINT64        Rip,
  IN UINT64        RequestedCr0
  );

STATIC
EFI_STATUS
VmxEnterThunkPm (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  );

STATIC
EFI_STATUS
VmxReenterThunkVm86 (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  );

STATIC
VOID
VmxThunkReturnToCaller (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  );

//
// S3 PI 16-bit FACS transfer: the RING-0 REAL-MODE VIEW.
//
// Forward declarations: HandleException and HandleCrAccess use these, and they
// are defined with the rest of the S3 wake-guest code further down (next to
// VmxEnterWakeVm86 / VmxLeaveWakeGuest, whose state machine they extend).
//
STATIC
EFI_STATUS
VmxEnterWakeReal (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  );

STATIC
EFI_STATUS
VmxEnterWakeVm86Vector (
  IN UINTN   CpuIndex,
  IN UINT32  CsSelector,
  IN UINT32  CsOffset,
  IN BOOLEAN FromRing0View
  );

STATIC
BOOLEAN
VmxWakeRealModeGp (
  VOID
  );

//
// External-interrupt vector histogram (PcdSse42HvApicTrace).  On this platform
// an external interrupt is the only way a device or the LAPIC timer reaches the
// guest, so this histogram is what proves whether the timer interrupt is being
// delivered at all - and, next to the x2APIC EOI count, whether the guest is
// acknowledging the vectors it receives.
//
STATIC UINT32  mExtIntVector[256];
STATIC UINT32  mExtIntInvalid;

//
// Guest RIP that was interrupted by an external interrupt, and how often.  A
// guest that livelocks is standing still at one address while the timer keeps
// interrupting it, so the hottest interrupted RIP *is* the stuck loop.
//
#define EXT_RIP_SLOTS  8

STATIC UINT64  mExtRip[EXT_RIP_SLOTS];
STATIC UINT32  mExtRipCount[EXT_RIP_SLOTS];
STATIC UINT32  mExtRipNext;

//
// Forward declaration.  S3Resume.c provides the armed-S3 teardown
// (park APs, VMXOFF the BSP, clear CR4.VMXE, then issue the real
// sleep OUT so the machine genuinely suspends).  Stubbed here as a
// separate weak linkage so the I/O handler compiles even when the
// S3 path is disabled at the PCD level.
//
// Returns TRUE when the sleep was REFUSED (the wake chain had nothing
// serviceable to publish): the caller then drops the SLP_EN write and resumes
// the guest, exactly like the disarmed path.  FALSE means "we slept" and never
// returns.
//
extern
BOOLEAN
S3PerformArmedSleep (
  IN UINT16  Pm1aPort,
  IN UINT16  SlpValue
  );

//
// 16-byte instruction stream at guest RIP, populated by the trampoline.
// Per-CPU: one buffer per logical CPU.  No longer CONST because the
// trampoline writes into the active CPU's slot.
//
// NOTE: the gLaunchRip / gLaunchRsp / gLaunchRflags globals that used
// to live here have been removed.  The captured launch state now flows
// from AsmVmxLaunchTrampoline to VmxLaunchGuestForCpu as register args
// (rsi/rdx/rcx), because the previous movabs / lea-sym(%rip) writes
// could not be relied upon to land at the right address under Bochs's
// OVMF (the PE loader's IMAGE_REL_BASED_DIR64 fixup was not being
// applied).  See VmxAsm.S and VmxLaunchGuestForCpu in Vmx.c.
//
UINT8  gInsnBytes[SSE42HV_MAX_VCPU][16];

// CR2 is not switched by VMX. Preserve the guest value per vCPU whenever
// control returns to VMX root, so host-side fault handling cannot conflate
// one processor's guest CR2 with another's.
//
// Set by whichever handler armed the VM-entry interrupt-information field for
// this exit; cleared when the exit is finalised.  Anything that does not
// inject must leave the field at 0 - a stale value is delivered as a bogus
// exception on the next VM entry (we have seen vector 0x0F, which is not an
// architectural exception, kill the machine).
//
STATIC BOOLEAN  mEntryInfoArmed[SSE42HV_MAX_VCPU];   // per CPU: one CPU must not clear another's
//
// v49 (audit 3.1/3.2): the value last armed by VmxWriteEntryInterrupt, per CPU.
// The boot KAT runs with VMX off, so VmxWrite() cannot store the VMCS field;
// this shadow is what lets the KAT prove that a failed CPUID/XSETBV emulation
// arms the *correct* fault (#UD / #GP(0)) and not a silent resume.  It is also
// the only way to observe the entry event from C, so keep it exact: the helper
// records the same value it writes to VMCS_CTRL_ENTRY_INTERRUPT_INFO.
//
STATIC UINT32   mLastEntryIntrInfo[SSE42HV_MAX_VCPU];

STATIC UINT64 mGuestCr2PerCpu[SSE42HV_MAX_VCPU];

//
// V30-C: the guest's CR8, i.e. its TPR.
//
// CR8 is NOT part of the VMCS guest-state area, and this platform has no TPR
// shadow / virtual APIC (Wolfdale, and Bochs matches it), so VM entry and exit
// do not switch it: root and non-root share one physical CR8.  The guest's own
// `mov cr8` executes natively here (CR8-load/store exiting is not armed), so
// the value read at VM-exit entry IS the guest's TPR.
//
// Any root-mode change to CR8 therefore leaks into the guest on VMRESUME.  CR8
// is an alias of the xAPIC TPR (LAPIC offset 0x80), so anything in root that
// touches either view - board firmware, a runtime driver invoked from an exit,
// a future debug path - silently changes the guest's interrupt-priority level
// for every interrupt until the guest writes CR8 again.  On a CPU without the
// TPR-shadow control there is no hardware to hide the sharing, so the exit path
// saves the guest's value at entry and restores it just before returning to the
// trampoline.
//
// HandleCrAccess keeps this shadow in step for the emulated CR8 write/read
// case, so arming CR8 exiting later cannot fight the restore.
//
STATIC UINT64 mGuestCr8[SSE42HV_MAX_VCPU];

STATIC
UINT64
VmxReadCr8 (
  VOID
  )
{
  UINT64  Value;

  __asm__ __volatile__ ("mov %%cr8, %0" : "=r" (Value));
  return Value;
}

STATIC
VOID
VmxWriteCr8 (
  IN UINT64  Value
  )
{
  __asm__ __volatile__ ("mov %0, %%cr8" : : "r" (Value) : "memory");
}

/**
  v53 (audit F-15): update the CR8/TPR shadow after a path that changed the
  physical TPR behind the exit path's back.

  The dispatcher snapshots CR8 at VM-exit entry and writes that snapshot back
  immediately before VMRESUME (this CPU has no TPR shadow / virtual APIC, so
  CR8 is shared between root and non-root).  An x2APIC WRMSR to IA32_X2APIC_TPR
  (0x808) is forwarded to the real LAPIC by ApicMsrWrite(), which changes the
  physical TPR - but the snapshot still held the pre-write value, so the
  restore immediately undid the guest's TPR write.  The MSR path calls this
  with CR8 = TPR[7:4] after a successful forward.

  Called only from VMX root, on the current CPU.
**/
VOID
VmxUpdateGuestCr8Shadow (
  IN UINT64  Cr8
  )
{
  UINTN  Cpu = VmxGetCurrentCpuIndex ();

  if (Cpu < SSE42HV_MAX_VCPU) {
    mGuestCr8[Cpu] = Cr8 & 0xF;
  }
}

//
// V34 (audit 2.1 of the second audit): TPR/CR8 check for queued injection.
//
// The xAPIC delivers an interrupt to the CPU only when the vector's priority
// class (vector >> 4) is strictly greater than the processor priority (TPR =
// CR8[3:0], raised by an in-service interrupt of a higher class).  While the
// CPU runs in VMX non-root with external-interrupt exiting DISARMED (all of
// long mode since v32/A1) that decision is the LAPIC's and the TPR is honoured
// by construction.
//
// The queue only fills while external-interrupt exiting IS armed, i.e. during a
// VM86 thunk phase (VmxSetVm86InterruptArming), because ACK_INTR_ON_EXIT makes
// the CPU ACK the vector on the exit.  A vector left in the queue when the
// guest leaves the VM86 phase is later injected from the queue in long mode -
// and that injection path must apply the TPR test itself, or a vector is
// delivered at a higher priority than the IRQL the kernel believes it raised
// (ISR/IPI racing a critical region: the class of corruption that is
// low-frequency and state-dependent).
//
// The count is the instrumentation the audit asks for: it tells us from a log
// whether the situation occurs at all.
//
STATIC UINTN  mIntrBlockedByTpr;

STATIC
BOOLEAN
VmxVectorAllowedByTpr (
  IN UINT32  Info
  )
{
  UINTN  Vector = Info & 0xFF;
  UINTN  Tpr    = (UINTN)(VmxReadCr8 () & 0xF);

  //
  // Vectors below 16 are not cacheable and are never queued; treat them as
  // always deliverable so this helper cannot accidentally suppress an NMI or
  // an INIT-SIPI style event.
  //
  if (Vector < 16) {
    return TRUE;
  }
  return (BOOLEAN)((Vector >> 4) > Tpr);
}

//
// V30-F: the guest RIP/RFLAGS/RSP the trampoline read from the VMCS at exit
// entry, and a bounded counter for the write-back consistency check documented
// at the single write-back point in VmxExitDispatch.
//
STATIC UINT64 mWriteBackEntryRip[SSE42HV_MAX_VCPU];
STATIC UINT64 mWriteBackEntryRflags[SSE42HV_MAX_VCPU];
STATIC UINT64 mWriteBackEntryRsp[SSE42HV_MAX_VCPU];
STATIC UINT32 mWriteBackChecked[SSE42HV_MAX_VCPU];
STATIC UINT32 mWriteBackDirectWrites;

//
// V23-2: VM-entry-failure bookkeeping.  One retry per CPU is allowed after
// clearing a stale armed entry-interruption (a recurring VMfailValid cause),
// and the failure class/POST code is what the final halt sink reports.
//
STATIC BOOLEAN  mEntryRetryUsed[SSE42HV_MAX_VCPU];
STATIC UINT32   mEntryFailField[SSE42HV_MAX_VCPU];
STATIC UINT8    mEntryFailPost[SSE42HV_MAX_VCPU];
//
// P1.3 (v33): bounded repair budget for reason-33 failures.  Each CPU may have
// its guest state repaired and retried a few times before falling back to the
// guest-visible fault; both counters reset on the next successful resume so a
// one-off legacy transition cannot exhaust them for the rest of the boot.
//
STATIC UINT32   mEntryRepairUsed[SSE42HV_MAX_VCPU];
STATIC BOOLEAN  mGuestFaultForced[SSE42HV_MAX_VCPU];

//
// POST code the assembly halt sink (.Lhalt in VmxExitAsm.S) writes to port
// 0x80 before it disables interrupts and halts.  C sets it to the failure
// class just before returning ExitActionHalt (0xDE VM-entry failure, 0xAD
// VMRESUME failure, 0xEE generic).  The default is the generic code, so even
// the trampoline's own early failure paths leave a latchable signal on a POST
// card / POST port - the headless sink a field machine has when serial logging
// is off.  This is the only unconditional port write in the driver and it only
// executes on a path that is about to halt the CPU forever.
//
UINT8  gVmxHaltPost = 0xEE;

//
// HARDWARE PANIC PATH (2026-12-05).  A tiny always-on exit-reason ring so the
// panic screen can show the shape that led to a fault, and the one-shot test
// hook used by PcdSse42HvPanicTest to force HandleTripleFault in a private
// build.  The ring is one byte + two indexes per exit; it is not a diagnostic
// feature that can be compiled out, because the panic screen is the only
// evidence on a board with no serial port.
//
STATIC UINT8    mRecentExitReasons[SSE42HV_MAX_VCPU][SSE42HV_PANIC_LAST_EXITS];
STATIC UINT8    mRecentExitCount[SSE42HV_MAX_VCPU];
STATIC UINT8    mRecentExitNext[SSE42HV_MAX_VCPU];
STATIC BOOLEAN  mPanicTestFired;

STATIC
VOID
VmxPanicFillFromVmcs (
  IN OUT SSE42HV_PANIC_INFO  *Info,
  IN UINT32                  Path,
  IN UINT8                   PostCode,
  IN UINT32                  Reason,
  IN UINT32                  Qualification
  );

/**
  Map the POST class (and, for the generic 0xEE, the exit reason) to the panic
  screen's fatal-path name.  Kept in one place so the screen, the README and the
  POST table cannot drift apart.
**/
STATIC
UINT32
VmxPanicPathFromPost (
  IN UINT8   PostCode,
  IN UINT32  Reason
  )
{
  switch (PostCode) {
    case 0xAD:
      return Sse42HvPanicPathVmResumeFailure;
    case 0xDE:
      return Sse42HvPanicPathVmEntryGuestState;
    case 0xDF:
      return Sse42HvPanicPathVmEntryMsrLoading;
    case 0xE1:
      return Sse42HvPanicPathNoGuestState;
    case 0xE2:
      //
      // 0xE2 is used by both the root-#PF sink (reason 14, the IDT vector) and
      // the dispatcher's bad-CPU-index sink (reason 1).  The reason argument
      // distinguishes them; there is no architectural #PF VM-exit reason.
      //
      return (Reason == 14) ?
             Sse42HvPanicPathRootPf : Sse42HvPanicPathBadCpuState;
    case 0xE3:
      return Sse42HvPanicPathFailClosed;
    case 0xE4:
      return Sse42HvPanicPathS3ParkRefusal;
    case 0xE5:
      return Sse42HvPanicPathAcpiFailClose;
    case 0xE6:
    case 0xE7:
      return Sse42HvPanicPathMadtFailClose;
    case 0xEF:
      return Sse42HvPanicPathRootGp;
    default:
      break;
  }

  if (Reason == (UINT32)VmxExitReasonTripleFault) {
    return Sse42HvPanicPathTripleFault;
  }
  if (Reason == (UINT32)VmxExitReasonMachineCheck) {
    return Sse42HvPanicPathMachineCheck;
  }
  return Sse42HvPanicPathUnhandledExit;
}

/**
  Last-resort observability for a fatal halt (V23-2).

  Writes a class code to the architectural POST port 0x80 (visible on a POST
  card or a chipset's POST-code latch even when no serial console is attached)
  and emits one always-on, machine-readable line.  Called from the dispatcher's
  single halt tail, so every C-level ExitActionHalt produces exactly one of
  these regardless of which handler returned it.

  Hardware profile: also paints the panic screen before returning to the
  trampoline's halt loop.  The trailer is still reached (the trampoline calls
  Sse42HvPanicHalt), so a caller that has already painted (HandleTripleFault)
  keeps its more detailed screen - the paint is idempotent.

  @param[in] PostCode  Failure class latched on port 0x80.
  @param[in] Reason    VM-exit reason (or a synthetic class) for the line.
  @param[in] Field     Failure-field class from VmxEntryFailureField(), or 0.
**/
STATIC
VOID
VmxFatalSink (
  IN UINT8   PostCode,
  IN UINT32  Reason,
  IN UINT32  Field
  )
{
  SSE42HV_PANIC_INFO  Info;

  gVmxHaltPost = PostCode;
  IoWrite8 (0x80, PostCode);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] FATAL-HALT: code=0x%02x reason=%u field=%u (POST 0x80)\n",
          (UINT32)PostCode, Reason, Field));

  VmxPanicFillFromVmcs (
    &Info,
    VmxPanicPathFromPost (PostCode, Reason),
    PostCode,
    Reason,
    0
    );
  Info.Field = Field;
  Sse42HvPanicShow (&Info);
}

/**
  V34 (audit 2.8): VMX-root #PF sink.

  A page fault in VMX root used to land on VmxHostFatalException, which does
  `cli; outb 0xEF; hlt` - a dead vCPU (or a dead machine) that says nothing.
  Root #PFs are possible: the exit path dereferences guest memory, the VM86
  emulator reads the IVT and descriptor tables through the host map, and the
  host identity map intentionally leaves device windows unmapped/UC.  A vCPU
  that names its fault (CR2 + the interrupted RIP, on the serial line and on
  POST 0x80) is diagnosable; a silent one is not.

  Called from VmxHostPfHandler (VmxExitAsm.S), which passes CR2 and the saved
  RIP before it gives up its stack.  Never returns: the interrupted root stack
  cannot be trusted after a fault in arbitrary code, so the only safe action is
  to record and stop.

  IST slots would let this survive a stack-overflow #PF; this CPU's TSS has no
  IST entries configured (VmxHostBuildGdtAndTss leaves IST=0), so a fault caused
  by a bad RSP would fault again here.  The globals are written before the
  serial output so a second fault still leaves the names in memory.
**/
VOID
EFIAPI
VmxHostPageFaultFatal (
  IN UINT64  Cr2,
  IN UINT64  Rip
  )
{
  SSE42HV_PANIC_INFO  Info;

  gVmxHaltPost = 0xE2;
  IoWrite8 (0x80, 0xE2);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] FATAL: VMX-root #PF at rip=0x%lx cr2=0x%lx - the host "
          "identity map has no page for that address (POST 0xE2, reason 14)\n",
          Rip, Cr2));

  //
  // Hardware profile: paint the panic screen directly (this path does not go
  // through VmxFatalSink - it needs CR2/root-RIP, which the sink does not
  // receive) and then freeze.  A root #PF is exactly the case where the old
  // code was a silent `cli; hlt`.
  //
  VmxPanicFillFromVmcs (&Info, Sse42HvPanicPathRootPf, 0xE2, 14, 0);
  Info.RootRip = Rip;
  Info.Cr2     = Cr2;
  Sse42HvPanicShow (&Info);
  Sse42HvPanicHalt (0xE2);
}

//
// #K (Windows-critical): events dropped because an AP was parked in the
// WAIT_FOR_SIPI fallback (HLT + RFLAGS.IF=0).  Bounded logging.
//
STATIC UINT32 mParkedEventDrops[SSE42HV_MAX_VCPU];

//
// #K (Windows-critical): the WAIT_FOR_SIPI fallback park.
//
// On parts without the WAIT_FOR_SIPI activity state (IA32_VMX_MISC bit 8
// clear, i.e. Penryn/Wolfdale) HandleInit parks an AP in HLT with
// RFLAGS.IF=0 and the software WaitForSipi flag set.  An AP in that state is
// not executing guest code: an external interrupt or NMI that reaches it must
// NOT be injected (which would resume it at the stale RIP after HLT) and must
// not move RIP.  Instead the event is dropped and the AP is put back into the
// park state.
//
// The activity state is read from the VMCS because the processor updates the
// field on the exit that woke it - the C-side state is not authoritative.
//
STATIC
BOOLEAN
VmxApParkedInHlt (
  IN UINTN  CpuIndex
  )
{
  UINTN  Activity = 0;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  if (!gVmxContext[CpuIndex].WaitForSipi) {
    return FALSE;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity))) {
    return FALSE;
  }
  return (BOOLEAN)(Activity == GUEST_ACTIVITY_HLT);
}

//
// Is NMI exiting offered by this CPU's VMX?  The HLT SIPI park wants it, but
// some 65 nm / NetBurst parts do not implement it.  Writing a pin-based
// control bit that is not in the allowed-1 set makes the *next* VM entry fail
// with "invalid control field" - so this is checked from the capability MSR,
// never assumed, and the park degrades to "no NMI protection" instead of
// killing VM entry.
//
STATIC BOOLEAN  mNmiExitingSupportKnown;
STATIC BOOLEAN  mNmiExitingSupported;
STATIC BOOLEAN  mNmiExitingUnavailableLogged;

//
// P1.4 (v33): every park must leave the VM-entry interruption-information
// field at 0.  A park writes GUEST_ACTIVITY_STATE=HLT/WAIT_FOR_SIPI and returns
// to VMRESUME; a value armed earlier in the same exit (by an external-interrupt
// or HLT/MWAIT delivery) would then be delivered into a CPU that is supposed to
// be parked.  For HLT that wakes the AP at the stale RIP after its HLT; for
// WAIT_FOR_SIPI the VM entry itself fails (no injected event is allowed in that
// state), which is the "reason 33 -> halt that vCPU" failure mode.
//
STATIC
VOID
VmxClearEntryInterruptInfo (
  IN UINTN  CpuIndex
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
  mEntryInfoArmed[CpuIndex] = FALSE;
}

STATIC
BOOLEAN
VmxNmiExitingSupported (
  VOID
  )
{
  UINT64  Basic;
  UINT64  Msr;

  if (!mNmiExitingSupportKnown) {
    Basic = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
    Msr = ((Basic & (UINT64)(1ULL << 55)) != 0)
            ? AsmReadMsr64 (MSR_IA32_VMX_TRUE_PINBASED_CTLS)
            : AsmReadMsr64 (MSR_IA32_VMX_PINBASED_CTLS);
    mNmiExitingSupported = ((UINT32)(Msr >> 32) & PIN_NMI_EXITING) != 0;
    mNmiExitingSupportKnown = TRUE;
  }
  return mNmiExitingSupported;
}

STATIC
VOID
VmxParkApInHlt (
  IN UINTN  CpuIndex
  )
{
  UINTN  ParkRflags = 0;
  UINTN  ParkPin    = 0;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  //
  // Clear RFLAGS.IF in both the VMCS and the C shadow: the dispatcher's
  // single write-back point republishes gGuestCurrent's RFLAGS on resume, so
  // clearing only the VMCS field would be undone.
  //
  if (!EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &ParkRflags))) {
    ParkRflags &= ~(UINTN)BIT9;
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, ParkRflags);
    gGuestCurrent->OrigRflags = ParkRflags;
  }
  //
  // NMI exiting protects the park: without it an NMI would be delivered to
  // the parked guest and wake it at the stale RIP.  If the hardware does not
  // offer the control, do NOT set the bit (that would make the next VM entry
  // fail); park unprotected and say so once.
  //
  if (!VmxNmiExitingSupported ()) {
    if (!mNmiExitingUnavailableLogged) {
      mNmiExitingUnavailableLogged = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: NMI exiting unsupported (IA32_VMX_"
              "PINBASED_CTLS allowed-1 bit 3 = 0)\n", (UINT64)CpuIndex));
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI park runs WITHOUT NMI protection "
              "(degraded, VM entry stays valid)\n", (UINT64)CpuIndex));
    }
  } else if (!EFI_ERROR (VmxRead (VMCS_CTRL_PIN, &ParkPin))) {
    if ((ParkPin & PIN_NMI_EXITING) == 0) {
      (VOID)VmxWrite (VMCS_CTRL_PIN, ParkPin | PIN_NMI_EXITING);
      if (!EFI_ERROR (VmxRead (VMCS_CTRL_PIN, &ParkPin)) &&
          ((ParkPin & PIN_NMI_EXITING) == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU%lu: NMI exiting advertised but refused by "
                "hardware - the SIPI park cannot be protected from NMI\n",
                (UINT64)CpuIndex));
      }
    }
  }
  //
  // The parked AP is entered with activity state HLT and RFLAGS.IF=0.  Its
  // VMCS interruptibility field must be zero: an AP woken by an NMI can carry
  // "blocking by NMI" (bit 3) out of the event, and the SDM forbids entering a
  // guest that is not in the active state with any blocking bit set.  Bochs
  // only validates bits 0:1, so the rigs would not catch this; real silicon
  // rejects the entry (VM-entry failure, invalid guest state).
  //
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_HLT);
  //
  // P1.4: the park must not carry an armed entry-interrupt-information value
  // into the entry (see VmxClearEntryInterruptInfo).
  //
  VmxClearEntryInterruptInfo (CpuIndex);
}

STATIC
VOID
VmxReparkAp (
  IN UINTN  CpuIndex
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  VmxParkApInHlt (CpuIndex);

  mParkedEventDrops[CpuIndex]++;
  if (mParkedEventDrops[CpuIndex] <= 8) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: event while SIPI-parked in HLT - dropped and "
            "re-parked (no injection, no RIP advance; %lu dropped)\n",
            (UINT64)CpuIndex, (UINT64)mParkedEventDrops[CpuIndex]));
  }
}

//
// 5a: last root-NMI count reported per CPU.  The root IDT's vector-2 handler
// (VmxHostNmiHandler in VmxExitAsm.S) counts NMIs taken while this CPU was in
// VMX root; the dispatcher logs one line the next time that CPU exits, because
// a DEBUG() call from inside the NMI handler would not be asynchronously safe.
//
STATIC UINT64 mRootNmiReported[SSE42HV_MAX_VCPU];

//
// VM-exit interruption-information field bit layout.
//
#define VM_EXIT_INTR_VALID   BIT31
#define VM_EXIT_INTR_TYPE_EXC 0x0    // exception
#define VM_EXIT_INTR_VECTOR(Info) ((UINT8)((Info) & 0xFF))
#define VM_EXIT_INTR_ERROR_CODE_VALID BIT11
#define VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION (3u << 8)
#define VM_ENTRY_INTR_TYPE_MASK                (7u << 8)
#define VM_ENTRY_INTR_TYPE_SOFTWARE_EXCEPTION  (6u << 8)
#define VM_ENTRY_INSTR_LENGTH_MAX              15u
#define VM_ENTRY_INTR_ERROR_CODE_VALID BIT11

#define VECTOR_UD  6
#define VECTOR_NM  7
#define VECTOR_XM  19
#define VECTOR_GP  13
#define VECTOR_PF  14
#define VECTOR_DB  1

//
// Defined next to the CR-access handler; declared here because the VM86 #GP
// handler (below) restores the long-mode state when a BSP real-mode thunk sets
// CR0.PE=1 again.
//
STATIC
VOID
VmxLeaveVm86RealMode (
  IN UINTN   CpuIndex,
  IN UINT64  RequestedCr0
  );

//
// Wake-guest mode (S3 wake chain, forward continuation - design finding F4).
// Declared here because the VM86 #GP handler below and the CR-access handler
// further down both use them; defined next to VmxLeaveVm86RealMode.
//
// These are NOT the firmware-thunk transitions: no long-mode snapshot is
// restored or taken, the guest's own CS/RIP/CR0 continue forward.
//
STATIC
VOID
VmxLeaveWakeGuest (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  );

STATIC
EFI_STATUS
VmxEnterWakeVm86 (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov
  );

/**
  Logical-CPU index of the calling processor, for per-CPU arrays.

  VmxGetCurrentCpuIndex() returns SSE42HV_MAX_VCPU - an explicit out-of-range
  sentinel - when this processor's APIC ID is not in mApicIdToCpuIndex[].  The
  idiom this replaces, "VmxGetCurrentCpuIndex () % SSE42HV_MAX_VCPU", "made it
  safe" by wrapping that sentinel onto the BSP: 64 % 64 == 0.  Every masked
  access therefore read and rewrote CPU 0's VMX_CPU_CONTEXT, CR2 shadow and
  entry-interruption bookkeeping from another processor - silent corruption of
  a VMCS the caller cannot see, which is worse than the out-of-bounds access it
  was papering over.

  This accessor never wraps and never returns.  An exit taken on a CPU whose
  APIC ID is not mapped cannot be finished correctly: the per-CPU state, the
  nesting counters and the guest's own saved image all belong to some other
  processor.  Stopping that CPU is the only safe answer, and it is a hard stop
  on purpose - ExitActionHalt is only available to the handlers, while several
  of the callers below are plain helpers.  VmxExitDispatch has already refused
  to dispatch such an exit (it checks the same sentinel before anything else),
  so this is the backstop for a future caller that forgets; it costs one
  compare on a path that is already thousands of cycles long.
**/
/**
  Does a CR0 guest/host mask make the guest's own `mov cr0` paging writes trap?

  The PG=0 illusion ("shadow paging") is a state machine whose ONLY exit is the
  guest's CR0.PG=1 write: that CR-access exit installs the deferred CR3 and
  re-derives EFER.LMA.  If the VMCS guest/host mask does not own PE and PG the
  write is applied by the processor directly, no exit happens, and the guest
  continues in a state where its 32-bit code has already loaded a 64-bit CS
  while EFER.LMA is still 0 - the 2-CPU S3 wake failure (AP RIP ran off into
  BIOS-shadow data at 0xFF65; measured).

  Every launch/re-launch path must therefore install a mask for which this
  returns TRUE.  Defined as a function so the SIPI launch readback and the
  VM86_LAUNCH_MASKS KAT test exactly the rule the VMCS is judged by.

  @param[in] Mask  CR0 guest/host mask.
  @retval TRUE     PE and PG are host-owned, so a PG write produces an exit.
**/
BOOLEAN
VmxCr0MaskOwnsPaging (
  IN UINT64  Mask
  )
{
  return (BOOLEAN)((Mask & (UINT64)(CR0_PE | CR0_PG)) ==
                   (UINT64)(CR0_PE | CR0_PG));
}

/**
  Logical-CPU index of the calling processor, for per-CPU arrays.

  VmxGetCurrentCpuIndex() returns SSE42HV_MAX_VCPU - an explicit out-of-range
  sentinel - when this processor's APIC ID is not in mApicIdToCpuIndex[].  The
  idiom this replaces, "VmxGetCurrentCpuIndex () % SSE42HV_MAX_VCPU", "made it
  safe" by wrapping that sentinel onto the BSP: 64 % 64 == 0.  Every masked
  access therefore read and rewrote CPU 0's VMX_CPU_CONTEXT, CR2 shadow and
  entry-interruption bookkeeping from another processor - silent corruption of
  a VMCS the caller cannot see, which is worse than the out-of-bounds access it
  was papering over.

  This accessor never wraps and never returns.  An exit taken on a CPU whose
  APIC ID is not mapped cannot be finished correctly: the per-CPU state, the
  nesting counters and the guest's own saved image all belong to some other
  processor.  Stopping that CPU is the only safe answer, and it is a hard stop
  on purpose - ExitActionHalt is only available to the handlers, while several
  of the callers below are plain helpers.  VmxExitDispatch has already refused
  to dispatch such an exit (it checks the same sentinel before anything else),
  so this is the backstop for a future caller that forgets; it costs one
  compare on a path that is already thousands of cycles long.
**/
STATIC
UINTN
VmxExitCpuIndex (
  VOID
  )
{
  UINTN  CpuIndex = VmxGetCurrentCpuIndex ();

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    UINT32  Eax;
    UINT32  Ebx;
    UINT32  Ecx;
    UINT32  Edx;

    AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM exit on a CPU with no vCPU slot (initial APIC ID 0x%lx "
            "not in the MP map) - stopping this CPU\n",
            (UINT64)((Ebx >> 24) & 0xFF)));
    CpuDeadLoop ();
    return 0;   // unreachable; stops the compiler assuming a value
  }
  return CpuIndex;
}

/**
  Arm VM-entry interruption information together with the matching VM-entry
  instruction length, and record that this exit injected something.

  The instruction-length field is architecturally used only when the
  interruption type is 6 (software exception).  INT3 and INTO arrive as type 6:
  the exit keeps the type in the exit-interruption-information field, which is
  why the re-injection path copies its bits 10:0 into the entry field.  On a
  Penryn-class CPU there is no "software-interrupt injection with instruction
  length 0" capability, so writing 0 there makes VM entry fail (the CPU reports
  it as a VM-entry failure, exit reason 33) and the exit path's answer to that
  is a halt - i.e. the platform dies on the guest's first INT3 or INTO.  A
  kernel debugger breakpoint is enough to trigger it.

  The length to use is the exit's: the guest RIP still points at the INT3/INTO
  instruction, and the CPU needs its length to push the correct return address.
  Type 3 (hardware exception) ignores the field, so #PF/#GP/#UD injections keep
  writing 0 - but they go through here too, so the two fields can never drift
  apart again.
**/
STATIC
VOID
VmxWriteEntryInterrupt (
  IN UINT32  EntryIntrInfo
  )
{
  UINTN  InsnLen = 0;

  if ((EntryIntrInfo & VM_ENTRY_INTR_TYPE_MASK) ==
      VM_ENTRY_INTR_TYPE_SOFTWARE_EXCEPTION) {
    if (EFI_ERROR (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen)) ||
        (InsnLen == 0) || (InsnLen > VM_ENTRY_INSTR_LENGTH_MAX)) {
      //
      // Both instructions that produce type 6 are one byte long, so a missing
      // or implausible exit length still has an architectural answer.  It is
      // deliberately not 0: 0 is the value that fails VM entry here.
      //
      InsnLen = 1;
    }
  }

  VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, InsnLen);
  VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, EntryIntrInfo);
  {
    UINTN  Cpu = VmxExitCpuIndex ();

    mEntryInfoArmed[Cpu]    = TRUE;
    mLastEntryIntrInfo[Cpu] = EntryIntrInfo;
  }
}

/**
  Mark the guest RFLAGS image that an exception is being re-injected for an
  emulated instruction that did NOT complete (V32/B3).

  When the processor raises a fault, the RFLAGS image it pushes has RF
  (resume flag, bit 16) set, so the guest's #PF/#UD/#GP handler can IRET and
  re-execute the instruction without immediately re-faulting on a debug
  breakpoint or instruction-fetch watchpoint.  VM-entry interruption
  injection does not do that: it pushes the guest's RFLAGS exactly as the
  VMCS holds it, so a VMM that injects a fault must set RF itself.

  The value is written through both the shadow and the VMCS: the dispatcher's
  single write-back point copies the shadow for every non-VM86 guest, but the
  VM86 phases are deliberately exempt from that write-back and would otherwise
  deliver the fault with the stale flags.
**/
STATIC
VOID
VmxSetReinjectRf (
  VOID
  )
{
  gGuestCurrent->OrigRflags |= (UINT64)BIT16;
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
}

//
// P1.1 (v33): root-mode NMI delivery.
//
// VmxHostNmiHandler (VmxExitAsm.S) runs on the root IDT when an NMI arrives
// while the CPU is already in VMX root.  NMI_EXITING does not cover that case
// (it only turns an NMI delivered to the guest into an exit), and the old
// handler counted the event and dropped it.  Dropping one is a lost platform
// hardware-error report: Windows uses NMI for WHEA, chassis intrusion and the
// kernel debugger, and Wolfdale-era firmware routes SMM/ME/IOCHK to LINT1-NMI.
//
// The handler sets this CPU's gVmxRootNmiPending[] byte; this function injects
// the NMI through VM-entry interruption information (type 2, vector 2) at the
// end of a resume-path exit, when the guest can actually take it.  If anything
// blocks delivery the flag stays set and the next exit retries: the event is
// deferred, never dropped.
//
// Delivery is refused (kept pending) when:
//   * the guest is in VM86/real-mode emulation - the IDTR is the 4-byte-entry
//     IVT, so VM-entry event injection fails ("gate descriptor is not valid")
//     and the vector is lost; the SIPI/VM86 guests are transient and the next
//     native-mode exit delivers it;
//   * the guest is in wait-for-SIPI (activity state 3) - VM entry forbids any
//     injected event in that state;
//   * the CPU is a SIPI-parked AP (HLT park, WaitForSipi) - waking it at the
//     stale RIP after the HLT is worse than deferring; the launch delivers it;
//   * any guest-interruptibility blocking bit is set.  For an NMI only bit 3
//     (blocking by NMI) is architecturally relevant, but the Bochs CPU model
//     the rigs run also refuses bits 0:1, and all four clear within one
//     instruction boundary of an IRET anyway;
//   * this exit already armed a different entry event (the field holds one
//     event only) - entry_info_free is FALSE.
//
//
// v48 (audit H-01): AP teardown on the refusal/failure paths.
//
// AP bring-up runs before the BSP launch, so by the time any refusal or
// failure path runs, healthy APs are already in VMX non-root.  The BSP writes
// the request magic into the shared arena mailbox and wakes each launched AP
// with an INIT (or a SIPI for a WAIT_FOR_SIPI self-started AP).  The AP takes a
// VM exit into THIS code, leaves VMX operation on its own CPU, restores the
// CR0/CR4/RFLAGS it had before VmxInitializeForCpu, acknowledges in the
// mailbox and stops.  It never returns to the guest: the machine is halting,
// so the only requirement is that no AP is left running virtualized with a
// native BSP.
//
STATIC BOOLEAN
VmxApTeardownRequested (
  VOID
  )
{
  UINT64  Phys = gVmxHostBlock.ApTeardownPhys;

  return (BOOLEAN)(Phys != 0 &&
                   *(volatile UINT8 *)(UINTN)Phys == SSE42HV_AP_TEARDOWN_MAGIC);
}

STATIC
VOID
VmxApTeardownSelf (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINT64            Phys = gVmxHostBlock.ApTeardownPhys;

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] AP%lu: launch refused/failed - leaving VMX operation "
          "(VMXOFF) and stopping; the BSP will not continue natively\n",
          (UINT64)CpuIndex));

  (VOID)AsmVmxoff ();
  //
  // Same order as VmxTeardownCpu: clear CR4.VMXE before touching CR0, then
  // restore the pre-VMX flags/stack discipline for this CPU.
  //
  AsmWriteCr4 (Ctx->SavedCr4);
  AsmWriteCr0 (Ctx->SavedCr0);
  AsmSetRflags (Ctx->SavedRflags);
  Ctx->VmxOn = FALSE;

  if (Phys != 0 && CpuIndex < SSE42HV_MAX_VCPU) {
    //
    // Driver-owned: Phys is the arena-backed AP-teardown mailbox published in
    // gVmxHostBlock, never a guest value.  DIAG assert pins that.
    //
    VMX_HOST_OWNED_ASSERT (Phys, 1 + SSE42HV_MAX_VCPU);
    *(volatile UINT8 *)(UINTN)(Phys + 1 + CpuIndex) = 1;
    MemoryFence ();
  }

  //
  // Stop in VMX root with IF=0 (the VMX-root invariant).  A later INIT-SIPI
  // from firmware or the OS resets this CPU natively; nothing here resumes
  // guest code.
  //
  Ctx->VmxOn = FALSE;
  VmxFatalSink (0xE5, 3, (UINT32)CpuIndex);
  CpuDeadLoop ();
}

//
// v48 (audit H-01): consume the one-shot NMI arming and execute an AP teardown
// before any handler runs.  Both live at the dispatcher entry so the tail's
// VMRESUME path is never reached with a stale entry-information field, and a
// teardown never has to unwind through VMX operations after VMXOFF.
//
STATIC UINT32 mRootNmiDelivered;
STATIC UINT32 mRootNmiDeferred;

//
// v48 (audit F-01): the NMI is the ONE injection whose arming outlives its own
// exit - VmxDeliverPendingRootNmi() runs after the dispatcher tail and arms
// VMCS_CTRL_ENTRY_INTERRUPT_INFO for the *next* VMRESUME, while the processor
// does not clear that field after delivery.  mEntryInfoArmed alone cannot tell
// the next exit "this value is a consumed NMI, clear it" apart from "a handler
// armed an event during this exit".  Track the NMI case separately and consume
// it at the top of the next dispatch, before any handler can arm its own event.
//
STATIC BOOLEAN  mNmiEntryInfoArmed[SSE42HV_MAX_VCPU];

STATIC
BOOLEAN
VmxConsumeConsumedNmiEntryInfo (
  IN UINTN  CpuIndex
  )
{
  if ((CpuIndex >= SSE42HV_MAX_VCPU) || !mNmiEntryInfoArmed[CpuIndex]) {
    return FALSE;
  }
  mNmiEntryInfoArmed[CpuIndex] = FALSE;
  mEntryInfoArmed[CpuIndex]    = FALSE;
  return TRUE;
}

/**
  v48 (audit F-01): pure state-machine KAT for the one-shot NMI rule.

  No VMCS access: the test drives the two bookkeeping flags and the consume
  helper exactly the way the dispatcher does, then restores the flags it
  touched.  A regression here re-injects every root NMI once (a spurious WHEA
  event, or a reason-33 entry failure while the guest is NMI-blocked).

  @retval TRUE   the consume rule matches "NMI armed by the previous exit is
                 cleared at the next dispatch; a handler-armed event is not".
**/
BOOLEAN
VmxNmiOneShotSelfTest (
  VOID
  )
{
  UINTN    Cpu = 0;
  BOOLEAN  SavedArmed;
  BOOLEAN  SavedNmi;
  BOOLEAN  Ok = TRUE;

  SavedArmed = mEntryInfoArmed[Cpu];
  SavedNmi   = mNmiEntryInfoArmed[Cpu];

  // Case 1: NMI armed by the previous exit -> consumed (and the tail must
  // write the VMCS field to 0 for this exit).
  mEntryInfoArmed[Cpu]    = TRUE;
  mNmiEntryInfoArmed[Cpu] = TRUE;
  if (!VmxConsumeConsumedNmiEntryInfo (Cpu)) {
    Ok = FALSE;
  }
  if (mEntryInfoArmed[Cpu] || mNmiEntryInfoArmed[Cpu]) {
    Ok = FALSE;
  }
  // Case 2: a handler armed an event during THIS exit -> must survive.
  mEntryInfoArmed[Cpu]    = TRUE;
  mNmiEntryInfoArmed[Cpu] = FALSE;
  if (VmxConsumeConsumedNmiEntryInfo (Cpu)) {
    Ok = FALSE;
  }
  if (!mEntryInfoArmed[Cpu]) {
    Ok = FALSE;
  }

  mEntryInfoArmed[Cpu]    = SavedArmed;
  mNmiEntryInfoArmed[Cpu] = SavedNmi;
  return Ok;
}


STATIC
VOID
VmxDeliverPendingRootNmi (
  IN UINTN    CpuIndex,
  IN BOOLEAN  EntryInfoFree
  )
{
  UINTN   Interruptibility = 0;
  UINTN   Activity = 0;
  UINT32  Info;

  if ((CpuIndex >= SSE42HV_MAX_VCPU) || (gVmxRootNmiPending[CpuIndex] == 0)) {
    return;
  }

  if (!EntryInfoFree ||
      gVmxContext[CpuIndex].GuestVm86Mode ||
      gVmxContext[CpuIndex].SipiVm86Guest ||
      gVmxContext[CpuIndex].WakeVm86Phase ||
      VmxApParkedInHlt (CpuIndex) ||
      (VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity) != EFI_SUCCESS) ||
      (Activity == GUEST_ACTIVITY_WAIT_FOR_SIPI) ||
      (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) != EFI_SUCCESS) ||
      ((Interruptibility & 0xF) != 0)) {
    //
    // Deferred, not lost.  Bounded: the first few occurrences, then one line
    // per 1024 so a long-lived pending NMI stays visible without flooding.
    //
    mRootNmiDeferred++;
    if ((mRootNmiDeferred <= 8) || ((mRootNmiDeferred & 0x3FF) == 0)) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] root NMI pending on cpu%lu deferred by the guest state "
              "(entry_free=%u vm86=%u activity=%lu intr=%lx; %lu deferred)\n",
              (UINT64)CpuIndex, (UINT32)(EntryInfoFree ? 1 : 0),
              (UINT32)((gVmxContext[CpuIndex].GuestVm86Mode ||
                        gVmxContext[CpuIndex].SipiVm86Guest ||
                        gVmxContext[CpuIndex].WakeVm86Phase) ? 1 : 0),
              (UINT64)Activity, (UINT64)Interruptibility,
              (UINT64)mRootNmiDeferred));
    }
    return;
  }

  //
  // NMI: interruption type 2, vector 2.  Instruction length is irrelevant for
  // an NMI and must be 0.
  //
  Info = VM_EXIT_INTR_VALID | ((UINT32)2 << 8) | (UINT32)2;
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, Info);
  mEntryInfoArmed[CpuIndex]    = TRUE;
  //
  // v48 (audit F-01): mark this arming as the one-shot NMI so the NEXT exit's
  // dispatcher tail clears the stale field before any handler arms its own
  // event.  Without this the next VMRESUME injected the same NMI a second time.
  //
  mNmiEntryInfoArmed[CpuIndex] = TRUE;
  gVmxRootNmiPending[CpuIndex] = 0;
  mRootNmiDelivered++;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] root NMI delivered to cpu%lu (count=%lu, %lu delivered)\n",
          (UINT64)CpuIndex, gVmxRootNmiCount, (UINT64)mRootNmiDelivered));
}

//
// Deliver #GP(0) to the guest.  Used when the hypervisor refuses to execute an
// instruction it intercepted (reserved CR8 bits, non-canonical value for a
// canonical MSR).  #GP pushes an error code, and for an instruction that did
// not execute the error code is 0 (SDM Vol. 3A, "Exception 13").  Guest RIP is
// not advanced by the caller, so the fault is reported against the instruction
// itself; the dispatcher's single write-back point copies the unchanged
// OrigRip back into the VMCS.
//
EXIT_ACTION
VmxInjectGuestGp0 (
  VOID
  )
{
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          VM_ENTRY_INTR_ERROR_CODE_VALID |
                          (VECTOR_GP & 0xFF));
  VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, 0);
  return ExitActionResume;
}

/**
  v46: is a guest value for CR3 architecturally loadable?

  Native MOV CR3 raises #GP(0) only for bits reserved in CR3.  In IA-32e mode
  those are the bits above MAXPHYADDR (CPUID.80000008H:EAX[7:0]); outside
  IA-32e mode the operand is 32 bits, so a caller that truncated correctly
  cannot produce a reserved bit.  CR3[4:0] are IGNORED with PAE (SDM Vol. 3A
  Table 4-7, "Use of CR3 with PAE Paging": bits 4:0 = Ignored), NOT reserved:
  a misaligned value is not a fault and this function must not invent one.

  This exists so the CR3 write path validates the value before it reaches the
  VMCS (where it would become a reason-33 VM-entry failure and be reported at
  the RIP after the instruction) and so the boot KAT can pin the rules without
  needing ring-0.

  @param[in] Value       The CR3 value the guest instruction would load.
  @param[in] LongMode    TRUE if the instruction executes with CS.L = 1.
  @param[in] MaxPhyAddr  CPUID.80000008H:EAX[7:0], already clamped to a sane
                         range (32..52) by the caller.

  @retval TRUE   the value is loadable (no reserved bit set).
  @retval FALSE  MOV CR3 would raise #GP(0).
**/
BOOLEAN
VmxCr3ValueIsLegal (
  IN UINT64   Value,
  IN BOOLEAN  LongMode,
  IN UINT32   MaxPhyAddr
  )
{
  if (!LongMode) {
    return TRUE;
  }
  if ((MaxPhyAddr < 32u) || (MaxPhyAddr > 52u)) {
    MaxPhyAddr = 36;
  }
  return (BOOLEAN)((Value >> MaxPhyAddr) == 0);
}

/**
  v46: the DR6 value a single-step #DB leaves behind.

  Hardware sets DR6.BS when it raises the trap.  A #DB injected through the
  VM-entry interruption-information field is synthetic: the processor does not
  update DR6 for it, so the guest's debug handler would see BS=0 and could not
  tell a single-step trap from a fault.  Set BS and preserve every other
  software-visible bit (B0-B3, BD, BT) exactly as the architecture does.

  @param[in] Dr6  The current DR6 value.

  @return DR6 with BS set.
**/
UINT64
VmxDr6AfterSingleStep (
  IN UINT64  Dr6
  )
{
  return Dr6 | (UINT64)X86_DR6_BS;
}

//------------------------------------------------------------------------------
// Effective segment base for the emulated descriptor-table memory operands.
//
// A VM86 segment's base is selector << 4, and the override prefix selects which
// segment the operand is relative to.  The firmware's thunk uses "2E:" (CS) for
// its LGDT/LIDT, so assuming DS silently read the wrong address - which is how
// a garbage GDTR got installed and the thunk's final far jump died on a null
// descriptor (triple fault at RIP 0x93).
//
STATIC
BOOLEAN
Vm86SegBase (
  IN  UINT8   SegPrefix,
  OUT UINT64  *Base
  )
{
  UINTN   Selector = 0;
  UINTN   BaseVal  = 0;
  UINT32  SelField;
  UINT32  BaseField;

  switch (SegPrefix) {
    case 0x26: SelField = VMCS_GUEST_ES_SELECTOR; BaseField = VMCS_GUEST_ES_BASE; break;
    case 0x2E: SelField = VMCS_GUEST_CS_SELECTOR; BaseField = VMCS_GUEST_CS_BASE; break;
    case 0x36: SelField = VMCS_GUEST_SS_SELECTOR; BaseField = VMCS_GUEST_SS_BASE; break;
    case 0x64: SelField = VMCS_GUEST_FS_SELECTOR; BaseField = VMCS_GUEST_FS_BASE; break;
    case 0x65: SelField = VMCS_GUEST_GS_SELECTOR; BaseField = VMCS_GUEST_GS_BASE; break;
    default:   SelField = VMCS_GUEST_DS_SELECTOR; BaseField = VMCS_GUEST_DS_BASE; break;
  }
  //
  // v52 (audit C-1): do not trust the base field on its own.  VM entry
  // guarantees base == selector << 4 for a VM86 guest, and every writer in
  // this driver maintains the identity, but the raw dereferences that used
  // to consume this value assumed it.  Verify the architectural invariant
  // here and refuse the instruction if the VMCS ever disagrees: a base that
  // is not selector<<4 means the VMCS is not the state we think it is, and
  // silently using it is exactly the C-1 class.
  //
  if (EFI_ERROR (VmxRead (SelField, &Selector)) ||
      EFI_ERROR (VmxRead (BaseField, &BaseVal))) {
    return FALSE;
  }
  if ((UINT64)BaseVal != ((UINT64)(Selector & 0xFFFF) << 4)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: segment %02x base 0x%lx != selector 0x%lx << 4 - "
            "refusing the instruction\n",
            (UINT32)SegPrefix, (UINT64)BaseVal, (UINT64)(Selector & 0xFFFF)));
    return FALSE;
  }
  *Base = (UINT64)BaseVal;
  return TRUE;
}

//
// v52 (audit C-1): the VM86 linear-address window.
//
// A VM86 segment has a fixed 16-bit limit: an effective address (even one
// computed with a 0x67 address-size override) must satisfy
// EA + operand-size - 1 <= 0xFFFF, and the base is selector << 4 (checked by
// Vm86SegBase).  The largest legal linear address is therefore
// 0xFFFF0 + 0xFFFF = 0x10FFEF.
//
// Enforcing the limit is what closes the audit's "arbitrary 32-bit CPL0
// access" class: before this, `67 0F 01 05 <disp32>` could compute any
// 32-bit EA and the handler dereferenced segment_base + EA as a host
// pointer in VMX root, i.e. straight at the local APIC, the RCBA/MSI window
// or an unbacked hole.  With the limit enforced the whole address space a
// VM86 guest can reach is the 1 MiB+64 KiB legacy window.
//
// Inside that window the legacy apertures are still reachable by a *segment
// that lives there* (the VGA BIOS at 0xC0000, a VGA data segment at 0xA0000),
// which is legitimate: those segments are the guest's own code/data.  What is
// rejected is a computed access that lands in 0xA0000-0xFFFFF from a segment
// outside it - the shape a descriptor-table instruction would need to aim at
// chipset-decoded space without owning it.
//
#define VMX_VM86_MAX_EA         0xFFFFULL
#define VMX_VM86_LINEAR_END     0x110000ULL   // 0xFFFF0 + 0xFFFF + 1

STATIC UINT32 mVm86RejectCount;

/**
  Does (SegBase + Ea, Length) stay inside the architectural VM86 window and
  outside the legacy apertures unless the segment itself lives there?

  Pure function, exported for the boot KAT.

  @param[in] SegBase  Guest segment base (already validated as selector << 4).
  @param[in] Ea       Effective address (32-bit forms allowed, then bounded
                      by the 64 KiB segment limit).
  @param[in] Length   Access length in bytes (1..8).

  @retval TRUE   the access is inside the guest's legal low-memory window.
**/
BOOLEAN
Vm86GuestWindowOk (
  IN UINT64  SegBase,
  IN UINT64  Ea,
  IN UINTN   Length
  )
{
  UINT64  Start;
  UINT64  End;

  if ((Length == 0) || (Length > 8) || (Ea > VMX_VM86_MAX_EA) ||
      ((UINT64)Length > (VMX_VM86_MAX_EA + 1) - Ea)) {
    return FALSE;                     // 16-bit segment limit exceeded
  }
  Start = SegBase + Ea;
  End   = Start + Length - 1;
  if (Start > VMX_VM86_LINEAR_END || End >= VMX_VM86_LINEAR_END) {
    return FALSE;
  }
  //
  // Conventional low RAM (IVT/BDA/EBDA/trampolines) and the 0x100000-0x10FFEF
  // HMA window (segment 0xFFFF0) are plain RAM.
  //
  if (End < 0xA0000) {
    return TRUE;
  }
  if ((Start >= 0x100000) && (End < VMX_VM86_LINEAR_END)) {
    return TRUE;
  }
  //
  // VGA (0xA0000-0xBFFFF) and the option-ROM/shadow window (0xC0000-0xFFFFF):
  // accepted only when the segment the access is relative to already lives
  // there.  A segment elsewhere computing into this range is the C-1 write
  // primitive, not a legitimate firmware access.
  //
  return (BOOLEAN)((SegBase >= 0xA0000) && (SegBase < 0x100000));
}

//
// The checked guest-memory accessors for the VM86 handlers.  These are the
// v52 replacement for every raw `*(volatile ...)(linear)` dereference the
// audit's C-1 names.  They mirror Vm86StringIoMemory's proven choice: while a
// firmware thunk runs (GuestVm86Mode) the guest CR3 is the driver's 32-bit
// PAE identity PDPT, so the direct root physical accessor is exact; the SIPI
// and S3-wake VM86 guests keep their own CR3, so those go through the page
// walker (which reports failure instead of faulting).
//
STATIC
BOOLEAN
Vm86GuestRead (
  IN  UINT64  Linear,
  OUT VOID    *Buffer,
  IN  UINTN   Length
  )
{
  EFI_STATUS  Status;

  if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode &&
      gVmxHostBlock.Pdpt32Phys != 0) {
    Status = VmxHostReadGuestPhysical (NULL, Linear, Buffer, Length);
  } else {
    Status = EmulatorReadGuestMemory (Linear, Buffer, Length);
  }
  return (BOOLEAN)(Status == EFI_SUCCESS);
}

STATIC
BOOLEAN
Vm86GuestWrite (
  IN UINT64       Linear,
  IN CONST VOID  *Buffer,
  IN UINTN        Length
  )
{
  EFI_STATUS  Status;

  if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode &&
      gVmxHostBlock.Pdpt32Phys != 0) {
    Status = VmxHostWriteGuestPhysical (NULL, Linear, Buffer, Length);
  } else {
    Status = EmulatorWriteGuestMemory (Linear, Buffer, Length);
  }
  return (BOOLEAN)(Status == EFI_SUCCESS);
}

/**
  Count and report (first few per boot) a rejected VM86 guest address.  The
  caller then takes the ordinary "instruction not emulated" path, which skips
  and resumes - the shipped policy for a VM86 #GP (PcdSse42HvVm86GpHalt is
  FALSE).  Nothing here halts or faults in VMX root.
**/
STATIC
BOOLEAN
Vm86RejectAccess (
  IN UINT64  Linear,
  IN UINT64  SegBase,
  IN UINT64  Ea,
  IN UINTN   Length,
  IN BOOLEAN Write
  )
{
  mVm86RejectCount++;
  if ((mVm86RejectCount <= 8) || ((mVm86RejectCount % 256) == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: rejected %a linear=0x%lx (seg=0x%lx ea=0x%lx "
            "len=%lu) - outside the 16-bit window/aperture policy (%lu)\n",
            Write ? "write" : "read", Linear, SegBase, Ea, (UINT64)Length,
            (UINT64)mVm86RejectCount));
  }
  return FALSE;
}

STATIC
BOOLEAN
Vm86ReadSeg (
  IN  UINT64  SegBase,
  IN  UINT64  Ea,
  OUT VOID    *Buffer,
  IN  UINTN   Length
  )
{
  if (!Vm86GuestWindowOk (SegBase, Ea, Length)) {
    return Vm86RejectAccess (SegBase + Ea, SegBase, Ea, Length, FALSE);
  }
  if (!Vm86GuestRead (SegBase + Ea, Buffer, Length)) {
    //
    // A rejected/failed VM86 access takes the generic "skip and resume" path
    // (the real-mode IVT cannot deliver a #PF), so any pending emulator fault
    // recorded by the page walker must not leak into the next instruction.
    //
    EmulatorClearPendingFault ();
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: guest read failed at linear=0x%lx len=%lu\n",
            (UINT64)(SegBase + Ea), (UINT64)Length));
    return FALSE;
  }
  return TRUE;
}

STATIC
BOOLEAN
Vm86WriteSeg (
  IN UINT64       SegBase,
  IN UINT64       Ea,
  IN CONST VOID  *Buffer,
  IN UINTN        Length
  )
{
  if (!Vm86GuestWindowOk (SegBase, Ea, Length)) {
    return Vm86RejectAccess (SegBase + Ea, SegBase, Ea, Length, TRUE);
  }
  if (!Vm86GuestWrite (SegBase + Ea, Buffer, Length)) {
    EmulatorClearPendingFault ();
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: guest write failed at linear=0x%lx len=%lu\n",
            (UINT64)(SegBase + Ea), (UINT64)Length));
    return FALSE;
  }
  return TRUE;
}

/**
  Absolute (segment-independent) checked read for the few low-memory tables a
  VM86 guest addresses without a segment base (the real-mode IVT).  Only
  conventional low RAM is accepted: an absolute access has no segment window
  to justify the apertures.
**/
STATIC
BOOLEAN
Vm86ReadLinear (
  IN  UINT64  Linear,
  OUT VOID    *Buffer,
  IN  UINTN   Length
  )
{
  if ((Length == 0) || (Linear + Length < Linear) ||
      (Linear + Length > 0xA0000)) {
    return Vm86RejectAccess (Linear, 0, Linear, Length, FALSE);
  }
  if (!Vm86GuestRead (Linear, Buffer, Length)) {
    EmulatorClearPendingFault ();
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: low-memory read failed at linear=0x%lx len=%lu\n",
            (UINT64)Linear, (UINT64)Length));
    return FALSE;
  }
  return TRUE;
}

//------------------------------------------------------------------------------
// Descriptor-table operand decode for a VM86 guest (LGDT/LIDT/SGDT/SIDT).
//
//
// Op points at the ModR/M byte; Regs holds the eight architectural 32-bit GPRs
// in ModR/M register order (EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI).  Returns
// the number of operand bytes that follow the ModR/M byte, or
// VM86_DT_OPERAND_REGISTER for a register operand (mod == 3), which none of
// these instructions encodes.
//
// The 16-bit-only table this replaces was wrong for every 32-bit address-size
// (0x67) form, in particular the ones that share a ModR/M value with a 16-bit
// form and therefore decode silently instead of failing loudly:
//
//   mod=00 rm=101  ->  [disp32]        (the 16-bit table reads [di])
//   mod=00 rm=100  ->  [SIB+disp]      (reads [si])
//   mod=00 rm=110  ->  [esi]           (reads [disp16])
//
// Measured, Windows WinPE 2 vCPU (`v35wL1`): the OS SIPI trampoline executes
// `66 67 0F 01 15 0C 00 00 00` at 0x1000:0x65F - "lgdt fword ptr [0x0000000C]"
// - with DS = 0x100 (base 0x1000), so the pseudo-descriptor the guest wrote is
// at linear 0x100C.  Reading rm=101 through the 16-bit table made it [di], and
// the trampoline had just computed EDI = CS << 4 = 0x1000, so the handler read
// linear 0x2000 - zeros - and installed GDTR base 0x0 / limit 0x0.
//
// The sequence two instructions later is `mov ax, 0x20 / mov ds, ax`
// (0x1000:0x672): 0x20 is the trampoline's protected-mode data selector (GDT
// index 4), so that load is a SELECTOR load, not a real-mode segment load - the
// guest is performing the architectural real-mode -> protected-mode transition
// and it needs the GDT its own LGDT just installed.  With GDTR limit 0 the load
// #GP'd; IDTR was still the real-mode IVT (base 0, limit 0xFFFF), so the fault
// escalated and CPU1 was gone: triple fault at linear 0x1675, reported as
// `rip=0x675`.
//
#define VM86_DT_OPERAND_REGISTER  0xFFFFFFFFu

STATIC
UINTN
Vm86DecodeDtOperand (
  IN  CONST UINT8  *Op,
  IN  BOOLEAN      Addr32,
  IN  CONST UINT32 *Regs,
  OUT UINTN        *Ea
  )
{
  UINT8  ModRm = Op[0];
  UINT8  Mod   = (UINT8)(ModRm >> 6);
  UINT8  Rm    = (UINT8)(ModRm & 7);

  *Ea = 0;
  if (Mod == 3) {
    return VM86_DT_OPERAND_REGISTER;
  }

  if (!Addr32) {
    //
    // 16-bit addressing: 0=[bx+si] 1=[bx+di] 2=[bp+si] 3=[bp+di]
    //                    4=[si] 5=[di] 6=[bp] 7=[bx], with an optional 8- or
    //                    16-bit displacement; mod=00 rm=110 is [disp16].
    //
    UINT32  EaVal;
    UINTN   Len = 0;

    if (Mod == 0 && Rm == 6) {
      *Ea = (UINTN)Op[1] | ((UINTN)Op[2] << 8);
      return 2;
    }
    switch (Rm) {
      case 0:  EaVal = (Regs[3] & 0xFFFF) + (Regs[6] & 0xFFFF); break;
      case 1:  EaVal = (Regs[3] & 0xFFFF) + (Regs[7] & 0xFFFF); break;
      case 2:  EaVal = (Regs[5] & 0xFFFF) + (Regs[6] & 0xFFFF); break;
      case 3:  EaVal = (Regs[5] & 0xFFFF) + (Regs[7] & 0xFFFF); break;
      case 4:  EaVal = Regs[6] & 0xFFFF; break;
      case 5:  EaVal = Regs[7] & 0xFFFF; break;
      case 6:  EaVal = Regs[5] & 0xFFFF; break;
      default: EaVal = Regs[3] & 0xFFFF; break;
    }
    if (Mod == 1) {
      EaVal += (UINT32)(INT8)Op[1];
      Len    = 1;
    } else if (Mod == 2) {
      EaVal += (UINT32)Op[1] | ((UINT32)Op[2] << 8);
      Len    = 2;
    }
    *Ea = (UINTN)(EaVal & 0xFFFF);
    return Len;
  }

  //
  // 32-bit addressing.  Full ModR/M + SIB: a real-mode stub rarely writes SIB,
  // but decoding it costs a few lines and a wrong EA here is a silent
  // GDTR/IDTR corruption - exactly the class of defect this function exists
  // for.
  //
  {
    UINT32  EaVal;
    UINTN   Ix = 1;

    if (Rm == 4) {
      UINT8  Sib  = Op[Ix++];
      UINT8  Ss   = (UINT8)(Sib >> 6);
      UINT8  Idx  = (UINT8)((Sib >> 3) & 7);
      UINT8  Base = (UINT8)(Sib & 7);

      EaVal = (Idx == 4) ? 0 : (Regs[Idx] << Ss);
      if (Mod == 0 && Base == 5) {
        EaVal += (UINT32)Op[Ix] | ((UINT32)Op[Ix + 1] << 8) |
                 ((UINT32)Op[Ix + 2] << 16) | ((UINT32)Op[Ix + 3] << 24);
        Ix    += 4;
      } else {
        EaVal += Regs[Base];
      }
    } else if (Mod == 0 && Rm == 5) {
      EaVal = (UINT32)Op[Ix] | ((UINT32)Op[Ix + 1] << 8) |
              ((UINT32)Op[Ix + 2] << 16) | ((UINT32)Op[Ix + 3] << 24);
      Ix   += 4;
    } else {
      EaVal = Regs[Rm];
    }
    if (Mod == 1) {
      EaVal += (UINT32)(INT8)Op[Ix];
      Ix    += 1;
    } else if (Mod == 2) {
      EaVal += (UINT32)Op[Ix] | ((UINT32)Op[Ix + 1] << 8) |
               ((UINT32)Op[Ix + 2] << 16) | ((UINT32)Op[Ix + 3] << 24);
      Ix    += 4;
    }
    *Ea = (UINTN)EaVal;
    return Ix - 1;
  }
}

/**
  Fetch a descriptor-table instruction's ModR/M operand from guest memory.

  v52 (audit C-1): Vm86DecodeDtOperand is a pure decoder over bytes, but the
  handler used to hand it a raw host pointer at CS.base + RIP + 2 - a
  guest-controlled address dereferenced in VMX root.  Fetch up to the six
  bytes an operand can occupy (ModR/M + SIB + disp32) through the checked
  accessor instead, then decode the private copy.

  A form whose operand bytes extend past the 16-bit CS limit (or past what
  could be read) is reported as VM86_DT_OPERAND_REGISTER, i.e. "not a usable
  memory operand", and the caller skips the instruction.

  @param[in]  CsBase    Guest CS base (validated).
  @param[in]  OpcodeRip Guest RIP of the 0F 01 opcode (prefixes consumed).
  @param[in]  Addr32    TRUE if a 0x67 prefix selected 32-bit addressing.
  @param[in]  Regs      The eight guest GPRs in ModR/M order.
  @param[out] Ea        Decoded effective address.

  @return Operand bytes after the ModR/M byte, or VM86_DT_OPERAND_REGISTER.
**/
STATIC
UINTN
Vm86FetchDtOperand (
  IN  UINT64        CsBase,
  IN  UINT64        OpcodeRip,
  IN  BOOLEAN       Addr32,
  IN  CONST UINT32  *Regs,
  OUT UINTN         *Ea
  )
{
  UINT8  Bytes[6];
  UINTN  Have = 0;
  UINTN  Op;
  UINTN  k;

  for (k = 0; k < sizeof (Bytes); k++) {
    if (!Vm86ReadSeg (CsBase, OpcodeRip + 2 + k, &Bytes[k], 1)) {
      break;
    }
    Have++;
  }
  if (Have == 0) {
    return VM86_DT_OPERAND_REGISTER;
  }
  Op = Vm86DecodeDtOperand (Bytes, Addr32, Regs, Ea);
  if ((Op != VM86_DT_OPERAND_REGISTER) && ((1 + Op) > Have)) {
    //
    // The decoder wanted operand bytes the guest cannot legally supply at
    // this RIP (the operand crosses the 64 KiB segment limit): architecturally
    // a #GP, so refuse instead of decoding from zero-filled bytes.
    //
    return VM86_DT_OPERAND_REGISTER;
  }
  return Op;
}

//------------------------------------------------------------------------------
// VM86 event accounting.
//
// The thunk's HLT idle loop and its bulk string I/O can each produce thousands
// of lines in one boot, so every report below follows the same shape as the
// #GP-skip diagnostic: the first few in full, then one periodic line with the
// running total.
//------------------------------------------------------------------------------
#define SSE42HV_VM86_HALT_DETAILS  6
#define SSE42HV_VM86_HALT_SUMMARY  500

//
// VM86 HLT no-op policy (2026-12-06).  A VM86 HLT is privileged and arrives here
// as #GP.  Parking it in GUEST_ACTIVITY_HLT is only correct if an interrupt can
// ever be delivered to wake it.  For a VM86 guest with CR4.VME the architectural
// interrupt-enable test is RFLAGS.IF | RFLAGS.VIF (GuestCanAcceptInterruptEx):
// IF=1 implies VIF under VME.  When BOTH are clear (the CSM thunk runs with
// EFLAGS.IF=0 and SeaBIOS's INT 13h wait path has not raised VIF either), no
// maskable interrupt can retire the HLT; only SMI/NMI could, and the VM86
// emulation has neither.  Parking there is what hung the first DUET+CSM
// bootmgfw load forever (VM86: HLT at rip=0x7D6A -> halted).  Such an HLT is
// therefore retired as a no-op: the BIOS polling loop re-checks the device and
// makes forward progress.  An HLT with IF or VIF set still parks, so an OS/firmware
// idle loop with interrupts enabled keeps costing zero CPU.
//
#define SSE42HV_VM86_HLT_NOOP_DETAILS  8
#define SSE42HV_VM86_HLT_NOOP_SUMMARY  100000
#define SSE42HV_VM86_HLT_NOOP_STORM    1000000

typedef enum {
  Vm86HltNotThunk = 0,   ///< not a firmware thunk (SIPI/VM86 guest): unchanged path
  Vm86HltSkip,           ///< no interrupt can ever wake it: retire as a no-op
  Vm86HltPark,           ///< IF or VIF set: a real halt, park until an interrupt
} VM86_HLT_ACTION;

STATIC
VOID
Vm86HltPolicyLog (
  IN UINTN   CpuIndex,
  IN UINTN   Rip,
  IN UINT32  Count,
  IN UINT64  Rflags
  )
{
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VM86: HLT with IF=0/VIF=0 at rip=0x%lx -> no-op (%lu "
          "consecutive, cpu%lu, rflags=0x%lx) - a real HLT here could never be "
          "woken (no SMI/NMI injection), so the polling loop must continue\n",
          (UINT64)Rip, (UINT64)Count, (UINT64)CpuIndex, Rflags));
  if (Count == SSE42HV_VM86_HLT_NOOP_STORM) {
    //
    // Bounded, one-shot diagnosis of a genuinely stuck BIOS loop.  This is a
    // POST code only (the 0x80 port is the platform's diagnostic port and is
    // already used by the panic/hardware profile); the guest keeps running.
    //
    IoWrite8 (0x80, 0xEA);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: HLT no-op STORM (%lu consecutive) - the firmware "
            "is spinning on a device that is not completing; POST 0xEA emitted, "
            "continuing as a no-op\n", (UINT64)Count));
  }
}

/**
  Decide what a VM86 HLT must do.  Pure function (no VMCS access), so the boot
  KAT pins it without a guest.

  @param[in] Rflags         RFLAGS at the HLT (BIT9 = IF, BIT19 = VIF, BIT17 = VM).
  @param[in] GuestVm86Mode  TRUE only for a BSP firmware thunk.
  @return Vm86HltNotThunk, Vm86HltSkip or Vm86HltPark.
**/
STATIC
VM86_HLT_ACTION
Vm86HltPolicy (
  IN UINT64   Rflags,
  IN BOOLEAN  GuestVm86Mode
  )
{
  if (!GuestVm86Mode) {
    return Vm86HltNotThunk;
  }
  //
  // IF (bit 9) or VIF (bit 19): an interrupt can be delivered under VME, so the
  // HLT is a real wait.  IF=1 implies VIF, but accept either: a thunk that did
  // `sti` has VIF=1 and IF=0, and it must still park.
  //
  if ((Rflags & (UINT64)(BIT9 | BIT19)) != 0) {
    return Vm86HltPark;
  }
  return Vm86HltSkip;
}

/**
  TRUE when the skip counter should produce a bounded report line.  The first
  few no-ops are detailed, then a periodic summary, plus the one-shot storm
  threshold.  Pure, so the boot KAT pins the arithmetic.
**/
STATIC
BOOLEAN
Vm86HltSkipReportDue (
  IN UINT32  Count
  )
{
  return (BOOLEAN)((Count <= SSE42HV_VM86_HLT_NOOP_DETAILS) ||
                   ((Count % SSE42HV_VM86_HLT_NOOP_SUMMARY) == 0) ||
                   (Count == SSE42HV_VM86_HLT_NOOP_STORM));
}

STATIC UINT32  mVm86HaltCount;
STATIC UINT32  mVm86HaltWakeCount;
STATIC UINT32  mVm86IntrDeliveries;
STATIC UINT32  mGdtrLogged;
STATIC UINT32  mDtOperandLogged;
STATIC UINT32  mVm86StringIoCount;
STATIC UINT32  mVm86MsrUnhandled;
STATIC UINT32  mApCrAccessLogged;
STATIC UINT32  mCrAccessLogged;

//
// A20-clear diagnostic (bounded: first occurrence per mechanism only).
//
// Vm86SpecialPortAccess below MASKS the guest's attempts to clear A20 because
// the hypervisor's identity map, the relocated image and every guest/OS buffer
// above 1 MiB depend on it.  That masking is deliberate, but it silently
// discards a guest action that faithful gating would have to emulate (by
// aliasing the 0x100000-0x1FFFFF window in the page tables).  Log the first
// real attempt so we can tell whether that work is ever justified.
//
STATIC BOOLEAN  mA20ClearPort92Logged;
STATIC BOOLEAN  mA20ClearKbcLogged;

//------------------------------------------------------------------------------
// VM86 port forwarding.
//
// A VM86 thunk's IN/OUT instructions arrive here as #GP (VM86 checks IOPL
// before it consults an I/O bitmap), and the caller forwards the access to the
// real hardware - otherwise INT 10h/INT 13h silently do nothing and the
// firmware thunk returns garbage.  These helpers hold the parts shared by the
// single-access forms (E4-E7 / EC-EF) and the string forms (6C-6F).
//------------------------------------------------------------------------------

//
// Bytes of one REP string-I/O transfer emulated per VM exit.  A chunk limit is
// needed because the whole REP runs in host context with the guest stopped; at
// the limit the instruction is left un-retired so it continues on the next
// #GP, which also keeps any single exit's latency bounded.
//
#define SSE42HV_VM86_STRING_IO_BYTES  (16 * 1024)

/**
  Ports the hypervisor must never let a real-mode thunk touch for real.

  A20 must stay enabled while the hypervisor owns the machine: our identity
  map, the relocated image and every guest/OS buffer above 1 MiB depend on it,
  so a thunk that disables the gate (port 92 bit 1, or the keyboard
  controller's 0xD1/0xDD/0xDF commands) would alias physical addresses onto
  low memory and corrupt all of it.  The firmware thunks only ever *enable*
  A20, so reporting it as enabled and dropping the disable writes costs
  nothing and makes that failure impossible.  Port 0x92 reads report A20 on.

  @retval TRUE   the access was satisfied here; *Value holds the IN result.
  @retval FALSE  forward the access to the real hardware.
**/
STATIC
BOOLEAN
Vm86SpecialPortAccess (
  IN     UINT16   Port,
  IN     BOOLEAN  IsOut,
  IN     UINTN    Size,
  IN OUT UINT32   *Value
  )
{
  static UINT8  mKbcCmd = 0;

  (VOID)Size;

  if (Port == 0x92) {
    if (IsOut) {
      if ((*Value & 0x02) == 0) {
        if (!mA20ClearPort92Logged) {
          mA20ClearPort92Logged = TRUE;
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] VM86: guest tried to CLEAR A20 via port 0x92 "
                  "(value 0x%02x) - write masked, A20 stays on (first occurrence)\n",
                  (UINT8)*Value));
        }
      }
      IoWrite8 (0x92, (UINT8)((*Value & 0xFF) | 0x02));      // A20 forced on
    } else {
      *Value = (*Value & ~0xFFu) | 0x02;
    }
    return TRUE;
  }
  if (Port == 0x64 && IsOut) {
    mKbcCmd = (UINT8)*Value;
    if (mKbcCmd == 0xDD || mKbcCmd == 0xDF) {
      if (!mA20ClearKbcLogged) {
        mA20ClearKbcLogged = TRUE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VM86: guest tried to CLEAR A20 with KBC command "
                "0x%02x - write masked, A20 stays on (first occurrence)\n",
                mKbcCmd));
      }
      return TRUE;
    }
    if (mKbcCmd == 0xD1) {
      return TRUE;
    }
  } else if (Port == 0x60 && IsOut && mKbcCmd == 0xD1) {
    if ((*Value & 0x02) == 0) {
      if (!mA20ClearKbcLogged) {
        mA20ClearKbcLogged = TRUE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VM86: guest tried to CLEAR A20 with KBC 0xD1 "
                "output-port data 0x%02x - write masked, A20 stays on "
                "(first occurrence)\n", (UINT8)*Value));
      }
    }
    mKbcCmd = 0;
    return TRUE;
  }
  return FALSE;
}

/**
  Width-correct port read/write for the forwarding paths.

  x86 allows an unaligned OUTW/OUTL or INW/INL (the bus splits it into byte
  cycles); EDK2's IoLib deliberately asserts that the port is naturally
  aligned, and the assertion is compiled in here (PcdDebugPropertyMask has
  ASSERT_ENABLE set even in RELEASE - the batch B log carries one).  Splitting
  the access into byte transfers keeps the architectural behaviour and stays
  silent.
**/
STATIC
UINT32
VmxPortRead (
  IN UINT16  Port,
  IN UINTN   Size
  )
{
  UINT32  Value = 0;
  UINTN   i;

  if (Size == 1) {
    return (UINT32)IoRead8 (Port);
  }
  if (Size == 2 && (Port & 1) == 0) {
    return (UINT32)IoRead16 (Port);
  }
  if (Size == 4 && (Port & 3) == 0) {
    return IoRead32 (Port);
  }
  for (i = 0; i < Size; i++) {
    Value |= (UINT32)IoRead8 ((UINT16)(Port + i)) << (8 * i);
  }
  return Value;
}

STATIC
VOID
VmxPortWrite (
  IN UINT16  Port,
  IN UINTN   Size,
  IN UINT32  Value
  )
{
  UINTN  i;

  if (Size == 1) {
    IoWrite8 (Port, (UINT8)Value);
    return;
  }
  if (Size == 2 && (Port & 1) == 0) {
    IoWrite16 (Port, (UINT16)Value);
    return;
  }
  if (Size == 4 && (Port & 3) == 0) {
    IoWrite32 (Port, Value);
    return;
  }
  for (i = 0; i < Size; i++) {
    IoWrite8 ((UINT16)(Port + i), (UINT8)(Value >> (8 * i)));
  }
}

/**
  Guest-memory side of a string I/O transfer, one element at a time.

  While a thunk runs in VM86 the guest's CR3 is the identity 32-bit PAE PDPT
  that VmxEnterVm86RealMode installs and VmxPrepareGuestEntryMode re-asserts
  before every entry (a guest MOV CR3 in VM86 is not emulated, so it cannot
  change it), so a VM86 linear address is also a host physical address.  Going
  straight to the identity map is not just an optimisation: a 512-byte
  `rep insw` is 256 elements, and a four-level page walk per element would
  multiply the cost of the transfer by an order of magnitude.  If the identity
  map is ever absent the walker is still used, so the helper is correct either
  way.
**/
STATIC
BOOLEAN
Vm86StringIoMemory (
  IN     BOOLEAN  Write,
  IN     UINT64   Linear,
  IN OUT UINT32   *Value,
  IN     UINTN    Size
  )
{
  UINT8       Buf[4];
  EFI_STATUS  Status;
  UINTN       i;

  for (i = 0; i < Size; i++) {
    Buf[i] = (UINT8)(*Value >> (8 * i));
  }

  if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode &&
      gVmxHostBlock.Pdpt32Phys != 0) {
    Status = Write
               ? VmxHostWriteGuestPhysical (NULL, Linear, Buf, Size)
               : VmxHostReadGuestPhysical (NULL, Linear, Buf, Size);
  } else {
    Status = Write
               ? EmulatorWriteGuestMemory (Linear, Buf, Size)
               : EmulatorReadGuestMemory (Linear, Buf, Size);
  }
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  if (!Write) {
    *Value = 0;
    for (i = 0; i < Size; i++) {
      *Value |= (UINT32)Buf[i] << (8 * i);
    }
  }
  return TRUE;
}

/**
  String I/O in a VM86 thunk: 6C INSB, 6D INSW/INSD, 6E OUTSB, 6F OUTSW/OUTSD.

  This is on the critical path for the Clover chain: CloverEFI's disk thunk at
  CS:0x2C52 contains `26 F3 66 6F` (ES: rep outsd) and the previous batches
  skipped it (#GP, 800 times in 76 s), so every sector the BIOS tried to write
  to the ATA data port was lost.

  Honoured here:
    * 66 - dword elements for 6D/6F (6C/6E are always byte);
    * 67 - 32-bit index registers and ECX as the count (SDM: the count
      register's size follows the address size);
    * F2/F3 - REP (REPNE behaves identically for string I/O);
    * DF - the memory index steps by -size when set;
    * the OUTS source segment, from the segment-override prefix (INS always
      uses ES:DI and ignores an override);
    * DX as the (fixed) port, forwarded through the same helpers as E4-EF.

  A REP is executed in chunks of SSE42HV_VM86_STRING_IO_BYTES so a huge count
  cannot hold the CPU for an unbounded time: when the chunk limit is reached
  the count and index registers are published and RIP is deliberately NOT
  advanced, so the instruction re-faults and continues where it left off -
  exactly the continuation semantics of an interrupted REP.

  @retval TRUE   the instruction was emulated (registers/RIP written).
  @retval FALSE  the guest memory access failed; let the caller report it.
**/
/**
  v48 (audit F-03): the single predicate both I/O paths must use.

  The REP string forms used to test GuestVm86Mode alone while the single-shot
  IN/OUT path tested GuestVm86Mode || WakeGuestMode.  The S3 wake guest runs in
  VM86 with WakeGuestMode (not GuestVm86Mode) set and legitimately touches
  hardware, so `rep insw` in that guest was discarded and RIP advanced: silent
  data loss on the resume path.  Keep the rule in one place and pin all four
  flag combinations in the boot KAT.

  @retval TRUE   forward the access to real hardware.
  @retval FALSE  AP SIPI stub: discard the access (no I/O is ever needed).
**/
BOOLEAN
Vm86StringIoForwards (
  IN BOOLEAN  GuestVm86Mode,
  IN BOOLEAN  WakeGuestMode
  )
{
  return (BOOLEAN)(GuestVm86Mode || WakeGuestMode);
}

/**
  v53 (audit F-12): next guest RIP for a VM86 string-I/O instruction.

  A REP that hits the 16 KiB chunk limit is left un-retired so it re-faults and
  continues.  That continuation MUST point at the START of the instruction, not
  at the opcode byte: the handler advances its local RIP past the prefix run
  before decoding, and writing that post-prefix address back dropped the
  operand-size / address-size / segment / REP prefixes - the continuation then
  executed a different instruction.  Pure; pinned by the boot KAT.
**/
UINTN
Vm86StringIoResumeRip (
  IN UINTN  InsnRip,
  IN UINTN  PrefixLen,
  IN UINTN  Remaining
  )
{
  return (Remaining != 0) ? InsnRip : (InsnRip + PrefixLen + 1);
}

STATIC
BOOLEAN
EmulateVm86StringIo (
  IN UINT8    Opcode,
  IN UINTN    InsnRip,
  IN UINTN    OpRip,
  IN UINTN    PrefixLen,
  IN UINT8    SegPrefix,
  IN BOOLEAN  Addr32,
  IN BOOLEAN  OpSize32,
  IN BOOLEAN  Rep,
  IN UINT64   Rflags
  )
{
  UINTN    Cpu       = VmxExitCpuIndex ();
  BOOLEAN  IsOut     = (BOOLEAN)((Opcode & 0x02) != 0);
  UINTN    Size      = OpSize32 ? 4 : 2;
  UINT64   IndexMask = Addr32 ? 0xFFFFFFFFull : 0xFFFFull;
  UINT64   CountMask = Addr32 ? 0xFFFFFFFFull : 0xFFFFull;
  UINT16   Port;
  UINT64   Index;
  UINT64   Count;
  UINT64   Rcx;
  UINT64   SegBase;
  UINT64   Linear;
  UINT32   Value;
  UINTN    Terminated;
  UINTN    MaxTerms;
  BOOLEAN  Down;

  if (Opcode == 0x6C || Opcode == 0x6E) {
    Size = 1;
  }

  if (!Vm86StringIoForwards (gVmxContext[Cpu].GuestVm86Mode,
                             gVmxContext[Cpu].WakeGuestMode)) {
    //
    // Same rule as the E4-E7/EC-EF forms: an AP SIPI stub running in VM86
    // never needs I/O, so discard the access instead of forwarding it.  The
    // S3 wake guest (WakeGuestMode) MUST forward - it is the OS's resume code
    // reading the disk.  v48 (audit F-03): the old code tested
    // GuestVm86Mode alone and dropped the wake guest's REP INS/OUTS.
    //
    VmxWrite (VMCS_GUEST_RIP, Vm86StringIoResumeRip (InsnRip, PrefixLen, 0));
    return TRUE;
  }

  Count  = X86GetGpr64 (REG_RCX) & CountMask;
  if (!Rep) {
    Count = 1;                      // no REP: exactly one element, CX unused
  }
  Rcx    = X86GetGpr64 (REG_RCX);
  Index  = X86GetGpr64 (IsOut ? REG_RSI : REG_RDI) & IndexMask;
  Port   = (UINT16)(X86GetGpr64 (REG_RDX) & 0xFFFF);
  Down   = (BOOLEAN)((Rflags & BIT10) != 0);          // DF
  //
  // v52 (audit C-1): the segment base is guest-controlled state; validate it
  // (Vm86SegBase checks base == selector << 4) instead of trusting it.  INS
  // always uses ES:DI and ignores an override; OUTS uses the override segment.
  //
  if (!Vm86SegBase (IsOut ? SegPrefix : 0x26, &SegBase)) {
    return FALSE;
  }

  //
  // Report the first few forms and then one line every 500, so the log proves
  // which string-I/O instruction was executed (and how often) without printing
  // one line per 512-byte ATA sector.
  //
  // v48 (audit M-09): INFO, not ERROR.  This fires from VMX root with IF=0 and
  // a 100-character 16550 line costs ~8.7 ms; the shipped image prints only
  // DEBUG_ERROR, so a firmware disk thunk could otherwise steal a SIPI window.
  //
  mVm86StringIoCount++;
  if (mVm86StringIoCount <= 8 || (mVm86StringIoCount % 500) == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VM86: string I/O #%lu %a%a%a port=0x%x count=%lu "
            "index=0x%lx seg=0x%lx rip=0x%lx\n",
            (UINT64)mVm86StringIoCount,
            IsOut ? "OUTS" : "INS",
            (Size == 1) ? "B" : ((Size == 2) ? "W" : "D"),
            Rep ? " (rep)" : "",
            (UINT32)Port, (UINT64)Count, (UINT64)Index, (UINT64)SegBase,
            (UINT64)OpRip));
  }

  MaxTerms   = SSE42HV_VM86_STRING_IO_BYTES / Size;
  Terminated = 0;
  while (Count != 0 && Terminated < MaxTerms) {
    Linear = SegBase + Index;
    //
    // v52 (audit C-1, string-I/O form): with a 0x67 prefix the index register
    // is 32-bit, so an unchecked SegBase + Index could leave the guest's
    // 16-bit segment (architecturally a #GP) and reach arbitrary physical
    // memory below 64 GiB through the root accessor.  Apply the same window
    // predicate the descriptor-table handlers use before every element.
    //
    if (!Vm86GuestWindowOk (SegBase, Index, Size)) {
      (VOID)Vm86RejectAccess (Linear, SegBase, Index, Size, (BOOLEAN)!IsOut);
      return FALSE;
    }

    if (IsOut) {
      if (!Vm86StringIoMemory (FALSE, Linear, &Value, Size)) {
        return FALSE;
      }
      //
      // v53 (audit F-03): a VM86 string OUT that overlaps PM1_CNT must not
      // reach the chipset.  Same fail-closed rule as the single-access form:
      // refuse the element and retire the REP.
      //
      {
        UINT16  SleepValue;
        UINTN   VmCpu = VmxExitCpuIndex ();
        VMX_CPU_CONTEXT  *VmCtx = (VmCpu < SSE42HV_MAX_VCPU)
                                  ? &gVmxContext[VmCpu] : NULL;

        if ((VmCtx != NULL) &&
            Sse42HvAcpiNormalizeSleepWrite (
              Port, (UINT8)Size, Value,
              Sse42HvAcpiResolveSleepPort (VmCtx->Pm1aCntPort),
              VmCtx->Pm1bCntPort, &SleepValue)) {
          UINT32  SleepClass = Sse42HvAcpiClassifySleepWrite (
                                 SleepValue, VmCtx->S3Armed, VmCtx->S3Found,
                                 VmCtx->S3SlpTypValid, VmCtx->S3SlpTyp,
                                 VmCtx->S5SlpTypValid, VmCtx->S5SlpTyp,
                                 VmCtx->SleepTrusted);
          if (SleepClass != SSE42HV_SLEEP_NONE) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] VM86: REFUSED string OUT 0x%x to PM1_CNT port "
                    "0x%x (class=%lu) - a real-mode sleep write would suspend "
                    "outside the S3 policy\n",
                    (UINT32)SleepValue, (UINT32)Port, (UINT64)SleepClass));
            Count = 0;
            break;
          }
        }
      }
      if (!Vm86SpecialPortAccess (Port, TRUE, Size, &Value)) {
        VmxPortWrite (Port, Size, Value);
      }
    } else {
      Value = 0;
      if (!Vm86SpecialPortAccess (Port, FALSE, Size, &Value)) {
        Value = VmxPortRead (Port, Size);
      }
      if (!Vm86StringIoMemory (TRUE, Linear, &Value, Size)) {
        return FALSE;
      }
    }

    Index = (Index + (Down ? 0 - (UINT64)Size : (UINT64)Size)) & IndexMask;
    Count--;
    Terminated++;
  }

  //
  // Publish the count only for a REP form.  A plain INS/OUTS executes exactly
  // one element and does not touch the count register (SDM Vol. 2: the string
  // I/O instructions update only the index register and RFLAGS), so writing
  // the decremented value back unconditionally cleared CX on every single
  // `insb`/`outsw` - a register the guest was still using.
  //
  if (Rep) {
    X86SetGpr64 (REG_RCX, (Rcx & ~CountMask) | (Count & CountMask));
  }
  X86SetGpr64 (IsOut ? REG_RSI : REG_RDI,
               (X86GetGpr64 (IsOut ? REG_RSI : REG_RDI) & ~IndexMask) |
               (Index & IndexMask));
  #if SSE42HV_TRACE_EXITS
  DEBUG ((DEBUG_WARN,
          "[Sse42Hv] VM86: string %a%a%a port=0x%x rip=0x%lx left=%lu\n",
          IsOut ? "OUT" : "IN", (Size == 1) ? "B" : ((Size == 2) ? "W" : "D"),
          Rep ? " rep" : "", (UINT32)Port, (UINT64)OpRip, (UINT64)Count));
  #endif

  if (Count != 0) {
    //
    // Chunk limit: leave RIP at the START of the instruction (prefixes
    // included) so the continuation re-faults with the original decode.
    //
    VmxWrite (VMCS_GUEST_RIP, Vm86StringIoResumeRip (InsnRip, PrefixLen, Count));
    return TRUE;
  }

  VmxWrite (VMCS_GUEST_RIP, Vm86StringIoResumeRip (InsnRip, PrefixLen, 0));
  return TRUE;
}

//------------------------------------------------------------------------------
// Real-mode interrupt frame (VM86).
//
// The architectural push order is FLAGS, CS, then IP, so the memory image the
// handler's IRET consumes is [SP]=IP, [SP+2]=CS, [SP+4]=FLAGS.  Bochs's VME
// redirect implements exactly that (cpu/vm8086.cc: push_16(flags);
// push_16(old_CS); push_16(old_IP)), and so does this pair of helpers.  The
// values pushed are the INTERRUPTED CS:IP - the handler's IVT target is only
// loaded into CS:IP, never written to the stack.
//
// A 2026 audit read an older version of the code, which wrote the three words
// in the reverse order and pushed the IVT target as the return address, and
// concluded that "every interrupt and INT n in a BIOS thunk" could never
// return.  The frame was indeed wrong, but the two fallbacks were not on the
// working path: with CR4.VME the processor virtualises the thunk's own
// `INT n` (Bochs only redirects BX_SOFTWARE_INTERRUPT), and no external
// interrupt had ever been delivered to a VM86 guest by emulation on either rig
// (zero "delivering vector" lines in every recorded log).  Both are still
// reachable - a platform whose CR4_FIXED1 drops VME, or a timer interrupt that
// arrives while a thunk has VIF=1 - so the frame is fixed and the in-guest KAT
// now round-trips it (VM86_INT_IRET_ROUNDTRIP) instead of trusting the code.
//------------------------------------------------------------------------------

/**
  Push a real-mode interrupt frame onto a VM86 guest's 16-bit stack.

  @param[in]  SsBase    Guest linear base of SS.
  @param[in]  Sp        Stack pointer before the push (16-bit).
  @param[in]  ReturnIp  IP of the interrupted instruction's successor.
  @param[in]  ReturnCs  CS selector of the interrupted code.
  @param[in]  Flags     FLAGS image to push.
  @param[out] NewSp     Stack pointer after the push.

  @retval TRUE   the frame was written.
  @retval FALSE  the frame would wrap below offset 0, or the write failed.
**/
BOOLEAN
Vm86PushInterruptFrame (
  IN  UINT64  SsBase,
  IN  UINT16  Sp,
  IN  UINT16  ReturnIp,
  IN  UINT16  ReturnCs,
  IN  UINT16  Flags,
  OUT UINT16  *NewSp
  )
{
  UINT32  Value;

  if ((NewSp == NULL) || (Sp < 6)) {
    return FALSE;
  }
  Value = ReturnIp;
  if (EFI_ERROR (EmulatorWriteGuestMemory (SsBase + Sp - 6, &Value, 2))) {
    return FALSE;
  }
  Value = ReturnCs;
  if (EFI_ERROR (EmulatorWriteGuestMemory (SsBase + Sp - 4, &Value, 2))) {
    return FALSE;
  }
  Value = Flags;
  if (EFI_ERROR (EmulatorWriteGuestMemory (SsBase + Sp - 2, &Value, 2))) {
    return FALSE;
  }
  *NewSp = (UINT16)(Sp - 6);
  return TRUE;
}

/**
  Read a 1-4 byte operand from a 16-bit stack, wrapping at offset 0xFFFF.

  With a 16-bit stack address size the stack pointer wraps modulo 0x10000 (SDM
  Vol. 1 6.2.2): an operand that starts near the top of the segment continues
  at offset 0 of the same segment, not in the next one.  The handlers used to
  bail to the "skip the instruction" path when Sp + Size crossed 0x10000, which
  retired the instruction without touching the stack and left SP/SS
  desynchronised from the guest's own frame accounting.  Split the access at
  the wrap instead and assemble the little-endian value.

  @param[in]  SsBase  Guest linear base of SS.
  @param[in]  Sp      16-bit stack offset (bits 15:0) of the operand.
  @param[in]  Size    Operand size in bytes (1..4).
  @param[out] Value   Zero-extended operand value.

  @retval EFI_SUCCESS            the operand was read.
  @retval EFI_INVALID_PARAMETER  Size is not 1..4.
  @retval other                  the underlying guest-memory read failed.
**/
STATIC
EFI_STATUS
Vm86ReadStackOperand (
  IN  UINTN   SsBase,
  IN  UINTN   Sp,
  IN  UINTN   Size,
  OUT UINT32  *Value
  )
{
  UINT8  Bytes[4];
  UINTN  First;
  UINTN  i;

  if ((Value == NULL) || (Size == 0) || (Size > sizeof (Bytes))) {
    return EFI_INVALID_PARAMETER;
  }
  First = 0x10000 - (Sp & 0xFFFF);
  if (First >= Size) {
    return EmulatorReadGuestMemory ((UINT64)SsBase + (Sp & 0xFFFF), Value, Size);
  }
  //
  // The tail bytes continue at offset 0.  They are assembled in memory order
  // (least-significant byte first), which is also the order the processor
  // reads a little-endian stack operand.
  //
  if (EFI_ERROR (EmulatorReadGuestMemory ((UINT64)SsBase + (Sp & 0xFFFF),
                                          Bytes, First))) {
    return EFI_DEVICE_ERROR;
  }
  if (EFI_ERROR (EmulatorReadGuestMemory ((UINT64)SsBase, Bytes + First,
                                          Size - First))) {
    return EFI_DEVICE_ERROR;
  }
  *Value = 0;
  for (i = 0; i < Size; i++) {
    *Value |= (UINT32)Bytes[i] << (8 * i);
  }
  return EFI_SUCCESS;
}

/**
  Pop the frame an IRET in VM86 mode consumes: [SP]=IP, [SP+2]=CS,
  [SP+4]=FLAGS.  The caller applies the architectural FLAGS mask; this helper
  only decodes the memory image, which is the half of the round trip the old
  code got backwards.

  @param[in]  SsBase    Guest linear base of SS.
  @param[in]  Sp        Stack pointer before the pop (16-bit).
  @param[out] ReturnIp  Popped IP.
  @param[out] ReturnCs  Popped CS.
  @param[out] Flags     Popped FLAGS image.
  @param[out] NewSp     Stack pointer after the pop.

  @retval TRUE   the frame was read.
  @retval FALSE  the read failed.
**/
BOOLEAN
Vm86PopIretFrame (
  IN  UINT64  SsBase,
  IN  UINT16  Sp,
  OUT UINT16  *ReturnIp,
  OUT UINT16  *ReturnCs,
  OUT UINT16  *Flags,
  OUT UINT16  *NewSp
  )
{
  UINT32  Popped;

  if ((ReturnIp == NULL) || (ReturnCs == NULL) || (Flags == NULL) ||
      (NewSp == NULL)) {
    return FALSE;
  }
  //
  // A frame that reaches the top of the segment wraps to offset 0 on the read
  // side, exactly like the POPF/segment-pop operands; refusing it here made a
  // legal IRET at SP 0xFFFC..0xFFFF skip the whole frame.
  //
  if (EFI_ERROR (Vm86ReadStackOperand ((UINTN)SsBase, Sp, 2, &Popped))) {
    return FALSE;
  }
  *ReturnIp = (UINT16)Popped;
  if (EFI_ERROR (Vm86ReadStackOperand ((UINTN)SsBase, ((UINTN)Sp + 2) & 0xFFFF,
                                       2, &Popped))) {
    return FALSE;
  }
  *ReturnCs = (UINT16)Popped;
  if (EFI_ERROR (Vm86ReadStackOperand ((UINTN)SsBase, ((UINTN)Sp + 4) & 0xFFFF,
                                       2, &Popped))) {
    return FALSE;
  }
  *Flags = (UINT16)Popped;
  *NewSp = (UINT16)(Sp + 6);
  return TRUE;
}

//------------------------------------------------------------------------------
// VM86 software-interrupt fallback (CR4.VME absent).
//
// With CR4.VME the processor does all of this itself: `INT n` reads the V86
// IVT entry, pushes FLAGS/CS/IP and clears IF/TF/RF; `PUSHF` pushes an image
// whose IOPL reads as 3; `IRET` pops the frame back.  When VME did NOT survive
// the CR4_FIXED1 mask every one of those is a #GP at CPL 3 instead, so the
// generic "skip the instruction" path silently drops the vector *and* the
// stack frame - and the caller's subsequent IRET then pops a frame that was
// never written.  Only the 16-bit IVT path is emulated here; interrupt/task
// gates and privilege transitions are batch C.
//
// Returns TRUE when the instruction was emulated (RIP/RSP/RFLAGS written).
//
//------------------------------------------------------------------------------
// v56 (audit C-1/C-2): offset of the imm8 operand that follows an opcode.
//
// `IN AL/AX, imm8` (E4..E7) and `INT n` (CD) encode their port / vector as the
// byte AFTER the opcode.  The v52 hardening fetched both through the checked
// accessor but anchored the effective address on the opcode itself (Ea = 0 from
// Lin = CS.base + Rip), so it read the opcode byte: every immediate-port I/O was
// forwarded to port 0xE4..0xE7 and every software interrupt dispatched IVT
// entry 0xCD.  Keeping the offset in one exported pure function lets the boot
// KAT pin it with the exact byte sequences, and keeps the two fetch sites from
// drifting apart again.
//
UINTN
EFIAPI
Vm86Imm8OperandOffset (
  IN UINT8  Opcode
  )
{
  if (((Opcode >= 0xE4) && (Opcode <= 0xE7)) || (Opcode == 0xCD)) {
    return 1;
  }
  return 0;
}

STATIC
BOOLEAN
EmulateVm86SoftwareInterrupt (
  IN UINT8    Opcode,
  IN UINTN    Rip,
  IN UINTN    CsBase,
  IN BOOLEAN  OpSize32
  )
{
  UINT64  SsBase = 0;
  UINTN   Sp;
  UINTN   Size;
  UINT32  Value;
  UINT64  CsVal;
  UINT8   Vector;
  UINT8   Iv[4];
  UINT16  Ip;
  UINT32  Flags;

  //
  // v52 (audit C-1): validate the guest SS base (base == selector << 4)
  // before it is used as a host-side stack address.
  //
  if (!Vm86SegBase (0x36, &SsBase)) {
    return FALSE;
  }
  Sp = (UINTN)(gGuestCurrent->OrigRsp & 0xFFFF);

  //
  // PUSHF / PUSHFD (0x9C).  In VM86 the pushed image shows IOPL as 3 (the
  // guest runs at IOPL 0, so software sees the "virtual" value) and RFLAGS[1]
  // is always 1.  The 32-bit form also clears VM and RF in the image.
  //
  if (Opcode == 0x9C) {
    //
    // v52 (audit H-1): operand size comes from the decoded prefix run
    // (OpSize32), not from the first raw byte: `2E 66 9C` is a 32-bit PUSHF
    // even though its first byte is the CS override.
    //
    Size = OpSize32 ? 4 : 2;
    if (Sp < Size) {
      return FALSE;
    }
    Value = (UINT32)gGuestCurrent->OrigRflags;
    Value = (Value & ~(UINT32)(BIT12 | BIT13)) | BIT12 | BIT13 | BIT1;
    if (Size == 4) {
      Value &= ~(UINT32)(BIT16 | BIT17);            // RF, VM cleared in the image
    }
    if (!Vm86WriteSeg (SsBase, (UINT64)(Sp - Size), &Value, Size)) {
      return FALSE;
    }
    gGuestCurrent->OrigRsp =
      (gGuestCurrent->OrigRsp & ~0xFFFFull) | (UINT64)((Sp - Size) & 0xFFFF);
    X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
    VmxWrite (VMCS_GUEST_RIP, Rip + 1);
    return TRUE;
  }

  //
  // INT n (0xCD), INT3 (0xCC), INTO (0xCE) and IRET (0xCF): the software half
  // of the V86 BIOS call.  The vector table is the real-mode IVT at linear 0
  // (the VM86 entry pins GDTR/IDTR to base 0, limit 0xFFFF), so the frame and
  // the gate are plain low-memory words.
  //
  // With CR4.VME the processor virtualises INT n/INT3/INTO itself (Bochs
  // redirects BX_SOFTWARE_INTERRUPT through v86_redirect_interrupt()), so this
  // fallback is not reached for them; it exists for a platform whose
  // CR4_FIXED1 drops VME.  In that case the frame must be the real-mode one
  // the handler's IRET pops: [SP]=IP of the instruction AFTER the interrupt,
  // [SP+2]=the interrupted CS, [SP+4]=FLAGS.  The old code wrote the three
  // words in the opposite order and pushed the IVT target as the return
  // address, so a handler that returned popped FLAGS as IP and never reached
  // the caller.
  //
  if ((Opcode == 0xCC) || (Opcode == 0xCD) || (Opcode == 0xCE)) {
    UINT16  InsnLen  = 1;
    UINT16  ReturnIp;
    UINT16  ReturnCs;
    UINT16  NewSp;
    UINTN   CsSel = 0;

    if (Opcode == 0xCD) {
      //
      // v56 (audit C-2): the vector is the byte AFTER the opcode.  The v52
      // hardening anchored the read on the opcode's linear address and passed
      // Ea = 0, i.e. it fetched 0xCD and dispatched IVT entry 0xCD for every
      // software interrupt.  Anchor on CS.base and use the architectural
      // effective address Rip + 1 so the 16-bit segment limit is enforced on
      // the immediate too.
      //
      if (!Vm86ReadSeg ((UINT64)CsBase,
                        (UINT64)Rip + (UINT64)Vm86Imm8OperandOffset (Opcode),
                        &Vector, 1)) {
        return FALSE;
      }
      InsnLen = 2;
    } else if (Opcode == 0xCC) {
      Vector = 3;
    } else {
      //
      // INTO: vector 4 only when OF is set, otherwise a no-op.
      //
      if ((gGuestCurrent->OrigRflags & BIT11) == 0) {
        VmxWrite (VMCS_GUEST_RIP, Rip + 1);
        return TRUE;
      }
      Vector = 4;
    }
    if (Sp < 6) {
      return FALSE;
    }
    if (!Vm86ReadLinear ((UINT64)Vector * 4, Iv, sizeof (Iv))) {
      return FALSE;
    }
    Ip     = (UINT16)(Iv[0] | (Iv[1] << 8));
    CsVal  = (UINT64)(Iv[2] | (Iv[3] << 8));
    Flags  = (UINT32)((gGuestCurrent->OrigRflags & ~(UINT64)(BIT12 | BIT13)) |
                      (UINT64)(BIT12 | BIT13 | BIT1));
    //
    // The interrupted CS:IP is the return address.  Rip already points past
    // any legacy prefixes (the #GP handler advanced it to the opcode), so the
    // successor is Rip + InsnLen.
    //
    if (EFI_ERROR (VmxRead (VMCS_GUEST_CS_SELECTOR, &CsSel))) {
      return FALSE;
    }
    ReturnCs = (UINT16)CsSel;
    ReturnIp = (UINT16)(Rip + InsnLen);
    if (!Vm86PushInterruptFrame ((UINT64)SsBase, (UINT16)Sp, ReturnIp, ReturnCs,
                                 (UINT16)Flags, &NewSp)) {
      return FALSE;
    }
    gGuestCurrent->OrigRsp =
      (gGuestCurrent->OrigRsp & ~0xFFFFull) | (UINT64)NewSp;
    X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
    //
    // Interrupt-gate semantics: IF, TF and RF cleared, VM and IOPL untouched.
    //
    gGuestCurrent->OrigRflags &= ~(UINT64)(BIT8 | BIT9 | BIT16);
    gGuestCurrent->OrigRflags |= BIT1;
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)gGuestCurrent->OrigRflags);
    //
    // Enter the handler through CS:IP from the IVT.  Base = value << 4 with
    // the full 16-bit value, exactly as the rest of the VM86 state is built.
    //
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_CS_SELECTOR, (UINTN)CsVal)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)(CsVal << 4))) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0xF3))) {
      return FALSE;
    }
    VmxWrite (VMCS_GUEST_RIP, (UINTN)Ip);
    return TRUE;
  }

  if (Opcode == 0xCF) {
    UINT16  PoppedIp;
    UINT16  PoppedCs;
    UINT16  PoppedFlags;
    UINT16  NewSp;
    UINT64  Keep    = (UINT64)(BIT12 | BIT13 | BIT17 | BIT19 | BIT20);
    UINT64  Allowed = (UINT64)(BIT0 | BIT2 | BIT4 | BIT6 | BIT7 | BIT8 | BIT9 |
                               BIT10 | BIT11 | BIT14 | BIT16 | BIT18 | BIT21);

    if (!Vm86PopIretFrame ((UINT64)SsBase, (UINT16)Sp, &PoppedIp, &PoppedCs,
                           &PoppedFlags, &NewSp)) {
      return FALSE;
    }
    gGuestCurrent->OrigRflags =
      (gGuestCurrent->OrigRflags & Keep) | ((UINT64)PoppedFlags & Allowed) | BIT1;
    gGuestCurrent->OrigRsp =
      (gGuestCurrent->OrigRsp & ~0xFFFFull) | (UINT64)NewSp;
    X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)gGuestCurrent->OrigRflags);
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_CS_SELECTOR, (UINTN)PoppedCs)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)PoppedCs << 4)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0xF3))) {
      return FALSE;
    }
    VmxWrite (VMCS_GUEST_RIP, (UINTN)PoppedIp);
    return TRUE;
  }

  return FALSE;
}

//------------------------------------------------------------------------------
// VM86 privileged-instruction handler.
//
// An AP runs in virtual-8086 mode.  The stub's 16-bit
// instructions execute natively, but its privileged ones - LGDT, LIDT, MOV CR0,
// MOV CR4 - raise #GP because VM86 is privilege level 3.  Emulate exactly those
// and let everything else be reported.
//
// Runs in VMX root with the identity map active, so a guest linear address for
// these low-memory descriptors is also a valid host address.
//
// Returns TRUE if the instruction was emulated (RIP advanced).
//

//
// VM86 HLT park accounting.  The firmware's idle loop halts once per timer
// tick, so both the park and the wake are reported like the #GP skips: the
// first few in full, then a periodic line carrying the running total.  (The
// counters themselves live near the top of the file, before the string-I/O
// handler that also uses them.)
//
/**
  Decode the legacy-prefix run in front of a VM86 instruction.

  v52 (audit H-1): operand size must be decided by whether a 0x66 appears
  ANYWHERE in the prefix run, not by the instruction's first raw byte.  With a
  segment override in front (`2E 66 9D`, `36 66 07`) the first byte is the
  override and the old `RawFirst == 0x66` tests decoded POPFD as POPF - the
  exact SS:SP drift that triple-faulted the Thunk16 shim before.  Keep the
  scan pure so the boot KAT can pin both prefix orders.

  @param[in]  Bytes      Instruction bytes starting at the instruction.
  @param[in]  Count      Number of valid bytes in Bytes.
  @param[out] SegPrefix  Last segment-override byte, or 0.
  @param[out] Addr32     0x67 seen.
  @param[out] OpSize32   0x66 seen (operand size 32, wherever it appears).
  @param[out] Rep        F2/F3 seen.

  @return Number of prefix bytes; Bytes[return] is the opcode if
          return < Count.
**/
UINTN
Vm86DecodePrefixes (
  IN  CONST UINT8  *Bytes,
  IN  UINTN        Count,
  OUT UINT8        *SegPrefix,
  OUT BOOLEAN      *Addr32,
  OUT BOOLEAN      *OpSize32,
  OUT BOOLEAN      *Rep
  )
{
  UINTN  i = 0;

  *SegPrefix = 0;
  *Addr32    = FALSE;
  *OpSize32  = FALSE;
  *Rep       = FALSE;
  while (i < Count) {
    UINT8  Pb = Bytes[i];

    if ((Pb == 0x26) || (Pb == 0x2E) || (Pb == 0x36) || (Pb == 0x3E) ||
        (Pb == 0x64) || (Pb == 0x65)) {
      *SegPrefix = Pb;
    } else if (Pb == 0x66) {
      *OpSize32 = TRUE;
    } else if (Pb == 0x67) {
      *Addr32 = TRUE;
    } else if ((Pb == 0xF2) || (Pb == 0xF3)) {
      *Rep = TRUE;
    } else {
      break;
    }
    i++;
  }
  return i;
}

STATIC
BOOLEAN
HandleVm86Privileged (
  VOID
  )
{
  UINTN   Rflags;
  UINTN   Rip;
  UINTN   InsnRip;
  UINTN   PrefixLen;
  UINTN   CsBase;
  UINT8   B0;
  UINT8   B1;
  UINT8   SegPrefix = 0;
  BOOLEAN Addr32    = FALSE;
  BOOLEAN OpSize32  = FALSE;
  BOOLEAN RepPrefix = FALSE;
  UINT8   ModRm;
  UINT8   Mod;
  UINT8   Reg;
  UINT8   Rm;
  UINTN   Ea;
  UINTN   InsnLen;
  if (VmxRead (VMCS_GUEST_RFLAGS, &Rflags) != EFI_SUCCESS ||
      (Rflags & BIT17) == 0) {                 // RFLAGS.VM
    return FALSE;
  }
  if (VmxRead (VMCS_GUEST_RIP, &Rip) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_CS_BASE, &CsBase) != EFI_SUCCESS) {
    return FALSE;
  }
  //
  // v53 (audit F-12): keep the instruction's original RIP and prefix length.
  // The decode below advances the local Rip to the opcode, but a REP that hits
  // the chunk limit must resume at the ORIGINAL instruction or the prefixes
  // are lost on the next #GP.
  //
  InsnRip   = Rip;
  PrefixLen = 0;
  {
    UINT8  PrefixBytes[15];
    UINTN  Have = 0;
    UINTN  Used;
    UINTN  i;

    //
    // v52 (audit C-1): the instruction bytes are at a guest-controlled
    // linear address (CS.base + RIP).  Fetch them through the checked
    // accessor and enforce the 16-bit segment limit - a raw host
    // dereference here is the audit's C-1 site 1.
    //
    // v56 (audit M-6): the buffer is the architectural maximum instruction
    // length (15 bytes), not 6.  The SDM allows up to 14 redundant prefixes
    // plus the opcode, so a legal 7+-prefix run used to leave the opcode
    // byte outside the buffer and the decoder read a prefix byte as the
    // opcode - a guest-visible difference on a legal instruction.  A run
    // that fills all 15 bytes has no opcode inside the instruction at all
    // (illegal encoding) and is refused below.
    //
    for (i = 0; i < sizeof (PrefixBytes); i++) {
      if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + i, &PrefixBytes[i], 1)) {
        break;
      }
      Have++;
    }
    if (Have == 0) {
      return FALSE;
    }
    Used = Vm86DecodePrefixes (PrefixBytes, Have, &SegPrefix, &Addr32,
                               &OpSize32, &RepPrefix);
    if (Used == sizeof (PrefixBytes)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM86: 15-byte prefix run at rip=0x%lx has no opcode "
              "(illegal encoding) - refusing the instruction\n",
              (UINT64)InsnRip));
      return FALSE;
    }
    if (Used != 0) {
      Rip += Used;
      PrefixLen = Used;
    }
  }
  //
  // Opcode bytes, again through the checked accessor.  A #GP whose opcode
  // lies outside the guest's 16-bit CS window cannot be emulated; returning
  // FALSE hands it to the generic skip path, which reports it.
  //
  if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip, &B0, 1)) {
    return FALSE;
  }
  //
  // Only the 0F-prefixed opcodes need the second byte; reading it
  // unconditionally would refuse a legal last-byte instruction at offset
  // 0xFFFF for an instruction that has no second byte.
  //
  B1 = 0;
  if (B0 == 0x0F) {
    if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 1, &B1, 1)) {
      return FALSE;
    }
  }
  //
  // WBINVD / INVD (0F 09 / 0F 08).  Privileged at CPL3, so a VM86 guest raises
  // #GP on them.  This became reachable as soon as the sender-side SIPI launch
  // ran the Linux real-mode trampoline, whose first two instructions are
  // `cli; wbinvd` (FA 0F 09) - the WBINVD faulted at EIP=1 and, because no
  // handler emulated it, the #GP was re-injected at the same EIP forever.
  //
  // In VMX non-root these instructions do not cause a VM exit at all on this
  // CPU class (there is no WBINVD/INVD-exiting control), so the only path here
  // is the VM86 #GP.  Execute WBINVD for both: it is the safe superset of INVD
  // (writeback + invalidate cannot corrupt memory, while INVD may discard dirty
  // lines - see the dispatcher's reason 54/63 comment) and then retire the
  // instruction.
  //
  if ((B0 == 0x0F) && ((B1 == 0x08) || (B1 == 0x09))) {
    AsmWbinvd ();
    VmxWrite (VMCS_GUEST_RIP, Rip + 2);
    return TRUE;
  }
  //
  // RDMSR / WRMSR: privileged at CPL3, so a VM86 guest raises #GP on them.
  // The firmware's long-mode -> real-mode teardown does exactly this pair
  // right after clearing CR0.PE (CloverEFI's thunk at CS:0xD1 is
  // RDMSR EFER / AND AH,0xFE / WRMSR EFER), which is legal in real mode and
  // fatal in VM86.  Emulate both for MSR 0xC0000080 (EFER) using the guest's
  // EFER shadow - which is 0 while the guest is in VM86, i.e. LME|LMA are
  // already clear, so the firmware's "clear LME" is already satisfied.  Any
  // other MSR keeps its #GP (return FALSE).
  //
  if ((B0 == 0x0F) && (B1 == 0x32)) {              // RDMSR
    UINT32  Msr = (UINT32)(X86GetGpr64 (REG_RCX) & 0xFFFFFFFFull);

    if (Msr == (UINT32)MSR_IA32_EFER) {
      UINT64  Efer = gVmxContext[VmxExitCpuIndex ()].GuestEfer;

      X86SetGpr64 (REG_RAX, Efer & 0xFFFFFFFFull);
      X86SetGpr64 (REG_RDX, (Efer >> 32) & 0xFFFFFFFFull);
      VmxWrite (VMCS_GUEST_RIP, Rip + 2);
      return TRUE;
    }
    //
    // IA32_MISC_ENABLE.  Linux's real-mode trampoline contains a copy of
    // verify_cpu(), which reads MSR 0x1A0 before it switches to protected
    // mode and historically clears the FAST_STRING bit.  It is a pass-through
    // MSR in long mode (no exit at all), so report the real value rather than
    // fabricating one - a stub that then decides to write it back must write
    // the same value the long-mode guest would.
    //
    if (Msr == (UINT32)MSR_IA32_MISC_ENABLE) {
      //
      // V38A: MISC_ENABLE is intercepted with a per-CPU shadow (it used to be
      // pass-through, which let the guest change the HOST's FAST_STRING bit).
      // The long-mode path traps the WRMSR; the VM86 path must report and store
      // the same shadow, not touch the live MSR.
      //
      UINTN  Vm86Cpu = VmxExitCpuIndex ();
      UINT64  Value = (Vm86Cpu < SSE42HV_MAX_VCPU)
                      ? gVmxContext[Vm86Cpu].GuestMiscEnable : 0;

      X86SetGpr64 (REG_RAX, Value & 0xFFFFFFFFull);
      X86SetGpr64 (REG_RDX, (Value >> 32) & 0xFFFFFFFFull);
      VmxWrite (VMCS_GUEST_RIP, Rip + 2);
      return TRUE;
    }
    //
    // Nothing else may execute RDMSR in VM86.  Name the MSR once in a while
    // instead of only returning FALSE: the #GP this produces cannot be
    // delivered to a VM86 guest with a real-mode IDTR, so a miss here shows up
    // as a silent instruction loop.
    //
    mVm86MsrUnhandled++;
    if (mVm86MsrUnhandled <= 8 || (mVm86MsrUnhandled % 256) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM86: RDMSR 0x%lx not emulated at rip=0x%lx "
              "(%lu unhandled MSR accesses)\n",
              (UINT64)Msr, (UINT64)Rip, (UINT64)mVm86MsrUnhandled));
    }
    return FALSE;
  }
  if ((B0 == 0x0F) && (B1 == 0x30)) {              // WRMSR
    UINT32  Msr = (UINT32)(X86GetGpr64 (REG_RCX) & 0xFFFFFFFFull);
    UINT64  Value = ((X86GetGpr64 (REG_RDX) & 0xFFFFFFFFull) << 32)
                  | (X86GetGpr64 (REG_RAX) & 0xFFFFFFFFull);

    if (Msr == (UINT32)MSR_IA32_EFER) {
      //
      // LME/LMA cannot be set from a VM86 guest: the CPU is still in long mode
      // in VMX root, and the thunk is clearing them anyway.
      //
      Value &= ~(UINT64)(BIT8 | BIT10);
      VmxSetGuestEfer (&gVmxContext[VmxExitCpuIndex ()], Value);
      VmxWrite (VMCS_GUEST_RIP, Rip + 2);
      return TRUE;
    }
    if (Msr == (UINT32)MSR_IA32_MISC_ENABLE) {
      //
      // V38A: same shadow the long-mode WRMSR path updates; the live MSR is
      // the host's and must not be written.  This is the value the firmware's
      // real-mode teardown expects to write back (it only clears FAST_STRING).
      //
      UINTN  Vm86Cpu = VmxExitCpuIndex ();

      if (Vm86Cpu < SSE42HV_MAX_VCPU) {
        gVmxContext[Vm86Cpu].GuestMiscEnable = Value;
      }
      VmxWrite (VMCS_GUEST_RIP, Rip + 2);
      return TRUE;
    }
    mVm86MsrUnhandled++;
    if (mVm86MsrUnhandled <= 8 || (mVm86MsrUnhandled % 256) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM86: WRMSR 0x%lx <- 0x%lx not emulated at rip=0x%lx "
              "(%lu unhandled MSR accesses)\n",
              (UINT64)Msr, Value, (UINT64)Rip, (UINT64)mVm86MsrUnhandled));
    }
    return FALSE;
  }

  //
  // POPF / POPFD: with IOPL=0 in VM86 this raises #GP, and the firmware's
  // real-mode teardown ends with POPFD (Bochs: "POPFD: #GP(0) in v8086 mode").
  // Emulate the VM86 semantics: pop 2 bytes (POPF) or 4 (POPFD, 66 prefix),
  // apply the flags a VM86 guest is allowed to change, keep IOPL/VM/IF (and
  // VIF/VIP), and fix up SP.
  //
  if (B0 == 0x9D) {
    //
    // v52 (audit H-1): operand size is the decoded prefix flag (OpSize32),
    // which is TRUE for a 0x66 anywhere in the prefix run - including after a
    // segment override (`2E 66 9D`).  The old test read the instruction's
    // first raw byte, so a prefixed POPFD was treated as a 16-bit POPF and
    // drifted SS:SP by two - the exact class of triple fault the file's own
    // comments record for the Thunk16 shim.
    //
    BOOLEAN IsPopfd = OpSize32;
    UINTN   InsnLen = 1;
    UINTN   Size    = IsPopfd ? 4 : 2;
    UINT64  SsBase  = 0;
    UINTN   Sp      = (UINTN)(gGuestCurrent->OrigRsp & 0xFFFF);
    UINT32  Popped  = 0;
    UINT64  Keep    = (UINT64)(BIT9 | BIT12 | BIT13 | BIT17 | BIT20);
    UINT64  Allowed = (UINT64)(BIT0 | BIT2 | BIT4 | BIT6 | BIT7 | BIT8 |
                               BIT10 | BIT11 | BIT14 | BIT16 | BIT18 | BIT21);

    if (!Vm86SegBase (0x36, &SsBase) ||
        EFI_ERROR (Vm86ReadStackOperand ((UINTN)SsBase, Sp, Size, &Popped))) {
      return FALSE;
    }
    gGuestCurrent->OrigRflags =
      (gGuestCurrent->OrigRflags & Keep) | ((UINT64)Popped & Allowed);
    //
    // VME: CR4.VME is set for the VM86 thunk guest and IOPL is 0, so a
    // POPF/POPFD in virtual-8086 mode must not change IF, but writes the
    // popped IF image into VIF (SDM Vol. 2B POPF: "If the IOPL is less than
    // 3, ... VIF is set to the value of IF in the stack image").  The old
    // code kept IF *and* VIF unchanged, so EDK2 Thunk16's `pushfd 0x202 ...
    // popfd` (the _ToUserCode -> user-code handoff) left IF=0/VIF=0: no
    // interrupt could be delivered through the IVT for the whole thunk and
    // external-interrupt exits queued the vector instead.  After the thunk
    // returned, the queued vector was injected in the middle of the return
    // transition (SS/DS still the thunk GDT's 0x10, GDTR already the
    // firmware GDT) -> guest #GP at CpuDxe DoIret, ExceptionData 8.
    //
    gGuestCurrent->OrigRflags &= ~(UINT64)BIT19;
    if (((UINT64)Popped & BIT9) != 0) {
      gGuestCurrent->OrigRflags |= BIT19;
    }
    //
    // RFLAGS[1] is reserved and always reads as 1 (SDM Vol. 1 -3.4.3): it is
    // neither in Keep nor in Allowed, so the popped value - whatever the
    // real-mode stub happened to push - decided it.  If the guest resumes
    // with bit 1 clear the very next VM entry fails with "VMENTER FAIL:
    // RFLAGS[1] cleared", which is exactly what happened as soon as the
    // EFER-shadow fix in the emulator let this handler run.  VM (bit 17) and
    // IOPL (bits 12:13) are in Keep, so they still cannot be changed here.
    //
    gGuestCurrent->OrigRflags |= BIT1;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VM86: POPF%a popped=0x%x (IF=%u) -> flags=0x%lx (VIF=%u)\n",
            IsPopfd ? "D" : "", (UINT32)Popped,
            (UINT32)(((UINT64)Popped >> 9) & 1),
            (UINT64)gGuestCurrent->OrigRflags,
            (UINT32)((gGuestCurrent->OrigRflags >> 19) & 1)));
    gGuestCurrent->OrigRsp =
      (gGuestCurrent->OrigRsp & ~0xFFFFull) | (UINT64)((Sp + Size) & 0xFFFF);
    X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
    //
    // Write RSP/RFLAGS straight into the VMCS: while GuestVm86Mode is set the
    // dispatcher's resume tail deliberately does NOT copy the Orig* fields back
    // (that is what keeps the VM86 state alive), so a value stored only in
    // gGuestCurrent never reaches the guest.  Losing the SP update here is why
    // the shim's far return read the wrong stack slot and turned the INT 16h
    // offset 0xE82E into a selector.
    //
    (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RIP, Rip + InsnLen);
    return TRUE;
  }

  //
  // MOV Sreg, r/m16 (8E /r).  In VM86 only SS (and CS) are privileged - the
  // data-segment loads DS/ES/FS/GS execute natively - so reaching here means
  // the guest is reloading SS.  Real-mode code does that all the time, and
  // SeaBIOS's transition16 ends with `xorw %cx,%cx; movw %cx,%ss` to drop back
  // to a paragraph-0 stack before it returns to its caller: skipping the write
  // leaves SS at the previous paragraph and every following pop/retf/iret reads
  // the wrong stack slot.  Emulate it architecturally: selector <- value,
  // base <- value<<4, limit 0xFFFF, AR 0xF3 (the only VM86-legal data type),
  // and set the MOV-SS interrupt shadow.
  //
  if (B0 == 0x8E) {
    UINT8   MovModRm = 0;
    UINT8   MovMod;
    UINT8   MovReg;
    UINT8   MovRm;
    UINTN   MovSel;
    UINTN   SelField;
    UINTN   BaseField;
    UINTN   LimitField;
    UINTN   ArField;
    BOOLEAN HaveSel = FALSE;

    if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 1, &MovModRm, 1)) {
      return FALSE;
    }
    MovMod = (UINT8)(MovModRm >> 6);
    MovReg = (UINT8)((MovModRm >> 3) & 7);
    MovRm  = (UINT8)(MovModRm & 7);
    if (MovReg == 2) {
      SelField = VMCS_GUEST_SS_SELECTOR; BaseField = VMCS_GUEST_SS_BASE;
      LimitField = VMCS_GUEST_SS_LIMIT;  ArField = VMCS_GUEST_SS_ACCESS_RIGHTS;
    } else if (MovReg == 0) {
      SelField = VMCS_GUEST_ES_SELECTOR; BaseField = VMCS_GUEST_ES_BASE;
      LimitField = VMCS_GUEST_ES_LIMIT;  ArField = VMCS_GUEST_ES_ACCESS_RIGHTS;
    } else if (MovReg == 3) {
      SelField = VMCS_GUEST_DS_SELECTOR; BaseField = VMCS_GUEST_DS_BASE;
      LimitField = VMCS_GUEST_DS_LIMIT;  ArField = VMCS_GUEST_DS_ACCESS_RIGHTS;
    } else if (MovReg == 4) {
      SelField = VMCS_GUEST_FS_SELECTOR; BaseField = VMCS_GUEST_FS_BASE;
      LimitField = VMCS_GUEST_FS_LIMIT;  ArField = VMCS_GUEST_FS_ACCESS_RIGHTS;
    } else if (MovReg == 5) {
      SelField = VMCS_GUEST_GS_SELECTOR; BaseField = VMCS_GUEST_GS_BASE;
      LimitField = VMCS_GUEST_GS_LIMIT;  ArField = VMCS_GUEST_GS_ACCESS_RIGHTS;
    } else {
      return FALSE;                 // MOV CS is not encodable / not emulated
    }
    if (MovMod == 3) {
      MovSel  = (UINTN)(X86GetGpr64 ((X86_GPR)MovRm) & 0xFFFF);
      HaveSel = TRUE;
    } else {
      //
      // Memory form: deliberately not emulated here.  The architectural
      // instruction length is only known after decoding the full 16-bit
      // addressing form, and guessing it would advance RIP into the middle of
      // the next instruction.  Returning FALSE hands the #GP to the generic
      // skip path, which uses the processor-reported instruction length.
      //
      return FALSE;
    }
    if (HaveSel) {
      (VOID)VmxWrite (SelField, MovSel & 0xFFFF);
      (VOID)VmxWrite (BaseField, (UINTN)((MovSel & 0xFFFF) << 4));
      (VOID)VmxWrite (LimitField, 0xFFFF);
      (VOID)VmxWrite (ArField, 0xF3);
      gGuestCurrent->OrigRflags = (UINT64)Rflags | BIT1;
      if (MovReg == 2) {
        //
        // MOV SS blocks interrupts and debug exceptions until the end of the
        // next instruction (SDM Vol. 3C 26.3.1.5).  Bit 1 is legal with the
        // ACTIVE activity state; the HLT park clears it before it writes the
        // HLT state.
        //
        UINTN  MovIntr = 0;

        if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &MovIntr) == EFI_SUCCESS) {
          (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, MovIntr | (UINTN)BIT1);
        }
      }
      VmxWrite (VMCS_GUEST_RIP, Rip + 2);
      return TRUE;
    }
    return FALSE;
  }

  //
  // Segment-register pops (POP ES/SS/DS, POP FS/GS): privileged at IOPL 0 in
  // VM86, so they arrive here as #GP.  They MUST still pop, because the stub's
  // stack frame accounting depends on it - the Thunk16 shim does
  // "push word [esp+0x3A] / pop gs" and then "popfd / lea esp,[esp+4] / retfd",
  // so a skipped pop leaves SP two bytes high and the final far return reads
  // the wrong slot (measured: E82E - the INT 16h *offset* - landed in CS
  // instead of in IP, sending the guest to 0xE82E:0 instead of 0xF000:0xE82E).
  //
  if ((B0 == 0x07) || (B0 == 0x17) || (B0 == 0x1F) ||
      ((B0 == 0x0F) && (B1 == 0xA1)) || ((B0 == 0x0F) && (B1 == 0xA9))) {
    //
    // v52 (audit H-1): 32-bit -vs- 16-bit segment pop is the decoded prefix
    // flag, not the instruction's first raw byte (`2E 66 07` is a 32-bit POP
    // ES).  The old test silently used the 16-bit width and its two-byte SP
    // drift is exactly what dislocated the shim's far-return frame.
    //
    BOOLEAN Pop32   = OpSize32;
    UINTN   InsnLen = (B0 == 0x0F) ? 2 : 1;
    UINTN   Size    = Pop32 ? 4 : 2;
    UINT64  SsBase  = 0;
    UINTN   Sp      = (UINTN)(gGuestCurrent->OrigRsp & 0xFFFF);
    UINT32  Popped  = 0;
    UINT32  SelField = 0;
    UINT32  BaseField = 0;
    UINT32  LimitField = 0;
    UINT32  ArField = 0;
    UINTN   Sel;

    if (B0 == 0x07) {
      SelField = VMCS_GUEST_ES_SELECTOR; BaseField = VMCS_GUEST_ES_BASE;
      LimitField = VMCS_GUEST_ES_LIMIT;  ArField = VMCS_GUEST_ES_ACCESS_RIGHTS;
    } else if (B0 == 0x17) {
      SelField = VMCS_GUEST_SS_SELECTOR; BaseField = VMCS_GUEST_SS_BASE;
      LimitField = VMCS_GUEST_SS_LIMIT;  ArField = VMCS_GUEST_SS_ACCESS_RIGHTS;
    } else if (B0 == 0x1F) {
      SelField = VMCS_GUEST_DS_SELECTOR; BaseField = VMCS_GUEST_DS_BASE;
      LimitField = VMCS_GUEST_DS_LIMIT;  ArField = VMCS_GUEST_DS_ACCESS_RIGHTS;
    } else if (B1 == 0xA1) {
      SelField = VMCS_GUEST_FS_SELECTOR; BaseField = VMCS_GUEST_FS_BASE;
      LimitField = VMCS_GUEST_FS_LIMIT;  ArField = VMCS_GUEST_FS_ACCESS_RIGHTS;
    } else {
      SelField = VMCS_GUEST_GS_SELECTOR; BaseField = VMCS_GUEST_GS_BASE;
      LimitField = VMCS_GUEST_GS_LIMIT;  ArField = VMCS_GUEST_GS_ACCESS_RIGHTS;
    }

    if (!Vm86SegBase (0x36, &SsBase) ||
        EFI_ERROR (Vm86ReadStackOperand ((UINTN)SsBase, Sp, Size, &Popped))) {
      return FALSE;
    }
    //
    // VM86 keeps the real-mode model: base = selector << 4, limit 0xFFFF,
    // AR = data/read-write/accessed at DPL 3.  The segment limit must satisfy
    // the VM86 entry checks on the next VM entry.
    //
    // Base MUST be derived from exactly the selector that is written: VM entry
    // rejects a VM86 segment whose base is not selector << 4 ("VMENTER FAIL:
    // VMCS v8086 guest bad DS.BASE").  The old code stored Sel & 0xFFF8 but
    // computed the base from the full 16-bit Sel, so any popped value with a
    // low bit set produced an invalid guest state on the next entry.  In VM86
    // the segment register holds a plain 16-bit value and the CPU uses *all*
    // of it: base = value << 4 (SDM Vol. 3C -20.1.1), which is also what the
    // VM-entry check compares against - so neither field is masked here.
    //
    Sel = (UINTN)(Popped & 0xFFFF);
    (VOID)VmxWrite (SelField, Sel);
    (VOID)VmxWrite (BaseField, (UINTN)(Sel << 4));
    (VOID)VmxWrite (LimitField, 0xFFFF);
    (VOID)VmxWrite (ArField, 0xF3);
    //
    // Write RSP straight into the VMCS as well as into the C-side shadow.
    // While GuestVm86Mode is set the dispatcher's resume tail deliberately
    // skips the Orig* -> VMCS copy, and VM entry loads RSP from GUEST_RSP, so
    // a value stored only in gGuestCurrent never reaches the guest - the same
    // defect POPF had (see the POPF handler above).  Losing the stack pointer
    // here misaligns the whole far-return frame of the Thunk16 shim.
    //
    gGuestCurrent->OrigRsp =
      (gGuestCurrent->OrigRsp & ~0xFFFFull) | (UINT64)((Sp + Size) & 0xFFFF);
    X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
    (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
    //
    // POP SS also establishes the MOV-SS interrupt shadow (SDM Vol. 3C
    // 26.3.1.5, "interruptibility state" bit 1): interrupts and debug
    // exceptions are inhibited until after the next instruction.  This exit was
    // raised by the instruction itself, so the hardware never recorded the
    // shadow; without it a following `pop ss; hlt` would let the queued
    // interrupt be delivered on the HLT boundary instead of after it.
    //
    // Bit 1 alone is legal with the ACTIVE activity state.  It is exactly the
    // bit the VM86 HLT park below has to clear before it can write the HLT
    // activity state (a non-active state rejects bits 0:1 - a reason-33 entry
    // failure).
    //
    if (B0 == 0x17) {
      UINTN  Interruptibility = 0;

      if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS) {
        (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                        Interruptibility | (UINTN)BIT1);
      }
    }
    VmxWrite (VMCS_GUEST_RIP, Rip + InsnLen);
    return TRUE;
  }

  //
  // PUSHF / INT n / IRET without CR4.VME.  These are not privileged in VM86
  // when VME is present (the CPU virtualises them), so reaching here at all
  // means VME is missing - the entry path records that in Ctx->Vm86Vme after
  // reading CR4 back.  Emulating them keeps the BIOS call and its stack frame
  // intact instead of "skipping" them (which is what produced the 28x CD 10 /
  // 4x CF / 2384x F4 storm at CS=0xF0000).
  //
  // PopF/pushF exception: VME virtualises the 16-bit PUSHF but NOT the 32-bit
  // PUSHFD - "PUSHFD: #GP(0) in v8086 mode" is the architectural behaviour
  // even with VME on, so a 66-prefixed 9C needs the emulation in either case.
  //
  {
    BOOLEAN  Vm86Vme = gVmxContext[VmxExitCpuIndex ()].Vm86Vme;

    if (!Vm86Vme || (B0 == 0x9C && OpSize32)) {
      if (EmulateVm86SoftwareInterrupt (B0, Rip, CsBase, OpSize32)) {
        return TRUE;
      }
    }
  }

  //
  // CLI / STI: privileged at IOPL 0, so VM86 raises #GP.  The stub uses them to
  // mask interrupts around its GDT/CR0 work.  v33 (P2.5): emulate the
  // architectural effect instead of advancing RIP as a no-op:
  //
  //   STI: RFLAGS.IF <- 1 and set the blocking-by-STI interruptibility bit, so
  //        the instruction after STI still runs with interrupts inhibited (the
  //        processor clears the bit at the next instruction boundary).  VM
  //        entry rejects blocking-by-STI together with IF=0, hence both writes.
  //   CLI: RFLAGS.IF <- 0 and clear blocking-by-STI (a shadow cannot survive
  //        an IF=0 instruction boundary; leaving it set would make the very
  //        next VM entry fail the consistency check).
  //
  // The VM86 paths write the VMCS directly: while a VM86 guest is running, the
  // dispatcher's resume tail deliberately does not copy the Orig* shadow back
  // (see the write-back guard), so a value stored only in gGuestCurrent never
  // reaches the guest.
  //
  if (B0 == 0xFA || B0 == 0xFB) {
    UINTN   NewRflags = Rflags;
    UINTN   Interruptibility = 0;
    BOOLEAN HaveInterruptibility =
      (BOOLEAN)(VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS);

    if (B0 == 0xFB) {                       // STI
      NewRflags |= BIT9;
      if (HaveInterruptibility) {
        (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, Interruptibility | BIT0);
      }
    } else {                                // CLI
      NewRflags &= ~(UINTN)BIT9;
      if (HaveInterruptibility && ((Interruptibility & BIT0) != 0)) {
        (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, Interruptibility & ~BIT0);
      }
    }
    gGuestCurrent->OrigRflags = NewRflags;
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, NewRflags);
    VmxWrite (VMCS_GUEST_RIP, Rip + 1);
    return TRUE;
  }

  //
  // IN / OUT: VM86 checks IOPL before it consults the I/O bitmap, so any port
  // access arrives here as #GP.
  //
  // Two very different callers land here:
  //   * the AP SIPI stub, which never needs I/O - discarding the access is the
  //     old behaviour and stays exactly as it was;
  //   * a BSP real-mode BIOS thunk (GuestVm86Mode), whose whole purpose is to
  //     touch VGA/disk ports - those MUST be forwarded to the host, otherwise
  //     INT 10h/INT 13h silently do nothing and the caller sees garbage.
  //
  //
  // The string forms (6C INS / 6D INSW|INSD / 6E OUTS / 6F OUTSW|OUTSD) are the
  // ones the firmware uses in bulk: CloverEFI's disk thunk contains
  // `26 F3 66 6F` (ES: rep outsd) and every sector it wrote to the ATA data
  // port was lost while this was unemulated.  They have their own handler
  // because they carry a repeat count and a memory operand.
  //
  if (B0 >= 0x6C && B0 <= 0x6F) {
    if (EmulateVm86StringIo (B0, InsnRip, Rip, PrefixLen, SegPrefix, Addr32,
                             OpSize32, RepPrefix, (UINT64)Rflags)) {
      return TRUE;
    }
    return FALSE;
  }

  if ((B0 >= 0xE4 && B0 <= 0xE7) || (B0 >= 0xEC && B0 <= 0xEF)) {
    // E4-E7 take an imm8 port (2 bytes); EC-EF use DX (1 byte).
    UINTN    IoLen   = (B0 <= 0xE7) ? 2 : 1;
    UINTN    IoCpu   = VmxExitCpuIndex ();
    BOOLEAN  IoIsOut = (B0 & 0x02) != 0;   // 0=IN, 1=OUT
    UINTN    IoSize  = ((B0 & 0x01) != 0) ? 2 : 1;   // 0=AL, 1=AX

    if (!gVmxContext[IoCpu].GuestVm86Mode && !gVmxContext[IoCpu].WakeGuestMode) {
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] VM86: IN/OUT opcode 0x%x at rip=0x%lx skipped (no I/O in the stub)\n",
              (UINT64)B0, (UINT64)Rip));
      #endif
      VmxWrite (VMCS_GUEST_RIP, Rip + IoLen);
      return TRUE;
    }

    {
      UINT16  Port;
      UINT64  Rax;
      UINT64  Mask;
      UINT32  Value;

      if (B0 <= 0xE7) {
        UINT8  PortByte = 0;

        //
        // v52 (audit C-1): the imm8 port byte is guest code at a
        // guest-controlled linear address - read it checked.
        //
        // v56 (audit C-1): the port is the byte AFTER the opcode.  v52
        // anchored the read at Lin (the opcode's linear address) with Ea = 0,
        // so `E6 70` forwarded the write to port 0xE6 (the opcode) and the
        // firmware's intended CMOS/POST/A20/KBC port was silently lost.  Read
        // at CS.base + Rip + 1: the segment limit then covers the immediate,
        // exactly as the instruction does.
        //
        if (!Vm86ReadSeg ((UINT64)CsBase,
                          (UINT64)Rip + (UINT64)Vm86Imm8OperandOffset (B0),
                          &PortByte, 1)) {
          return FALSE;
        }
        Port = PortByte;
      } else {
        Port = (UINT16)(X86GetGpr64 (REG_RDX) & 0xFFFF);
      }
      Rax   = X86GetGpr64 (REG_RAX);
      Mask  = (IoSize == 2) ? 0xFFFFull : 0xFFull;
      Value = (UINT32)Rax;

      //
      // v53 (audit F-03): a real-mode thunk's OUT to PM1_CNT bypassed the S3
      // policy completely (this path forwards to hardware without consulting
      // the classifier).  Refuse it and retire the instruction: a dropped
      // sleep write can only prevent a suspend, never cause a bare-metal
      // resume.
      //
      if (IoIsOut) {
        UINT16  SleepValue;
        VMX_CPU_CONTEXT  *VmCtx = (IoCpu < SSE42HV_MAX_VCPU)
                                  ? &gVmxContext[IoCpu] : NULL;

        if ((VmCtx != NULL) &&
            Sse42HvAcpiNormalizeSleepWrite (
              Port, (UINT8)IoSize, Value,
              Sse42HvAcpiResolveSleepPort (VmCtx->Pm1aCntPort),
              VmCtx->Pm1bCntPort, &SleepValue)) {
          UINT32  SleepClass = Sse42HvAcpiClassifySleepWrite (
                                 SleepValue, VmCtx->S3Armed, VmCtx->S3Found,
                                 VmCtx->S3SlpTypValid, VmCtx->S3SlpTyp,
                                 VmCtx->S5SlpTypValid, VmCtx->S5SlpTyp,
                                 VmCtx->SleepTrusted);
          if (SleepClass != SSE42HV_SLEEP_NONE) {
            //
            // The S3 wake guest asking for another suspend: the resumed
            // guest's own real-mode wake path runs in VM86, so its PM1 write
            // arrives here as a #GP, not as an I/O exit.  Run the same armed
            // teardown the I/O-exit path runs.  The wake C stage restored the
            // guest's FACS vectors, so the publish reads the guest's vector
            // again (a second suspend from the wake guest is how the synthetic
            // 3-cycle S3 launcher re-arms; a real OS leaves VM86 and takes the
            // I/O-exit path).  A firmware real-mode thunk (GuestVm86Mode, not
            // WakeGuestMode) keeps the refusal below: it must never suspend
            // behind the VMM's back.
            //
            if (VmCtx->WakeGuestMode &&
                (SleepClass == SSE42HV_SLEEP_S3) &&
                VmCtx->S3Armed) {
              UINT16  SleepPort = ((VmCtx->Pm1bCntPort != 0) &&
                                   ((Port == VmCtx->Pm1bCntPort) ||
                                    (Port == (UINT16)(VmCtx->Pm1bCntPort + 1))))
                                    ? VmCtx->Pm1bCntPort
                                    : Sse42HvAcpiResolveSleepPort (VmCtx->Pm1aCntPort);

              DEBUG ((DEBUG_INFO,
                      "[Sse42Hv] VM86 wake guest: S3 OUT 0x%x to port 0x%x - "
                      "running the armed S3 teardown\n",
                      (UINT32)SleepValue, (UINT32)SleepPort));
              if (S3PerformArmedSleep (SleepPort, SleepValue)) {
                //
                // TRUE: the publish was refused, the write is dropped and the
                // guest resumes, exactly like the I/O-exit path.
                //
                VmxWrite (VMCS_GUEST_RIP, Rip + IoLen);
                return TRUE;
              }
              //
              // FALSE means the publish succeeded and the real OUT did not
              // suspend the platform: halt rather than resume a guest whose
              // VMX was switched off (same rule as the I/O-exit path).
              //
              DEBUG ((DEBUG_ERROR,
                      "[Sse42Hv] VM86 wake guest: the platform did not suspend "
                      "after the S3 OUT - halting\n"));
              CpuDeadLoop ();
            }
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] VM86: REFUSED OUT 0x%x to PM1_CNT port 0x%x "
                    "(class=%lu) - forwarding it would suspend outside the S3 "
                    "policy\n",
                    (UINT32)SleepValue, (UINT32)Port, (UINT64)SleepClass));
            VmxWrite (VMCS_GUEST_RIP, Rip + IoLen);
            return TRUE;
          }
        }
      }

      if (!Vm86SpecialPortAccess (Port, IoIsOut, IoSize, &Value)) {
        if (IoIsOut) {
          VmxPortWrite (Port, IoSize, Value);
        } else {
          Rax = (Rax & ~Mask) | ((UINT64)VmxPortRead (Port, IoSize) & Mask);
          X86SetGpr64 (REG_RAX, Rax);
        }
      } else if (!IoIsOut) {
        Rax = (Rax & ~Mask) | ((UINT64)Value & Mask);
        X86SetGpr64 (REG_RAX, Rax);
      }
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] thunk VM86: %a%a port=0x%x %a\n",
              IoIsOut ? "OUT" : "IN",
              (IoSize == 2) ? "W" : "B",
              (UINT64)Port,
              IoIsOut ? "forwarded" : "read"));
      #endif
    }
    VmxWrite (VMCS_GUEST_RIP, Rip + IoLen);
    return TRUE;
  }

  //
  // HLT (0xF4) in VM86 is privileged, so it #GPs - with CR4.VME the CPU
  // virtualises CLI/STI/INT n/IRET but never HLT.  The firmware's idle loop is
  // literally `F4 EB FD` (hlt; jmp $), which was producing ~260 000 skips in
  // 76 s.
  //
  // Emulate it as a real halt.  The activity state cannot be HLT while the
  // guest is a VM86 guest: VM entry requires SS.DPL == 0 for the HLT activity
  // state (SDM Vol. 3C 26.3.1.5) while a VM86 guest's SS access rights must be
  // 0xF3, DPL 3.  So the CPU is parked for the duration of the halt in the
  // closest legal state: the same 16-bit code/stack, addresses and CRs, but
  // with RFLAGS.VM cleared and CS/SS made ring-0 code/data segments.  Nothing
  // executes while it is halted, and VmxUnparkVm86Halt() (called by the
  // dispatcher on the wake-up exit, whatever its reason) puts VM86 back
  // before any guest instruction or interrupt frame is built.
  //
  if (B0 == 0xF4) {
    VMX_CPU_CONTEXT  *HaltCtx = &gVmxContext[VmxExitCpuIndex ()];
    VM86_HLT_ACTION   HltAction;

    HltAction = Vm86HltPolicy ((UINT64)Rflags, HaltCtx->GuestVm86Mode);
    if (HltAction == Vm86HltNotThunk) {
      //
      // Not a thunk: the AP SIPI stub path.  Leave RIP on the instruction so
      // the halt stays visible in the samples, as before.
      //
      return FALSE;
    }
    if (HltAction == Vm86HltSkip) {
      //
      // No interrupt can ever retire this HLT: IF=0 and VIF=0.  Parking the
      // vCPU in GUEST_ACTIVITY_HLT would hang the firmware's BIOS call forever
      // (the measured DUET+CSM first-post-VMLAUNCH INT 13h: SeaBIOS's wait loop
      // HLTs with IF=0, and no SMI/NMI can be injected into the VM86 guest).
      // Retire it as a no-op: the BIOS polling loop re-checks the device and
      // makes forward progress.  Bounded logging keeps a genuinely stuck loop
      // visible without ever parking.
      //
      (VOID)VmxWrite (VMCS_GUEST_RIP, Rip + 1);
      HaltCtx->Vm86HltNoopCount++;
      if (Vm86HltSkipReportDue (HaltCtx->Vm86HltNoopCount)) {
        Vm86HltPolicyLog (VmxExitCpuIndex (), Rip, HaltCtx->Vm86HltNoopCount,
                          (UINT64)Rflags);
      }
      return TRUE;
    }

    //
    // A real halt (IF or VIF set): the existing park path below.  Reset the
    // no-op streak: this HLT is not part of a no-wake polling loop.
    //
    HaltCtx->Vm86HltNoopCount = 0;

    //
    // RIP is already past the prefixes, so this retires exactly the HLT byte.
    //
    (VOID)VmxWrite (VMCS_GUEST_RIP, Rip + 1);
    HaltCtx->Vm86HaltRflags = (UINT64)Rflags;
    HaltCtx->Vm86HaltRsp    = (UINT64)(gGuestCurrent->OrigRsp & 0xFFFF);
    (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);   // 16-bit code, DPL 0
    (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x0093);   // data RW, DPL 0
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS,
                    ((UINT64)Rflags & ~(UINT64)BIT17) | (UINT64)BIT1);
    //
    // SDM Vol. 3C 26.3.1.5: an activity state other than ACTIVE requires the
    // STI/MOV-SS blocking bits (interruptibility state 0:1) to be clear, or VM
    // entry fails with InvalidGuestState (reason 33).  HandleHlt does the same
    // for the long-mode park; the VM86 park used to write the HLT activity
    // state without it, which was harmless only while no emulated VM86
    // instruction set those bits.  POP SS now does (V24-3 paired fix), so
    // `pop ss; hlt` would otherwise die on the next VM entry.  The HLT is the
    // instruction the shadow protected, so dropping it here is architecturally
    // right.
    //
    {
      UINTN    HltInterruptibility = 0;
      BOOLEAN  HltIntrRead = (BOOLEAN)(VmxRead (VMCS_GUEST_INTERRUPTIBILITY,
                                                &HltInterruptibility) == EFI_SUCCESS);

      if (HltIntrRead && (HltInterruptibility & 0x3) != 0) {
        (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                        HltInterruptibility & ~(UINTN)0x3);
      }
      if (EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_HLT))) {
        //
        // Cannot park the CPU; put the VM86 attributes back and let the caller
        // skip the HLT, exactly as before this was emulated.
        //
        (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x00F3);
        (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x00F3);
        (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)Rflags);
        if (HltIntrRead) {
          (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, HltInterruptibility);
        }
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VM86: HLT could not set the HLT activity state - skipping\n"));
        return FALSE;
      }
      //
      // P1.4 (v33): a halted VM86 guest is a park; no armed entry event may
      // survive into the entry that puts it there.
      //
      VmxClearEntryInterruptInfo (VmxExitCpuIndex ());
    }
    HaltCtx->Vm86HaltParked = TRUE;
    mVm86HaltCount++;
    if (mVm86HaltCount <= SSE42HV_VM86_HALT_DETAILS ||
        (mVm86HaltCount % SSE42HV_VM86_HALT_SUMMARY) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM86: HLT at rip=0x%lx -> halted (%lu halts), "
              "rsp=0x%lx\n",
              (UINT64)Rip, (UINT64)mVm86HaltCount,
              (UINT64)HaltCtx->Vm86HaltRsp));
    }
    return TRUE;
  }
  //
  // LGDT / LIDT: 0F 01 /2 and /3, memory operand.
  //
  if (B0 == 0x0F && B1 == 0x01) {
    UINT32  DtRegs[8];
    UINTN   DtIdx;

    //
    // v52 (audit C-1): the ModR/M byte is guest code at the guest's linear
    // address; fetch it through the checked accessor.  The decoded operand
    // bytes that follow (disp8/disp16/disp32) are consumed by
    // Vm86DecodeDtOperand from the same buffer below.
    //
    if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 2, &ModRm, 1)) {
      return FALSE;
    }
    Mod   = (UINT8)(ModRm >> 6);
    Reg   = (UINT8)((ModRm >> 3) & 7);
    Rm    = (UINT8)(ModRm & 7);
    //
    // Materialise the guest's GPRs once: the operand-address decoder below is
    // a pure function of the ModR/M bytes and this array, which is what lets
    // the boot KAT (VmxVm86DtOperandSelfTest) pin every addressing form
    // without a VMCS.  Eight VMREADs, and only a descriptor-table instruction
    // reaches them.
    //
    for (DtIdx = 0; DtIdx < 8; DtIdx++) {
      DtRegs[DtIdx] = (UINT32)X86GetGpr64 ((X86_GPR)DtIdx);
    }
    //
    // SGDT / SIDT: 0F 01 /0 and /1.  Some stubs save the firmware GDTR/IDTR
    // before installing their own; in VM86 this is privileged, so store the
    // current values through the guest DS base.
    //
    if (Reg == 0 || Reg == 1) {
      UINTN   StoreEa  = 0;
      UINTN   StoreLen;
      UINTN   StoreOp;
      UINT64  StoreDs;
      UINT64  StoreLimit;
      UINT64  StoreBase;

      StoreOp = Vm86FetchDtOperand ((UINT64)CsBase, (UINT64)Rip, Addr32,
                                    DtRegs, &StoreEa);
      if (StoreOp == VM86_DT_OPERAND_REGISTER) {
        return FALSE;                 // SGDT/SIDT have no register form
      }
      StoreLen = 3 + StoreOp;
      //
      // The operand is relative to the override segment (the thunk writes
      // "2E: sgdt"), not always DS.  v52 (audit C-1): validate the segment
      // base and route the store through the checked accessor.
      //
      if (!Vm86SegBase (SegPrefix, &StoreDs)) {
        return FALSE;
      }
      if (Reg == 0) {
        (VOID)VmxRead (VMCS_GUEST_GDTR_LIMIT, &StoreLimit);
        (VOID)VmxRead (VMCS_GUEST_GDTR_BASE, &StoreBase);
      } else {
        (VOID)VmxRead (VMCS_GUEST_IDTR_LIMIT, &StoreLimit);
        (VOID)VmxRead (VMCS_GUEST_IDTR_BASE, &StoreBase);
      }
      //
      // In VM86 the hardware tables are pinned to 0/0xFFFF (the IVT), so report
      // back what the guest itself programmed with LGDT/LIDT - the shadow holds
      // the pre-thunk values (seeded from the live GDTR/IDTR by
      // VmxSnapshotLongMode) until the thunk writes its own.  That keeps
      // SGDT/SIDT consistent with the guest's model of the world instead of
      // exposing our internal pinning.
      //
      if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode) {
        VMX_CPU_CONTEXT  *Ctx = &gVmxContext[VmxExitCpuIndex ()];

        if (Reg == 0) {
          StoreLimit = Ctx->Vm86ShadowGdtrLimit;
          StoreBase  = Ctx->Vm86ShadowGdtrBase;
        } else {
          StoreLimit = Ctx->Vm86ShadowIdtrLimit;
          StoreBase  = Ctx->Vm86ShadowIdtrBase;
        }
      }
      {
        UINT16  StoreLim16 = (UINT16)StoreLimit;
        UINT32  StoreBase32 = (UINT32)StoreBase;

        if (!Vm86WriteSeg (StoreDs, (UINT64)StoreEa, &StoreLim16, 2) ||
            !Vm86WriteSeg (StoreDs, (UINT64)StoreEa + 2, &StoreBase32, 4)) {
          return FALSE;
        }
      }
      VmxWrite (VMCS_GUEST_RIP, Rip + StoreLen);
      return TRUE;
    }
    if (Reg != 2 && Reg != 3) {
      return FALSE;
    }
    //
    // LGDT / LIDT from a VM86 guest must NOT take effect.  A VM86 guest has no
    // descriptor tables of its own: its vectors come from the real-mode IVT at
    // 0 (GDTR/IDTR base 0, limit 0xFFFF, set by VmxEnterVm86RealMode).  The
    // measured failure was the 16-bit code executing LIDT with a protected-mode
    // IDT: emulating it installed base 0x501C9000 / limit 0x5018, after which
    // every exception delivery in VM86 went through a long-mode IDT and failed
    // ("gate descriptor is not valid", millions of times), and no injected
    // exception could ever be delivered.  Skip the instruction and keep the IVT;
    // the stub's own SGDT/SIDT/LGDT/LIDT dance is satisfied by doing nothing,
    // because it re-loads the same tables when it returns to protected mode.
    //
    if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode) {
      VMX_CPU_CONTEXT  *Ctx = &gVmxContext[VmxExitCpuIndex ()];
      UINTN            SkipLen;
      UINTN            ShadowEa = 0;
      UINTN            ShadowOp;
      UINT64           DsBase = 0;

      ShadowOp = Vm86FetchDtOperand ((UINT64)CsBase, (UINT64)Rip, Addr32,
                                     DtRegs, &ShadowEa);
      if (ShadowOp == VM86_DT_OPERAND_REGISTER) {
        return FALSE;
      }
      SkipLen = 3 + ShadowOp;
      //
      // The pseudo-descriptor lives at the override segment's base + EA: the
      // thunk's "2E: lgdt" is CS-relative.  Reading DS+EA instead is what
      // installed a garbage GDTR (see the comment in the prefix loop).
      // v52 (audit C-1): the base and the six operand bytes are guest state;
      // validate the base and read the bytes through the checked accessor.
      //
      if (!Vm86SegBase (SegPrefix, &DsBase)) {
        return FALSE;
      }

      //
      // A VM86 guest has no descriptor tables of its own (its vectors are the
      // IVT at 0), so the hardware GDTR/IDTR stay at 0/0xFFFF.  Record what the
      // guest *wrote* in the shadow fields and report it back on SGDT/SIDT, so
      // the program sees exactly the value it programmed instead of noticing
      // that its LGDT/LIDT vanished.
      //
      {
        UINT16  ShadowLim16 = 0;
        UINT32  ShadowBase32 = 0;

        if (!Vm86ReadSeg (DsBase, (UINT64)ShadowEa, &ShadowLim16, 2) ||
            !Vm86ReadSeg (DsBase, (UINT64)ShadowEa + 2, &ShadowBase32, 4)) {
          return FALSE;
        }
        if (Reg == 2) {
          Ctx->Vm86ShadowGdtrLimit = ShadowLim16;
          Ctx->Vm86ShadowGdtrBase  = ShadowBase32;
        } else {
          Ctx->Vm86ShadowIdtrLimit = ShadowLim16;
          Ctx->Vm86ShadowIdtrBase  = ShadowBase32;
        }
      }
      //
      // V32/A2: LGDT/LIDT from a VM86 thunk is not rare - the S3/Clover paths
      // execute thousands of them (measured: 775-1300 lines per boot), and each
      // line is ~80 characters inside VMX root with IF=0 (~7 ms at 115200).
      // Keep the first few and every 1024th as a liveness/sanity sample; the
      // thunk's own shadow fields are what the guest reads back, and a real
      // regression (wrong base/limit) shows up in the first samples.
      //
      mGdtrLogged++;
      if ((mGdtrLogged <= 8) || ((mGdtrLogged % 1024) == 0)) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] VM86: %a virtualised at rip=0x%lx -> base=0x%lx limit=0x%lx\n",
                (Reg == 2) ? "LGDT" : "LIDT", (UINT64)Rip,
                (UINT64)((Reg == 2) ? Ctx->Vm86ShadowGdtrBase : Ctx->Vm86ShadowIdtrBase),
                (UINT64)((Reg == 2) ? Ctx->Vm86ShadowGdtrLimit : Ctx->Vm86ShadowIdtrLimit)));
        //
        // The GDT the stub installs is the one its post-thunk `jmp 0:...` looks
        // up, so name its first two descriptors when it is installed.
        //
        if (Reg == 2 && Ctx->Vm86ShadowGdtrBase != 0 &&
            Ctx->Vm86ShadowGdtrBase >= 0x1000 &&
            Ctx->Vm86ShadowGdtrBase + 16 <= 0xA0000) {
          UINT64  Gd0 = 0;
          UINT64  Gd1 = 0;

          //
          // v52 (audit C-1): the shadow GDTR base is guest-written and was
          // dereferenced raw here.  It is a diagnostic only; read it through
          // the checked accessor and accept only conventional low RAM.
          //
          if (Vm86ReadLinear (Ctx->Vm86ShadowGdtrBase, &Gd0, sizeof (Gd0)) &&
              Vm86ReadLinear (Ctx->Vm86ShadowGdtrBase + 8, &Gd1, sizeof (Gd1))) {
            DEBUG ((DEBUG_INFO, "[Sse42Hv]   GDT[0]=0x%lx GDT[1]=0x%lx\n", Gd0, Gd1));
          }
        }
      }      VmxWrite (VMCS_GUEST_RIP, Rip + SkipLen);
      (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, 0);
      (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
      (VOID)VmxWrite (VMCS_GUEST_IDTR_BASE, 0);
      (VOID)VmxWrite (VMCS_GUEST_IDTR_LIMIT, 0xFFFF);
      return TRUE;
    }
    {
      UINTN  DtOp = Vm86FetchDtOperand ((UINT64)CsBase, (UINT64)Rip, Addr32,
                                        DtRegs, &Ea);

      if (DtOp == VM86_DT_OPERAND_REGISTER) {
        return FALSE;                 // LGDT/LIDT have no register form
      }
      InsnLen = 3 + DtOp;
    }
    {
      UINT64  DsBase;
      UINT16  Limit;
      UINT32  Base32;
      //
      // CS-relative for the firmware's "2E: lgdt" - see Vm86SegBase.
      // v52 (audit C-1): validate the base and read the pseudo-descriptor
      // through the checked accessor.
      //
      if (!Vm86SegBase (SegPrefix, &DsBase) ||
          !Vm86ReadSeg (DsBase, (UINT64)Ea, &Limit, 2) ||
          !Vm86ReadSeg (DsBase, (UINT64)Ea + 2, &Base32, 4)) {
        return FALSE;
      }
      if (Reg == 2) {
        VmxWrite (VMCS_GUEST_GDTR_BASE, Base32);
        VmxWrite (VMCS_GUEST_GDTR_LIMIT, Limit);
        #if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_WARN, "[Sse42Hv] VM86: LGDT base=0x%lx limit=0x%lx\n",
                (UINT64)Base32, (UINT64)Limit));
        #endif
      } else {
        VmxWrite (VMCS_GUEST_IDTR_BASE, Base32);
        VmxWrite (VMCS_GUEST_IDTR_LIMIT, Limit);
        #if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_WARN, "[Sse42Hv] VM86: LIDT base=0x%lx limit=0x%lx\n",
                (UINT64)Base32, (UINT64)Limit));
        #endif
      }
      //
      // V36: evidence for the descriptor-table operand decode.  A SIPI-launched
      // VM86 guest is the OS's own AP trampoline: that is the one caller whose
      // pseudo-descriptor address was silently mis-computed (see
      // Vm86DecodeDtOperand), and the failure mode is a triple fault with no
      // other trace, so print the address the instruction really addresses and
      // the six bytes it reads there.  Bounded to the first few per boot: after
      // the trampoline has run this is silent for the rest of the boot, and a
      // healthy Linux/Clover boot prints nothing at all.
      //
      if (gVmxContext[VmxExitCpuIndex ()].SipiVm86Guest &&
          (mDtOperandLogged < 6)) {
        UINTN   OldEa   = 0;
        BOOLEAN HadOld  = FALSE;

        mDtOperandLogged++;
        //
        // The 16-bit-only reading of the same ModR/M: rm=101 is [di] and
        // rm=110 is [disp16].  Printed next to the correct answer so one log
        // line proves which address the pre-v36 handler used.
        //
        if (Addr32 && Mod == 0 && Rm == 5) {
          OldEa  = DtRegs[7] & 0xFFFF;
          HadOld = TRUE;
        } else if (Addr32 && Mod == 0 && Rm == 6) {
          UINT16  Disp16 = 0;

          //
          // v52 (audit C-1): the disp16 is guest code; fetch it checked.
          //
          if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 3, &Disp16, 2)) {
            return FALSE;
          }
          OldEa  = Disp16;
          HadOld = TRUE;
        }
        if (HadOld) {
          UINT16  OldLim = 0;
          UINT32  OldBase = 0;

          if (!Vm86ReadSeg ((UINT64)DsBase, (UINT64)OldEa, &OldLim, 2) ||
              !Vm86ReadSeg ((UINT64)DsBase, (UINT64)OldEa + 2, &OldBase, 4)) {
            return FALSE;
          }

          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] VM86 dt: SIPI guest %a at rip=0x%lx addr32=%u "
                  "ea=0x%lx -> dsbase+ea=0x%lx limit=0x%lx base=0x%lx "
                  "(16-bit decode would read 0x%lx: limit=0x%x base=0x%x)\n",
                  (Reg == 2) ? "LGDT" : "LIDT", (UINT64)Rip, (UINT32)(Addr32 ? 1 : 0),
                  (UINT64)Ea, (UINT64)(DsBase + Ea), (UINT64)Limit, (UINT64)Base32,
                  (UINT64)(DsBase + OldEa), (UINT32)OldLim, (UINT32)OldBase));
        } else {
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] VM86 dt: SIPI guest %a at rip=0x%lx addr32=%u "
                  "ea=0x%lx -> dsbase+ea=0x%lx limit=0x%lx base=0x%lx\n",
                  (Reg == 2) ? "LGDT" : "LIDT", (UINT64)Rip, (UINT32)(Addr32 ? 1 : 0),
                  (UINT64)Ea, (UINT64)(DsBase + Ea), (UINT64)Limit, (UINT64)Base32));
        }
      }
      VmxWrite (VMCS_GUEST_RIP, Rip + InsnLen);
      return TRUE;
    }
  }
  //
  // MOV CRn, r32: 0F 22 /r.  This is how the stub leaves VM86 (CR0.PE).
  //
  //
  // MOV r32, CRn: 0F 20 /r.  The Windows AP stub reads CR0 (then ORs 0x11)
  // before it writes it, so this has to work before the write path matters.
  // Read the architectural value the guest should see: CR0 without the bits we
  // force internally (VMXE lives in CR4, PG is always 1 here).
  //
  if (B0 == 0x0F && B1 == 0x20) {
    UINT8   CrModRm = 0;
    UINT8   RdCr;
    UINT8   RdGpr;
    UINT64  RdVal = 0;

    //
    // v52 (audit C-1): the ModR/M byte is guest code at a guest-controlled
    // linear address; fetch it through the checked accessor.
    //
    if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 2, &CrModRm, 1)) {
      return FALSE;
    }
    RdCr  = (UINT8)((CrModRm >> 3) & 7);
    RdGpr = (UINT8)(CrModRm & 7);

    if (RdCr == 0) {
      (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &RdVal);
    } else if (RdCr == 4) {
      (VOID)VmxRead (VMCS_CR4_READ_SHADOW, &RdVal);
    } else {
      return FALSE;
    }
    X86SetGpr64 ((X86_GPR)RdGpr, RdVal);
    VmxWrite (VMCS_GUEST_RIP, Rip + 3);
    return TRUE;
  }

  if (B0 == 0x0F && B1 == 0x22) {
    UINT8   CrModRm = 0;
    UINT8   CrNum;
    UINT8   Gpr;
    UINT64  Value;
    UINT64  Fixed1;

    //
    // v52 (audit C-1): checked fetch of the guest's ModR/M byte.
    //
    if (!Vm86ReadSeg ((UINT64)CsBase, (UINT64)Rip + 2, &CrModRm, 1)) {
      return FALSE;
    }
    CrNum = (UINT8)((CrModRm >> 3) & 7);
    Gpr   = (UINT8)(CrModRm & 7);
    Value = X86GetGpr64 ((X86_GPR)Gpr) & 0xFFFFFFFF;
    if (CrNum == 0) {
      //
      // Distinguish the two directions the stub uses MOV CR0 for:
      //
      //   PE=0 -> the firmware is *entering* real mode.  We are already in
      //           VM86 (VmxEnterVm86RealMode ran when the guest cleared PE),
      //           so the write has already been honoured; ignoring it and
      //           advancing is correct.  Leaving VM86 here - which this code
      //           used to do for every CR0 write - put the CPU back in long
      //           mode in the middle of the 16-bit teardown, after which every
      //           following real-mode byte #GP'd (the F0 3D 00 C0 9F 53 storm).
      //
      //   PE=1 -> the stub is returning to protected mode.  Restore the
      //           long-mode snapshot and resume at the guest's own RIP (the
      //           following far jump reloads CS from the GDT it just loaded).
      //
      {
        UINTN            ThunkCpu = VmxExitCpuIndex ();
        VMX_CPU_CONTEXT  *ThunkCtx = &gVmxContext[ThunkCpu];

        //
        // S3 wake chain: the OS's own wake vector is running as this CPU's
        // guest.  Its CR0.PE=1 write must CONTINUE FORWARD (design finding F4) -
        // the OS is building its own protected mode and long mode from here, so
        // restoring a long-mode snapshot would resume it at the hypervisor's
        // saved CS/RIP/CR3 in the middle of its resume.  Checked before the
        // GuestVm86Mode branch: the wake guest never sets that flag, so this is
        // the only place it can be routed to the forward path.
        //
        if (ThunkCtx->WakeGuestMode && ((Value & 1) != 0)) {
          VmxLeaveWakeGuest (ThunkCpu, (UINT64)(Rip + 3), Value);
          return TRUE;
        }
        //
        // ... and the opposite direction while it is still in VM86: CR0.PE=0 is
        // already the truth for a VM86 guest (it *is* real mode), so retire the
        // write instead of falling into the protected-mode branch, which would
        // leave VM86 in the wrong direction.
        //
        if (ThunkCtx->WakeGuestMode && ((Value & 1) == 0)) {
          VmxWrite (VMCS_GUEST_RIP, Rip + 3);
          return TRUE;
        }

        if (ThunkCtx->GuestVm86Mode) {
          //
          // Nested protected mode (PcdSse42HvThunkNestedPm): the guest's
          // `mov cr0` is a mode switch, not the thunk's return.  The classifier
          // decides which one, and the only transition that ends the thunk is
          // the guest restoring the caller's own CR0 with PG=1.
          //
          if (FeaturePcdGet (PcdSse42HvThunkNestedPm) && ThunkCtx->ThunkGuest) {
            VMX_THUNK_CR0_ACTION  ThunkAct;

            ThunkAct = VmxThunkCr0Action ((UINT64)Value, ThunkCtx->ThunkCallerCr0,
                                          TRUE, TRUE);
            switch (ThunkAct) {
            case VmxThunkCr0Vm86Stay:
              VmxWrite (VMCS_GUEST_RIP, Rip + 3);
              return TRUE;
            case VmxThunkCr0ToPm:
              if (EFI_ERROR (VmxEnterThunkPm (ThunkCpu, (UINT64)(Rip + 3),
                                              (UINT64)Value))) {
                VmxThunkRejectLoud (ThunkCpu, "nested PM entry failed",
                                    (UINT64)Rip, (UINT64)Value);
                Sse42HvPanicHalt (0xE4);
              }
              return TRUE;
            case VmxThunkCr0Return:
              VmxThunkReturnToCaller (ThunkCpu, (UINT64)(Rip + 3), (UINT64)Value);
              return TRUE;
            case VmxThunkCr0RejectPaging:
            default:
              VmxThunkRejectLoud (ThunkCpu,
                                  "mov cr0 with PG=1 inside the thunk",
                                  (UINT64)Rip, (UINT64)Value);
              Sse42HvPanicHalt (0xE4);
              return TRUE;
            }
          }
          if ((Value & 1) == 0) {                 // CR0.PE being cleared
            VmxWrite (VMCS_GUEST_RIP, Rip + 3);
            return TRUE;
          }
          VmxLeaveVm86RealMode (ThunkCpu, Value);
          //
          // GuestVm86Mode is now FALSE, so the dispatcher's resume tail will
          // copy the C-side Orig* shadow into the VMCS again - and that shadow
          // still holds the VM86 values (RFLAGS.VM=1, the 16-bit SP, the
          // pre-leave RIP).  Writing only VMCS_GUEST_RIP here was useless: the
          // tail overwrote RIP, RFLAGS and RSP with the stale VM86 state, and
          // the next entry died with "VMENTER FAIL: Enter to x86-64 guest with
          // RFLAGS.VM" (VM-entry failure basic=33, measured).  Publish the
          // long-mode values into the shadow as well so both write-back paths
          // agree.
          //
          gGuestCurrent->OrigRip    = Rip + 3;
          gGuestCurrent->OrigRsp    = ThunkCtx->Vm86SavedRsp;
          gGuestCurrent->OrigRflags = ThunkCtx->Vm86SavedRflags;
          VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
          //
          // The instruction after the `mov cr0` that sets PE is the thunk's
          // `jmp 0:strict dword 0` (EA xx xx xx xx 00 00), which is a legacy
          // encoding that does not exist in 64-bit mode - but IS valid in
          // IA-32e *compatibility* mode, which is exactly where real hardware
          // is after `mov cr0` sets PE with EFER.LME=1: LMA becomes 1 while CS
          // is still the 16-bit legacy descriptor the real-mode code used.  The
          // snapshot's CS (L=1) put the guest straight into 64-bit mode, where
          // that far jump is #UD - measured as an immediate triple fault at
          // RIP 0x93 (CS base 0x98000 + 3).  So keep CS 16-bit (D=0, G=0,
          // limit 0xFFFF) and let the far jump itself load the 64-bit CS from
          // the GDT the stub installed with LGDT.
          //
          (VOID)VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)ThunkCtx->Vm86SavedCsBase);
          (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
          (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);
          //
          // The far jump resolves through the GDTR the stub's LGDT set - which
          // we deferred (VM86 has no descriptor tables).  Publish it now,
          // otherwise the jump walks the restored long-mode GDT and lands on a
          // null descriptor.  The IDTR keeps the snapshot value: the 64-bit
          // epilogue reloads it a few bytes later, and the guest's LIDT image
          // was a 16-bit IDT that cannot deliver anything in this mode.
          //
          if (ThunkCtx->Vm86ShadowGdtrLimit != 0) {
            (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, (UINTN)ThunkCtx->Vm86ShadowGdtrBase);
            (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, ThunkCtx->Vm86ShadowGdtrLimit);
          }
          //
          // N8: the deferred values have now been published into the VMCS, so
          // the shadow must not outlive the thunk - a later SGDT/SIDT must
          // never report a table from a previous thunk.  The next entry
          // re-seeds it from the live GDTR/IDTR in VmxSnapshotLongMode.
          //
          ThunkCtx->Vm86ShadowGdtrBase  = 0;
          ThunkCtx->Vm86ShadowGdtrLimit = 0;
          ThunkCtx->Vm86ShadowIdtrBase  = 0;
          ThunkCtx->Vm86ShadowIdtrLimit = 0;
          return TRUE;
        }
      }
      {
        UINT64  RequestedCr0 = Value;      // exactly what the guest wrote
        UINTN   SpCpu        = VmxExitCpuIndex ();

        Fixed1 = AsmReadMsr64 (0x487);
        Value |= AsmReadMsr64 (0x486);
        Value &= Fixed1;
        //
        // The value came from the guest's own CR0 read (the read shadow carries
        // CD|NW from reset), so a round trip through `mov cr0` would put CD/NW
        // into the REAL guest CR0: the AP then runs with caches disabled
        // (~100x slowdown, Windows DPC_WATCHDOG_VIOLATION).  CD/NW are
        // guest-owned but must not be forced on; drop them like
        // VmxEnterVm86RealMode does.  Bochs accepts the entry either way, so
        // only the timing shows it.
        //
        Value &= ~((UINT64)(CR0_CD | CR0_NW));
        Value |= BIT31;                        // never leave paging off
        VmxWrite (VMCS_GUEST_CR0, Value);
        //
        // A SIPI-launched AP leaves VM86 here, through the guest's OWN
        // `mov cr0` - so this is the trigger point that must not depend on any
        // firmware event.  CloverEFI delivers neither ReadyToBoot nor
        // ExitBootServices dependably, which is exactly why the AP launch is
        // done through the VM86/VM-exit path in the first place; the same code
        // must serve OVMF (whose 2-CPU ExitBootServices hang came from the
        // firmware's own MpFuncs stub being resumed unpaged) and Clover.
        //
        // So from the first CR0 write out of VM86 until the guest itself writes
        // CR0 with PG=1, every CR3 write is deferred into ShadowCr3 and the CPU
        // keeps running on the identity tables.  The guest's own `CR0.PG=1`
        // write is the architectural commit point (HandleCrAccess installs
        // ShadowCr3 with LMA already correct), which is exactly the ordering
        // the firmware's Flat32Start expects: paging off -> `mov cr3` -> EFER
        // LME -> `bts eax,31 / mov cr0`.
        //
        // The arm is unconditional on the requested PG bit.  A freshly-SIPI'd
        // AP is architecturally unpaged (INIT/SIPI reset CR3 and CR0.PG), so
        // its first CR3 load is the initial page-table load - it can never
        // legitimately be a live switch, whatever the stub believes CR0 says.
        //
        {
          if (!gVmxContext[SpCpu].ShadowPaging) {
            UINTN  SpCr3 = 0;

            if (VmxRead (VMCS_GUEST_CR3, &SpCr3) == EFI_SUCCESS) {
              gVmxContext[SpCpu].ShadowCr3 = (UINT64)SpCr3;
            }
            gVmxContext[SpCpu].ShadowPaging = TRUE;
            //
            // The loadable EFER must lose LME/LMA now: the real CR0.PG is
            // forced to 1 below, and the processor refuses to load LME=1 while
            // paging is on (VM-entry failure reason 34).
            //
            VmxRefreshEferMsrList (&gVmxContext[SpCpu]);
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SIPI/VM86: shadow paging ON at the PE transition "
                    "(guest PG=%u, real CR3=0x%lx stays identity)\n",
                    (UINT32)((RequestedCr0 & BIT31) != 0),
                    (UINT64)gVmxHostBlock.Pdpt32Phys));
          } else if ((RequestedCr0 & BIT31) != 0) {
            //
            // Already armed and the guest re-asserted PG: same commit point as
            // HandleCrAccess, kept here so this path stays self-consistent if a
            // guest ever re-enters VM86 and leaves again.
            //
            gVmxContext[SpCpu].ShadowPaging = FALSE;
            if (gVmxContext[SpCpu].ShadowCr3 != 0) {
              (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)gVmxContext[SpCpu].ShadowCr3);
            }
            VmxRefreshEferMsrList (&gVmxContext[SpCpu]);
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SIPI/VM86: shadow paging OFF, guest CR3=0x%lx "
                    "restored\n", gVmxContext[SpCpu].ShadowCr3));
          }
          //
          // Publish the guest's own view: PG=0 (the architectural real-mode ->
          // protected-mode transition) is exactly what it wrote; a PG=1 request
          // keeps its bit set and only has its CR3 load deferred.
          //
          VmxWrite (VMCS_CR0_READ_SHADOW,
                    ((RequestedCr0 & BIT31) == 0) ? RequestedCr0 : Value);
        }
      }
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VM86: MOV CR0 -> 0x%lx (leaving VM86)\n", Value));
      #endif
      //
      // Protected mode from here: drop RFLAGS.VM so the next entry is no longer
      // a VM86 guest.  The stub's following far jump uses the GDT it just loaded.
      //
      if (VmxRead (VMCS_GUEST_RFLAGS, &Rflags) == EFI_SUCCESS) {
        Rflags &= ~(UINT64)BIT17;
        Rflags |= BIT1;
        VmxWrite (VMCS_GUEST_RFLAGS, Rflags);
        //
        // A SIPI trampoline launched as VM86 (SipiVm86Guest) is not gated by
        // GuestVm86Mode, so the dispatcher's generic write-back is suppressed
        // for as long as the VM86 state lasts.  Leaving VM86 ends it: publish
        // the protected-mode RIP/RFLAGS into the shadow and drop the flag, so
        // the write-back in this same exit stores the transition state instead
        // of restoring VM86 at the `mov cr0`.
        //
        gGuestCurrent->OrigRip    = Rip + 3;
        gGuestCurrent->OrigRflags = Rflags;
        gVmxContext[VmxExitCpuIndex ()].SipiVm86Guest = FALSE;
        {
          //
          // The read shadow is the CR0 the guest asked for at this transition
          // (both branches above publish RequestedCr0 there).  Printing it next
          // to the real value distinguishes the two cases that used to look
          // identical in the log: PG=0 -> shadow paging armed (deferred CR3,
          // the architectural sequence), PG=1 -> the stub thinks paging was
          // already on, which is exactly the lie that killed the firmware AP.
          //
          UINTN  Cr0View = 0;

          (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &Cr0View);
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] SIPI/VM86: CPU%lu left VM86 at rip=0x%lx -> "
                  "protected mode (cr0.real=0x%lx view=0x%lx shadowPaging=%u)\n",
                  (UINT64)(VmxExitCpuIndex ()),
                  (UINT64)(Rip + 3), (UINT64)Value, (UINT64)Cr0View,
                  (UINT32)(gVmxContext[VmxExitCpuIndex ()].ShadowPaging ? 1 : 0)));
        }
      }
        //
        //
        // The VM86 segments are data types (0xF3) for all six; with RFLAGS.VM
        // cleared the next entry needs a code type in CS or Bochs rejects it.
        // The stub far-jumps into the GDT it just loaded, which reloads CS
        // properly, but this entry has to be legal first.
        //
        VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);   // 16-bit code, DPL 0
        VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x0093);   // data, DPL 0
        VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, 0x0093);
        VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, 0x0093);
        VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, 0x10000);  // unusable
        VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, 0x10000);
        // Leaving VM86: #GP interception was only needed for the VM86
        // transitions, so drop it on this CPU.  The launch-time bitmap is
        // #UD-only (VmxSetupVmcsControls), so this restores exactly the
        // baseline every other CPU still has.
        //
        {
          UINTN  Bitmap = 0;
          if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
            (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                            (UINT32)(Bitmap & ~(UINTN)EXCEPTION_BITMAP_GP));
          }
        }
        //
        // N8: same hygiene on the non-snapshot leave path (an AP's SIPI
        // trampoline programs VM86 without VmxSnapshotLongMode): no
        // descriptor shadow survives the leave.
        //
        {
          VMX_CPU_CONTEXT  *LeaveCtx =
            &gVmxContext[VmxExitCpuIndex ()];

          LeaveCtx->Vm86ShadowGdtrBase  = 0;
          LeaveCtx->Vm86ShadowGdtrLimit = 0;
          LeaveCtx->Vm86ShadowIdtrBase  = 0;
          LeaveCtx->Vm86ShadowIdtrLimit = 0;
        }
    } else if (CrNum == 4) {
      VMX_CPU_CONTEXT  *Cr4Ctx = &gVmxContext[VmxExitCpuIndex ()];
      UINT64            RequestedCr4;

      //
      // Keep what the guest wrote for the read shadow: this is the CR4 view
      // the guest reads back, and it is the only place OSXSAVE can live (the
      // real field below is masked by CR4_FIXED1, where bit 18 is 0 on this
      // host).  The OS's S3 wake trampoline writes CR4 with CR4_STATE, which
      // includes OSXSAVE on an XSAVE-capable kernel; dropping it here would
      // make the resumed kernel read back a CR4 that contradicts the CPUID it
      // was suspended with.
      //
      RequestedCr4 = Value & ~(UINT64)CR4_VMXE;
      Fixed1 = AsmReadMsr64 (0x489);
      Value |= AsmReadMsr64 (0x488);
      Value &= Fixed1;
      Value |= BIT5;                         // PAE for the identity tables
      //
      // A guest MOV CR4 inside a VM86 thunk must not drop VME: without it
      // every subsequent INT n is a #GP and the BIOS call is lost.  VME is
      // only re-asserted when the entry path already proved that CR4_FIXED1
      // accepts it, so this cannot create an invalid guest state.
      //
      if (Cr4Ctx->GuestVm86Mode && Cr4Ctx->Vm86Vme) {
        Value |= BIT0;
      }
      VmxWrite (VMCS_GUEST_CR4, Value);
      VmxWrite (VMCS_CR4_READ_SHADOW, RequestedCr4);
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VM86: MOV CR4 -> 0x%lx\n", Value));
      #endif
    } else {
      return FALSE;
    }
    VmxWrite (VMCS_GUEST_RIP, Rip + 3);
    return TRUE;
  }
  return FALSE;
}
//
// ---- Exception identity diagnostic (Defect B) -----------------------------
//
// HandleException() re-injects an exception without advancing RIP, so a guest
// whose handler returns to the faulting instruction faults forever and every
// VM exit is reason 0.  To identify *which* instruction loops, dump the first
// few occurrences of each vector in full (vector, RIP, error code, CR2,
// CS/RFLAGS, CR0/CR3/CR4/EFER, instruction bytes) and keep a small (tag,RIP)
// histogram so the loop address stays visible after the dump budget is spent.
//
// Bounded by construction: fixed tables, capped output, no guest-memory loop,
// and the only memory access goes through the page walker, which reports
// failure instead of faulting.  It cannot livelock.
//
#define SSE42HV_FAULT_DUMP_PER_VECTOR  5
#define SSE42HV_FAULT_DUMP_TOTAL       24
#define SSE42HV_RIP_SAMPLE_SLOTS       8
#define SSE42HV_RIP_SAMPLE_PERIOD      50000
#define SSE42HV_RIP_SAMPLE_PRINTS      20

typedef struct {
  UINT32  Tag;     // guest exception vector, or 52 for a timer sample
  UINT64  Rip;
  UINT32  Count;
} SSE42HV_RIP_SAMPLE;

//
// Defect 5c: the RIP sampler and the fault dump are PER CPU.  They used to be
// plain globals updated with an unsynchronised read-modify-write, which two
// CPUs exiting concurrently could lose, and - worse - the 24-entry dump
// budget was shared, so one CPU stuck in a fault loop spent the whole budget
// and the other CPU's first (possibly informative) fault was never dumped.
// Per-CPU tables give each CPU its own sampler and its own budget; no lock is
// needed because only the owning CPU touches its entries.
//
STATIC UINT32             mFaultDumpPerVector[SSE42HV_MAX_VCPU][32];
STATIC UINT32             mFaultDumpTotal[SSE42HV_MAX_VCPU];
STATIC SSE42HV_RIP_SAMPLE mRipSamples[SSE42HV_MAX_VCPU][SSE42HV_RIP_SAMPLE_SLOTS];
STATIC UINT32             mRipSampleCount[SSE42HV_MAX_VCPU];
STATIC UINT32             mRipSamplePrints[SSE42HV_MAX_VCPU];

#if SSE42HV_EXIT_BATCH
//
// #UD exit batching instrument (V38).
//
// One #UD exit is one sample for the RIP sampler, no matter how many
// instructions the batch folded into it, so the sampler alone cannot say
// whether batching is possible.  These counters record the *batch length* of
// every exit that emulated at least one instruction:
//
//   Hist[n]  number of #UD exits whose batch emulated exactly n instructions
//            (n = 1 means the instruction after the #UD one was not
//            emulatable - i.e. a native instruction followed, or TF stopped
//            the batch - and is the count a batching scheme wants to minimise)
//   Exits    sum of Hist[]  (#UD exits that emulated something)
//   Emulated sum of n * Hist[n] (emulated instructions, batched or not)
//
// Printed next to the every-50000-samples RIP sample block, so a Windows boot
// leaves the histogram of the whole run in the COM2 log without a new print
// cadence.  Per CPU, like everything else on this path.
//
typedef struct {
  UINT32  Hist[SSE42HV_EXIT_BATCH_MAX + 1];
  UINT64  Exits;
  UINT64  Emulated;
} SSE42HV_EXIT_BATCH_STATS;

STATIC SSE42HV_EXIT_BATCH_STATS mBatchStats[SSE42HV_MAX_VCPU];
#endif


//
// VM86 unhandled-#GP skip accounting (defect 6c).
//
// Skipping an instruction advances RIP without doing what it says, so the
// architectural effect is lost and the only trace is the diagnostic below.
// That diagnostic used to be unconditional, which made one skipped BIOS call
// produce thousands of identical lines (measured: 2402 in a single Clover
// boot) and bury everything else in the log.  Report the first few sites in
// full, then one summary line every SSE42HV_VM86_SKIP_SUMMARY skips, so a
// skip that never stops is still visible - with its total count - after the
// detail budget is gone.
//
#define SSE42HV_VM86_SKIP_DETAILS  8
#define SSE42HV_VM86_SKIP_SUMMARY  200

STATIC UINT32             mVm86SkipCount;
STATIC UINT32             mVm86SkipDetails;
//
// v64: RUNAWAY SKIP TRIPWIRE.
//
// The skip fallback exists for firmware thunks whose unemulated instruction is
// individually harmless.  It is NOT progress, and the S3 PI defect proved what
// happens when a control transfer lands in it: 721,800 consecutive one-byte
// skips in 550 s, and the kernel executed nothing at all.  So count CONSECUTIVE
// skips - the streak is reset by any exit that is not itself a skip - and halt
// once it is longer than any legitimate thunk's.  The log then says "RUNAWAY",
// not "still skipping", and the machine stops instead of pretending to advance.
// The threshold is 65536: 80x the largest measured legitimate run (800 skips
// of a single BIOS instruction, before that instruction was emulated) so a
// different board firmware with a longer legitimate sequence still passes, and
// well below the 721,800 one-byte skips in 550 s of the S3 defect it exists to
// stop.  (v64 used 4096, only 5x the measured run - a margin for that one
// firmware, not for hardware in general.)  It still HALTS rather than only
// logging: a skip loop is not progress and would otherwise hang silently.
//
#define SSE42HV_VM86_SKIP_RUNAWAY  65536
STATIC UINT32             mVm86SkipStreak[SSE42HV_MAX_VCPU];
STATIC UINT8              mVm86SkipPending[SSE42HV_MAX_VCPU];
// One-shot log for the S3 wake guest's VM86 HLT idle (the `hlt; jmp $` loop
// re-faults once per iteration and must not print each time).
STATIC UINT32             mWakeHltIdleLogged;

STATIC
VOID
VmxSampleRip (
  IN UINT32  Tag,
  IN UINT64  Rip
  )
{
  UINTN               Index;
  UINTN               Victim;
  UINTN               CpuIndex;
  SSE42HV_RIP_SAMPLE  *Samples;
  UINT32              *Count;
  UINT32              *Prints;

  //
  // v37: the rip sampler is a diagnostic (16-slot scan + counters on every
  // intercepted exception) and measured at 3.6 us/exit, 1.8% of the emulated
  // PCMPISTRI exit.  PcdSse42HvExitDiag is FALSE in a shipped image, so the
  // compiler removes this body; diagnostic builds keep it.
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }

  CpuIndex = VmxExitCpuIndex ();
  Samples  = mRipSamples[CpuIndex];
  Count    = &mRipSampleCount[CpuIndex];
  Prints   = &mRipSamplePrints[CpuIndex];

  if (*Count != 0xFFFFFFFF) {
    (*Count)++;
  }

  Victim = 0;
  for (Index = 0; Index < SSE42HV_RIP_SAMPLE_SLOTS; Index++) {
    if (Samples[Index].Count == 0) {
      Samples[Index].Tag   = Tag;
      Samples[Index].Rip   = Rip;
      Samples[Index].Count = 1;
      break;
    }
    if (Samples[Index].Tag == Tag && Samples[Index].Rip == Rip) {
      Samples[Index].Count++;
      break;
    }
    if (Samples[Index].Count < Samples[Victim].Count) {
      Victim = Index;
    }
  }
  if (Index == SSE42HV_RIP_SAMPLE_SLOTS) {
    // Table full, no match: evict the coldest slot.
    Samples[Victim].Tag   = Tag;
    Samples[Victim].Rip   = Rip;
    Samples[Victim].Count = 1;
  }

  if ((*Count % SSE42HV_RIP_SAMPLE_PERIOD) != 0 ||
      *Prints >= SSE42HV_RIP_SAMPLE_PRINTS) {
    return;
  }
  (*Prints)++;
  for (Index = 0; Index < SSE42HV_RIP_SAMPLE_SLOTS; Index++) {
    if (Samples[Index].Count != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] rip-sample#%lu cpu%lu tag=%u rip=0x%lx hits=%lu\n",
              (UINT64)*Count, (UINT64)CpuIndex, (UINT32)Samples[Index].Tag,
              (UINT64)Samples[Index].Rip,
              (UINT64)Samples[Index].Count));
    }
  }

#if SSE42HV_EXIT_BATCH
  //
  // Batch-length histogram of this CPU, next to the sampler (same cadence).
  // Only non-zero bins are printed, so a workload with no batching
  // opportunities - the expected Windows shape - prints a single "h1=" term.
  //
  {
    UINTN  Bin;

    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] batch cpu%lu exits=%lu instr=%lu",
            (UINT64)CpuIndex, (UINT64)mBatchStats[CpuIndex].Exits,
            (UINT64)mBatchStats[CpuIndex].Emulated));
    for (Bin = 1; Bin <= SSE42HV_EXIT_BATCH_MAX; Bin++) {
      if (mBatchStats[CpuIndex].Hist[Bin] != 0) {
        DEBUG ((DEBUG_ERROR, " h%lu=%lu", (UINT64)Bin,
                (UINT64)mBatchStats[CpuIndex].Hist[Bin]));
      }
    }
    DEBUG ((DEBUG_ERROR, "\n"));
  }
#endif
}

//
// Execution-mode transition trace (deferred-CR3 / PG=0 illusion).
//
// Why this exists: the illusion's arming and disarming messages were
// DEBUG_WARN, and this firmware's debug mask is 0x80400040
// (INFO|VERBOSE|ERROR) - WARN is filtered out.  Measured consequence on the
// Windows 11 25H2 boot: the log showed
//   "LMA set while shadow paging was on: deferred CR3=0x1AB000 committed"
// without ever showing the illusion being ARMED, so the condition that armed
// it was invisible.  The per-CPU ring is always recorded and dumped by
// HandleTripleFault, so the sequence that led to a fault survives any print
// budget.  The per-event COM print itself is behind PcdSse42HvHotPathTrace
// (default FALSE): a COM2 line at 115200 baud is ~9 ms inside the exit path
// (IF=0), and Windows has 200 us-class timeouts in its early kernel/AP
// bring-up, so a CR3-switch storm must not write hundreds of lines there.
//
// Tags, numeric in the ring dump:
//   1 CR0w  guest `mov cr0`: A=requested CR0, B=previous CR0 read shadow, C=0
//   2 CR3s  guest `mov cr3` while the illusion is on: A=new CR3, B=old saved
//   3 CR3w  guest `mov cr3` with the illusion off: A=new, B=old live CR3
//   4 SPon  illusion ARMED: A=requested CR0, B=saved CR3, C=identity CR3
//   5 SPof  illusion DISARMED by a CR0.PG=1 write: A=CR3 restored
//   6 LMA   EFER.LMA re-derived: A=old EFER, B=new EFER, C=real CR0
//   7 LMAc  deferred CR3 COMMITTED at LMA set: A=new EFER, B=CR3, C=real CR0
//   8 EFER  guest WRMSR IA32_EFER: A=value written, B=shadow before, C=after
//
#define SSE42HV_MODE_EVT_SLOTS   16
#define SSE42HV_MODE_EVT_PRINTS  96

typedef struct {
  UINT32  Tag;
  UINT32  Cpu;
  UINT64  Rip;
  UINT64  A;
  UINT64  B;
  UINT64  C;
} SSE42HV_MODE_EVENT;

STATIC SSE42HV_MODE_EVENT  mModeEvents[SSE42HV_MAX_VCPU][SSE42HV_MODE_EVT_SLOTS];
STATIC UINT32              mModeEventNext[SSE42HV_MAX_VCPU];
STATIC UINT32              mModeEventPrints;

STATIC CONST CHAR8 *CONST mModeEventNames[] = {
  "?", "CR0w", "CR3s", "CR3w", "SPon", "SPof", "LMA", "LMAc", "EFER"
};

VOID
VmxTraceModeEvent (
  IN CONST CHAR8  *Tag,
  IN UINT64        A,
  IN UINT64        B,
  IN UINT64        C
  )
{
  UINTN  Cpu;
  UINTN  Slot;
  UINT32 TagId;
  UINTN  Cr0 = 0, Cr3 = 0, Rip = 0, CsBase = 0, Sh0 = 0, Sh4 = 0;

  if (Tag == NULL) {
    return;
  }
  TagId = 0;
  for (Slot = 1; Slot <= 8; Slot++) {
    if (AsciiStrCmp (Tag, mModeEventNames[Slot]) == 0) {
      TagId = (UINT32)Slot;
      break;
    }
  }
  Cpu = VmxExitCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  Slot = mModeEventNext[Cpu];
  mModeEventNext[Cpu] = (UINT32)((Slot + 1) % SSE42HV_MODE_EVT_SLOTS);
  mModeEvents[Cpu][Slot].Tag = TagId;
  mModeEvents[Cpu][Slot].Cpu = (UINT32)Cpu;
  mModeEvents[Cpu][Slot].Rip = (UINT64)gGuestCurrent->OrigRip;
  mModeEvents[Cpu][Slot].A   = A;
  mModeEvents[Cpu][Slot].B   = B;
  mModeEvents[Cpu][Slot].C   = C;

  if (mModeEventPrints >= SSE42HV_MODE_EVT_PRINTS) {
    return;
  }
  mModeEventPrints++;

  (VOID)VmxRead (VMCS_GUEST_RIP, &Rip);
  (VOID)VmxRead (VMCS_GUEST_CR0, &Cr0);
  (VOID)VmxRead (VMCS_GUEST_CR3, &Cr3);
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &Sh0);
  (VOID)VmxRead (VMCS_CR4_READ_SHADOW, &Sh4);
  //
  // While the illusion is armed the guest is a 32-bit unpaged stub that still
  // has a long-mode IDT loaded: an undeliverable #GP there parks Bochs in a
  // silent interrupt() loop.  Intercept it so DumpExceptionFault leaves a
  // record.  Bounded: only inside the illusion, and never cleared here (the
  // VM86 paths own their own arming/disarming).
  //
#if SSE42HV_ILLUSION_GP_TRACE
  if (gVmxContext[Cpu].ShadowPaging) {
    UINTN  SpBitmap = 0;
    if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &SpBitmap) == EFI_SUCCESS &&
        (SpBitmap & (UINTN)EXCEPTION_BITMAP_GP) == 0) {
      (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                      (UINT32)(SpBitmap | (UINTN)EXCEPTION_BITMAP_GP));
    }
  }
#endif
  if (FeaturePcdGet (PcdSse42HvHotPathTrace)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MODE %a cpu%lu rip=0x%lx csb=0x%lx cr0=0x%lx sh0=0x%lx "
            "cr3=0x%lx sh3=0x%lx sp=%u efer=0x%lx a=0x%lx b=0x%lx c=0x%lx\n",
            Tag, (UINT64)Cpu, (UINT64)Rip, (UINT64)CsBase, (UINT64)Cr0,
            (UINT64)Sh0, (UINT64)Cr3, gVmxContext[Cpu].ShadowCr3,
            (UINT32)(gVmxContext[Cpu].ShadowPaging ? 1 : 0),
            gVmxContext[Cpu].GuestEfer, A, B, C));
  }
  (VOID)Sh4;
}

//
// Dump the mode-event ring of every CPU (oldest first) plus the guest state the
// processor will load.  Called from the triple-fault handler: this is the only
// record of the sequence that produced an inconsistent RIP/CS/CR3.
//
STATIC
VOID
VmxDumpModeEvents (
  VOID
  )
{
  UINTN  Cpu;
  UINTN  i;

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    for (i = 0; i < SSE42HV_MODE_EVT_SLOTS; i++) {
      UINTN  Slot = (mModeEventNext[Cpu] + i) % SSE42HV_MODE_EVT_SLOTS;
      SSE42HV_MODE_EVENT  *E = &mModeEvents[Cpu][Slot];

      if (E->Tag == 0) {
        continue;
      }
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   ev%lu cpu%lu %a rip=0x%lx a=0x%lx b=0x%lx c=0x%lx\n",
              (UINT64)i, (UINT64)Cpu, mModeEventNames[E->Tag], E->Rip,
              E->A, E->B, E->C));
    }
  }
}

//
// AP LAUNCH TRACE (SSE42HV_AP_TRACE, default 0) - see Internal.h.
//
// Records, for every VM exit, exactly the state the CR0/CR3/EFER transition
// logic is about to read, and dumps the ring (plus the low-memory pages an AP
// or OS wake trampoline runs from) when the guest triple-faults.  The dump is
// the only record of the instruction sequence between "left VM86" and a wild
// branch: those instructions execute natively, so nothing else prints.
//
#if SSE42HV_AP_TRACE

typedef struct {
  UINT32  Reason;
  UINT32  MsrIndex;     ///< for MSR exits: the MSR number (ECX on WRMSR)
  UINT64  Rip;          ///< guest RIP at the exit
  UINT64  Cr0;          ///< real guest CR0 (what the processor loads)
  UINT64  Sh0;          ///< CR0 read shadow (the guest's view)
  UINT64  Cr3;          ///< real guest CR3
  UINT64  Efer;         ///< guest EFER shadow
  UINT64  EferLoad;     ///< EFER the VM-entry MSR-load list will load
  UINT64  Qual;         ///< exit qualification
  UINT64  ShadowCr3;
  UINT32  ShadowPaging;
  UINT32  Pad;
} SSE42HV_AP_TRACE_REC;

STATIC SSE42HV_AP_TRACE_REC  mApTrace[SSE42HV_MAX_VCPU][SSE42HV_AP_TRACE_DEPTH];
STATIC UINT32                mApTraceNext[SSE42HV_MAX_VCPU];

STATIC
VOID
VmxApTraceRecord (
  IN UINT16              Basic,
  IN GUEST_CPU_STATE     *Guest
  )
{
  UINTN                Cpu = VmxExitCpuIndex ();
  SSE42HV_AP_TRACE_REC *R;
  UINTN                V = 0;

  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  R = &mApTrace[Cpu][mApTraceNext[Cpu] % SSE42HV_AP_TRACE_DEPTH];
  R->Reason = (UINT32)Basic;
  R->MsrIndex = 0;
  if ((Basic == 31) || (Basic == 32)) {          // RDMSR / WRMSR
    V = 0;
    if (VmxRead (VMCS_EXIT_QUALIFICATION, &V) == EFI_SUCCESS) {
      R->MsrIndex = (UINT32)(V & 0xFFFFFFFFull);
    }
    if (Basic == 32) {
      R->MsrIndex = (UINT32)Guest->Rcx;
    }
  }
  R->Rip = Guest->OrigRip;
  V = 0; (VOID)VmxRead (VMCS_GUEST_CR0, &V); R->Cr0 = (UINT64)V;
  V = 0; (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &V); R->Sh0 = (UINT64)V;
  V = 0; (VOID)VmxRead (VMCS_GUEST_CR3, &V); R->Cr3 = (UINT64)V;
  (VOID)VmxRead (VMCS_EXIT_QUALIFICATION, &V); R->Qual = (UINT64)V;
  R->Efer = gVmxContext[Cpu].GuestEfer;
  R->EferLoad = (gVmxContext[Cpu].MsrEntryLoad != NULL)
                  ? gVmxContext[Cpu].MsrEntryLoad[SSE42HV_VMX_MSR_LIST_EFER].MsrValue
                  : 0;
  R->ShadowCr3 = gVmxContext[Cpu].ShadowCr3;
  R->ShadowPaging = (UINT32)(gVmxContext[Cpu].ShadowPaging ? 1 : 0);
  R->Pad = 0;
  mApTraceNext[Cpu]++;
}

//
// Physical-memory hex dump from VMX root (diagnostic only).  v52 (audit C-1):
// the bytes go through VmxHostReadGuestPhysical (bounded, returns a status)
// instead of a raw host dereference, so a rig-injected bad address prints 0
// rather than turning a diagnostic into a root #PF.
//
STATIC
VOID
VmxApTraceMem (
  IN UINT64  Addr,
  IN UINTN   Length
  )
{
  UINTN  i;
  UINTN  j;

  if (Addr + Length > 0x100000000ULL) {
    return;
  }
  for (i = 0; i < Length; i += 16) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv]   mem 0x%lx:", Addr + i));
    for (j = 0; j < 16 && i + j < Length; j++) {
      UINT8  Byte = 0;

      (VOID)VmxHostReadGuestPhysical (NULL, Addr + i + j, &Byte, 1);
      DEBUG ((DEBUG_ERROR, " %02x", (UINTN)Byte));
    }
    DEBUG ((DEBUG_ERROR, "\n"));
  }
}

STATIC
VOID
VmxApTraceDump (
  IN UINTN  Cpu
  )
{
  UINT32  Count;
  UINT32  Start;
  UINT32  i;

  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  Count = mApTraceNext[Cpu];
  if (Count > SSE42HV_AP_TRACE_DEPTH) {
    Count = SSE42HV_AP_TRACE_DEPTH;
  }
  Start = (mApTraceNext[Cpu] + SSE42HV_AP_TRACE_DEPTH - Count) % SSE42HV_AP_TRACE_DEPTH;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] APTRACE cpu%lu: last %u exits (oldest first; "
          "r=exit reason, msr=ECX on RDMSR/WRMSR)\n",
          (UINT64)Cpu, (UINT32)Count));
  for (i = 0; i < Count; i++) {
    SSE42HV_AP_TRACE_REC  *R = &mApTrace[Cpu][(Start + i) % SSE42HV_AP_TRACE_DEPTH];
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   A%02u r=%u msr=0x%x rip=0x%lx cr0=0x%lx sh0=0x%lx "
            "cr3=0x%lx efer=0x%lx ld=0x%lx qual=0x%lx sp=%u scr3=0x%lx\n",
            (UINT64)i, (UINT32)R->Reason, (UINT32)R->MsrIndex, R->Rip,
            R->Cr0, R->Sh0, R->Cr3, R->Efer, R->EferLoad, R->Qual,
            (UINT32)R->ShadowPaging, R->ShadowCr3));
  }
}

#endif   // SSE42HV_AP_TRACE

//
// POST-EXITBOOTSERVICES HANDOFF TRACE (SSE42HV_POST_EBS_TRACE, default 0).
//
// Armed from the ExitBootServices notification, which runs as guest firmware
// code; printed from the VM-exit path, which runs from the relocated image.
// The arming value therefore travels through VmxHostSyncScalar, the same
// mechanism gCompatBsState uses (a plain global would leave the relocated
// copy - the one the exit path reads - untouched).
//
// Why one line per exit: after ExitBootServices the OS loader hands the CPU to
// the kernel, and the kernel's first phase prints nothing on any channel we
// can read.  "The machine went quiet" then admits three very different
// explanations - a bad handoff target, a kernel that dies before its debugger
// exists, a kernel that legitimately stops polling - and the guest state at
// each exit distinguishes them.  A RIP that the CR3 in force does not map is
// the signature of the three mode bugs this driver has already had, so the
// first exits and the first faults also get a page-table walk.
//
#if SSE42HV_POST_EBS_TRACE

STATIC UINT32  mPostBootLinesLeft;   // the relocated copy drives the exit path
STATIC UINT32  mPostBootWalks;
STATIC UINT32  mPostBootFaults;

//
// One compact line: does the guest's current CR3 map this linear address?
//
STATIC
VOID
VmxPostBootWalk (
  IN UINT64  Va
  )
{
  UINTN   Cr3;
  UINTN   Table;
  UINTN   Index;
  UINT64  Pml4e;
  UINT64  Pdpte;
  UINT64  Pde;
  UINT64  Pte;

  Pml4e = 0;
  Pdpte = 0;
  Pde   = 0;
  Pte   = 0;
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR3, &Cr3))) {
    return;
  }
  Table = (UINTN)Cr3 & ~(UINTN)0xFFF;
  Index = (UINTN)((Va >> 39) & 0x1FF);
  if (!EFI_ERROR (VmxHostReadGuestPhysical (
                    NULL, (UINT64)Table + Index * 8, &Pml4e, 8)) &&
      ((Pml4e & 1) != 0)) {
    Table = (UINTN)(Pml4e & 0x000FFFFFFFFFF000ULL);
    Index = (UINTN)((Va >> 30) & 0x1FF);
    if (!EFI_ERROR (VmxHostReadGuestPhysical (
                      NULL, (UINT64)Table + Index * 8, &Pdpte, 8)) &&
        ((Pdpte & 1) != 0) && ((Pdpte & BIT7) == 0)) {
      Table = (UINTN)(Pdpte & 0x000FFFFFFFFFF000ULL);
      Index = (UINTN)((Va >> 21) & 0x1FF);
      if (!EFI_ERROR (VmxHostReadGuestPhysical (
                        NULL, (UINT64)Table + Index * 8, &Pde, 8)) &&
          ((Pde & 1) != 0) && ((Pde & BIT7) == 0)) {
        Table = (UINTN)(Pde & 0x000FFFFFFFFFF000ULL);
        Index = (UINTN)((Va >> 12) & 0x1FF);
        (VOID)VmxHostReadGuestPhysical (
                NULL, (UINT64)Table + Index * 8, &Pte, 8);
      }
    }
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] POSTWALK va=0x%lx cr3=0x%lx pml4=0x%lx pdpt=0x%lx "
          "pd=0x%lx pt=0x%lx\n",
          Va, (UINT64)Cr3, Pml4e, Pdpte, Pde, Pte));
}

STATIC
VOID
VmxTracePostBootExit (
  IN UINT16  Basic,
  IN UINTN   Rip
  )
{
  UINTN   Cpu;
  UINTN   Cs;
  UINTN   Cr0;
  UINTN   Cr3;
  UINTN   Rflags;
  UINTN   IntInfo;
  UINTN   ErrCode;
  UINT64  Efer;
  UINT32  Seq;

  if (mPostBootLinesLeft == 0) {
    return;
  }
  mPostBootLinesLeft--;
  Seq = SSE42HV_POST_EBS_TRACE_LINES - mPostBootLinesLeft;
  Cpu = VmxExitCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  Cs      = 0;
  Cr0     = 0;
  Cr3     = 0;
  Rflags  = 0;
  IntInfo = 0;
  ErrCode = 0;
  (VOID)VmxRead (VMCS_GUEST_CS_SELECTOR, &Cs);
  (VOID)VmxRead (VMCS_GUEST_CR0, &Cr0);
  (VOID)VmxRead (VMCS_GUEST_CR3, &Cr3);
  (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Rflags);
  Efer = gVmxContext[Cpu].GuestEfer;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] POSTEBS n=%lu cpu%lu basic=%u rip=0x%lx cs=0x%lx "
          "cr0=0x%lx cr3=0x%lx efer=0x%lx\n",
          (UINT64)Seq, (UINT64)Cpu, (UINT32)Basic, (UINT64)Rip, (UINT64)Cs,
          (UINT64)Cr0, (UINT64)Cr3, Efer));
  if (Basic == VmxExitReasonExceptionNmi) {
    mPostBootFaults++;
    if (!EFI_ERROR (VmxRead (VMCS_RO_EXIT_INTERRUPT_INFO, &IntInfo))) {
      if ((IntInfo & VM_EXIT_INTR_ERROR_CODE_VALID) != 0) {
        (VOID)VmxRead (VMCS_RO_EXIT_INTERRUPT_ERROR, &ErrCode);
      }
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] POSTEBS exc cpu%lu vec=0x%lx int=0x%lx err=0x%lx "
              "cr2=0x%lx rflags=0x%lx\n",
              (UINT64)Cpu, (UINT64)VM_EXIT_INTR_VECTOR (IntInfo),
              (UINT64)IntInfo, (UINT64)ErrCode,
              (UINT64)mGuestCr2PerCpu[Cpu], (UINT64)Rflags));
    }
  }
  //
  // First few exits: is the instruction pointer mapped by the CR3 in force?
  // First few faults: the same for the faulting linear address.  Bounded.
  //
  if (mPostBootWalks < 4 ||
      (Basic == VmxExitReasonExceptionNmi && mPostBootWalks < 12)) {
    mPostBootWalks++;
    VmxPostBootWalk ((UINT64)Rip);
    if (Basic == VmxExitReasonExceptionNmi &&
        (mGuestCr2PerCpu[Cpu] >> 32) == 0) {
      VmxPostBootWalk ((UINT64)mGuestCr2PerCpu[Cpu]);
    }
  }
}

#endif // SSE42HV_POST_EBS_TRACE

//
// Arm the handoff trace.  Called from the ExitBootServices notification; the
// counter has to reach the relocated image's copy because the exit path runs
// from there.
//
VOID
VmxExitArmPostBootTrace (
  VOID
  )
{
#if SSE42HV_POST_EBS_TRACE
  //
  // Runtime switch, not a build switch: a shipped image keeps the diagnostic
  // PCD FALSE and pays nothing, while the rig firmware can ask "where did the
  // OS stop" without a second firmware build (see Internal.h).
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }
  mPostBootLinesLeft = SSE42HV_POST_EBS_TRACE_LINES;
  VmxHostSyncScalar (&mPostBootLinesLeft, sizeof (mPostBootLinesLeft));
#endif
}

//
// Physical-memory hex dump from VMX root.  Diagnostic only, and (v52, audit
// C-1) every byte goes through the bounded physical accessor rather than a raw
// host dereference, so a rig-supplied bad address prints 0 instead of faulting
// in root.  Only compiled when a diagnostic that uses it is enabled (an unused
// STATIC function is a build warning).
//
#if SSE42HV_STEP_TRACE || SSE42HV_WINPE_THUNK_SRC
STATIC
VOID
VmxDiagDumpPhys (
  IN UINT64  Addr,
  IN UINTN   Length
  )
{
  UINTN  i;
  UINTN  j;

  if (Addr + Length > 0x100000000ULL) {
    return;
  }
  for (i = 0; i < Length; i += 16) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv]   mem 0x%lx:", Addr + i));
    for (j = 0; j < 16 && i + j < Length; j++) {
      UINT8  Byte = 0;

      (VOID)VmxHostReadGuestPhysical (NULL, Addr + i + j, &Byte, 1);
      DEBUG ((DEBUG_ERROR, " %02x", (UINTN)Byte));
    }
    DEBUG ((DEBUG_ERROR, "\n"));
  }
}
#endif

//
// Bounded stack trace for the 64<->32-bit mode-switch window (the deferred-CR3 /
// PG=0 illusion).  Always compiled (DEBUG_ERROR, so the firmware's 0x80400040
// mask does not filter it) but bounded: a handful of lines per CPU.
//
// Why: the Windows 11 25H2 boot manager's thunk does
//     push rax / push rdx / push rcx ... pop rax / call rax
// so the call target is the guest's RCX *as pushed*, and a null target there
// was misread for a round as a lost stack slot.  Printing RSP plus the four
// dwords at RSP at the CR0 write (the instruction after the pushes) and again
// at the EFER write (the instruction before the pop) makes the two hypotheses
// distinguishable at a glance:
//   * same RSP and same contents, and the saved RAX/RDX match the values the
//     caller just materialised -> the guest itself pushed that RCX;
//   * RSP or contents differ -> our exit handling moved/lost the frame.
// The physical read is only taken while the illusion is ARMED, because that is
// exactly when the guest runs on our 1:1 identity tables (so RSP is a valid
// physical address).  Outside that window this prints the registers only.
//
#define SSE42HV_SPSTK_PRINTS  8

STATIC UINT32 mSpStkPrints;

VOID
VmxTraceIllusionStack (
  IN CONST CHAR8  *Tag
  )
{
  UINTN   Cpu;
  UINTN   Rip = 0;
  UINTN   Rsp = 0;
  UINTN   CsAr = 0;
  UINT32  Stk[4];

  //
  // v48 (audit M-09): ~8.7 ms per 16550 line from VMX root with IF=0.  This
  // trace is diagnostic-only; keep it out of shipped images.
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }

  if (Tag == NULL) {
    return;
  }
  Cpu = VmxExitCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU || mSpStkPrints >= SSE42HV_SPSTK_PRINTS) {
    return;
  }
  if (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr) != EFI_SUCCESS) {
    return;
  }
  //
  // Only 16/32-bit compatibility contexts are interesting here: a long-mode
  // guest (CS.L=1) is not a mode-switch thunk.
  //
  if (((CsAr >> 13) & 1) != 0) {
    return;
  }
  (VOID)VmxRead (VMCS_GUEST_RIP, &Rip);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);
  ZeroMem (Stk, sizeof (Stk));
  if (gVmxContext[Cpu].ShadowPaging && Rsp < 0x80000000ULL) {
    UINT8  StkBytes[sizeof (Stk)];

    //
    // v52 (audit C-1): RSP is guest state.  While the PG=0 illusion is armed
    // the guest's linear address IS its physical address (see the comment
    // above), so read the frame through the bounded physical accessor instead
    // of dereferencing a guest-chosen address raw.
    //
    if (!EFI_ERROR (VmxHostReadGuestPhysical (NULL, (UINT64)Rsp,
                                             StkBytes, sizeof (StkBytes)))) {
      CopyMem (Stk, StkBytes, sizeof (Stk));
    }
  }
  mSpStkPrints++;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] SPSTK %a cpu%lu rip=0x%lx rsp=0x%lx rax=0x%lx rcx=0x%lx "
          "rdx=0x%lx sp=%u stk=%08x %08x %08x %08x\n",
          Tag, (UINT64)Cpu, (UINT64)Rip, (UINT64)Rsp,
          gGuestCurrent->Rax, gGuestCurrent->Rcx, gGuestCurrent->Rdx,
          (UINT32)(gVmxContext[Cpu].ShadowPaging ? 1 : 0),
          Stk[0], Stk[1], Stk[2], Stk[3]));
}

#if SSE42HV_WINPE_THUNK_SRC
//
// RIG-SPECIFIC DIAGNOSTIC (Windows 11 25H2 WinPE): where the thunk's null call
// target comes from.  When this boot manager calls its 64->32-bit BIOS thunk it
// loads the 32-bit function pointer from a global (winload.exe+0x15C71E:
// `mov rbx,[rip+0x7ff43]` = the thunk entry) and passes the BIOS-call gate in
// RCX, which it read as `mov ecx,[rax]` with rax = *(winload.exe+0x1DC670).
// The three globals and both code sites are dumped once, so the null is visible
// at its source instead of only at the pop.
//
// The image is winload.exe loaded at 0x557000 (four independent RVA matches:
// thunk 0x179F88, helper 0x15C704, its continuation 0x15C72F, caller 0x2FD98).
// Re-derive the base for another image/run from those offsets.
//
#define SSE42HV_WINPE_THUNK_BASE  0x557000ULL
#define SSE42HV_WINPE_RVA_GLOBALS 0x1DC668ULL   // thunk / gate ptr / block ptr
#define SSE42HV_WINPE_RVA_HELPER  0x15C700ULL
#define SSE42HV_WINPE_RVA_CALLER  0x2FC80ULL

STATIC UINT32 mWinpeSrcPrints;

STATIC
VOID
VmxTraceWinpeThunkSource (
  VOID
  )
{
  UINT64  Base;
  UINT64  Gate;

  if (mWinpeSrcPrints != 0) {
    return;
  }
  mWinpeSrcPrints++;
  Base = SSE42HV_WINPE_THUNK_BASE;
  Gate = 0;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] WPSRC winload.exe base=0x%lx globals=0x%lx helper=0x%lx "
          "caller=0x%lx\n",
          Base, Base + SSE42HV_WINPE_RVA_GLOBALS,
          Base + SSE42HV_WINPE_RVA_HELPER, Base + SSE42HV_WINPE_RVA_CALLER));
  //
  // 0x1DC668 = &thunk entry, 0x1DC670 = BIOS-call gate pointer (the value the
  // caller loads into RCX indirectly), 0x1DC678 = the boot-manager block it was
  // taken from.
  //
  VmxDiagDumpPhys (Base + SSE42HV_WINPE_RVA_GLOBALS, 32);
  Gate = 0;
  //
  // v52 (audit C-1): rig diagnostic - read the guest-chosen gate pointer
  // through the bounded physical accessor, never raw.
  //
  (VOID)VmxHostReadGuestPhysical (NULL,
                                  Base + SSE42HV_WINPE_RVA_GLOBALS + 8,
                                  &Gate, sizeof (Gate));
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] WPSRC gate=0x%lx", Gate));
  if (Gate != 0 && Gate + 16 < 0x100000000ULL) {
    UINT32  GateWord = 0;

    (VOID)VmxHostReadGuestPhysical (NULL, Gate, &GateWord, sizeof (GateWord));
    DEBUG ((DEBUG_ERROR, " *(u32)gate=0x%08x\n", GateWord));
    VmxDiagDumpPhys (Gate, 16);
  } else {
    DEBUG ((DEBUG_ERROR, " (null: linear 0 is mapped and zeroed in this guest, "
            "so the dereference reads 0 instead of faulting)\n"));
    VmxDiagDumpPhys (0, 16);
  }
  VmxDiagDumpPhys (Base + SSE42HV_WINPE_RVA_HELPER, 48);
  VmxDiagDumpPhys (Base + SSE42HV_WINPE_RVA_CALLER, 32);
}
#endif   // SSE42HV_WINPE_THUNK_SRC

//
// Instruction single-step tracer for the PG=0 illusion (diagnostic).
//
// RFLAGS.TF + #DB interception turns every guest instruction into a VM exit for
// a bounded number of instructions, which is the only practical way to follow
// a mode switch that ends in a wild branch: the Bochs debugger is ~30x slower
// and a 4-minute boot would take hours.  Armed when the illusion arms, disarmed
// automatically when the budget is spent.
//
#if SSE42HV_STEP_TRACE
STATIC UINT32 mStepLeft[SSE42HV_MAX_VCPU];
STATIC UINT32 mStepPrints;
STATIC UINT32 mStepOneShot[SSE42HV_MAX_VCPU];

STATIC VOID VmxStepTraceArm (IN UINT32 Count);

/**
  One-shot arm for an S3 wake AP (diagnostic): single-step the instructions that
  follow the guest's WRMSR IA32_EFER while the PG=0 illusion is armed.  Only the
  non-BSP CPU of a tree that has reached S3ResumePrepare is traced, so a cold
  boot's AP bring-up does not consume the budget.
**/
VOID
VmxStepTraceArmWakeAp (
  IN UINT32  Count
  )
{
  UINTN  Cpu = VmxExitCpuIndex ();
  UINTN  Cr0Mask = 0;

  if (Cpu == 0 || Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  if (!gVmxContext[Cpu].S3WakeChain) {
    return;
  }
  if (mStepOneShot[Cpu] != 0) {
    return;
  }
  //
  // Only trace the CPU whose CR0 guest/host mask has lost PE|PG: that is the
  // state a parked AP is left in, and the state in which its own `mov cr0`
  // that sets PG produces no exit.  A healthy (cold-boot) AP is not traced, so
  // the one-shot budget is never spent before the S3 cycle.
  //
  if (VmxRead (VMCS_CR0_GUEST_HOST_MASK, &Cr0Mask) != EFI_SUCCESS) {
    return;
  }
  if ((Cr0Mask & (UINTN)(CR0_PE | CR0_PG)) == (UINTN)(CR0_PE | CR0_PG)) {
    return;
  }
  mStepOneShot[Cpu] = 1;
  VmxStepTraceArm (Count);
}

STATIC
VOID
VmxStepTraceArm (
  IN UINT32  Count
  )
{
  UINTN  Cpu = VmxExitCpuIndex ();
  UINTN  Rfl = 0;
  UINTN  Bitmap = 0;
  UINTN  Cr0 = 0;
  UINTN  Cr3 = 0;

  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  mStepLeft[Cpu] = Count;
  (VOID)VmxRead (VMCS_GUEST_CR0, &Cr0);
  (VOID)VmxRead (VMCS_GUEST_CR3, &Cr3);
  if (VmxRead (VMCS_GUEST_RFLAGS, &Rfl) == EFI_SUCCESS) {
    Rfl |= BIT8;
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Rfl);
    gGuestCurrent->OrigRflags |= BIT8;
  }
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP, (UINT32)(Bitmap | 2));   // #DB
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] STEP: %u instructions from rip=0x%lx cr0=0x%lx cr3=0x%lx "
          "efer=0x%lx sp=%u\n", Count, (UINT64)gGuestCurrent->OrigRip,
          (UINT64)Cr0, (UINT64)Cr3, gVmxContext[Cpu].GuestEfer,
          (UINT32)(gVmxContext[Cpu].ShadowPaging ? 1 : 0)));
  //
  // Diagnostic context for the Windows boot manager's 64->32-bit thunk: the
  // code around the PG=0 write, the stack it is about to pop a call target
  // from, and the page the S3 park stub reserved (0x9F000).
  //
  VmxDiagDumpPhys (0x6D0F80, 96);
  VmxDiagDumpPhys (0x6B3700, 96);
  VmxDiagDumpPhys ((UINT64)gGuestCurrent->OrigRsp - 16, 64);
  VmxDiagDumpPhys (0x9F000, 48);
}

//
// Log one traced instruction and keep (or stop) single-stepping.  Returns TRUE
// when the exit was consumed by the tracer.
//
STATIC
BOOLEAN
VmxStepTraceDb (
  VOID
  )
{
  UINTN  Cpu = VmxExitCpuIndex ();
  UINTN  Rip = 0, Rfl = 0, Rsp = 0, CsBase = 0, Bitmap = 0;

  if (Cpu >= SSE42HV_MAX_VCPU || mStepLeft[Cpu] == 0) {
    return FALSE;
  }
  mStepLeft[Cpu]--;
  (VOID)VmxRead (VMCS_GUEST_RIP, &Rip);
  (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Rfl);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  if (mStepPrints < 200) {
    UINT32  Stk[4];
    UINT8   StkBytes[sizeof (Stk)];

    ZeroMem (Stk, sizeof (Stk));
    //
    // v52 (audit C-1): the traced guest's RSP is guest state; read the frame
    // through the bounded physical accessor instead of dereferencing it raw.
    //
    if (!EFI_ERROR (VmxHostReadGuestPhysical (NULL, (UINT64)Rsp,
                                             StkBytes, sizeof (StkBytes)))) {
      CopyMem (Stk, StkBytes, sizeof (Stk));
    }
    mStepPrints++;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] STEP%03lu rip=0x%lx csb=0x%lx rsp=0x%lx rfl=0x%lx "
            "insn=%02x %02x %02x %02x %02x %02x %02x %02x "
            "stk=%08x %08x %08x %08x\n",
            (UINT64)(SSE42HV_STEP_TRACE_COUNT - mStepLeft[Cpu]),
            (UINT64)Rip, (UINT64)CsBase, (UINT64)Rsp, (UINT64)Rfl,
            (UINTN)gInsnBytes[Cpu][0], (UINTN)gInsnBytes[Cpu][1],
            (UINTN)gInsnBytes[Cpu][2], (UINTN)gInsnBytes[Cpu][3],
            (UINTN)gInsnBytes[Cpu][4], (UINTN)gInsnBytes[Cpu][5],
            (UINTN)gInsnBytes[Cpu][6], (UINTN)gInsnBytes[Cpu][7],
            Stk[0], Stk[1], Stk[2], Stk[3]));
  }
  gGuestCurrent->OrigRip = (UINT64)Rip;
  gGuestCurrent->OrigRsp = (UINT64)Rsp;
  gGuestCurrent->OrigRflags = (UINT64)Rfl;
  if (mStepLeft[Cpu] == 0) {
    Rfl &= ~(UINTN)BIT8;
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Rfl);
    gGuestCurrent->OrigRflags = (UINT64)Rfl;
    if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
      (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP, (UINT32)(Bitmap & ~2));
    }
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] STEP: budget spent, tracing off\n"));
  }
  return TRUE;
}
#endif   // SSE42HV_STEP_TRACE

STATIC
BOOLEAN
GetGuestBytes (
  IN  UINT64   Linear,
  OUT UINT8    *Buffer,
  IN  UINTN    Length,
  IN  BOOLEAN  Execute,
  OUT UINT32   *PfError
  )
{
  GUEST_PAGING_STATE  State;
  EFI_STATUS          Status;
  UINTN               Value;
  UINTN               CpuIndex;
  UINT32              LocalError;

  //
  // v52 (audit M-1): PfError is optional and four call sites pass NULL.  The
  // unconditional store wrote four zero bytes to linear 0 - the guest's INT 0
  // vector - on every VM86 skip diagnostic.  Never write through the pointer
  // unless the caller supplied one.
  //
  if (PfError != NULL) {
    *PfError = 0;
  }
  if (Buffer == NULL) {
    return FALSE;
  }
  SetMem (Buffer, Length, 0);
  ZeroMem (&State, sizeof (State));

  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR0, &Value))) {
    return FALSE;
  }
  State.Cr0 = (UINT64)Value;
  CpuIndex = VmxExitCpuIndex ();
  if ((CpuIndex < SSE42HV_MAX_VCPU) && gVmxContext[CpuIndex].ShadowPaging) {
    //
    // V34 (second-audit correction): while the PG=0 illusion is armed the
    // guest believes paging is OFF, so its linear addresses ARE physical, and
    // VMCS_GUEST_CR3 holds the identity PDPT this driver installed - not the
    // guest's own page tables (those are saved in ShadowCr3 for the moment the
    // guest re-enables PG).  Walking the identity table happens to give the
    // right answer, but walking it means treating a table the guest is not
    // using as authoritative, and a CR3 that is not a legal PAE PDPT (the
    // measured below-1MiB case) makes the walker fail on an address the guest
    // would read fine.  Treat the access as unpaged: that is the guest's view.
    //
    State.Cr0 &= ~(UINT64)CR0_PG;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR3, &Value))) {
    return FALSE;
  }
  State.Cr3 = (UINT64)Value;
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Value))) {
    return FALSE;
  }
  State.Cr4 = (UINT64)Value;
  if (EFI_ERROR (VmxRead (VMCS_GUEST_IA32_EFER, &Value))) {
    //
    // No GUEST_IA32_EFER field on first-gen VT-x.  Use the software shadow:
    // the old fallback read the *host* EFER, which is LMA=1 while a VM86 guest
    // is running, so the walker treated the 32-bit PAE PDPT as a PML4 and the
    // faulting instruction stayed invisible.  VmxSetGuestEfer keeps this
    // shadow in step with the guest (0, LME|LMA clear, while in VM86).
    //
    State.Efer = gVmxContext[VmxExitCpuIndex ()].GuestEfer;
  } else {
    State.Efer = (UINT64)Value;
  }
  if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_SELECTOR, &Value))) {
    State.Cpl = (UINT8)(Value & 3);
  }
  //
  // VM86 is CPL 3 even though the CS selector's RPL does not say so: a VM86
  // selector is a segment value, not a descriptor, and the pagination checks
  // the CPU actually applies are the CPL-3 (user) ones.
  //
  if (!EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Value)) && (Value & BIT17) != 0) {
    State.Cpl = 3;
  }
  State.PhysicalAddressBits = 36;

  if ((State.Cr0 & CR0_PG) == 0) {
    //
    // Paging off: the linear address is the physical address and the IA-32e
    // walker cannot be used.
    //
    return (BOOLEAN)(VmxHostReadGuestPhysical (NULL, Linear, Buffer, Length)
                     == EFI_SUCCESS);
  }

  LocalError = 0;
  if (Execute) {
    Status = GuestMemoryFetchLinearEx (
               &State, Linear, Buffer, Length,
               VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64, NULL,
               &LocalError, NULL);
  } else {
    Status = GuestMemoryReadLinearEx (
               &State, Linear, Buffer, Length,
               VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64, NULL,
               &LocalError, NULL);
  }
  if (PfError != NULL) {
    *PfError = LocalError;
  }
  return (BOOLEAN)(Status == EFI_SUCCESS);
}

//
// Print the guest's page-table entries for one linear address, using the guest
// CR3 from the VMCS and the VMX-root physical reader.  This shows *which* walk
// level refuses the translation (absent PDE vs. present=0 PTE, ...).
//
STATIC
VOID
DumpFaultPageWalk (
  IN UINT64  Va
  )
{
  UINTN   Cr3;
  UINT64  Pml4e;
  UINT64  Pdpte;
  UINT64  Pde;
  UINT64  Pte;
  UINT64  Table;
  UINTN   Index;

  Pml4e = 0;
  Pdpte = 0;
  Pde   = 0;
  Pte   = 0;

  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR3, &Cr3))) {
    return;
  }
  Table = (UINT64)Cr3 & ~0xFFFULL;
  Index = (UINTN)((Va >> 39) & 0x1FF);
  if (EFI_ERROR (VmxHostReadGuestPhysical (NULL, Table + Index * 8, &Pml4e, 8))) {
    return;
  }
  if ((Pml4e & 1) != 0) {
    Table = Pml4e & 0x000FFFFFFFFFF000ULL;
    Index = (UINTN)((Va >> 30) & 0x1FF);
    if (!EFI_ERROR (VmxHostReadGuestPhysical (NULL, Table + Index * 8, &Pdpte, 8)) &&
        ((Pdpte & 1) != 0) && ((Pdpte & BIT7) == 0)) {
      Table = Pdpte & 0x000FFFFFFFFFF000ULL;
      Index = (UINTN)((Va >> 21) & 0x1FF);
      if (!EFI_ERROR (VmxHostReadGuestPhysical (NULL, Table + Index * 8, &Pde, 8)) &&
          ((Pde & 1) != 0) && ((Pde & BIT7) == 0)) {
        Table = Pde & 0x000FFFFFFFFFF000ULL;
        Index = (UINTN)((Va >> 12) & 0x1FF);
        (VOID)VmxHostReadGuestPhysical (NULL, Table + Index * 8, &Pte, 8);
      }
    }
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   walk va=0x%lx cr3=0x%lx pml4e=0x%lx pdpte=0x%lx "
          "pde=0x%lx pte=0x%lx\n",
          Va, (UINT64)Cr3, Pml4e, Pdpte, Pde, Pte));

  //
  // Shape of the guest's identity map: how many 2-MiB PDEs are present in each
  // of the four page directories reachable from PDPT[0..3].  A full 4-GiB
  // identity map is 512 per directory; a small count means the decompressor
  // only mapped the ranges it expected to touch.
  //
  {
    UINT64  Counts[4];
    UINT32  Mask[16];
    UINTN   Dir;
    UINTN   Slot;

    SetMem (Mask, sizeof (Mask), 0);
    for (Dir = 0; Dir < 4; Dir++) {
      Counts[Dir] = 0;
      Table = (Pml4e & 0x000FFFFFFFFFF000ULL);
      Index = (UINTN)(((Va >> 39) & 0x1FF));
      (VOID)Index;
      if ((Pml4e & 1) == 0) {
        break;
      }
      if (EFI_ERROR (VmxHostReadGuestPhysical (
                       NULL, Table + ((UINT64)Dir * 8), &Pdpte, 8))) {
        break;
      }
      if (((Pdpte & 1) == 0) || ((Pdpte & BIT7) != 0)) {
        continue;
      }
      Table = Pdpte & 0x000FFFFFFFFFF000ULL;
      for (Slot = 0; Slot < 512; Slot++) {
        UINT64  Value = 0;
        if (EFI_ERROR (VmxHostReadGuestPhysical (
                         NULL, Table + ((UINT64)Slot * 8), &Value, 8))) {
          break;
        }
        if ((Value & 1) != 0) {
          Counts[Dir]++;
          if (Dir == 0) {
            Mask[Slot >> 5] |= (UINT32)(1u << (Slot & 31));
          }
        }
      }
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   pdn: dir0=%lu dir1=%lu dir2=%lu dir3=%lu\n",
            Counts[0], Counts[1], Counts[2], Counts[3]));
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   pd0m0: %08x %08x %08x %08x\n",
            Mask[0], Mask[1], Mask[2], Mask[3]));
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   pd0m1: %08x %08x %08x %08x\n",
            Mask[4], Mask[5], Mask[6], Mask[7]));
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   pd0m2: %08x %08x %08x %08x\n",
            Mask[8], Mask[9], Mask[10], Mask[11]));
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   pd0m3: %08x %08x %08x %08x\n",
            Mask[12], Mask[13], Mask[14], Mask[15]));
  }
}

/**
  Linear address of a guest RIP.

  A VM86 selector is a segment value, not a descriptor, so EIP is relative to
  CS.base and the fault dump must add it before asking the page walker (and
  before the instruction bytes can be fetched).  Every other mode already has
  the base folded in or uses a 0 base.
**/
STATIC
UINT64
GuestRipLinear (
  IN UINT64  Rip
  )
{
  UINTN  Rflags = 0;
  UINTN  CsBase = 0;

  if (VmxRead (VMCS_GUEST_RFLAGS, &Rflags) == EFI_SUCCESS &&
      (Rflags & BIT17) != 0 &&
      VmxRead (VMCS_GUEST_CS_BASE, &CsBase) == EFI_SUCCESS) {
    return (UINT64)CsBase + Rip;
  }
  return Rip;
}

STATIC
VOID
DumpExceptionFault (
  IN UINT32  Vector,
  IN UINTN   ExitIntrInfo
  )
{
  UINTN    Rip;
  UINT64   RipLinear;
  UINTN    ErrCode;
  UINTN    Cs;
  UINTN    Rflags;
  UINTN    Cr0;
  UINTN    Cr3;
  UINTN    Cr4;
  UINTN    Efer;
  UINT64   Cr2;
  UINT8    Bytes[16];
  UINT32   PfError;
  UINTN    CpuIndex;
  BOOLEAN  HaveBytes;
  BOOLEAN  HaveErrorCode;

  //
  // v48 (audit M-09): a fault dump is up to eight 100-character 16550 lines
  // emitted from VMX root with IF=0 - roughly 70 ms of blocked root time per
  // exception, 24 times per CPU.  That is exactly the v40 SIPI-loss class.
  // Shipped images keep the bounded counters but emit nothing; diagnostic
  // builds (PcdSse42HvExitDiag=TRUE) keep the full dump.
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }

  if (Vector >= 32) {
    return;
  }
  CpuIndex = VmxExitCpuIndex ();
  if (mFaultDumpPerVector[CpuIndex][Vector] >= SSE42HV_FAULT_DUMP_PER_VECTOR ||
      mFaultDumpTotal[CpuIndex] >= SSE42HV_FAULT_DUMP_TOTAL) {
    return;
  }
  mFaultDumpPerVector[CpuIndex][Vector]++;
  mFaultDumpTotal[CpuIndex]++;

  Rip          = 0;
  ErrCode      = 0;
  Cs           = 0;
  Rflags       = 0;
  Cr0          = 0;
  Cr3          = 0;
  Cr4          = 0;
  Efer         = 0;
  Cr2          = mGuestCr2PerCpu[VmxExitCpuIndex ()];
  HaveErrorCode = (ExitIntrInfo & VM_EXIT_INTR_ERROR_CODE_VALID) != 0;

  if (EFI_ERROR (VmxRead (VMCS_GUEST_RIP, &Rip))) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] EXC: GUEST_RIP unreadable\n"));
    return;
  }
  if (HaveErrorCode) {
    if (EFI_ERROR (VmxRead (VMCS_RO_EXIT_INTERRUPT_ERROR, &ErrCode))) {
      ErrCode = 0;
    }
  }
  VmxRead (VMCS_GUEST_CS_SELECTOR, &Cs);
  VmxRead (VMCS_GUEST_RFLAGS, &Rflags);
  VmxRead (VMCS_GUEST_CR0, &Cr0);
  VmxRead (VMCS_GUEST_CR3, &Cr3);
  VmxRead (VMCS_GUEST_CR4, &Cr4);
  RipLinear = GuestRipLinear ((UINT64)Rip);
  if (EFI_ERROR (VmxRead (VMCS_GUEST_IA32_EFER, &Efer))) {
    //
    // Same fallback as the emulator's paging state (EmulatorGetPagingState):
    // not every VMX implementation exposes the guest EFER field.  Do NOT read
    // the MSR - in VMX root it holds the HOST EFER (LMA=1) while a VM86 thunk
    // runs with GuestEfer=0, so the dump claimed LMA=1 for a guest that has
    // been in virtual-8086 mode for the whole thunk.  This is the twin of the
    // B1 fix and of the emulator's own fallback.
    //
    Efer = gVmxContext[VmxExitCpuIndex ()].GuestEfer;
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] EXC#%lu cpu%lu vec=%lu%a rip=0x%lx err=0x%lx cr2=0x%lx "
          "cs=0x%lx rflags=0x%lx\n",
          (UINT64)mFaultDumpTotal[CpuIndex], (UINT64)CpuIndex, (UINT32)Vector,
          (Vector == VECTOR_PF) ? "(#PF)" :
          ((Vector == VECTOR_UD) ? "(#UD)" :
           ((Vector == VECTOR_GP) ? "(#GP)" : "")),
          (UINT64)Rip, (UINT64)ErrCode, Cr2, (UINT64)Cs, (UINT64)Rflags));

  HaveBytes = GetGuestBytes (RipLinear, Bytes, sizeof (Bytes), TRUE, &PfError);
  if (HaveBytes) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   insn: %02x %02x %02x %02x %02x %02x %02x %02x"
            " %02x %02x %02x %02x %02x %02x %02x %02x\n",
            (UINTN)Bytes[0],  (UINTN)Bytes[1],  (UINTN)Bytes[2],
            (UINTN)Bytes[3],  (UINTN)Bytes[4],  (UINTN)Bytes[5],
            (UINTN)Bytes[6],  (UINTN)Bytes[7],  (UINTN)Bytes[8],
            (UINTN)Bytes[9],  (UINTN)Bytes[10], (UINTN)Bytes[11],
            (UINTN)Bytes[12], (UINTN)Bytes[13], (UINTN)Bytes[14],
            (UINTN)Bytes[15]));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   insn: unavailable (walk of rip failed, pferr=0x%x)\n",
            (UINT32)PfError));
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   cr0=0x%lx cr3=0x%lx cr4=0x%lx efer=0x%lx err-valid=%a\n",
          (UINT64)Cr0, (UINT64)Cr3, (UINT64)Cr4, (UINT64)Efer,
          HaveErrorCode ? "yes" : "no"));

  //
  // Faulting-address determination.  CR2 is not preserved across the VM exit
  // on this implementation (it reads 0 in VMX root), but on a #PF exit the
  // exit qualification carries the faulting linear address - on a data write
  // it must equal the instruction's computed operand (RAX-4 here) - so use it
  // and cross-check the guest's own page tables at that address.
  //
  {
    UINTN    Qual = 0;
    UINT64   FaultVa;
    UINT8    Prev[16];
    UINT32   PrevError = 0;

    VmxRead (VMCS_EXIT_QUALIFICATION, &Qual);
    FaultVa = (UINT64)Qual;
    if (FaultVa == 0) {
      FaultVa = Cr2;
    }

    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   gpr: rax=0x%lx rbx=0x%lx rdx=0x%lx rsp=0x%lx\n",
            gGuestCurrent->Rax, gGuestCurrent->Rbx, gGuestCurrent->Rdx,
            gGuestCurrent->OrigRsp));

    if (Vector == VECTOR_PF) {
      UINT8    Probe;
      UINT32   MapError = 0;
      BOOLEAN  Mapped;

      Mapped = GetGuestBytes (FaultVa, &Probe, 1, FALSE, &MapError);
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   #PF faddr=0x%lx mapped-now=%a walk-pferr=0x%x "
              "P=%u W=%u U=%u I=%u\n",
              FaultVa, Mapped ? "yes" : "no", (UINT32)MapError,
              (UINT32)(ErrCode & 1), (UINT32)((ErrCode >> 1) & 1),
              (UINT32)((ErrCode >> 2) & 1), (UINT32)((ErrCode >> 4) & 1)));
      DumpFaultPageWalk (FaultVa);

      //
      // Where the guest's #PF handler lives: with an iret-only stub the
      // reinjected fault returns straight to the faulting store and loops.
      //
      {
        UINT8   Gate[16];
        UINTN   IdtBase = 0;
        UINT64  Offset;

        if (!EFI_ERROR (VmxRead (VMCS_GUEST_IDTR_BASE, &IdtBase)) &&
            !EFI_ERROR (VmxHostReadGuestPhysical (
                          NULL, (UINT64)IdtBase + (14 * 16), Gate, 16))) {
          Offset = (UINT64)Gate[0] | ((UINT64)Gate[1] << 8) |
                   ((UINT64)Gate[6] << 16) | ((UINT64)Gate[7] << 24) |
                   ((UINT64)Gate[8] << 32) | ((UINT64)Gate[9] << 40) |
                   ((UINT64)Gate[10] << 48) | ((UINT64)Gate[11] << 56);
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv]   idt14: base=0x%lx off=0x%lx sel=0x%x attr=0x%x\n",
                  (UINT64)IdtBase, Offset,
                  (UINT32)(Gate[2] | (Gate[3] << 8)), (UINT32)Gate[5]));
        }
      }
    }

    if (RipLinear >= 16 &&
        GetGuestBytes (RipLinear - 16, Prev, sizeof (Prev), TRUE, &PrevError)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   prev: %02x %02x %02x %02x %02x %02x %02x %02x"
              " %02x %02x %02x %02x %02x %02x %02x %02x\n",
              (UINTN)Prev[0],  (UINTN)Prev[1],  (UINTN)Prev[2],
              (UINTN)Prev[3],  (UINTN)Prev[4],  (UINTN)Prev[5],
              (UINTN)Prev[6],  (UINTN)Prev[7],  (UINTN)Prev[8],
              (UINTN)Prev[9],  (UINTN)Prev[10], (UINTN)Prev[11],
              (UINTN)Prev[12], (UINTN)Prev[13], (UINTN)Prev[14],
              (UINTN)Prev[15]));
    }
  }
}


//
// ---- #UD exit batching (V38) ---------------------------------------------
//
// After a #UD instruction has been emulated, the emulator would return to the
// guest (VMRESUME) and the instruction after it would execute natively.  If
// that instruction is *also* one this hypervisor must emulate (the guest would
// #UD on it), the same exit can emulate it in place and repeat, turning N
// exits into one.
//
// The "must emulate" predicate is exactly the one the #UD interception uses:
// EmulatorEmulate() returning EFI_SUCCESS at that RIP.  There is no second
// opcode table to keep in step with the emulator.  The speculative call is
// rolled back unless it succeeded, so the batch commits only whole,
// successfully emulated instructions:
//
//   * A fault raised by an instruction inside the batch (#PF/#GP from its
//     memory operand, #UD from a malformed form, #NM/#XM from the XMM guards,
//     a non-canonical address) is NOT injected from here: the batch stops
//     before that instruction, the guest's RIP is left at it, and the guest
//     executes it itself, so the fault is delivered by the hardware at the
//     same RIP with the same architectural state.  EmulatorEmulate() advances
//     RIP only on success, and every handler reads its memory operands before
//     writing its result, so the rollback only has to cover the register
//     state an aborted handler may have touched on its way to the fault.  The
//     guest register file (GPRs, RIP, RFLAGS, RSP, XMM) and the emulated
//     MXCSR are snapshotted per attempt and restored on a failed attempt.
//     XCR0 needs no rollback: XSETBV either commits (success, part of the
//     batch) or raises #GP without modifying XCR0.
//
//   * RIP/RFLAGS/RSP are written back once, after the last instruction of the
//     batch; the VMCS sees exactly the state the last emulated instruction
//     left.
//
//   * The STI/MOV-SS interruptibility shadow is consumed by the FIRST
//     instruction of the batch and cleared once afterwards (the same
//     architecturally correct boundary the single-shot path uses).
//
//   * RFLAGS.TF=1 disables batching entirely: every instruction must produce
//     its own #DB at its own boundary.  RFLAGS.RF is a one-instruction
//     qualifier: the instruction that has just been emulated is the one it
//     applied to, so it is cleared at that instruction boundary (once per
//     emulated instruction, and before the batch continues).  This is also
//     what stops RF from becoming sticky on Bochs, which does not model the
//     processor's clear-on-completion and otherwise leaves RF=1 set forever
//     after the first reinjected fault.
//
//   * The loop is bounded (SSE42HV_EXIT_BATCH_MAX) so a pathological guest
//     cannot keep the exit path for an unbounded time or delay an interrupt
//     indefinitely.
//
// Interrupts, checked against the current code (V32/A1): external-interrupt
// exiting is armed only for a VM86 phase (VmxSetVm86InterruptArming), so in
// long mode and in 32-bit protected mode a maskable interrupt is never a VM
// exit - the LAPIC delivers it to the guest.  While this loop runs we are in
// VMX root, and a VM exit enters root mode with IF=0 (VmxRootRflags in
// VmxExitAsm.S proves the assumption: "a VM exit loads RFLAGS with 0x2 and no
// root path executes STI").  An interrupt that arrives during the batch is
// therefore not taken in root mode and not lost: its IRR bit stays set in the
// LAPIC and the processor takes it at the first instruction boundary after
// the batch - which is the VMRESUME that ends it.  To the interrupt controller
// the batch is one longer instruction, not a hidden interrupt; the bound keeps
// that delay small.  SSE42HV_EXIT_BATCH_IF1_STOP=1 is available for the
// strictest policy (never batch while IF=1), at the cost of disabling the
// feature wherever the guest is interruptible.
//
// Tuning note (measured, see docs/V38_EXIT_BATCH.md): every hot #UD site in a
// Windows boot (POPCNT in page-frame loops, PCMPISTRI in wcsrchr/memcmp loops)
// is followed by a native instruction, so a batch almost always has length 1.
// With SSE42HV_EXIT_BATCH=0 the loop and its snapshot are compiled out.
//
#if SSE42HV_EXIT_BATCH
#if SSE42HV_EXIT_BATCH_PROBE
STATIC UINT8  mBatchProbeEntry[SSE42HV_MAX_VCPU];
STATIC UINT8  mBatchProbeReject[SSE42HV_MAX_VCPU];
#endif

STATIC
UINT32
VmxExitBatchEmulate (
  IN UINT32  FirstEmulated
  )
{
  GUEST_CPU_STATE  Snapshot;
  UINT32           SavedMxcsr;
  UINT32           Length;
  EFI_STATUS       Status;
  UINTN            BatchCpu;

  //
  // VM86 has its own interrupt model (V32/A1 still arms external-interrupt
  // exiting there, and the CPU ACKs the vector on the exit): do not fold
  // instructions behind that boundary.  The same per-CPU flags the #GP skip
  // path uses identify the VM86 phases (BSP thunk, SIPI trampoline, wake).
  //
  BatchCpu = VmxExitCpuIndex ();
#if SSE42HV_EXIT_BATCH_PROBE
  if (mBatchProbeEntry[BatchCpu] == 0) {
    mBatchProbeEntry[BatchCpu] = 1;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] batch-probe cpu%lu rip=0x%lx rflags=0x%lx "
            "vm86=%u/%u/%u max=%u\n",
            (UINT64)BatchCpu, gGuestCurrent->OrigRip,
            gGuestCurrent->OrigRflags,
            (UINT32)(gVmxContext[BatchCpu].GuestVm86Mode ? 1 : 0),
            (UINT32)(gVmxContext[BatchCpu].SipiVm86Guest ? 1 : 0),
            (UINT32)(gVmxContext[BatchCpu].WakeVm86Phase ? 1 : 0),
            (UINT32)SSE42HV_EXIT_BATCH_MAX));
  }
#endif
  if (gVmxContext[BatchCpu].GuestVm86Mode ||
      gVmxContext[BatchCpu].SipiVm86Guest ||
      gVmxContext[BatchCpu].WakeVm86Phase) {
    return FirstEmulated;
  }

  Length = FirstEmulated;
  while (Length < SSE42HV_EXIT_BATCH_MAX) {
    //
    // Single-step: the instruction after an emulated one must raise #DB at
    // this boundary, so nothing may be folded in behind it.
    //
    if ((gGuestCurrent->OrigRflags & BIT8) != 0) {
      break;
    }
    //
    // RF (resume flag) is a one-instruction qualifier: the processor clears it
    // when the instruction it applies to completes.  The instruction that just
    // completed is exactly the one RF applied to (RF is only ever set right
    // after a fault re-injection, or by the guest's own IRET/POPF for the next
    // instruction), so clear it here and the next instruction of the batch
    // runs with the architecturally correct RFLAGS.  Not clearing it is also
    // what made RF sticky on Bochs, which does not model the clear on native
    // retirement: every subsequent exit saw RF=1.
    //
    gGuestCurrent->OrigRflags &= ~(UINT64)BIT16;
#if SSE42HV_EXIT_BATCH_IF1_STOP
    if ((gGuestCurrent->OrigRflags & BIT9) != 0) {
      break;
    }
#endif
    CopyMem (&Snapshot, gGuestCurrent, sizeof (Snapshot));
    SavedMxcsr = XsaveGetGuestMxcsr ();
    Status     = EmulatorEmulate ();
    if (Status == EFI_SUCCESS) {
      Length++;
      continue;
    }
#if SSE42HV_EXIT_BATCH_PROBE
    if (mBatchProbeReject[BatchCpu] == 0) {
      mBatchProbeReject[BatchCpu] = 1;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] batch-reject cpu%lu st=%r rip=0x%lx rflags=0x%lx "
              "len=%lu\n",
              (UINT64)BatchCpu, Status, gGuestCurrent->OrigRip,
              gGuestCurrent->OrigRflags, (UINT64)Length));
    }
#endif
    //
    // Not an instruction this hypervisor emulates, or an instruction whose
    // emulation raised an architectural fault.  Either way the guest must see
    // it natively at this RIP: undo whatever the aborted attempt touched and
    // hand the instruction back to the guest.
    //
    CopyMem (gGuestCurrent, &Snapshot, sizeof (Snapshot));
    XsaveSetGuestMxcsr (SavedMxcsr);
    EmulatorClearPendingFault ();
    break;
  }
  return Length;
}
#endif

//
// GPR bracket across exception exits.  Defined with the other diagnostics
// below, but HandleException (above it in the file) must be able to mark the
// paths that legitimately emulate an instruction and therefore may write guest
// registers.  Everything else - in particular every re-injection - must leave
// all sixteen GPRs, RIP, RSP and RFLAGS bit-identical.
//
typedef enum {
  GprBracketPathReinject = 0,   // generic exception re-injection: NO writes allowed
  GprBracketPathUdEmulated,     // #UD emulated by the software emulator: writes allowed
  GprBracketPathVm86,           // VM86 privileged-instruction emulation / skip: allowed
  GprBracketPathDbTrace,        // #DB single-step tracer consumed: allowed
  GprBracketPathApPark          // NMI to a parked AP, re-park: allowed
} GPR_BRACKET_PATH;

STATIC
VOID
VmxGprBracketExpectWrites (
  IN GPR_BRACKET_PATH  Path
  );

/**
  A #GP taken inside the RING-0 REAL-MODE VIEW (VmxEnterWakeReal).

  The only architectural event that faults in that view is a real-mode selector
  operation protected mode cannot resolve: the transfer's own far jump to the
  OS's 16-bit wake vector (`EA`/`9A` with 16-bit operands).  That is not a fault
  on hardware - it is the handover to the OS - so it is emulated as a real-mode
  far transfer.  From there the OS's real-mode prologue runs in the VM86 wake
  guest (VmxEnterWakeVm86Vector), the construction the legacy FACS chain
  proves with this same kernel.

  Anything else in this view is a genuine fault in the firmware's transfer.  It
  HALTS, with a marker of its own, instead of being skipped: the VM86 skip
  policy exists for firmware thunks whose instructions are individually
  optional, and it is exactly what turned this defect into a 721,800-fault
  loop in which the kernel executed nothing.

  @retval TRUE   the transfer was handed over; the guest is in VM86 now.
  @retval FALSE  unhandled; the caller halts.
**/
STATIC
BOOLEAN
VmxWakeRealModeGp (
  VOID
  )
{
  UINTN    Cpu = VmxExitCpuIndex ();
  UINT64   Rip;
  UINT64   CsBase = 0;
  UINT64   Lin;
  UINT64   Offset = 0;
  UINT8    Bytes[16];
  UINTN    k = 0;
  UINTN    OpAt;
  UINTN    i;
  UINTN    OffSize;
  UINT8    Op;
  UINT32   Sel;
  BOOLEAN  OpSize32 = FALSE;

  if (Cpu >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  Rip = (UINT64)gGuestCurrent->OrigRip;
  if (VmxRead (VMCS_GUEST_CS_BASE, &CsBase) != EFI_SUCCESS) {
    return FALSE;
  }
  Lin = CsBase + Rip;
  if (!GetGuestBytes (Lin, Bytes, sizeof (Bytes), TRUE, NULL)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - the transfer's instruction bytes at "
            "linear 0x%lx are unreadable; halting instead of skipping\n", Lin));
    return FALSE;
  }
  while (k < sizeof (Bytes)) {
    UINT8  B = Bytes[k];

    if (B == 0x66) {                     // operand-size override
      OpSize32 = TRUE;
      k++;
      continue;
    }
    if ((B == 0x67) || (B == 0x2E) || (B == 0x36) || (B == 0x3E) ||
        (B == 0x26) || (B == 0x64) || (B == 0x65) ||
        (B == 0xF0) || (B == 0xF2) || (B == 0xF3)) {
      k++;
      continue;
    }
    break;
  }
  OpAt = k;
  if (OpAt >= sizeof (Bytes)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - prefix-only instruction stream at "
            "linear 0x%lx; halting instead of skipping\n", Lin));
    return FALSE;
  }
  Op = Bytes[OpAt];
  if ((Op != 0xEA) && (Op != 0x9A)) {    // jmp far / call far
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - #GP in the ring-0 real-mode transfer "
            "at linear 0x%lx is not a real-mode far transfer "
            "(opcode 0x%02x, bytes %02x %02x %02x %02x %02x %02x); halting "
            "instead of skipping\n",
            Lin, (UINTN)Op, (UINTN)Bytes[0], (UINTN)Bytes[1], (UINTN)Bytes[2],
            (UINTN)Bytes[3], (UINTN)Bytes[4], (UINTN)Bytes[5]));
    return FALSE;
  }
  OffSize = OpSize32 ? 4 : 2;
  if ((OpAt + 1 + OffSize + 2) > sizeof (Bytes)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - truncated far transfer at linear "
            "0x%lx; halting instead of skipping\n", Lin));
    return FALSE;
  }
  for (i = 0; i < OffSize; i++) {
    Offset |= (UINT64)Bytes[OpAt + 1 + i] << (8 * i);
  }
  Sel = (UINT32)Bytes[OpAt + 1 + OffSize] |
        ((UINT32)Bytes[OpAt + 2 + OffSize] << 8);
  //
  // In real mode the whole 16-bit value is the segment: selector 0x991D means
  // "base 0x991D0", and bit 2 (the protected-mode LDT/TI bit) has no meaning.
  // The real-mode wake vector must therefore NOT be rejected for having it set:
  // measured OVMF transfer `EA 00 00 1D 99` -> segment 0x991D, and the first
  // version of this decoder refused it as an "LDT selector".
  //
  // What IS checked is that base+offset is representable in the 1 MiB+64K
  // real-mode window, which VmxEnterWakeVm86Vector validates.
  //
  if (Offset > 0xFFFF) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - far transfer offset 0x%lx does not "
            "fit a 16-bit real-mode IP; halting instead of skipping\n", Offset));
    return FALSE;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: ring-0 real-mode transfer: far %a at rip=0x%lx "
          "-> %04x:%04x - handing over to the VM86 wake guest (the legacy "
          "chain's construction)\n",
          (Op == 0xEA) ? "jmp" : "call", Rip, Sel, (UINT32)Offset));
  if (EFI_ERROR (VmxEnterWakeVm86Vector (Cpu, Sel, (UINT32)Offset, TRUE))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: REFUSED - the VM86 wake-guest entry at "
            "%04x:%04x failed; halting instead of skipping\n", Sel, (UINT32)Offset));
    return FALSE;
  }
  return TRUE;
}

STATIC
EXIT_ACTION
HandleException (
  VOID
  )
{
  UINTN  ExitIntrInfo;
  UINTN  ExitIntrError;
  UINT8  Vector;
  EFI_STATUS  Status;

  if (EFI_ERROR (VmxRead (VMCS_RO_EXIT_INTERRUPT_INFO, &ExitIntrInfo))) {
    return ExitActionHalt;
  }
  if ((ExitIntrInfo & VM_EXIT_INTR_VALID) == 0) {
    return ExitActionHalt;
  }

  Vector = VM_EXIT_INTR_VECTOR (ExitIntrInfo);

#if SSE42HV_STEP_TRACE
  //
  // Single-step tracer: consume the #DB of a traced instruction without
  // delivering it to the guest (the guest never asked for this one).
  //
  if (Vector == 1 && VmxStepTraceDb ()) {
    VmxGprBracketExpectWrites (GprBracketPathDbTrace);
    return ExitActionResume;
  }
#endif

  //
  // #K: an NMI delivered to a SIPI-parked AP must not resume it at the stale
  // RIP it stopped on.  Drop it and re-enter the park state.
  //
  if ((Vector == 2) && VmxApParkedInHlt (VmxExitCpuIndex ())) {
    VmxReparkAp (VmxExitCpuIndex ());
    VmxGprBracketExpectWrites (GprBracketPathApPark);
    return ExitActionResume;
  }

  //
  // Defect B: identify the faulting instruction before the handler
  // emulates or re-injects anything.  A reinjected fault returns to the
  // same RIP and faults again, so this dump is the only place the loop
  // is observable.
  //
  if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_SAMPLE)) {
    VmxSampleRip ((UINT32)Vector, (UINT64)gGuestCurrent->OrigRip);
  }
  DumpExceptionFault ((UINT32)Vector, ExitIntrInfo);

    //
    // S3 PI 16-bit transfer: a #GP inside the RING-0 REAL-MODE VIEW is the
    // guest's real-mode far transfer (protected mode resolves the selector
    // through the GDT VmxEnterWakeReal deliberately emptied).  Hand it to the
    // wake guest's VM86 entry at the vector itself, or halt.  It is never
    // "skipped": a skipped byte inside a control transfer is a fabricated
    // instruction stream - the measured defect skipped 721,800 of them and the
    // kernel executed nothing.
    //
    if (Vector == 13 && gVmxContext[VmxExitCpuIndex ()].WakeRealMode) {
      if (VmxWakeRealModeGp ()) {
        VmxGprBracketExpectWrites (GprBracketPathVm86);
        return ExitActionResume;
      }
      return ExitActionHalt;
    }

    //
    // A #GP from a VM86 guest means a privileged instruction: emulate it.
    //
    if (Vector == 13 && HandleVm86Privileged ()) {
      VmxGprBracketExpectWrites (GprBracketPathVm86);
      return ExitActionResume;
    }

    //
    // A VM86 guest cannot receive an injected #GP: exception delivery uses the
    // IDT, and this guest's IDTR is the real-mode IVT (base 0, limit 0xFFFF),
    // so the gate is the IVT's bytes, delivery fails and recurses - Bochs logs
    // ~1.6 million "gate descriptor is not valid" lines in a single run and the
    // thunk never advances.  So an instruction the VM86 handler does not
    // emulate stops the CPU with a full dump: advancing RIP by the exit
    // instruction length was a blind guess that turned the following bytes into
    // an instruction the guest never wrote, and the real failure then showed up
    // somewhere unrelated.  A clean boot reaches this point zero times.
    //
    // The test is GuestVm86Mode OR SipiVm86Guest, not GuestVm86Mode alone:
    // that flag only marks a BSP real-mode thunk.  An AP launched into VM86 by
    // SipiSetupVm86Guest is a VM86 guest too (RFLAGS.VM is set), and gating on
    // GuestVm86Mode alone re-injected its unhandled #GP into the real-mode IVT
    // until the platform died.  Reading RFLAGS.VM here instead was measured to
    // perturb the SMP bring-up timing enough to re-open a latent "Booting SMP
    // configuration" hang, so the per-CPU flag is used: it is set and cleared
    // exactly around the AP's VM86 phase and touches nothing on the BSP.
    //
    if (gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode ||
        gVmxContext[VmxExitCpuIndex ()].SipiVm86Guest ||
        gVmxContext[VmxExitCpuIndex ()].WakeVm86Phase) {
      UINTN   SkipLen = 0;
      UINT8   B0 = 0;
      UINT8   B1 = 0;
      //
      // VM86 EIP is an offset from CS.base, so the instruction bytes live at
      // the LINEAR address, not at raw RIP.  The thunk runs at CS.base
      // 0x98000, and reading low memory instead of 0x98xxx both printed
      // useless bytes and fed the LOCK/REP heuristic below with whatever
      // happens to sit at physical 0-64K (it saw an 0xF0 and mis-sized the
      // skip, splitting "66 9D" into two one-byte skips).
      //
      UINT64  RipLin = GuestRipLinear ((UINT64)gGuestCurrent->OrigRip);

      (VOID)GetGuestBytes (RipLin, &B0, 1, TRUE, NULL);
      (VOID)GetGuestBytes (RipLin + 1, &B1, 1, TRUE, NULL);
      if ((VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &SkipLen) != EFI_SUCCESS) ||
          (SkipLen == 0) || (SkipLen > 15)) {
        SkipLen = 1;
      }
      //
      // S3 wake guest: HLT is privileged in VM86, so the OS's real-mode resume
      // code that ends in an idle HLT lands here.  The generic "skip one byte"
      // policy below resumes at the instruction after the HLT, but a real
      // `hlt; jmp $` loop jumps straight back, so it re-faults forever - and
      // the per-site logging turned that into a 46,000-line serial flood in
      // one measured wake.  Emulate the HLT explicitly: retire it, keep the
      // guest ACTIVE (the VMCS "HLT" activity state is ILLEGAL for a VM86
      // guest - its SS.DPL is 3 and VM entry validates SS.DPL==0 for HLT), log
      // the idle once, and resume.  Every iteration is one #GP exit, so
      // external interrupts and the timer are still checked and delivered:
      // this is a busy idle, not a stopped CPU.
      //
      if ((B0 == 0xF4) && gVmxContext[VmxExitCpuIndex ()].WakeVm86Phase) {
        UINTN  HltRip = gGuestCurrent->OrigRip + 1;

        (VOID)VmxWrite (VMCS_GUEST_RIP, HltRip);
        gGuestCurrent->OrigRip = HltRip;
        if (mWakeHltIdleLogged == 0) {
          mWakeHltIdleLogged = 1;
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] S3 WAKE: HLT idle at rip=0x%lx - VM86 HLT retired "
                  "as an idle; RIP continues at 0x%lx on the next entry\n",
                  (UINT64)(HltRip - 1), (UINT64)HltRip));
        }
        return ExitActionResume;
      }
      //
      // A LOCK/REP prefix on an instruction that cannot take it raises #GP
      // before the opcode is even decoded, and the exit instruction length for
      // such a #GP is just the prefix plus opcode (2 for "F0 3D ..."), so
      // skipping that many bytes lands in the middle of the real instruction
      // and the stream mis-aligns.  Drop only the prefix and let the rest of
      // the instruction execute normally; if it faults again, we are back here
      // with the prefix gone.
      //
      if ((B0 == 0xF0) || (B0 == 0xF2) || (B0 == 0xF3)) {
        SkipLen = 1;
      }
      //
      // DEBUG_ERROR, not WARN: the driver's PcdDebugPrintErrorLevel is
      // ERROR|INFO, so a WARN here would never reach the log and the opcode
      // that needs emulating would stay invisible.  DEBUG_ERROR survives in
      // RELEASE builds (measured: 2402 of these lines in one RELEASE Clover
      // boot), so the level itself is not the "silent in RELEASE" problem -
      // the VOLUME is.  Bound it: first few sites in full, then a periodic
      // summary that still names the site and carries the running total.
      //
      {
        UINTN    CsBase = 0;
        UINT8    Bytes[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
        UINTN    k;
        UINT32   SkipNo  = ++mVm86SkipCount;
        BOOLEAN  FirstFew = (BOOLEAN)(mVm86SkipDetails < SSE42HV_VM86_SKIP_DETAILS);
        BOOLEAN  Detailed = (BOOLEAN)(FirstFew ||
                                      ((SkipNo % SSE42HV_VM86_SKIP_SUMMARY) == 0));

        if (Detailed) {
          (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
          for (k = 0; k < sizeof (Bytes); k++) {
            (VOID)GetGuestBytes (RipLin + k, &Bytes[k], 1, TRUE, NULL);
          }
          //
          // V32/A2: the FIRST sites print at ERROR (a new unemulated instruction
          // is a real finding and must survive a shipped build's ERROR-only
          // level).  The periodic repeat prints at INFO: a thunk loop can reach
          // this line hundreds of thousands of times in one boot (measured:
          // ~900 ERROR lines per Clover boot before this split), and repeating
          // "still skipping" in VMX root with IF=0 costs more than it tells us.
          //
          if (FirstFew) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] VM86: unhandled #GP #%lu at cs=0x%lx rip=0x%lx "
                    "lin=0x%lx len=%lu bytes=%02x %02x %02x %02x %02x %02x %02x %02x"
                    " - unhandled\n",
                    (UINT64)SkipNo, (UINT64)CsBase, (UINT64)gGuestCurrent->OrigRip,
                    (UINT64)RipLin, (UINT64)SkipLen,
                    (UINTN)Bytes[0], (UINTN)Bytes[1], (UINTN)Bytes[2], (UINTN)Bytes[3],
                    (UINTN)Bytes[4], (UINTN)Bytes[5], (UINTN)Bytes[6], (UINTN)Bytes[7]));
          } else {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] VM86: still skipping #GP #%lu at rip=0x%lx "
                    "bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                    (UINT64)SkipNo, (UINT64)gGuestCurrent->OrigRip,
                    (UINTN)Bytes[0], (UINTN)Bytes[1], (UINTN)Bytes[2], (UINTN)Bytes[3],
                    (UINTN)Bytes[4], (UINTN)Bytes[5], (UINTN)Bytes[6], (UINTN)Bytes[7]));
          }
          if (FirstFew) {
            UINTN  Rfl = 0;
            UINTN  Cr0 = 0;
            UINTN  Cr4 = 0;
            UINTN  CsLim = 0;
            UINTN  CsAr = 0;
            UINTN  Cpu = VmxExitCpuIndex ();

            mVm86SkipDetails++;
            (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Rfl);
            (VOID)VmxRead (VMCS_GUEST_CR0, &Cr0);
            (VOID)VmxRead (VMCS_GUEST_CR4, &Cr4);
            (VOID)VmxRead (VMCS_GUEST_CS_LIMIT, &CsLim);
            (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr);
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv]   err=0x%lx rflags=0x%lx cr0=0x%lx cr4=0x%lx "
                    "cs.lim=0x%lx cs.ar=0x%lx vm86=%u efer=0x%lx rsp=0x%lx\n",
                    (UINT64)(ExitIntrInfo & 0xFFFF), (UINT64)Rfl, (UINT64)Cr0,
                    (UINT64)Cr4, (UINT64)CsLim, (UINT64)CsAr,
                    (UINT32)(gVmxContext[Cpu].GuestVm86Mode ? 1 : 0),
                    (UINT64)gVmxContext[Cpu].GuestEfer,
                    (UINT64)gGuestCurrent->OrigRsp));
            if (mVm86SkipDetails == SSE42HV_VM86_SKIP_DETAILS) {
              DEBUG ((DEBUG_ERROR,
                      "[Sse42Hv] VM86: %lu skip sites reported in full; further "
                      "skips print one line every %u\n",
                      (UINT64)mVm86SkipDetails,
                      (UINT32)SSE42HV_VM86_SKIP_SUMMARY));
            }
          }
        }

        //
        // V23-3 (regression vs v20): this branch used to halt unconditionally.
        // The v20 audit asked for "fail loudly" and that was right for Linux,
        // whose EFI stub drives no BIOS thunks - but Windows booted through
        // CloverEFI drives the BIOS display/RTC/disk thunks (INT 10h/13h/RTC)
        // as VM86 guests during winload/bootmgr, and one instruction the thunk
        // emulator does not know is enough to wedge the platform permanently
        // there.  Resolve it per environment, not per OS:
        //
        //   PcdSse42HvVm86GpHalt == TRUE  -> the loud halt (the fail-closed
        //                                    choice: a path that has never
        //                                    been measured must stop rather
        //                                    than skip silently);
        //   FALSE                         -> skip + resume (the PRAGMATIC
        //                                    choice, and what both the DEC and
        //                                    the DSC have always shipped: the
        //                                    measured evidence is zero
        //                                    unhandled VM86 #GP, but Windows
        //                                    booted through CloverEFI drives
        //                                    BIOS thunks, so a skip is the
        //                                    only safe default there).
        //
        // Reconciliation (v46 audit): an older comment called TRUE the "V41
        // shipping default"; that was wrong - DEC and DSC have always shipped
        // FALSE, and the private builds force FALSE.  The shipped profile is
        // answered at boot by a KAT line that prints the effective value
        // (DxeMain.c, ReadyToBoot), so this can no longer be archaeology.
        //
        // A real #GP cannot be injected into these guests: their IDTR is the
        // real-mode IVT, so exception delivery reads 4-byte "gates", fails and
        // recurses (measured: ~1.6M Bochs "gate descriptor is not valid" lines
        // and no forward progress).  The skip is therefore the fallback, and
        // the detailed dump above records exactly what was skipped - bounded
        // to SSE42HV_VM86_SKIP_DETAILS sites and a periodic summary.
        //
        if (FeaturePcdGet (PcdSse42HvVm86GpHalt)) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] VM86: unhandled #GP - halting instead of skipping the "
                  "instruction (RIP unchanged at 0x%lx, "
                  "PcdSse42HvVm86GpHalt=TRUE)\n",
                  (UINT64)gGuestCurrent->OrigRip));
          return ExitActionHalt;
        }

        if (Detailed) {
          //
          // V32/A2: first sites at ERROR (new finding survives a shipped
          // build), periodic repeats at INFO (diagnostic builds only) - a thunk
          // skip loop reaches this line hundreds of times per boot.
          //
          DEBUG ((FirstFew ? DEBUG_ERROR : DEBUG_INFO,
                  "[Sse42Hv] VM86: unhandled #GP #%lu at rip=0x%lx - skipping "
                  "%lu byte(s) and resuming (v20 policy; set "
                  "PcdSse42HvVm86GpHalt=TRUE to halt)\n",
                  (UINT64)SkipNo, (UINT64)gGuestCurrent->OrigRip,
                  (UINT64)SkipLen));
        }
        //
        // VM86 EIP is an offset from CS.base: advancing the guest's RIP field
        // is the architectural "instruction retired" update here.  The
        // dispatcher's generic RIP/RFLAGS/RSP write-back is skipped while any
        // of the VM86 flags is set, so write the VMCS explicitly.
        //
        {
          UINTN  StreakCpu = VmxExitCpuIndex ();

          if (StreakCpu < SSE42HV_MAX_VCPU) {
            mVm86SkipStreak[StreakCpu]++;
            mVm86SkipPending[StreakCpu] = 1;
            if (mVm86SkipStreak[StreakCpu] > SSE42HV_VM86_SKIP_RUNAWAY) {
              UINTN  RunRflags = 0;
              UINTN  RunCr0 = 0;
              UINTN  RunCpu = StreakCpu;

              (VOID)VmxRead (VMCS_GUEST_RFLAGS, &RunRflags);
              (VOID)VmxRead (VMCS_GUEST_CR0, &RunCr0);
              DEBUG ((DEBUG_ERROR,
                      "[Sse42Hv] VM86: *** RUNAWAY SKIP LOOP - %lu CONSECUTIVE "
                      "unemulated #GP skips (last rip=0x%lx, rflags=0x%lx "
                      "cr0=0x%lx, efer=0x%lx, vm86=%u/%u/%u) - halting: a skip "
                      "loop is not progress ***\n",
                      (UINT64)mVm86SkipStreak[StreakCpu],
                      (UINT64)gGuestCurrent->OrigRip, (UINT64)RunRflags,
                      (UINT64)RunCr0,
                      (UINT64)gVmxContext[RunCpu].GuestEfer,
                      (UINT32)(gVmxContext[RunCpu].GuestVm86Mode ? 1 : 0),
                      (UINT32)(gVmxContext[RunCpu].SipiVm86Guest ? 1 : 0),
                      (UINT32)(gVmxContext[RunCpu].WakeVm86Phase ? 1 : 0)));
              return ExitActionHalt;
            }
          }
        }
        gGuestCurrent->OrigRip += SkipLen;
        (VOID)VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
        VmxGprBracketExpectWrites (GprBracketPathVm86);
        return ExitActionResume;
      }
    }

  if (Vector != VECTOR_UD) {
    //
    // Not #UD - let it propagate.  Re-inject the same exception into
    // the guest and resume.
    //
#if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] exception vector=%lu (0x%lx) rip=0x%lx err=0x%lx reinjecting\n",
            (UINT64)Vector, (UINT64)Vector, (UINT64)gGuestCurrent->OrigRip,
            (UINT64)(ExitIntrInfo & 0xFFFF)));
#endif
      // Only the architectural bits of the exit-interrupt-information field
      // may be copied to the entry field (bits 31 and 10:0).  Passing the raw
      // value through leaked reserved bits into VM entry.
      //
      //
      // CR2 is NOT part of the VMCS guest/host state area: no VMX transition
      // switches it, and this implementation leaves it reading 0 in VMX root
      // (measured).  A #PF that is re-injected without restoring CR2 therefore
      // reaches the guest's fault handler with CR2 = 0 - and a handler that
      // "faults in" the page named by CR2 (Linux's decompressor does exactly
      // that in do_boot_page_fault()) then maps address 0 forever and makes no
      // progress.  The emulator's pending-fault path already writes CR2 before
      // injecting; the generic re-injection path must do the same, taking the
      // faulting linear address from the exit qualification (on a #PF exit it
      // is the address, and it matches the faulting instruction's operand).
      //
      if (Vector == VECTOR_PF) {
        UINTN  FaultLinear = 0;

        //
        // Exit qualification is authoritative for a reason-0 #PF: it is the
        // faulting linear address, and 0 is a perfectly ordinary one (the
        // first page of the address space - a Win32 guest faults there during
        // normal startup).  The old test also skipped the restore when the
        // address was 0, which conflated "VMREAD failed" with "the address is
        // 0" and delivered those faults to the guest with CR2 = 0: the
        // handler then "faults in" page 0 instead of the page it actually
        // touched.  Only a failed VMREAD is a reason not to touch CR2.
        //
        if (!EFI_ERROR (VmxRead (VMCS_EXIT_QUALIFICATION, &FaultLinear))) {
          mGuestCr2PerCpu[VmxExitCpuIndex ()] = (UINT64)FaultLinear;
          AsmWriteCr2 (FaultLinear);
        }
      }
      if (Vector == 2) {
        UINT64  Interruptibility = 0;

        //
        // V23-4: an NMI is re-injected through the entry-interruption-info
        // field, and VM entry rejects that while the guest interruptibility
        // state still carries the STI/MOV-SS blocking bits.  Those bits
        // describe the instruction the NMI interrupted - they gate maskable
        // interrupt recognition, not an asynchronous NMI - so clear bits 0:1
        // before the injection.  HandleHlt already does exactly this for the
        // HLT activity state; bit 3 (blocking by NMI) is architectural state
        // and is deliberately left alone.
        //
        if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS &&
            (Interruptibility & 0x3) != 0) {
          (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                          Interruptibility & ~(UINT64)0x3);
        }
      }
      //
      // MV2.  Inject through the shared helper: for a guest INT3/INTO the exit
      // interruption type is 6, and the entry instruction length must then be
      // the exit's length.  Writing 0 unconditionally is what makes VM entry
      // fail (and the exit path halt) on Penryn-class silicon.
      //
      VmxWriteEntryInterrupt ((UINT32)ExitIntrInfo & 0x80000FFF);
    if ((ExitIntrInfo & VM_EXIT_INTR_ERROR_CODE_VALID) != 0) {
      if (VmxRead (VMCS_RO_EXIT_INTERRUPT_ERROR, &ExitIntrError) != EFI_SUCCESS) {
        return ExitActionHalt;
      }
      VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, (UINT32)ExitIntrError);
    }
    return ExitActionResume;
  }

  //
  // It's #UD.  Try to emulate.
  //
  // The emulator is the one component on this path that is *allowed* to write
  // guest registers (CPUID, POPCNT, CRC32, XGETBV ...), so the bracket stops
  // treating a change as corruption from here on.  A #UD that reaches the
  // re-injection tail below also says emulated, which is the conservative
  // choice: the emulator may have decoded and partially updated state before
  // it reported failure, and that is a different investigation than "our
  // exception path scrambled a register".
  //
  VMX_BENCH_START (VmxBenchSlotUdPre);
  VmxGprBracketExpectWrites (GprBracketPathUdEmulated);
  EmulatorClearPendingFault ();
  VMX_BENCH_STOP (VmxBenchSlotUdPre);
  VMX_BENCH_START (VmxBenchSlotEmulator);
  Status = EmulatorEmulate ();
  VMX_BENCH_STOP (VmxBenchSlotEmulator);
  if (Status == EFI_SUCCESS) {
    VMX_BENCH_START (VmxBenchSlotUdPost);
    //
    // V38: one exit may emulate more than one instruction.  The first one is
    // the #UD instruction above; while the instruction at the updated RIP is
    // also one this hypervisor emulates, emulate it here too.  The helper
    // returns the number of instructions committed and leaves gGuestCurrent at
    // the boundary after the last of them (a failed speculative instruction is
    // rolled back).  With SSE42HV_EXIT_BATCH=0 the helper does not exist and
    // the block below sees exactly the single instruction it always did.
    //
#if SSE42HV_EXIT_BATCH
    {
      UINTN   BatchCpu = VmxExitCpuIndex ();
      UINT32  BatchLen;

      BatchLen = VmxExitBatchEmulate (1);
      if (BatchCpu >= SSE42HV_MAX_VCPU) {
        BatchCpu = 0;
      }
      mBatchStats[BatchCpu].Exits++;
      mBatchStats[BatchCpu].Emulated += BatchLen;
      //
      // BatchLen is >= 1 and <= SSE42HV_EXIT_BATCH_MAX by construction; the
      // guard is belt-and-braces for the array index.
      //
      mBatchStats[BatchCpu].Hist[MIN (BatchLen,
                                      (UINT32)SSE42HV_EXIT_BATCH_MAX)]++;
    }
#endif
    //
    // V32/B3: the emulated instruction retired, so apply the architectural
    // instruction-boundary effects the processor would have applied itself.
    //
    //   * GUEST_INTERRUPTIBILITY bits 0:1 (the STI / MOV-SS shadow).  The VMCS
    //     records "interrupts inhibited for the next instruction"; when that
    //     next instruction is the one emulated here, the CPU never executed it,
    //     so the hardware never cleared the shadow.  Leaving it set makes the
    //     guest non-interruptible for one extra instruction with no
    //     architectural reason, and VM entry rejects some injections while it
    //     is set (the same InvalidGuestState the interrupt-delivery path works
    //     around).  The shadow belongs to the first instruction of a batch and
    //     is consumed by it, so the clear happens once, after the batch.
    //
    //   * RFLAGS.TF: a debug trap (#DB) is raised at the instruction boundary
    //     after the instruction.  This IS that boundary.  #DB from TF is a
    //     TRAP: the processor pushes the EFLAGS image with TF SET (the
    //     instruction completed; the handler must iret with TF set to keep
    //     single-stepping) and clears TF only for the handler's own execution.
    //     v46 (audit): the old code cleared TF in the VMCS before injecting the
    //     #DB, so the pushed image lacked TF and the guest's single-step
    //     session silently ended after one instruction.  Leave TF in the VMCS;
    //     VM-entry event delivery performs the architectural clear for the
    //     handler.  RF is not set: a TF trap is not a fault and the
    //     instruction has completed.  (A batch never runs with TF=1: the helper
    //     stops after the first instruction, so this is that instruction's
    //     boundary.)
    //
    {
      UINT64  Interruptibility = 0;

      if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS &&
          (Interruptibility & 0x3) != 0) {
        (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                        Interruptibility & ~(UINT64)0x3);
      }
    }
    //
    // Write back RIP and RFLAGS the emulator has updated.
    //
    // V38: RF is a one-instruction qualifier and the instruction it applied to
    // has just completed (either as the batch's first instruction or as the
    // only one), so clear it here - the processor clears it on completion, and
    // not doing so made it sticky on Bochs (which does not model that clear)
    // and left every later exit with RF=1.  The batch helper relies on this
    // same boundary between the instructions it folds.
    //
    gGuestCurrent->OrigRflags &= ~(UINT64)BIT16;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    if ((gGuestCurrent->OrigRflags & BIT8) != 0) {
      //
      // TF stays set in the pushed EFLAGS image (see the comment above): only
      // RF was cleared.  The VMCS already carries the TF-set RFLAGS written a
      // few lines above, and VM-entry event delivery clears TF for the handler
      // after pushing the architectural image.
      //
      // DR6.BS: hardware sets it for a native #DB; a synthetic injected #DB
      // does not update DR6.  DR6 is not part of the VMCS guest-state area, so
      // a direct write here is what the guest reads in its handler.  The root
      // does not use the debug registers.
      //
      AsmWriteDr6 (VmxDr6AfterSingleStep (AsmReadDr6 ()));
      VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                              VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                              (VECTOR_DB & 0xFF));
    }
    VMX_BENCH_STOP (VmxBenchSlotUdPost);
    return ExitActionResume;
  }

  //
  // Architectural XMM guards from the emulator (Emulator.h): CR0.EM=1 or
  // CR4.OSFXSR=0 means #UD, CR0.TS=1 means #NM (vector 7, no error code).
  // EMULATOR_STATUS_XM is an unmasked SIMD floating-point exception raised by
  // an emulated SSE4.1 instruction (vector 19, #XM, no error code).
  // Guest RIP is deliberately NOT advanced: the instruction did not execute.
  // WIN-CRITICAL: Windows uses CR0.TS for lazy kernel FPU state; injecting
  // #NM is what lets its handler save the state instead of the emulator
  // silently clobbering XMM across a context switch.
  //
  if ((Status == EMULATOR_STATUS_UD) || (Status == EMULATOR_STATUS_NM) ||
      (Status == EMULATOR_STATUS_XM)) {
    UINTN  GuardVector = (Status == EMULATOR_STATUS_NM) ? VECTOR_NM
                       : (Status == EMULATOR_STATUS_XM) ? VECTOR_XM
                       : VECTOR_UD;

    VmxSetReinjectRf ();
    VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                            VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                            (GuardVector & 0xFF));
    return ExitActionResume;
  }

  // Guest paging faults discovered by the software walker must be
  // delivered as guest exceptions, not converted to #UD or host errors.
  {
    UINT8 FaultVector;
    UINT32 FaultError;
    UINT64 FaultCr2;
    if (EmulatorGetPendingFault (&FaultVector, &FaultError, &FaultCr2)) {
      if (FaultVector == VECTOR_PF) {
        //
        // CR2 is a per-logical-CPU architectural register, not a VMCS
        // field.  Restore it immediately before VM-entry so the guest's
        // #PF handler observes the faulting linear address.
        //
        // The index is bounds-checked here rather than taken from
        // VmxExitCpuIndex(): this is an EXIT_ACTION path, so the prescribed
        // answer for "this CPU has no slot" is to stop the exit, not to park
        // the CPU inside an accessor.
        //
        UINTN  PfCpu = VmxGetCurrentCpuIndex ();

        if (PfCpu >= SSE42HV_MAX_VCPU) {
          return ExitActionHalt;
        }
        mGuestCr2PerCpu[PfCpu] = FaultCr2;
        AsmWriteCr2 (FaultCr2);
        VmxSetReinjectRf ();
        VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                                VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                                VM_ENTRY_INTR_ERROR_CODE_VALID | VECTOR_PF);
        VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, FaultError);
        return ExitActionResume;
      }
      if (FaultVector == VECTOR_GP) {
        VmxSetReinjectRf ();
        VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                                VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                                VM_ENTRY_INTR_ERROR_CODE_VALID | VECTOR_GP);
        VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, 0);
        return ExitActionResume;
      }
    }
  }

  //
  // An instruction recognized by an emulator but rejected for an
  // architecturally invalid operand/value (EFI_DEVICE_ERROR) faults
  // with #GP(0), not #UD.  In particular XSETBV with an unsupported
  // XCR0 bit must raise #GP while leaving XCR0 unchanged.
  //
  if (Status == EFI_DEVICE_ERROR) {
    VmxSetReinjectRf ();
    VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                            VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                            VM_ENTRY_INTR_ERROR_CODE_VALID |
                            (VECTOR_GP & 0xFF));
    VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, 0);
    return ExitActionResume;
  }

  //
  // Not an instruction we handle.  Re-inject #UD so the guest sees
  // what it would have seen without the hypervisor.
  //
  // Log the opcode bytes: when a guest dies on a #UD, the instruction it could
  // not execute is the whole story, and the RIP alone does not identify it.
  //
  #if SSE42HV_TRACE_EXITS
  {
    //
    // gInsnBytes is per-CPU (UINT8[SSE42HV_MAX_VCPU][16]); an un-indexed
    // `gInsnBytes[0]` is the CPU-0 ROW, not byte 0, so the eight %02x
    // arguments below printed row pointers instead of the opcode bytes.
    //
    UINTN  TraceCpu = VmxGetCurrentCpuIndex ();

    if (TraceCpu >= SSE42HV_MAX_VCPU) {
      TraceCpu = 0;
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] #UD on unhandled insn at RIP=0x%lx bytes=%02x %02x %02x %02x "
            "%02x %02x %02x %02x\n",
            gGuestCurrent->OrigRip,
            gInsnBytes[TraceCpu][0], gInsnBytes[TraceCpu][1],
            gInsnBytes[TraceCpu][2], gInsnBytes[TraceCpu][3],
            gInsnBytes[TraceCpu][4], gInsnBytes[TraceCpu][5],
            gInsnBytes[TraceCpu][6], gInsnBytes[TraceCpu][7]));
  }
  #endif
  if (FeaturePcdGet (PcdSse42HvHaltOnUnhandledExit)) {
    return ExitActionHalt;
  }
  //
  // V3 (v0.25.10): inject #UD as a hardware exception (type=3), not
  // type=0 (external interrupt).  The prior code wrote
  // `VM_EXIT_INTR_VALID | (VECTOR_UD & 0xFF)` which left the type
  // field (bits 10:8) = 0 - "external interrupt".  On real Intel
  // silicon this fails the VM-entry interruption-info consistency
  // check (VM-instruction error 28), which C6 then halts on, so the
  // guest never saw the #UD it should have.  Use type=3 (hardware
  // exception); #UD does not require an instruction length.
  //
  VmxSetReinjectRf ();
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          (VECTOR_UD & 0xFF));
  return ExitActionResume;
}

//
// Other exits we tolerate silently.
//
// V32: reason-1 (external interrupt) exits only exist while a VM86 phase runs
// (or on a CPU that forces PIN_EXTERNAL_INTERRUPT_EXITING; see
// VmxSetVm86InterruptArming in Vmx.c).  In long mode and in 16/32-bit
// protected mode the guest receives maskable interrupts natively - the VMCS
// does not intercept them - so this handler is not on the steady-state path.
// Keeping it correct for VM86 still matters: there the CPU has already ACKed
// the interrupt on exit (EXIT_CTRL_ACK_INTR is armed together with the exit),
// and the vector must be pushed through the real-mode IVT by emulation.  If
// the guest cannot take it at the instant of the exit, the hypervisor owns it
// (its LAPIC ISR bit is set) and must deliver it later: inject it through
// VM-entry interruption information for a protected/long-mode guest, or push
// the real-mode frame for a VM86 guest.
//
// VMCS_RO_EXIT_INTERRUPT_INFO field layout (SDM -27.2.2):
//   bit 31     valid
//   bits 7:0   vector
//   bits 10:8  type (0=hw ext intr)
// We mirror it into VMCS_CTRL_ENTRY_INTERRUPT_INFO unchanged.
//
//
// Pending external-interrupt state, per CPU.
//
// A VM86 external interrupt exits with reason 1 and the CPU has already ACKed
// it, so the hypervisor owns it and must deliver it later if the VM86 guest is
// not ready right now.  Injecting it while the guest is STI/MOV-SS blocked or
// has IF=0 does not merely delay it - VM entry FAILS with InvalidGuestState
// (observed: "VM-entry failed; previous exit reason 1, this one 33").  So:
// deliver the real-mode frame only when the guest can take it, otherwise park
// the vector and enable interrupt-window exiting to be woken when it becomes
// interruptible.
//
//
// Pending external interrupts, per vCPU.
//
// This used to be a single slot (one UINT32 + one BOOLEAN per CPU).  That loses
// interrupts: an edge-triggered vector that the LAPIC has already ACKed is gone
// from the ISR the moment the guest takes it, so overwriting it cannot be
// repaired by the hardware re-raising - the classic recipe for a missed clock
// tick and a CLOCK_WATCHDOG_TIMEOUT.  A ring keeps deliveries in flight per CPU.
//
// V31 (C-2): depth 8 -> 64.  Every entry in this ring has ALREADY been
// acknowledged at the LAPIC (EXIT_CTRL_ACK_INTR is set), i.e. its In-Service
// bit is set and only an EOI can clear it.  An overflow therefore used to be
// unrecoverable: the evicted vector was never injected, no EOI ever arrived for
// it, and that priority class stayed blocked on that CPU forever (all vectors
// of equal or lower priority, including the OS's timer if it is the victim,
// simply stop).  Depth 64 makes an overflow need 64 *distinct* vectors pending
// while the guest cannot accept a single one, which the interrupt-window and
// HLT/MWAIT exits below already work to prevent.  The overflow path is kept as
// a last-resort backstop, and it now unblocks the class instead of wedging it.
//
#define SSE42HV_INTR_QUEUE_DEPTH  64

STATIC UINT32  mIntrQueue[SSE42HV_MAX_VCPU][SSE42HV_INTR_QUEUE_DEPTH];
STATIC UINT32  mIntrHead[SSE42HV_MAX_VCPU];
STATIC UINT32  mIntrTail[SSE42HV_MAX_VCPU];
STATIC UINT32  mIntrDropped[SSE42HV_MAX_VCPU];

/**
  End-of-interrupt to the real local APIC, from VMX root.

  REMOVED in v33 (P2.3).  It was used by the queue-overflow backstop and by the
  VM86 delivery-failure path; both now drop and count instead.  The reason is
  the one the audit gives: an xAPIC EOI retires the LAPIC's current
  highest-priority in-service bit, which is not necessarily the vector being
  abandoned, so a "cleanup" EOI can block an unrelated class forever or
  double-deliver.  Tracking the in-service stack would be a much larger change
  than the failure it prevents, and both call sites are backstops.
**/

/** Interrupt priority class of a vector: the high nibble (SDM PPR rules). **/
STATIC
UINT32
VmxIntrPriority (
  IN UINT32  Info
  )
{
  return (Info & 0xFF) >> 4;
}

STATIC
BOOLEAN
VmxQueueInterrupt (
  IN UINT32  CpuIndex,
  IN UINT32  Info
  )
{
  UINT32  Tail;
  UINT32  i;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  Tail = mIntrTail[CpuIndex];
  //
  // Coalesce an identical pending vector.  A level/edge LAPIC source whose
  // interrupt is still queued (the timer is the common one) does not need a
  // second slot: the guest will take the vector once and the device is
  // serviced, so a duplicate only fills the ring and evicts a different
  // interrupt.
  //
  for (i = mIntrHead[CpuIndex]; i != Tail; i = (i + 1) % SSE42HV_INTR_QUEUE_DEPTH) {
    if ((mIntrQueue[CpuIndex][i] & 0xFF) == (Info & 0xFF)) {
      return TRUE;
    }
  }
  if ((Tail + 1) % SSE42HV_INTR_QUEUE_DEPTH == mIntrHead[CpuIndex]) {
    //
    // Full (C-2 backstop; unreachable with depth 64 in any configuration this
    // platform can produce).  Every queued vector was ACKed at the LAPIC, so
    // one of them has to be abandoned.
    //
    // V34 (second-audit correction): the victim is now the LEAST urgent class
    // (SMALLEST vector >> 4), and it is EOIed.  The previous code kept the
    // largest priority - i.e. it dropped the timer/IPI class first, the worst
    // possible choice, and left that class blocked in the LAPIC's ISR forever.
    //
    // The EOI is deliberate and logged, not silent: an xAPIC EOI retires the
    // LAPIC's current highest-priority in-service class, which is not
    // necessarily the evicted vector.  That residual risk is accepted here
    // because the alternative (no EOI at all) leaves the evicted class wedged
    // for the rest of the boot - strictly worse - and because with v32/A1 the
    // queue is VM86-phase-only, where an overflow needs 64 distinct vectors
    // pending with the guest unable to take one.  The log records the victim,
    // its class and the EOI so the decision is reconstructable.
    //
    UINT32  Victim = mIntrHead[CpuIndex];
    UINT32  VictimPri = VmxIntrPriority (mIntrQueue[CpuIndex][Victim]);
    UINT32  VictimVector = mIntrQueue[CpuIndex][Victim] & 0xFF;
    UINT32  Last = (Tail + SSE42HV_INTR_QUEUE_DEPTH - 1) % SSE42HV_INTR_QUEUE_DEPTH;

    for (i = (Victim + 1) % SSE42HV_INTR_QUEUE_DEPTH; i != Tail;
         i = (i + 1) % SSE42HV_INTR_QUEUE_DEPTH) {
      UINT32  Pri = VmxIntrPriority (mIntrQueue[CpuIndex][i]);
      if (Pri < VictimPri) {
        VictimPri    = Pri;
        Victim       = i;
        VictimVector = mIntrQueue[CpuIndex][i] & 0xFF;
      }
    }
    for (i = Victim; i != Last; i = (i + 1) % SSE42HV_INTR_QUEUE_DEPTH) {
      mIntrQueue[CpuIndex][i] =
        mIntrQueue[CpuIndex][(i + 1) % SSE42HV_INTR_QUEUE_DEPTH];
    }
    Tail = Last;
    mIntrTail[CpuIndex] = Tail;
    mIntrDropped[CpuIndex]++;
    //
    // EOI the abandoned vector's class.  ApicMsrWrite(0x80B) is the portable
    // form: the real x2APIC EOI MSR when the platform is in x2APIC mode, and
    // the xAPIC EOI MMIO write when it is not (Apic.c owns that mapping).
    //
    (VOID)ApicMsrWrite (0x80B, 0);
    if (mIntrDropped[CpuIndex] <= 4 || (mIntrDropped[CpuIndex] % 256) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] interrupt queue full on cpu%lu - evicted LEAST urgent "
              "vector 0x%x (class %lu) and EOIed its class (%lu lost, new "
              "vector 0x%x)\n",
              (UINT64)CpuIndex, (UINT32)VictimVector, (UINT64)VictimPri,
              (UINT64)mIntrDropped[CpuIndex], (UINT32)(Info & 0xFF)));
    }
  }
  mIntrQueue[CpuIndex][Tail] = Info;
  mIntrTail[CpuIndex] = (Tail + 1) % SSE42HV_INTR_QUEUE_DEPTH;
  return TRUE;
}

STATIC
BOOLEAN
VmxPeekInterrupt (
  IN  UINT32  CpuIndex,
  OUT UINT32  *Info
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU || mIntrHead[CpuIndex] == mIntrTail[CpuIndex]) {
    return FALSE;
  }
  *Info = mIntrQueue[CpuIndex][mIntrHead[CpuIndex]];
  return TRUE;
}

STATIC
VOID
VmxPopInterrupt (
  IN UINT32  CpuIndex
  )
{
  if (CpuIndex < SSE42HV_MAX_VCPU && mIntrHead[CpuIndex] != mIntrTail[CpuIndex]) {
    mIntrHead[CpuIndex] = (mIntrHead[CpuIndex] + 1) % SSE42HV_INTR_QUEUE_DEPTH;
  }
}

STATIC
VOID
VmxSetInterruptWindowExiting (
  IN BOOLEAN  Enable
  )
{
  UINTN  Ctrls = 0;

  if (VmxRead (VMCS_CTRL_PROCESSOR, &Ctrls) != EFI_SUCCESS) {
    return;
  }
  if (Enable) {
    Ctrls |= PROC_INTR_WINDOW_EXITING;
  } else {
    Ctrls &= ~(UINTN)PROC_INTR_WINDOW_EXITING;
  }
  VmxWrite (VMCS_CTRL_PROCESSOR, Ctrls);
}

/**
  TRUE when the guest is in a state that can accept an injected external
  interrupt: not blocked by STI/MOV SS/SMI and its interrupt-enable flag set.

  V23-7 splits this into the shadow-aware test below: at an HLT instruction
  boundary the STI/MOV-SS shadow has just expired (the HLT was the instruction
  the shadow protected), so the queued-interrupt delivery may ignore those two
  bits while SMI blocking always applies.
**/
STATIC
BOOLEAN
GuestCanAcceptInterruptEx (
  IN BOOLEAN  IgnoreStiMovSsShadow
  )
{
  UINT64  Interruptibility = 0;
  UINT64  Rflags = 0;
  UINT64  BlockingMask;

  if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) != EFI_SUCCESS) {
    return FALSE;
  }
  BlockingMask = IgnoreStiMovSsShadow ? 0x4 : 0x7;   // SMI always blocks
  if ((Interruptibility & BlockingMask) != 0) {
    return FALSE;
  }
  if (VmxRead (VMCS_GUEST_RFLAGS, &Rflags) != EFI_SUCCESS) {
    return FALSE;
  }
  if ((Rflags & BIT17) != 0) {                  // RFLAGS.VM: a VM86 guest
    //
    // With CR4.VME the guest's CLI/STI/POPF/IRET act on VIF (RFLAGS bit 19),
    // not IF (bit 9): an STI in the thunk leaves RFLAGS at 0x20002 - IF=0 -
    // and sets VIF.  Testing IF alone therefore rejected every interrupt for
    // the whole thunk, which is how the 64-entry ring below filled up and
    // dropped the newest vectors.  IF=1 implies VIF under VME, so accepting
    // either is the architectural test.  VIP (bit 20) means a virtual
    // interrupt is already pending at the V86 monitor, in which case the CPU
    // would not take another one yet.
    //
    if ((Rflags & BIT20) != 0) {
      return FALSE;
    }
    return (BOOLEAN)((Rflags & (BIT9 | BIT19)) != 0);
  }
  if ((Rflags & BIT9) == 0) {                   // IF=0: guest masked it
    return FALSE;
  }
  return TRUE;
}

STATIC
BOOLEAN
GuestCanAcceptInterrupt (
  VOID
  )
{
  return GuestCanAcceptInterruptEx (FALSE);
}

//
// HLT/MWAIT interception while an ACKed external interrupt is queued.
//
// When an external interrupt causes a VM exit, the CPU has already ACKed it
// from the local APIC (the LAPIC moved the vector from IRR to ISR).  If the
// guest cannot take it at that instant (RFLAGS.IF=0 or an STI/MOV-SS shadow),
// the vector is queued and interrupt-window exiting is armed.  The window exit
// normally delivers it as soon as the guest becomes interruptible.
//
// There is one hole: HLT and MWAIT.  If the guest halts before the window
// opens, the halted CPU never evaluates the window event, and the ACKed vector
// is stuck in the LAPIC's ISR with no IRR bit outstanding.  Every later
// interrupt of the same or lower priority class is then blocked by a PPR that
// never drops (measured on Bochs: "lapic(0): not delivering int 0xEC because
// processor priority is 0xE0", after which the BSP takes no timer exit again).
//
// KVM closes this by intercepting HLT; this driver does not intercept HLT or
// MWAIT in steady state (they are the guest's idle instructions and exiting
// them would burn the host CPU).  Instead the two exiting bits are armed only
// while the queue is non-empty and disarmed as soon as it drains.  When the
// halt instruction does produce an exit, the queued vector is injected and the
// instruction is left for the guest to re-execute after the handler returns -
// which is exactly the architectural "interrupt woke the CPU from HLT" shape.
//
STATIC BOOLEAN  mHaltExitSupportKnown;
STATIC UINT32   mHaltExitBits;
STATIC UINT32   mHaltDeliverLogged;

STATIC
UINT32
VmxHaltMwaitExitBits (
  VOID
  )
{
  if (!mHaltExitSupportKnown) {
    UINT64  Basic;
    UINT64  Msr;
    UINT32  Allowed1;

    Basic = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
    if ((Basic & (UINT64)(1ULL << 55)) != 0) {
      Msr = AsmReadMsr64 (MSR_IA32_VMX_TRUE_PROCBASED_CTLS);
    } else {
      Msr = AsmReadMsr64 (MSR_IA32_VMX_PROCBASED_CTLS);
    }
    Allowed1 = (UINT32)(Msr >> 32);
    mHaltExitBits = Allowed1 & (PROC_HLT_EXITING | PROC_MWAIT_EXITING);
    mHaltExitSupportKnown = TRUE;
  }
  return mHaltExitBits;
}

STATIC
VOID
VmxSetHaltMwaitExiting (
  IN BOOLEAN  Enable
  )
{
  UINTN   Ctrls;
  UINTN   CpuIndex;
  UINT32  Bits;

  Bits = VmxHaltMwaitExitBits ();
  if (Bits == 0) {
    return;
  }
  if (VmxRead (VMCS_CTRL_PROCESSOR, &Ctrls) != EFI_SUCCESS) {
    return;
  }
  if (Enable) {
    Ctrls |= (UINTN)Bits;
  } else {
    //
    // V28: the interrupt-window machinery arms both halt bits while an ACKed
    // interrupt is queued and clears them when the queue drains.  On a
    // firmware-started AP whose HLT trap is what makes the WAIT_FOR_SIPI park
    // possible, clearing HLT exiting here would silently disarm that trap and
    // a later firmware HLT would leave the AP in the HLT state again.  Keep
    // only the HLT bit when the AP watch owns it; MWAIT exiting (never armed
    // by the watch) is still cleared, as on every other CPU.
    //
    CpuIndex = VmxGetCurrentCpuIndex ();
    if (CpuIndex < SSE42HV_MAX_VCPU && gVmxContext[CpuIndex].ApHltWatch) {
      Bits &= ~(UINT32)PROC_HLT_EXITING;
    }
    Ctrls &= ~(UINTN)Bits;
  }
  (VOID)VmxWrite (VMCS_CTRL_PROCESSOR, Ctrls);
}

/**
  V28: arm HLT exiting on a firmware-started AP's VMCS.

  See the long comment on ApHltWatch in Internal.h.  The ap's firmware park is
  a `cli; hlt` loop, and Bochs delivers a SIPI only to a CPU whose activity
  state is WAIT_FOR_SIPI; trapping the HLT is what lets HandleHlt convert that
  park into the state the SIPI model honours.  The BSP, self-started APs (which
  are already launched into WAIT_FOR_SIPI) and CPUs without the WAIT_FOR_SIPI
  activity state are left untouched.

  @param[in] CpuIndex  Logical CPU whose loaded VMCS to arm.
**/
VOID
VmxArmApHltExiting (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             Ctrls = 0;
  UINTN             ReadBack = 0;

  if (CpuIndex == 0 || CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  Ctx = &gVmxContext[CpuIndex];
  if (Ctx->SelfStarted || Ctx->ApHltWatch) {
    return;
  }
  //
  // V34 (audit 2.1): once the OS has launched this CPU, the firmware park is
  // over for good.  Re-arming here would resurrect the "a CLI; HLT on an
  // OS-owned AP turns into a WAIT_FOR_SIPI park and the CPU vanishes" defect
  // after every VMCS re-setup (S3 re-arm, re-launch, ...).
  //
  if (Ctx->ApHltWatchRetired) {
    return;
  }
  //
  // WAIT_FOR_SIPI is only a legal VM-entry activity state when IA32_VMX_MISC
  // bit 8 is set.  Where it is not (Penryn/Wolfdale), HLT is the correct park
  // and the INIT kick is the wake-up, so there is nothing to convert and the
  // trap would only add exits.
  //
  if (!gVmxHostBlock.VmxMiscWaitForSipiHw) {
    return;
  }
  if ((VmxHaltMwaitExitBits () & PROC_HLT_EXITING) == 0) {
    STATIC BOOLEAN  HltExitUnavailableLogged;
    if (!HltExitUnavailableLogged) {
      HltExitUnavailableLogged = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] AP HLT park: HLT exiting not offered by this CPU "
              "(allowed-1 bit 7 = 0) - firmware APs stay in the HLT park and a "
              "rapid INIT-SIPI can lose the SIPI\n"));
    }
    return;
  }
  if (EFI_ERROR (VmxRead (VMCS_CTRL_PROCESSOR, &Ctrls))) {
    return;
  }
  if ((Ctrls & PROC_HLT_EXITING) == 0) {
    (VOID)VmxWrite (VMCS_CTRL_PROCESSOR, Ctrls | PROC_HLT_EXITING);
  }
  if (EFI_ERROR (VmxRead (VMCS_CTRL_PROCESSOR, &ReadBack)) ||
      ((ReadBack & PROC_HLT_EXITING) == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: AP HLT park: HLT exiting refused by hardware "
            "(ctrls=0x%lx) - firmware APs stay in the HLT park\n",
            (UINT64)CpuIndex, (UINT64)ReadBack));
    return;
  }
  Ctx->ApHltWatch = TRUE;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU%lu: AP HLT park armed (HLT exiting set on this AP's "
          "VMCS; an IF=0 HLT becomes the WAIT_FOR_SIPI park)\n",
          (UINT64)CpuIndex));
}

/**
  S3 PI: keep the HLT/MWAIT trap armed for an AP the FIRMWARE started for its
  own S3 resume (see S3FirmwareAp in Internal.h and section 7.5 of
  docs/S3_PI_16BIT_TRANSFER.md).

  Called on the AP itself from SipiEmulateAndLaunch when the launch is the
  firmware's S3-resume MP wake.  It re-establishes the FIRMWARE ownership the
  pre-sleep OS launch retired (the S3 reset handed the CPU back to the
  firmware) and arms MWAIT exiting as well as HLT exiting, because EDK II's
  relocated loop picks the MWAIT path from CPUID.01H:ECX.MONITOR rather than
  from its HLT/MWAIT loop mode.

  A part that refuses either bit is reported: without the trap the AP would
  halt natively under the firmware's transient page table, which is the
  defect this path exists to avoid.

  @param[in] CpuIndex  Logical AP whose loaded VMCS to arm (1..MAX_VCPU-1).
**/
VOID
VmxArmS3FirmwareApHalt (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             Want;
  UINTN             Ctrls = 0;

  if (CpuIndex == 0 || CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  Ctx = &gVmxContext[CpuIndex];
  Want = (UINTN)VmxHaltMwaitExitBits ();

  Ctx->S3FirmwareAp      = TRUE;
  Ctx->ApHltWatchRetired = FALSE;   // the S3 reset made this the firmware's CPU
  Ctx->ApHltWatch        = TRUE;

  if (Want == 0 || EFI_ERROR (VmxRead (VMCS_CTRL_PROCESSOR, &Ctrls))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: S3 firmware AP: HLT/MWAIT exiting not reportable "
            "(want=0x%lx ctrls=0x%lx) - its loop halt cannot become the "
            "WAIT_FOR_SIPI park\n", (UINT64)CpuIndex, (UINT64)Want,
            (UINT64)Ctrls));
    return;
  }
  if ((Ctrls & Want) != Want) {
    (VOID)VmxWrite (VMCS_CTRL_PROCESSOR, Ctrls | Want);
  }
  if (EFI_ERROR (VmxRead (VMCS_CTRL_PROCESSOR, &Ctrls)) ||
      ((Ctrls & Want) != Want)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: S3 firmware AP: HLT/MWAIT exiting refused by the "
            "processor (want=0x%lx ctrls=0x%lx) - the firmware AP would halt "
            "natively under its own page table\n",
            (UINT64)CpuIndex, (UINT64)Want, (UINT64)Ctrls));
    return;
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] CPU%lu: S3 firmware AP: HLT/MWAIT exiting armed for the "
          "firmware's relocated loop (its halt becomes the WAIT_FOR_SIPI "
          "park)\n", (UINT64)CpuIndex));
}

/**
  V34 (audit 2.1): retract the firmware HLT-park watch from this CPU.

  The watch exists so a firmware-started AP's `cli; hlt` idle loop becomes the
  WAIT_FOR_SIPI park a SIPI can wake.  It is meaningful only while the CPU is
  still the firmware's: the moment we launch it into guest code, the OS owns it
  and its HLTs are the OS's own (HalStopOtherProcessors, processor parking,
  idle with interrupts masked).  Converting one of those into a
  WAIT_FOR_SIPI park makes the CPU disappear from the running set, which shows
  up later as an IPI timeout / scheduler deadlock ("random bugcheck") with no
  defect in the exit that did it.

  Must run on the CPU itself (its VMCS is loaded): the HLT/MWAIT exiting bits
  live in that VMCS.  The bits are left alone when an ACKed external interrupt
  is still queued - the queued-interrupt machinery owns them until it drains,
  and clearing them there would strand the vector in the LAPIC's ISR.

  @param[in] CpuIndex  Logical CPU to disarm (must be the current CPU for the
                       VMCS edit to take effect).
  @param[in] Retire    TRUE: never HLT-park this CPU again (OS launched it).
                       FALSE: just drop the trap (readiness-probe re-park).
**/
VOID
VmxDisarmApHltWatch (
  IN UINTN    CpuIndex,
  IN BOOLEAN  Retire
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT32            QueuedInfo;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  Ctx = &gVmxContext[CpuIndex];
  if (Retire) {
    Ctx->ApHltWatchRetired = TRUE;
  }
  if (!Ctx->ApHltWatch) {
    return;
  }
  //
  // Clear the software flag first: VmxSetHaltMwaitExiting(FALSE) preserves the
  // HLT bit while ApHltWatch owns it.
  //
  Ctx->ApHltWatch = FALSE;
  if (CpuIndex != VmxGetCurrentCpuIndex ()) {
    //
    // A VMCS edit from another CPU would target the wrong VMCS.  The flag is
    // cleared (so the park decision changes) and the trap is dropped the next
    // time this CPU clears the bits itself; log it because that asymmetry is
    // the one case this helper cannot complete.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: AP HLT watch retired from CPU%lu - the HLT "
            "exiting bits can only be cleared on the AP itself\n",
            (UINT64)CpuIndex, (UINT64)VmxGetCurrentCpuIndex ()));
    return;
  }
  if (VmxPeekInterrupt ((UINT32)CpuIndex, &QueuedInfo)) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: AP HLT watch retired; HLT/MWAIT exiting kept "
            "for the queued vector 0x%x\n",
            (UINT64)CpuIndex, (UINT32)(QueuedInfo & 0xFF)));
    return;
  }
  VmxSetHaltMwaitExiting (FALSE);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] CPU%lu: AP HLT watch %a (HLT exiting cleared%a)\n",
          (UINT64)CpuIndex, Retire ? "RETIRED" : "disarmed",
          Retire ? " - this CPU is owned by the OS from now on" : ""));
}

/**
  V34 (audit 2.1): pure ownership predicate for the firmware AP HLT park.

  A CPU the OS has started (ApState == 3) - or one whose watch has been retired
  (it was launched at least once) - must never be turned into the firmware
  WAIT_FOR_SIPI park by a `cli; hlt`.  Kept pure and exported so the boot KAT
  can pin the whole table.

  @param[in] Retired  ApHltWatchRetired for the CPU.
  @param[in] ApState  AP state machine value (0/1/2 = not launched, 3 = launched).

  @retval TRUE   the OS owns this CPU; do not park it.
**/
BOOLEAN
VmxApHltParkIsOsOwned (
  IN BOOLEAN  Retired,
  IN UINT32   ApState
  )
{
  return (BOOLEAN)(Retired || (ApState == 3));
}

//------------------------------------------------------------------------------
// V36: boot KAT for the VM86 descriptor-table operand decoder.
//
// Vm86DecodeDtOperand decides which linear address LGDT/LIDT/SGDT/SIDT read or
// write for a real-mode guest.  Getting it wrong is silent - the instruction
// still "succeeds" and the corruption only shows up later as a #GP when the
// guest loads its first protected-mode selector - so every addressing form the
// SIPI trampolines use is pinned here, with the measured Windows vector as the
// first case.
//
// Registers are the ones the Windows trampoline had at the fault: EDI = CS<<4 =
// 0x1000 and DS.base = 0x1000, which is what turned a dropped disp32 into a
// read of linear 0x2000 instead of 0x100C.
//
STATIC UINTN
Vm86DtOperandCase (
  IN  UINTN   CaseNo,
  IN  CONST UINT8  *Op,
  IN  BOOLEAN Addr32,
  IN  CONST UINT32 *Regs,
  IN  UINTN   ExpectEa,
  IN  UINTN   ExpectLen
  )
{
  UINTN   Ea  = 0;
  UINTN   Len = Vm86DecodeDtOperand (Op, Addr32, Regs, &Ea);

  if ((Len != ExpectLen) || (Ea != ExpectEa)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   KAT dt-case %lu FAIL: addr32=%u ea=0x%lx (want 0x%lx) "
            "len=%lu (want %lu)\n",
            (UINT64)CaseNo, (UINT32)(Addr32 ? 1 : 0), (UINT64)Ea,
            (UINT64)ExpectEa, (UINT64)Len, (UINT64)ExpectLen));
    return 1;
  }
  return 0;
}

/**
  V36: boot KAT for the VM86 descriptor-table operand decoder.

  Twelve cases: the five 16-bit real-mode forms, the four 32-bit (0x67) forms
  whose encodings collide with 16-bit ones, both SIB shapes, and the register
  operand that must be rejected.  The decoder is pure (bytes + a register
  array), so this runs at boot without a VMCS or a guest.  A regression here
  is a triple-faulted AP during the OS's SIPI trampoline, so the caller
  refuses to launch the guest on failure.

  @retval TRUE   every case matched.
**/
BOOLEAN
EFIAPI
VmxVm86DtOperandSelfTest (
  VOID
  )
{
  UINT32  R[8];
  UINTN   Fails = 0;
  UINTN   Cases = 0;
  UINTN   i;

  for (i = 0; i < 8; i++) {
    R[i] = 0;
  }

  //
  // Case 1-2: the measured Windows SIPI trampoline instruction
  //   `66 67 0F 01 15 0C 00 00 00` = lgdt fword ptr [0x0000000C], DS = 0x100.
  // With addr32 it is [disp32] = 0x0C, so linear = 0x1000 + 0x0C = 0x100C
  // (where the guest wrote the pseudo-descriptor).  Without addr32 the same
  // ModR/M is 16-bit [di], and EDI = 0x1000 is what the pre-v36 handler read -
  // linear 0x2000, zeros, GDTR base 0 limit 0.
  //
  {
    static CONST UINT8  WindowsLgdt[5] = { 0x15, 0x0C, 0x00, 0x00, 0x00 };

    R[7] = 0x1000;                                  // EDI = CS << 4
    Cases++;
    Fails += Vm86DtOperandCase (Cases, WindowsLgdt, TRUE, R, 0x0C, 4);
    Cases++;
    Fails += Vm86DtOperandCase (Cases, WindowsLgdt, FALSE, R, 0x1000, 0);
  }

  //
  // Case 3: 16-bit [disp16] - `lgdt fword ptr [0x1234]` (mod=00 rm=110).  This
  // is the Linux/Clover real-mode form; it must keep working.
  //
  {
    static CONST UINT8  Disp16[3] = { 0x16, 0x34, 0x12 };

    Cases++;
    Fails += Vm86DtOperandCase (Cases, Disp16, FALSE, R, 0x1234, 2);
  }

  //
  // Case 4: 16-bit [bx+si] - mod=00 rm=000.
  //
  {
    static CONST UINT8  BxSi[1] = { 0x10 };

    R[3] = 0x0100;                                  // EBX
    R[6] = 0x0020;                                  // ESI
    Cases++;
    Fails += Vm86DtOperandCase (Cases, BxSi, FALSE, R, 0x0120, 0);
  }

  //
  // Case 5: 16-bit [bp+di+disp8] - mod=01 rm=011, disp8 = 0xF0 (-16).
  //
  {
    static CONST UINT8  BpDiDisp8[2] = { 0x5B, 0xF0 };

    R[5] = 0x0100;                                  // EBP
    R[7] = 0x0020;                                  // EDI
    Cases++;
    Fails += Vm86DtOperandCase (Cases, BpDiDisp8, FALSE, R, 0x0110, 1);
  }

  //
  // Case 6: 16-bit [bp+disp16] - mod=10 rm=110, disp16 = 0x0100.
  //
  {
    static CONST UINT8  BpDisp16[3] = { 0x96, 0x00, 0x01 };

    R[5] = 0x0200;                                  // EBP
    Cases++;
    Fails += Vm86DtOperandCase (Cases, BpDisp16, FALSE, R, 0x0300, 2);
  }

  //
  // Case 7: addr32 [esi] - mod=00 rm=110.  The 16-bit table would read this as
  // [disp16], i.e. the first two bytes of the following instruction.
  //
  {
    static CONST UINT8  Esi[1] = { 0x16 };

    R[6] = 0x4000;                                  // ESI
    Cases++;
    Fails += Vm86DtOperandCase (Cases, Esi, TRUE, R, 0x4000, 0);
  }

  //
  // Case 8: addr32 [ebx+esi*4+disp8] - mod=01 rm=100, SIB=0xB3, disp8=0x10.
  //
  {
    static CONST UINT8  SibDisp8[3] = { 0x54, 0xB3, 0x10 };

    R[3] = 0x1000;                                  // EBX
    R[6] = 0x0100;                                  // ESI
    Cases++;
    Fails += Vm86DtOperandCase (Cases, SibDisp8, TRUE, R, 0x1410, 2);
  }

  //
  // Case 9: addr32 [ebp+disp32] - mod=10 rm=101, disp32 = 0x2000.
  //
  {
    static CONST UINT8  EbpDisp32[5] = { 0x95, 0x00, 0x20, 0x00, 0x00 };

    R[5] = 0x1000;                                  // EBP
    Cases++;
    Fails += Vm86DtOperandCase (Cases, EbpDisp32, TRUE, R, 0x3000, 4);
  }

  //
  // Case 10: addr32 [esi*8+disp32] - mod=00 rm=100, SIB=0xF5 (index ESI,
  // scale 8, no base), disp32 = 0x1000.
  //
  {
    static CONST UINT8  SibNoBase[6] = { 0x14, 0xF5, 0x00, 0x10, 0x00, 0x00 };

    R[6] = 0x0010;                                  // ESI
    Cases++;
    Fails += Vm86DtOperandCase (Cases, SibNoBase, TRUE, R, 0x1080, 5);
  }

  //
  // Case 11: addr32 [eax] with SIB index = ESP (no index) - SIB=0x04.
  //
  {
    static CONST UINT8  SibNoIndex[2] = { 0x14, 0x04 };

    for (i = 0; i < 8; i++) {
      R[i] = 0;
    }
    R[0] = 0x2000;                                  // EAX
    Cases++;
    Fails += Vm86DtOperandCase (Cases, SibNoIndex, TRUE, R, 0x2000, 1);
  }

  //
  // Case 12: a register operand (mod=11) is not a legal LGDT/LIDT/SGDT/SIDT
  // operand and must be reported as such instead of being read as an address.
  //
  {
    static CONST UINT8  RegOperand[1] = { 0xD0 };

    Cases++;
    if (Vm86DecodeDtOperand (RegOperand, FALSE, R, &i) != VM86_DT_OPERAND_REGISTER) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   KAT dt-case %lu FAIL: mod=3 accepted as a memory "
              "operand\n", (UINT64)Cases));
      Fails++;
    }
  }

  if (Fails != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT VM86 descriptor-table operand decode: FAIL (%lu/%lu "
            "cases wrong) - LGDT/LIDT would read the wrong address and a "
            "real-mode AP would triple-fault on its first protected-mode "
            "selector load\n", (UINT64)Fails, (UINT64)Cases));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] KAT VM86 descriptor-table operand decode: PASS (%lu/%lu: "
          "16-bit [disp16]/[bx+si]/[bp+di+d8]/[bp+d16], 32-bit [disp32]/[esi]/"
          "[SIB+d8]/[SIB+d32]/[ebp+d32], mod=3 rejected)\n",
          (UINT64)Cases, (UINT64)Cases));
  return TRUE;
}

/**
  Boot KAT for the VM86 HLT no-op policy (2026-12-06).

  The policy is pure (RFLAGS + GuestVm86Mode), so it runs at boot without a
  VMCS or a guest.  Twelve cases:
    - a non-thunk (SIPI VM86 guest) keeps the old unhandled path;
    - a thunk HLT with IF=0 and VIF=0 retires as a no-op (the fix: parking
      that state is what hung the first DUET+CSM bootmgfw load forever);
    - a thunk HLT with IF=1, VIF=1 (VME's architectural enable), or both
      still parks - an OS/firmware idle loop must cost no CPU;
    - the skip report schedule is bounded (first 8, every 100,000, and the
      one-shot 1,000,000 storm).
  A regression here is either a silent boot hang (no-op missing) or a 100% CPU
  idle loop (park missing), so the caller refuses to launch on failure.
**/
BOOLEAN
EFIAPI
VmxVm86HltPolicySelfTest (
  VOID
  )
{
  UINTN  Fails = 0;
  UINTN  Cases = 0;

  Cases++;
  if (Vm86HltPolicy (0, FALSE) != Vm86HltNotThunk) {
    Fails++;
  }

  // IF=0 and VIF=0: no maskable interrupt can ever retire the HLT.
  Cases++;
  if (Vm86HltPolicy (BIT17, TRUE) != Vm86HltSkip) {
    Fails++;
  }
  Cases++;
  if (Vm86HltPolicy (BIT17 | BIT1, TRUE) != Vm86HltSkip) {
    Fails++;
  }

  // IF, VIF, or both: a real wait; the park path must stay.
  Cases++;
  if (Vm86HltPolicy (BIT17 | BIT9, TRUE) != Vm86HltPark) {
    Fails++;
  }
  Cases++;
  if (Vm86HltPolicy (BIT17 | BIT19, TRUE) != Vm86HltPark) {
    Fails++;
  }
  Cases++;
  if (Vm86HltPolicy (BIT17 | BIT9 | BIT19, TRUE) != Vm86HltPark) {
    Fails++;
  }

  // Bounded skip report: detailed first 8, then 100k, then the 1M storm.
  Cases++;
  if (!Vm86HltSkipReportDue (1)) {
    Fails++;
  }
  Cases++;
  if (!Vm86HltSkipReportDue (8)) {
    Fails++;
  }
  Cases++;
  if (Vm86HltSkipReportDue (9)) {
    Fails++;
  }
  Cases++;
  if (Vm86HltSkipReportDue (99999)) {
    Fails++;
  }
  Cases++;
  if (!Vm86HltSkipReportDue (100000)) {
    Fails++;
  }
  Cases++;
  if (!Vm86HltSkipReportDue (1000000)) {
    Fails++;
  }

  if (Fails != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT VM86 HLT policy: FAIL (%lu/%lu cases wrong) - a "
            "thunk HLT with no interrupt enable would park forever (boot hang) "
            "or an interruptible idle HLT would spin at 100%%\n",
            (UINT64)Fails, (UINT64)Cases));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] KAT VM86 HLT policy: PASS (%lu/%lu: IF=0/VIF=0 retires, "
          "IF=1 or VIF=1 parks, skip report 1..8/100k/1M)\n",
          (UINT64)Cases, (UINT64)Cases));
  return TRUE;
}

/**
  Boot KAT for the nested-protected-mode transition table
  (PcdSse42HvThunkNestedPm).

  The whole table is pure (two CR0 values and a direction), so it runs at boot
  without a VMCS or a guest.  A regression here is either a thunk that hangs in
  the middle of a BIOS's protected-mode handler (the DUET+CSM failure this
  exists to fix) or, worse, a paging transition that is taken for the thunk's
  return and restores the caller's snapshot inside the BIOS's own code.  The
  caller refuses to launch on failure.

  Cases:
    1.  no thunk guest                       -> the caller's normal path
    2.  VM86, PE=0                           -> retire (already real mode)
    3.  VM86, PE=1, PG=0                     -> enter the nested PM phase
    4.  VM86, PE=1, PG=1, == caller CR0      -> thunk return (Thunk16 epilogue)
    5.  VM86, PE=1, PG=1, caller was unpaged -> refused
    6.  VM86, PE=1, PG=1, other bits differ  -> refused
    7.  PM, PE=0                             -> back to VM86
    8.  PM, PE=1, PG=0                       -> normal CR0 update in PM
    9.  PM, PE=1, PG=1, unpaged caller       -> the caller's own paging commit
    10. PM, PE=1, PG=1, paged caller, differs-> refused
    11. CD/NW-only difference, PG=1          -> still the caller's CR0 (return)
    12. VM86 re-entry representability table (paragraph CS base + 16-bit RIP)

  @retval TRUE   every case matches.
  @retval FALSE  a case is wrong (the caller refuses to launch).
**/
BOOLEAN
EFIAPI
VmxThunkNestedPmSelfTest (
  VOID
  )
{
  UINTN  Fails = 0;
  UINTN  Cases = 0;

  //
  // The caller's two shapes: paged long mode (PG=1) and the 32-bit unpaged
  // excursion the PG=0 illusion exists for (PG=1 real, PG=0 as the guest sees).
  //
  CONST UINT64  CallerPaged   = BIT31 | BIT16 | BIT5 | BIT4 | BIT0;   // PG|WP|NE|ET|PE
  CONST UINT64  CallerUnpaged =          BIT16 | BIT5 | BIT4 | BIT0;   // WP|NE|ET|PE
  CONST UINT64  Vm86RealCr0   =          BIT16 | BIT5 | BIT4;          // WP|NE|ET

  Cases++;
  if (VmxThunkCr0Action (CallerPaged, CallerPaged, TRUE, FALSE) != VmxThunkCr0NotThunk) {
    Fails++;
  }

  //
  // In VM86: PE=0 is already true (retire); PE=1 with PG=0 is the nested-PM
  // transition - the value SeaBIOS's transition32 writes from inside the INT 13h
  // handler, which the old model mistook for the thunk returning.
  //
  Cases++;
  if (VmxThunkCr0Action (Vm86RealCr0, CallerUnpaged, TRUE, TRUE) != VmxThunkCr0Vm86Stay) {
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (CallerUnpaged, CallerUnpaged, TRUE, TRUE) != VmxThunkCr0ToPm) {
    Fails++;
  }

  Cases++;
  if (VmxThunkCr0Action (CallerPaged, CallerPaged, TRUE, TRUE) != VmxThunkCr0Return) {
    Fails++;
  }
  //
  // A CD/NW difference is host-owned cache control and must not stop the return
  // from being recognised.
  //
  Cases++;
  if (VmxThunkCr0Action ((CallerPaged | CR0_CD | CR0_NW), CallerPaged, TRUE, TRUE) !=
      VmxThunkCr0Return) {
    Fails++;
  }

  Cases++;
  if (VmxThunkCr0Action (BIT31 | BIT0, CallerUnpaged, TRUE, TRUE) !=
      VmxThunkCr0RejectPaging) {
    //
    // A 16-bit real-mode BIOS turning paging on inside the thunk: unmodelled.
    //
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (BIT31 | BIT16 | BIT0, CallerPaged, TRUE, TRUE) !=
      VmxThunkCr0RejectPaging) {
    Fails++;
  }

  Cases++;
  if (VmxThunkCr0Action (BIT4, CallerUnpaged, FALSE, TRUE) != VmxThunkCr0ToVm86) {
    //
    // PE=0 from the nested PM phase: the BIOS is going back to real mode.
    //
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (CallerUnpaged, CallerUnpaged, FALSE, TRUE) != VmxThunkCr0ToPm) {
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (CallerPaged, CallerUnpaged, FALSE, TRUE) !=
      VmxThunkCr0EndPaging) {
    //
    // The unpaged caller re-enabling paging on its way back to 64-bit code is
    // ITS transition (the normal shadow-paging commit), not the thunk's.
    //
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (BIT31 | BIT0, CallerPaged, FALSE, TRUE) !=
      VmxThunkCr0ToPaged) {
    //
    // From the nested 32-bit PM phase, turning paging on is the thunk's own
    // transition to paged 32-bit protected mode (the PG=1 commit).
    //
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (BIT31 | BIT16 | BIT5 | BIT0, CallerPaged,
                         FALSE, TRUE) != VmxThunkCr0ToPaged) {
    //
    // Any non-caller CR0 with PG=1 from the PM phase is the same transition;
    // the caller's own CR0 is the only value that ends the thunk.
    //
    Fails++;
  }
  Cases++;
  if (VmxThunkCr0Action (BIT31 | BIT0, CallerUnpaged, FALSE, TRUE) !=
      VmxThunkCr0EndPaging) {
    //
    // An unpaged caller re-enabling paging is still ITS commit, not a thunk
    // paged phase (the pre-thunk CR0 has PG=0).
    //
    Fails++;
  }

  //
  // VM86 re-entry: a real-mode CS base is a 16-byte-aligned paragraph below
  // 1 MiB and IP must fit in 16 bits.
  //
  Cases++;
  if (!VmxThunkVm86ReentryOk (0x000F0000, 0xCFE4)) {   // SeaBIOS transition16
    Fails++;
  }
  Cases++;
  if (!VmxThunkVm86ReentryOk (0x00000000, 0x0000)) {
    Fails++;
  }
  Cases++;
  if (!VmxThunkVm86ReentryOk (0x0009F000, 0xFFFF)) {
    Fails++;
  }
  Cases++;
  if (VmxThunkVm86ReentryOk (0x0000000C, 0x1000)) {    // not a paragraph
    Fails++;
  }
  Cases++;
  if (VmxThunkVm86ReentryOk (0x00100000, 0x0000)) {    // above 1 MiB
    Fails++;
  }
  Cases++;
  if (VmxThunkVm86ReentryOk (0x000F0000, 0x10000)) {   // IP > 16 bits
    Fails++;
  }

  if (Fails != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT thunk nested PM: FAIL (%lu/%lu cases wrong) - a BIOS "
            "that leaves real mode would be mistaken for the thunk's return\n",
            (UINT64)Fails, (UINT64)Cases));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] KAT thunk nested PM: PASS (%lu/%lu: PE=1/PG=0 enters PM, "
          "PG=1 from PM enters paged 32-bit, PE=0 returns to VM86, the caller's "
          "own CR0 ends the thunk, PG=1 from VM86 is refused)\n",
          (UINT64)Cases, (UINT64)Cases));
  return TRUE;
}

/**
  V34 (audit 2.1): boot KAT for the AP HLT-park ownership table.

  Six cases, all expressible without a VMCS: a fresh firmware AP (state 0/1/2,
  watch not retired) must stay parkable - that is the V28 behaviour the park
  exists for - and a launched (3) or retired CPU must never be.  A regression
  here is a silently vanishing CPU, so it is checked at every boot next to the
  other self-tests.
**/
BOOLEAN
EFIAPI
VmxApLifecycleSelfTest (
  VOID
  )
{
  UINTN  Fails = 0;

  //
  // Parkable: the firmware still owns the CPU.
  //
  if (VmxApHltParkIsOsOwned (FALSE, 0)) { Fails++; }
  if (VmxApHltParkIsOsOwned (FALSE, 1)) { Fails++; }
  if (VmxApHltParkIsOsOwned (FALSE, 2)) { Fails++; }
  //
  // Never parkable: launched, or retired after a launch.
  //
  if (!VmxApHltParkIsOsOwned (FALSE, 3)) { Fails++; }
  if (!VmxApHltParkIsOsOwned (TRUE, 0))  { Fails++; }
  if (!VmxApHltParkIsOsOwned (TRUE, 3))  { Fails++; }

  if (Fails != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT AP-HLT-park ownership: FAIL (%lu/6 cases wrong) - "
            "an OS-owned AP can be parked again; a `cli; hlt` on it would make "
            "the CPU vanish\n", (UINT64)Fails));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] KAT AP-HLT-park ownership: PASS (6/6: state 0/1/2 "
          "parkable, state 3 and retired never)\n"));
  return TRUE;
}

/**
  Called from the HLT and MWAIT exit handlers.  When an ACKed interrupt is
  queued and the guest can take it, inject it and tell the caller to leave RIP
  on the halt instruction so the guest re-executes it after the handler.  The
  halt exiting bits are disarmed first: the queue owns the delivery now and a
  re-armed exit would only re-enter this path.

  @retval TRUE   an interrupt was injected (resume without retiring the halt).
  @retval FALSE  nothing to deliver; the caller keeps its normal behaviour.
**/
STATIC
BOOLEAN
VmxDeliverQueuedInterruptBeforeHalt (
  VOID
  )
{
  UINTN   CpuIndex;
  UINT32  PendingInfo;

  if (VmxHaltMwaitExitBits () == 0) {
    return FALSE;
  }
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  if (!VmxPeekInterrupt ((UINT32)CpuIndex, &PendingInfo)) {
    //
    // Defensive: nothing queued means the exiting bits should not still be
    // set.  Leaving them set would turn the guest's idle loop into an exit
    // storm, so disarm here even when there is nothing to deliver.
    //
    VmxSetHaltMwaitExiting (FALSE);
    return FALSE;
  }
  //
  // V34 (audit 2.1): the same TPR/CR8 test the LAPIC would apply.  A vector
  // ACKed during a VM86 phase can still be queued here after the guest returned
  // to long mode and raised its IRQL: delivering it through the halt would run
  // the handler above the priority the kernel believes it is at.  Keep it
  // queued (the caller parks the CPU; a later exit's tail or the CR8 write path
  // re-arms the window once the TPR allows delivery).
  //
  if (!VmxVectorAllowedByTpr (PendingInfo)) {
    mIntrBlockedByTpr++;
    if ((mIntrBlockedByTpr <= 8) || ((mIntrBlockedByTpr & 0xFF) == 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] cpu%lu: HLT delivery holds vector 0x%lx - blocked by "
              "TPR (cr8=0x%lx); kept queued, %lu blocked so far\n",
              (UINT64)CpuIndex, (UINT64)(PendingInfo & 0xFF),
              (UINT64)(VmxReadCr8 () & 0xF), (UINT64)mIntrBlockedByTpr));
    }
    return FALSE;
  }
  if (!GuestCanAcceptInterrupt ()) {
    UINT64  Interruptibility = 0;
    //
    // V23-7: at the HLT instruction boundary the STI/MOV-SS shadow has just
    // expired - the HLT was the instruction it protected - so if those are the
    // only blocking bits, clear them and deliver here.  This preserves the S3
    // fix's purpose (the ACKed vector must not be stranded behind a halted CPU
    // that never evaluates interrupt-window exiting) without its side effect:
    // the v20 fix RETIRED the HLT in this case, so a guest parked on
    // `cli; hlt` fell through to the next instruction instead of staying
    // parked.  SMI blocking (bit 2) is real state and is NOT ignored.
    //
    if (!GuestCanAcceptInterruptEx (TRUE)) {
      return FALSE;
    }
    if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS) {
      (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                      Interruptibility & ~(UINT64)0x3);
    }
  }
  VmxSetHaltMwaitExiting (FALSE);
  mEntryInfoArmed[VmxExitCpuIndex ()] = TRUE;
  VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, PendingInfo & 0x80000FFF);
  VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
  VmxPopInterrupt ((UINT32)CpuIndex);
  if (!VmxPeekInterrupt ((UINT32)CpuIndex, &PendingInfo)) {
    VmxSetInterruptWindowExiting (FALSE);
  } else {
    VmxSetHaltMwaitExiting (TRUE);
  }
  if (mHaltDeliverLogged < 6) {
    mHaltDeliverLogged++;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] HLT/MWAIT: delivered queued vector 0x%x to cpu%lu at "
            "halt rip=0x%lx\n",
            (UINT32)(PendingInfo & 0xFF), (UINT64)CpuIndex,
            (UINT64)gGuestCurrent->OrigRip));
  }
  return TRUE;
}

/**
  Deliver a hardware interrupt to a VM86 guest the way real-mode vectoring does:
  push FLAGS/CS/IP on the 16-bit stack and enter the handler through the IVT.

  The VM-entry interruption-information path cannot be used here.  A hardware
  interrupt delivered to a VM86 guest is taken through the IDT even when
  CR4.VME redirects the guest's *software* INT n through the IVT, and this
  guest's IDTR is pinned to base 0 / limit 0xFFFF (the real-mode IVT), so the
  "gate descriptor" is four bytes of IVT followed by unrelated low memory:
  delivery fails with "gate descriptor is not valid" and the interrupt is lost.
  KVM solves the same problem with kvm_inject_realmode_interrupt(); this is
  that emulation, using the VME flag rules of the CPU's own V86 redirection
  (Bochs v86_redirect_interrupt, SDM Vol. 3C 20.3):

    * the pushed flags image shows IOPL=3 and IF = the guest's VIF;
    * the live flags lose VIF, TF and RF, so the handler starts with interrupts
      masked; IRET maps the stacked IF back into VIF, and the handler's STI
      sets VIF again.

  @retval TRUE  the frame was pushed and CS:IP now points at the IVT handler.
**/
STATIC
BOOLEAN
EmulateVm86HardwareInterrupt (
  IN UINT8  Vector
  )
{
  UINTN    SsBase = 0;
  UINTN    Sp;
  UINT64   Rflags = 0;
  UINT64   Flags;
  UINT64   NewRflags;
  UINT64   CsVal;
  UINTN    RetRip = 0;
  UINTN    RetCs = 0;
  UINT16   Ip;
  UINT16   NewSp;
  UINT8    Iv[4];

  if (EFI_ERROR (VmxRead (VMCS_GUEST_SS_BASE, &SsBase)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Rflags)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RIP, &RetRip)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_CS_SELECTOR, &RetCs))) {
    return FALSE;
  }
  Sp = (UINTN)(gGuestCurrent->OrigRsp & 0xFFFF);
  if (Sp < 6) {
    return FALSE;
  }
  //
  // The real-mode vector: 4 bytes at vector * 4 (offset, then segment).
  //
  if (EFI_ERROR (EmulatorReadGuestMemory ((UINT64)Vector * 4, Iv, sizeof (Iv)))) {
    return FALSE;
  }
  Ip    = (UINT16)(Iv[0] | (Iv[1] << 8));
  CsVal = (UINT64)(Iv[2] | (Iv[3] << 8));

  Flags = (Rflags & ~(UINT64)(BIT12 | BIT13)) | (UINT64)(BIT12 | BIT13 | BIT1);
  if ((Rflags & BIT19) != 0) {
    Flags |= BIT9;                  // VIF becomes the stacked IF
  } else {
    Flags &= ~(UINT64)BIT9;
  }

  //
  // Push the INTERRUPTED CS:IP, not the IVT target: the handler's IRET returns
  // to the instruction the interrupt interrupted.  (The old code pushed the
  // handler's own Ip/CsVal and put FLAGS where IRET pops IP, so any handler
  // that returned popped FLAGS as the next IP.)
  //
  if (!Vm86PushInterruptFrame ((UINT64)SsBase, (UINT16)Sp,
                               (UINT16)RetRip, (UINT16)RetCs,
                               (UINT16)Flags, &NewSp)) {
    return FALSE;
  }

  NewRflags = (Rflags & ~(UINT64)(BIT8 | BIT9 | BIT16 | BIT19)) | (UINT64)BIT1;
  gGuestCurrent->OrigRsp = (gGuestCurrent->OrigRsp & ~0xFFFFull) |
                           (UINT64)NewSp;
  gGuestCurrent->OrigRflags = NewRflags;
  X86SetGpr64 (REG_RSP, gGuestCurrent->OrigRsp);
  (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)NewRflags);
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CS_SELECTOR, (UINTN)CsVal)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)(CsVal << 4))) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x00F3))) {
    return FALSE;
  }
  (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)Ip);

  mVm86IntrDeliveries++;
  if (mVm86IntrDeliveries <= 8 || (mVm86IntrDeliveries % 500) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: delivering vector 0x%x via the IVT "
            "(ip=0x%x cs=0x%x return=0x%x:0x%x rsp=0x%lx, %lu delivered)\n",
            (UINT32)Vector, (UINT32)Ip, (UINT32)CsVal,
            (UINT32)(RetCs & 0xFFFF), (UINT32)(RetRip & 0xFFFF),
            (UINT64)NewSp, (UINT64)mVm86IntrDeliveries));
  }
  return TRUE;
}

/**
  Pop the oldest queued interrupt and deliver it to a VM86 guest by emulation.
  The vector is removed first: if the delivery cannot be completed (a bad guest
  stack or vector, which should not happen) retrying it forever would stall the
  guest, so it is counted as lost instead.
**/
STATIC
BOOLEAN
Vm86DeliverPendingInterrupt (
  IN UINT32  CpuIndex
  )
{
  UINT32  PendingInfo;

  if (!VmxPeekInterrupt (CpuIndex, &PendingInfo)) {
    return FALSE;
  }
  VmxPopInterrupt (CpuIndex);
  if (!EmulateVm86HardwareInterrupt ((UINT8)(PendingInfo & 0xFF))) {
    //
    // The vector was ACKed at the LAPIC before it was queued but could not be
    // delivered (a guest stack/IVT the emulation cannot use - it should not
    // happen).  v33 (P2.3): drop and count; do NOT raise an EOI.  The EOI
    // register retires the LAPIC's current highest in-service bit, which need
    // not be this vector, so the "cleanup" could unblock/double-deliver an
    // unrelated class.  A lost event with a visible counter is the honest
    // outcome here.
    //
    mIntrDropped[CpuIndex]++;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: could not deliver vector 0x%x "
            "(%lu interrupts lost on cpu%lu, no EOI raised)\n",
            (UINT32)(PendingInfo & 0xFF), (UINT64)mIntrDropped[CpuIndex],
            (UINT64)CpuIndex));
    return FALSE;
  }
  return TRUE;
}

STATIC
EXIT_ACTION
HandleExternalInterrupt (
  VOID
  )
{
  UINTN    ExitIntrInfo;
  UINTN    CpuIndex;
  UINT32   Remaining;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }

  //
  // #K: the CPU already ACKed this interrupt on exit, but an AP parked for
  // INIT-SIPI-SIPI must not be resumed (and must not have an interrupt
  // injected) on account of it: drop it, keep RFLAGS.IF=0 and stay halted.
  // The OS's SIPI is the only legitimate wake-up.
  //
  if (VmxApParkedInHlt (CpuIndex)) {
    VmxReparkAp (CpuIndex);
    return ExitActionResume;
  }

  if (VmxRead (VMCS_RO_EXIT_INTERRUPT_INFO, &ExitIntrInfo) != EFI_SUCCESS ||
      (ExitIntrInfo & VM_EXIT_INTR_VALID) == 0) {
#if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO, "[Sse42Hv] ext-intr raw info=0x%lx (valid=%u vector=%u)\n",
            (UINT64)ExitIntrInfo, (UINT64)((ExitIntrInfo >> 31) & 1), (UINT64)(ExitIntrInfo & 0xFF)));
#endif
    if (FeaturePcdGet (PcdSse42HvApicTrace)) {
      mExtIntInvalid++;
    }
    return ExitActionResume;
  }

  if (FeaturePcdGet (PcdSse42HvApicTrace)) {
    UINT32  Slot;

    mExtIntVector[ExitIntrInfo & 0xFF]++;
    for (Slot = 0; Slot < EXT_RIP_SLOTS; Slot++) {
      if (mExtRipCount[Slot] != 0 && mExtRip[Slot] == gGuestCurrent->OrigRip) {
        mExtRipCount[Slot]++;
        break;
      }
    }
    if (Slot == EXT_RIP_SLOTS) {
      Slot = mExtRipNext;
      mExtRipNext = (mExtRipNext + 1) % EXT_RIP_SLOTS;
      mExtRip[Slot] = gGuestCurrent->OrigRip;
      mExtRipCount[Slot] = 1;
    }
  }

  //
  // A VM86 guest cannot be given an injected interrupt: delivery would use the
  // IDT, which is pinned to the real-mode IVT (see
  // EmulateVm86HardwareInterrupt).  Queue the vector and deliver the OLDEST
  // one by emulation once the guest can take an interrupt.  Queueing first also
  // gives the "woke from HLT but interrupts are still masked" case the right
  // shape: the vector stays pending while the guest continues after the HLT.
  //
  // MV1: all three VM86 flags, not just GuestVm86Mode.  That flag marks a BSP
  // firmware thunk only; SipiSetupVm86Guest() sets SipiVm86Guest and the S3
  // wake path sets WakeVm86Phase, and both leave the guest with RFLAGS.VM=1,
  // CS/DS at real-mode segments and IDTR = the IVT.  Injecting the exit's
  // vector through VMCS entry-interruption information for those guests sends
  // it to an IVT whose gate types are invalid, delivery fails, and the vector
  // the CPU already ACKed is lost - a dropped timer tick per wake, not just a
  // missing interrupt.  Every other VM86 predicate in this file already tests
  // the three flags together; these two were the exceptions.
  //
  if (gVmxContext[CpuIndex].GuestVm86Mode ||
      gVmxContext[CpuIndex].SipiVm86Guest ||
      gVmxContext[CpuIndex].WakeVm86Phase) {
    VmxQueueInterrupt (CpuIndex, (UINT32)ExitIntrInfo);
    if (GuestCanAcceptInterrupt () && Vm86DeliverPendingInterrupt (CpuIndex)) {
      //
      // The frame and CS:IP are written straight into the VMCS by the
      // emulation; nothing is injected, so the entry-interrupt-information
      // field is left 0 by the dispatcher's tail.
      //
      if (!VmxPeekInterrupt (CpuIndex, &Remaining)) {
        VmxSetInterruptWindowExiting (FALSE);
        VmxSetHaltMwaitExiting (FALSE);
      }
      return ExitActionResume;
    }
    VmxSetInterruptWindowExiting (TRUE);
    VmxSetHaltMwaitExiting (TRUE);
    return ExitActionResume;
  }

  if (GuestCanAcceptInterrupt ()) {
    //
    // Deliver now.  Instruction length is irrelevant for external interrupts.
    //
    mEntryInfoArmed[VmxExitCpuIndex ()] = TRUE;
      VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, (UINT32)ExitIntrInfo & 0x80000FFF);
#if SSE42HV_TRACE_EXITS
    {
      UINTN  Rb = 0;
      (VOID)VmxRead (VMCS_CTRL_ENTRY_INTERRUPT_INFO, &Rb);
      DEBUG ((DEBUG_INFO, "[Sse42Hv] intr writeback: wrote=0x%lx read=0x%lx\n",
              (UINT64)((UINT32)ExitIntrInfo & 0x80000FFF), (UINT64)Rb));
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] injecting vector 0x%lx (raw info 0x%lx, rip=0x%lx)\n",
              (UINT64)(ExitIntrInfo & 0xFF), (UINT64)ExitIntrInfo,
              (UINT64)gGuestCurrent->OrigRip));
    }
#endif
    VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
    return ExitActionResume;
  }

  //
  // Not deliverable yet: remember it and ask to be woken when the guest becomes
  // interruptible.  The queue is a per-CPU 64-entry ring (SSE42HV_INTR_QUEUE_DEPTH);
  // VmxQueueInterrupt coalesces a duplicate vector and, when the ring is full,
  // drops the OLDEST entry (and counts it) instead of the incoming one.
  //
  VmxQueueInterrupt (CpuIndex, (UINT32)ExitIntrInfo);
  mEntryInfoArmed[VmxExitCpuIndex ()] = TRUE;
  VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
  VmxSetInterruptWindowExiting (TRUE);
  //
  // Also intercept HLT/MWAIT until the queue drains: a guest that halts before
  // the window opens would never see the ACKed vector again (the LAPIC's ISR
  // bit stays set and blocks every later interrupt of that priority class).
  //
  VmxSetHaltMwaitExiting (TRUE);
  return ExitActionResume;
}

/**
  Interrupt-window exit: the guest just became able to take an interrupt.
  Deliver anything pending and stop asking for window exits.
**/
STATIC
EXIT_ACTION
HandleInterruptWindow (
  VOID
  )
{
  UINTN   CpuIndex;
  UINT32  PendingInfo;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }

  if (VmxPeekInterrupt (CpuIndex, &PendingInfo)) {
#if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO, "[Sse42Hv] window pending info=0x%lx (valid=%u)\n",
            (UINT64)PendingInfo, (UINT64)((PendingInfo >> 31) & 1)));
#endif
    if (GuestCanAcceptInterrupt ()) {
      //
      // MV1: the same three-flag VM86 test as HandleExternalInterrupt.  A SIPI
      // trampoline or an S3 wake guest in its VM86 phase cannot take a
      // VMCS-injected interrupt either; emulating the delivery keeps the ACKed
      // vector instead of dropping it on an invalid IVT gate.
      //
      if (gVmxContext[CpuIndex].GuestVm86Mode ||
          gVmxContext[CpuIndex].SipiVm86Guest ||
          gVmxContext[CpuIndex].WakeVm86Phase) {
        (VOID)Vm86DeliverPendingInterrupt (CpuIndex);
        if (!VmxPeekInterrupt (CpuIndex, &PendingInfo)) {
          VmxSetInterruptWindowExiting (FALSE);
          VmxSetHaltMwaitExiting (FALSE);
        }
        return ExitActionResume;
      }
      mEntryInfoArmed[VmxExitCpuIndex ()] = TRUE;
      //
      // V34 (audit 2.1): the TPR (CR8) test the LAPIC applies before it
      // delivers.  The head vector was ACKed while external-interrupt exiting
      // was armed (a VM86 thunk phase); this long-mode window exit must not
      // deliver it at a priority above the IRQL the kernel believes it holds.
      // Do not pop a blocked head: keep it queued.
      //
      // The window exiting bit is CLEARED here rather than left armed: a window
      // exit with nothing injected re-fires immediately on the next entry (the
      // guest is interruptible in the VMX sense - that is what the window
      // means), so leaving it set would livelock the vCPU instead of delaying
      // one vector.  Progress is guaranteed by the three retry points that see
      // the same queue: this tail on any later exit (CR3 writes are intercepted
      // on this CPU class and happen on every context switch), a CR8 write, and
      // HandleHlt's delivery before it parks the CPU.  Halting with the vector
      // queued and the window disarmed is safe: the HLT exit happens (halt
      // exiting is armed while the queue is non-empty) and either delivers the
      // vector or parks the CPU, which then wakes on a native interrupt.
      //
      if (!VmxVectorAllowedByTpr ((UINT32)PendingInfo)) {
        mIntrBlockedByTpr++;
        if ((mIntrBlockedByTpr <= 8) || ((mIntrBlockedByTpr & 0xFF) == 0)) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] cpu%lu: window exit holds vector 0x%lx - blocked "
                  "by TPR (cr8=0x%lx); kept queued, %lu blocked so far\n",
                  (UINT64)CpuIndex, (UINT64)(PendingInfo & 0xFF),
                  (UINT64)(VmxReadCr8 () & 0xF), (UINT64)mIntrBlockedByTpr));
        }
        VmxSetInterruptWindowExiting (FALSE);
        (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
        mEntryInfoArmed[VmxExitCpuIndex ()] = FALSE;
        return ExitActionResume;
      }
      VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, PendingInfo & 0x80000FFF);
      VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
      VmxPopInterrupt (CpuIndex);
      if (!VmxPeekInterrupt (CpuIndex, &PendingInfo)) {
        VmxSetInterruptWindowExiting (FALSE);
        VmxSetHaltMwaitExiting (FALSE);
      }
    }
  } else {
    VmxSetInterruptWindowExiting (FALSE);
    VmxSetHaltMwaitExiting (FALSE);
  }
  return ExitActionResume;
}

//
// Exit accounting.  A hypervisor that hangs in the field is undiagnosable
// without numbers: these counters turn "it stopped" into "it stopped after N
// exits, dominated by reason R".  The heartbeat is cheap (one compare per
// exit) and is emitted every 2000 exits: coarse enough not to flood the
// serial line (one line per 2000 exits), fine enough that a short boot run
// still reports numbers.
//
STATIC UINT32  mExitCounts[64];
//
// V40: per-CPU exit counts.  This is the per-CPU activity sampler that answers
// "did the AP execute anything after the shell?" from the hypervisor side: a
// CPU parked in the WAIT_FOR_SIPI park takes no exits, so its counter freezes;
// a running AP keeps taking the guest's SSE4.2 #UD / MSR / CR exits.  Printed
// in the diag heartbeat and in the phase-boundary summary (relocated copy, see
// VmxExitSummary).
//
STATIC UINT64  mCpuExitCounts[SSE42HV_MAX_VCPU];
STATIC UINT32  mHltLogged = 0;
STATIC UINT32  mHltParkedWithQueue = 0;   // V23-7 diagnostics, bounded
STATIC UINT32  mHltRetireWithQueue = 0;
STATIC UINT32  mStringIoLogged = 0;
//
// v52 (audit H-3b): file scope so VmxExitResetDiagnostics() can clear it.
// It used to be a function-scope static inside HandleIoInstruction.
//
STATIC UINTN   mUnknownSlpTypWrites = 0;
STATIC UINT32  IsIoLogged = 0;
STATIC UINT32  mTotalExits = 0;

/**
  Fill the panic-screen state from the live VMCS and this CPU's exit ring.

  Called on the fatal path only.  Every VMREAD is best-effort: a VMCS that is
  not current (a root fault before VMPTRLD, an AP whose state is gone) simply
  leaves the field zero and HaveVmcs stays 0, so the screen says "n/a" rather
  than faulting again.

  @param[out] Info            Zeroed and filled.
  @param[in]  Path            Panic-path class for the banner.
  @param[in]  PostCode        POST class being latched.
  @param[in]  Reason          Exit reason / synthetic class.
  @param[in]  Qualification   Caller-known qualification, or 0 to read the VMCS.
**/
STATIC
VOID
VmxPanicFillFromVmcs (
  IN OUT SSE42HV_PANIC_INFO  *Info,
  IN UINT32                  Path,
  IN UINT8                   PostCode,
  IN UINT32                  Reason,
  IN UINT32                  Qualification
  )
{
  UINTN                Cpu;
  UINTN                Value;
  UINTN                RingIndex;
  UINT8                Count;
  UINT8                Start;

  if (Info == NULL) {
    return;
  }

  ZeroMem (Info, sizeof (*Info));
  Info->Path          = Path;
  Info->PostCode      = PostCode;
  Info->Reason        = Reason;
  Info->Qualification = Qualification;
  Info->CpuIndex      = 0xFF;
  Info->ApicId        = 0xFF;
  Info->ExitCount     = mTotalExits;

  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu < SSE42HV_MAX_VCPU) {
    Info->CpuIndex = (UINT32)Cpu;
    Info->ApicId   = gVmxContext[Cpu].ApicId;
    Info->IsBsp    = (UINT8)((Cpu == 0) ? 1 : 0);
    Info->VmxOn    = (UINT8)(gVmxContext[Cpu].VmxOn ? 1 : 0);

    Count = mRecentExitCount[Cpu];
    if (Count > SSE42HV_PANIC_LAST_EXITS) {
      Count = SSE42HV_PANIC_LAST_EXITS;
    }
    Info->LastExitCount = Count;
    if (Count != 0) {
      Start = (UINT8)((mRecentExitNext[Cpu] + SSE42HV_PANIC_LAST_EXITS - Count) %
                      SSE42HV_PANIC_LAST_EXITS);
      for (RingIndex = 0; RingIndex < Count; RingIndex++) {
        Info->LastExitReasons[RingIndex] =
          mRecentExitReasons[Cpu][(Start + RingIndex) % SSE42HV_PANIC_LAST_EXITS];
      }
    }
  }

  if (gGuestCurrent != NULL) {
    Info->ShadowRip = (UINT64)gGuestCurrent->OrigRip;
    Info->GuestRsp  = (UINT64)gGuestCurrent->OrigRsp;
  }

  if ((Cpu >= SSE42HV_MAX_VCPU) || !gVmxContext[Cpu].VmxOn) {
    return;
  }

  Info->HaveVmcs = 1;
  if (AsmVmread (VMCS_GUEST_RIP, &Value) == 0) {
    Info->VmcsRip = (UINT64)Value;
    if (Info->ShadowRip == 0) {
      Info->ShadowRip = (UINT64)Value;
    }
  }
  if (AsmVmread (VMCS_GUEST_RSP, &Value) == 0) {
    Info->GuestRsp = (UINT64)Value;
  }
  if (AsmVmread (VMCS_GUEST_CR0, &Value) == 0) {
    Info->GuestCr0 = (UINT64)Value;
  }
  if (AsmVmread (VMCS_GUEST_CR3, &Value) == 0) {
    Info->GuestCr3 = (UINT64)Value;
  }
  if (AsmVmread (VMCS_GUEST_CR4, &Value) == 0) {
    Info->GuestCr4 = (UINT64)Value;
  }
  if (AsmVmread (VMCS_GUEST_CS_SELECTOR, &Value) == 0) {
    Info->CsSel = (UINT16)Value;
  }
  if (AsmVmread (VMCS_GUEST_CS_ACCESS_RIGHTS, &Value) == 0) {
    Info->CsAr = (UINT16)Value;
  }
  if (AsmVmread (VMCS_GUEST_ACTIVITY_STATE, &Value) == 0) {
    Info->Activity = (UINT32)Value;
  }
  if (AsmVmread (VMCS_GUEST_IA32_EFER, &Value) == 0) {
    Info->GuestEfer = (UINT64)Value;
  } else {
    Info->GuestEfer = gVmxContext[Cpu].GuestEfer;
  }
  if (Qualification == 0) {
    if (AsmVmread (VMCS_EXIT_QUALIFICATION, &Value) == 0) {
      Info->Qualification = (UINT32)Value;
    }
  }
  if (AsmVmread (VMCS_RO_INSTR_ERROR, &Value) == 0) {
    Info->InstrError = (UINT32)Value;
  }
}

/**
  VMX-root #GP / unexpected-exception sink (called from VmxExitAsm.S).

  The interrupted root stack is not trusted after a fault in arbitrary code, so
  this never returns: it paints the panic screen with the interrupted RIP and
  the error code, then halts.

  @param[in] Rip        Interrupted root RIP (0 when the stub has no saved RIP).
  @param[in] ErrorCode  Exception error code, or 0.
  @param[in] Vector     IDT vector (13 for #GP, 0xFF for the generic sink).
**/
VOID
EFIAPI
VmxRootFatalException (
  IN UINT64  Rip,
  IN UINT64  ErrorCode,
  IN UINT32  Vector
  )
{
  SSE42HV_PANIC_INFO  Info;

  if (gSse42HvPanicInProgress != 0) {
    CpuDeadLoop ();
  }

  VmxPanicFillFromVmcs (
    &Info,
    (Vector == 13) ? Sse42HvPanicPathRootGp : Sse42HvPanicPathRootException,
    0xEF,
    Vector,
    0
    );
  Info.RootRip  = Rip;
  Info.Field    = (UINT32)ErrorCode;
  Sse42HvPanicShow (&Info);
  Sse42HvPanicHalt (0xEF);
}

//
// V40: the deferred INIT-evidence drain (defined next to HandleInit) is called
// from the heartbeat below, so it needs a forward declaration.
//
STATIC
VOID
VmxInitLogDrain (
  VOID
  );

//
// V32 premise check (diagnostic build only, PcdSse42HvExitStats): how many VM
// exits were taken with the ROOT RFLAGS.IF set.  A VM exit loads RFLAGS with
// 0x2, so this must stay 0; a non-zero value would mean some root-mode code
// path enabled interrupts and the "a pending maskable interrupt waits in the
// LAPIC IRR until the next VM entry" argument behind the VM86-only
// external-interrupt arming no longer holds.
//
STATIC UINT32  mRootIfSeen;

//
// VMRESUME-failure reporter, called from VmxExitAsm.S when the VM entry is
// rejected.  Without it a failed resume is a silent root-mode halt.
//
VOID
EFIAPI
VmxResumeFailure (
  VOID
  )
{
  UINT64  InsnErr = 0;
  UINT64  EntryCtl = 0;
  UINT64  ProcCtl = 0;
  UINT64  Rip = 0, Rsp = 0, Rflags = 0;
  UINT64  Cr0 = 0, Cr3 = 0, Cr4 = 0, Activity = 0;
  UINTN   CpuIndex;

  //
  // Do NOT route this through VmxExitCpuIndex(): when the APIC ID is not in
  // the MP map that accessor CpuDeadLoops, which would dead-loop inside the
  // failure handler before it dumps the very state it exists to dump.  The
  // raw index is safe here because it is only printed.
  //
  CpuIndex = VmxGetCurrentCpuIndex ();

  (VOID)AsmVmread (VMCS_RO_INSTR_ERROR, &InsnErr);
  (VOID)AsmVmread (VMCS_CTRL_ENTRY, &EntryCtl);
  (VOID)AsmVmread (VMCS_CTRL_PROCESSOR, &ProcCtl);
  (VOID)AsmVmread (VMCS_GUEST_RIP, &Rip);
  (VOID)AsmVmread (VMCS_GUEST_RSP, &Rsp);
  (VOID)AsmVmread (VMCS_GUEST_RFLAGS, &Rflags);
  (VOID)AsmVmread (VMCS_GUEST_CR0, &Cr0);
  (VOID)AsmVmread (VMCS_GUEST_CR3, &Cr3);
  (VOID)AsmVmread (VMCS_GUEST_CR4, &Cr4);
  (VOID)AsmVmread (VMCS_GUEST_ACTIVITY_STATE, &Activity);

  //
  // V23-2: the trampoline halts right after this call; make the halt
  // observable even with no serial console (POST port 0x80) and record the
  // failure class in one machine-readable line.  VMRESUME itself failed, so
  // the VMCS instruction-error field is the authoritative class here.
  //
  gVmxHaltPost = 0xAD;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VMRESUME-FAIL: instr_error=0x%x entry=0x%lx proc=0x%lx\n",
          (UINT32)InsnErr, EntryCtl, ProcCtl));
  if (CpuIndex < SSE42HV_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** VMRESUME FAILED on cpu%lu: instr_error=0x%x "
            "entry=0x%lx proc=0x%lx ***\n",
            (UINT64)CpuIndex, (UINT32)InsnErr, EntryCtl, ProcCtl));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] *** VMRESUME FAILED on cpu=? (APIC ID not in the MP map): "
            "instr_error=0x%x entry=0x%lx proc=0x%lx ***\n",
            (UINT32)InsnErr, EntryCtl, ProcCtl));
  }
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   rip=0x%lx rsp=0x%lx rflags=0x%lx cr0=0x%lx cr3=0x%lx "
          "cr4=0x%lx activity=0x%lx\n",
          Rip, Rsp, Rflags, Cr0, Cr3, Cr4, Activity));

  //
  // Hardware profile: the trampoline calls Sse42HvPanicHalt as soon as this
  // returns.  Paint now with the values just read, so the screen is not a
  // generic "trampoline halt" but names VMRESUME and the instruction error.
  //
  {
    SSE42HV_PANIC_INFO  Info;

    VmxPanicFillFromVmcs (&Info, Sse42HvPanicPathVmResumeFailure, 0xAD, 0, 0);
    Info.VmcsRip   = Rip;
    Info.GuestRsp  = Rsp;
    Info.GuestCr0  = Cr0;
    Info.GuestCr3  = Cr3;
    Info.GuestCr4  = Cr4;
    Info.Activity  = (UINT32)Activity;
    Info.InstrError = (UINT32)InsnErr;
    Info.Field      = (UINT32)InsnErr;
    Sse42HvPanicShow (&Info);
  }
}

//
// CLOVER runtime-services dependency repair.  See the call site in
// VmxExitAccount and the full explanation in DxeMain.c: the firmware zeroes
// the EFI_BOOT_SERVICES table at ExitBootServices while its runtime drivers
// still call it, so the first exit that observes the zeroed signature puts the
// saved copy back.  The table's page stays mapped after ExitBootServices only
// because the compatibility layer reports boot-services memory as runtime.
//
// V31 (C-1): this write only ever happens on firmware that needs it.  The arm
// path (Sse42HvArmBootServicesRepair) is gated on gST->FirmwareVendor being
// CLOVER and publishes state 1 only in that case; on OVMF - the Windows rig -
// the state stays 0 and neither this function nor its caller's state test can
// reach the restore below, so the hypervisor never stamps firmware function
// pointers over memory that firmware never told the OS to preserve.
//
// H-4: the check-then-act used to be unguarded.  Two CPUs can take a VM exit in
// the instruction after ExitBootServices; both would pass the signature test
// and both would copy, and one could be writing while the other was inside a
// firmware runtime call reading the pointers being overwritten.  The interlock
// below makes exactly one CPU the writer, and the field-by-field 8-byte stores
// make any pointer a concurrent reader could observe whole.
//
VOID
VmxCompatRepairBootServices (
  VOID
  )
{
  EFI_BOOT_SERVICES  *Bs;
  UINT64             *Src;
  UINTN              Words;
  UINTN              i;

  //
  // Cheap while disarmed: one load.  Only the CLOVER arm path ever writes 1.
  //
  if ((gCompatBsState != 1) || (gCompatBsPhys == 0)) {
    return;
  }

  Bs = (EFI_BOOT_SERVICES *)(UINTN)gCompatBsPhys;
  if (Bs->Hdr.Signature != 0) {
    //
    // Still intact: ExitBootServices has not run (or has not zeroed it yet).
    //
    return;
  }

  //
  // H-4 single-writer claim.  1 (armed) -> 3 (claimed) is taken by exactly one
  // CPU; every other CPU returns and lets the winner finish.  State 3 is never
  // written anywhere else, and 2 (restored) ends the repair for good.
  //
  // v49 (audit 3.15): a fault in the copy cannot strand the election at 3
  // while the machine keeps running.  This runs in VMX root on the identity
  // map, which maps every frame below VMX_HOST_PHYSICAL_LIMIT (64 GiB) with
  // present 2 MiB pages; the destination is a firmware table pointer below
  // 4 GiB and the source is the driver's own BSS.  A fault here would reach
  // the root #PF sink, which halts (POST 0xE2) - there is no "retry by another
  // CPU" outcome to implement a rollback for.  If a future change makes this
  // copy capable of faulting recoverably, it must reset the state to 1 before
  // returning, not leave 3.
  //
  if (InterlockedCompareExchange32 (&gCompatBsState, 1, 3) != 1) {
    return;
  }

  //
  // Restore whole pointer slots, not a byte stream: the saved table is 8-byte
  // aligned, and an aligned 8-byte store is indivisible, so a CPU executing a
  // firmware runtime routine either sees the old (zero) slot or the restored
  // pointer - never a half-written address.  CopyMem makes no such promise.
  //
  Words = sizeof (gCompatSavedBs) / sizeof (UINT64);
  STATIC_ASSERT (
    (sizeof (EFI_BOOT_SERVICES) % sizeof (UINT64)) == 0,
    "boot-services table must be a whole number of 8-byte slots"
    );
  Src = (UINT64 *)(UINTN)&gCompatSavedBs;
  for (i = 0; i < Words; i++) {
    ((volatile UINT64 *)(UINTN)gCompatBsPhys)[i] = Src[i];
  }
  MemoryFence ();

  gCompatBsState = 2;
  DEBUG ((
    DEBUG_INFO,
    "[Sse42Hv] runtime-map compat: boot-services table restored at 0x%lx "
    "(firmware zeroed it at ExitBootServices; its runtime drivers still call "
    "it) - %lu pointer slots, single writer, EOI-free\n",
    gCompatBsPhys,
    (UINT64)Words
    ));
}

STATIC
VOID
VmxExitAccount (
  IN UINT16  Basic
  ){
  UINTN   i;
  UINT32  Total;
  UINTN   ExitCpu;

  //
  // Snapshot the counter: two CPUs run this path concurrently and the plain
  // increment is not atomic, so re-reading mTotalExits after the (slow) serial
  // heartbeat can see a different value and silently skip the periodic dumps.
  //
  Total = ++mTotalExits;
  ExitCpu = VmxGetCurrentCpuIndex ();

  //
  // Hardware panic path: keep the last eight exit reasons per CPU.  Two byte
  // stores; the panic screen is the only evidence on a board with no serial
  // port, so this stays unconditional.
  //
  if (ExitCpu < SSE42HV_MAX_VCPU) {
    UINT8  RingSlot = mRecentExitNext[ExitCpu];

    mRecentExitReasons[ExitCpu][RingSlot] = (UINT8)(Basic & 0xFF);
    mRecentExitNext[ExitCpu] = (UINT8)((RingSlot + 1) % SSE42HV_PANIC_LAST_EXITS);
    if (mRecentExitCount[ExitCpu] < SSE42HV_PANIC_LAST_EXITS) {
      mRecentExitCount[ExitCpu]++;
    }
  }

  //
  // CLOVER runtime-services repair (cheap while disarmed: one load).  DxeCore
  // zeroes the boot services table at ExitBootServices, but this firmware's
  // runtime drivers still call gBS->RaiseTPL/RestoreTPL; put the saved copy
  // back the moment the firmware has zeroed it.  Runs from VMX root, on the
  // root page tables, so it writes the guest's physical memory directly.  See
  // DxeMain.c for the full dependency and the runtime-map half of the fix.
  //
  if (gCompatBsState == 1) {
    VmxCompatRepairBootServices ();
  }

  if (Basic < 64) {
    mExitCounts[Basic]++;
  }
  if (ExitCpu < SSE42HV_MAX_VCPU) {
    mCpuExitCounts[ExitCpu]++;
  }
  //
  // V28: per-CPU HLT-exit accounting, taken here (not in HandleHlt) so every
  // HLT exit is counted whichever handler path consumes it.  This is the
  // BSP-idle evidence: HLT exiting is armed only on firmware-started APs, so
  // CPU0 should stay at 0 - the BSP's only possible HLT exits are the
  // pre-existing queued-interrupt deliveries (the HLT/MWAIT delivery lines),
  // never the AP park.  The heartbeat below prints the counters.
  //
  if (Basic == VmxExitReasonHlt && ExitCpu < SSE42HV_MAX_VCPU) {
    gVmxContext[ExitCpu].HltExitCount++;
  }

  //
  // The periodic heartbeat is a hot-path print: one ~100 character INFO line
  // per 2000 exits costs ~8.7 ms in VMX root at 115200 baud with IF=0, and it
  // is not needed by a shipped build.  It (and the PcdSse42HvApicTrace storm
  // dump inside it) is now behind PcdSse42HvExitStats.  The counters below are
  // still accumulated unconditionally - they are what the fatal-dump paths
  // read - only the printing is gated.
  //
  if (!FeaturePcdGet (PcdSse42HvExitStats) &&
      !FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }

  if ((Total % 2000) != 0) {
    return;
  }
  //
  // V40: this heartbeat is the only place the deferred INIT evidence is
  // printed.  It MUST NOT run on an INIT exit: the post-INIT SIPI is ~100 us
  // behind, and ~9 ms of serial output here is exactly what lost CPU1 in the
  // v39 diag arm (see VmxInitLogDefer).  Skipping means this heartbeat is
  // simply not printed; the counters it would have shown are still there for
  // the next one.
  //
  if (Basic == VmxExitReasonInitSignal) {
    return;
  }
  VmxInitLogDrain ();
  DEBUG ((DEBUG_INFO, "[Sse42Hv] exits=%lu top:", (UINT64)Total));
  for (i = 0; i < 64; i++) {
    if (mExitCounts[i] != 0) {
      DEBUG ((DEBUG_INFO, " %u=%lu", (UINT32)i, (UINT64)mExitCounts[i]));
    }
  }
  //
  // V40: per-CPU exit sampler (see mCpuExitCounts).  It is what lets the log
  // answer "did CPU1 execute after the OS launched it" without a guest tool:
  // a parked AP's number freezes, a running AP's keeps climbing.
  //
  DEBUG ((DEBUG_INFO, " |cpu-exits"));
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    if (mCpuExitCounts[i] != 0 || gVmxContext[i].Present) {
      DEBUG ((DEBUG_INFO, " %lu=%lu", (UINT64)i, (UINT64)mCpuExitCounts[i]));
    }
  }
  //
  // Interrupts the delivery path had to give up on (a full queue, or a frame
  // that could not be pushed).  Zero is the healthy value; a non-zero one here
  // means a vector was lost, which is otherwise invisible.
  //
  {
    UINT64  Dropped = 0;

    for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
      Dropped += mIntrDropped[i];
    }
    if (Dropped != 0) {
      DEBUG ((DEBUG_INFO, " intr-drop=%lu", Dropped));
    }
  }
  //
  // V28: HLT exits per CPU.  This is the BSP-idle evidence: HLT exiting is
  // armed only on firmware-started APs, so CPU0 must stay at 0 while its
  // `sti; hlt` idle runs natively.  A non-zero CPU0 count is exactly the
  // regression the earlier global-HLT-exit attempt produced (the whole machine
  // went silent).  The parenthesised park count is how many of those exits
  // became the WAIT_FOR_SIPI park.
  //
  {
    BOOLEAN  HltPrinted = FALSE;

    for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
      if (gVmxContext[i].HltExitCount != 0) {
        if (!HltPrinted) {
          DEBUG ((DEBUG_INFO, " |hlt"));
          HltPrinted = TRUE;
        }
        DEBUG ((DEBUG_INFO, " cpu%lu=%lu", (UINT64)i,
                (UINT64)gVmxContext[i].HltExitCount));
        if (gVmxContext[i].ApHltParkCount != 0) {
          DEBUG ((DEBUG_INFO, "(park=%lu)",
                  (UINT64)gVmxContext[i].ApHltParkCount));
        }
      }
    }
  }
  //
  // Storm forensics (PcdSse42HvApicTrace): append the x2APIC MSR summary and
  // the two hottest guest RIPs to the heartbeat line.  Kept to one bounded
  // DEBUG call so a livelocking guest cannot turn the log into the bottleneck.
  //
  if (FeaturePcdGet (PcdSse42HvApicTrace)) {
    UINT32  Vec;
    UINT32  BestVec = 0;
    UINT32  Slot;
    UINT32  BestRip = 0;

    for (Vec = 0; Vec < 256; Vec++) {
      if (mExtIntVector[Vec] > mExtIntVector[BestVec]) {
        BestVec = Vec;
      }
    }
    for (Slot = 0; Slot < EXT_RIP_SLOTS; Slot++) {
      if (mExtRipCount[Slot] > mExtRipCount[BestRip]) {
        BestRip = Slot;
      }
    }
    DEBUG ((DEBUG_INFO, " |ext %u=%lu inval=%lu |stuck %lx:%lu",
            BestVec, (UINT64)mExtIntVector[BestVec], (UINT64)mExtIntInvalid,
            mExtRip[BestRip], (UINT64)mExtRipCount[BestRip]));
    ApicTraceLine ();
    MsrTraceLine ();
  }
  //
  // V32 premise evidence: exits taken with root RFLAGS.IF set.  Zero is the
  // expected (and architecturally required) value; printed only when non-zero
  // so a healthy log stays short.
  //
  if (mRootIfSeen != 0) {
    DEBUG ((DEBUG_ERROR, " |ROOT-IF-SET=%lu(!)", (UINT64)mRootIfSeen));
  }
  DEBUG ((DEBUG_INFO, "\n"));
}

STATIC
VOID
DumpGuestStateOnEntryFailure (
  IN UINT32  ExitReason
  );

/**
  One-line exit accounting summary at a phase boundary (ReadyToBoot,
  ExitBootServices).

  Exit accounting is audit gap R4: in the field a hang is indistinguishable from
  a slow boot, and there was no way to ask how many VM exits a boot took.  The
  counters themselves are already maintained on every exit (VmxExitAccount);
  this prints them once per boundary - never per exit - and is DEBUG_ERROR so a
  production image (error-level logging) still records it.

  Format is machine-readable: one `key=value` per reason, plus the exception
  sampler's count (the `rip-sample#N` number), which is how the emulated-SSE4.2
  workload is counted.

  @param[in] Why  Boundary label, e.g. "ebs".
**/
VOID
VmxExitSummary (
  IN CONST CHAR8  *Why
  )
{
  UINTN    i;
  UINT32   Total;
  UINT32   *Counts;
  UINT32   *Samples;

  //
  // Read the counters of the RELOCATED image copy: the exit handler increments
  // those (it runs from reserved memory), while this function is called from
  // guest-mode firmware context in the original image.  Reading the local
  // copies reported total=0 on the first run - the same two-copy trap that hid
  // the benchmark's own flags.
  //
  Counts  = (UINT32 *)VmxHostGetRelocatedSymbol ((UINTN)mExitCounts);
  Samples = (UINT32 *)VmxHostGetRelocatedSymbol ((UINTN)mRipSampleCount);
  //
  // Driver-owned: the relocated image's own counter.  DIAG assert keeps a
  // future edit from feeding a guest address here.
  //
  VMX_HOST_OWNED_ASSERT ((UINTN)&mTotalExits, sizeof (mTotalExits));
  Total   = *(volatile UINT32 *)VmxHostGetRelocatedSymbol ((UINTN)&mTotalExits);
  if (Counts == NULL) {
    Counts = mExitCounts;
  }
  if (Samples == NULL) {
    Samples = mRipSampleCount;
  }

  DEBUG ((DEBUG_ERROR, "[Sse42Hv] exit-summary why=%a total=%lu", Why,
          (UINT64)Total));
  for (i = 0; i < 64; i++) {
    if (Counts[i] != 0) {
      DEBUG ((DEBUG_ERROR, " r%u=%lu", (UINT32)i, (UINT64)Counts[i]));
    }
  }
  //
  // V40: per-CPU exit sampler, from the relocated copy for the same reason as
  // the reason counters above.  A CPU parked in the WAIT_FOR_SIPI park takes no
  // exits, so its number freezes: this is the hypervisor-side proof that an AP
  // is (or is not) executing between phase boundaries.
  //
  {
    UINT64  *CpuExits = (UINT64 *)VmxHostGetRelocatedSymbol ((UINTN)mCpuExitCounts);

    if (CpuExits == NULL) {
      CpuExits = mCpuExitCounts;
    }
    DEBUG ((DEBUG_ERROR, " cpu-exits"));
    for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
      if (CpuExits[i] != 0 || gVmxContext[i].Present) {
        DEBUG ((DEBUG_ERROR, " %lu=%lu", (UINT64)i, (UINT64)CpuExits[i]));
      }
    }
  }
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    if (Samples[i] != 0) {
      DEBUG ((DEBUG_ERROR, " sampled%lu=%lu",
              (UINT64)i, (UINT64)Samples[i]));
    }
  }
  //
  // v37: the instruction-fetch translation cache's behaviour, once per phase
  // boundary.  hit/miss is the ratio that decides whether the cache is doing
  // anything, flush is the number of TLB invalidations the guest asked for, and
  // "on"/"off" is the hardware verdict on INVLPG exiting (FetchCache.h).  This
  // is the evidence that the invalidation set was complete and exercised.
  //
  {
    UINT64  Hits    = 0;
    UINT64  Misses  = 0;
    UINT64  Flushes = 0;
    BOOLEAN Usable  = FALSE;

    VmxFetchCacheStats (&Hits, &Misses, &Flushes, &Usable);
    DEBUG ((DEBUG_ERROR, " fetchcache=%a hit=%lu miss=%lu flush=%lu",
            Usable ? "on" : "off", Hits, Misses, Flushes));
  }
  DEBUG ((DEBUG_ERROR, "\n"));

#if SSE42HV_EXIT_BATCH
  //
  // Final batch-length histogram, from the relocated copy (this runs in guest
  // mode; the exit handler incremented that copy).
  //
  {
    SSE42HV_EXIT_BATCH_STATS  *Stats;
    UINT64                    BatchExits = 0;
    UINT64                    BatchInstr = 0;
    UINTN                     Cpu;
    UINTN                     Bin;

    Stats = (SSE42HV_EXIT_BATCH_STATS *)
            VmxHostGetRelocatedSymbol ((UINTN)mBatchStats);
    if (Stats == NULL) {
      Stats = mBatchStats;
    }
    for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
      BatchExits += Stats[Cpu].Exits;
      BatchInstr += Stats[Cpu].Emulated;
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] batch-summary why=%a exits=%lu instr=%lu",
            Why, BatchExits, BatchInstr));
    for (Bin = 1; Bin <= SSE42HV_EXIT_BATCH_MAX; Bin++) {
      UINT64  BinCount = 0;

      for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
        BinCount += Stats[Cpu].Hist[Bin];
      }
      if (BinCount != 0) {
        DEBUG ((DEBUG_ERROR, " h%lu=%lu", (UINT64)Bin, BinCount));
      }
    }
    DEBUG ((DEBUG_ERROR, "\n"));
  }
#endif
}

#if SSE42HV_EXIT_BENCH
#if SSE42HV_EXIT_BATCH
/**
  Sum the per-CPU batch counters of the relocated image copy.

  Called from guest-mode code (the storm), where the literal addresses of the
  counters name the ORIGINAL image's BSS; the exit handler increments the
  RELOCATED copy.  Same two-copy rule as VmxExitSummary.
**/
STATIC
VOID
VmxBatchReadTotals (
  OUT UINT64  *Exits,
  OUT UINT64  *Instr
  )
{
  SSE42HV_EXIT_BATCH_STATS  *Stats;
  UINTN                     Cpu;

  *Exits = 0;
  *Instr = 0;
  Stats  = (SSE42HV_EXIT_BATCH_STATS *)
           VmxHostGetRelocatedSymbol ((UINTN)mBatchStats);
  if (Stats == NULL) {
    Stats = mBatchStats;
  }
  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    *Exits += Stats[Cpu].Exits;
    *Instr += Stats[Cpu].Emulated;
  }
}
#endif  // SSE42HV_EXIT_BATCH

/**
  V38 measurement: exits/instruction of a synthetic run length of 4.

  The measured Windows workload has no run of consecutive emulated instructions
  (each hot #UD instruction is followed by a native one), so it cannot show
  whether the batching loop works or what it would save.  This storm can: it
  executes Count iterations of four back-to-back PCMPISTRI instructions - bytes
  the guest really #UDs on - so with batching off it costs 4*Count exits and
  with batching on it must cost Count exits (one per iteration).  Runs in guest
  mode, like VmxBenchStorm (DxeMain calls it right after that one, before
  interrupts are re-enabled), so every instruction is a genuine #UD exit.

  Markers are DEBUG_ERROR so the external marker-timestamp tool can turn
  BATCHSTART -> BATCHDONE into a host wall time, exactly like [THRU] Pn/Dn.
**/
VOID
VmxBatchStorm (
  VOID
  )
{
  UINTN   Count;
  UINT64  T0;
  UINT64  T1;
  UINT64  ExitsBefore;
  UINT64  ExitsAfter;
#if SSE42HV_EXIT_BATCH
  UINT64  BatchExitsBefore;
  UINT64  BatchInstrBefore;
  UINT64  BatchExitsAfter;
  UINT64  BatchInstrAfter;
#endif
  UINT32  *Total;

  Count = FixedPcdGet32 (PcdSse42HvExitBenchCount);
  if (Count == 0) {
    return;
  }

  Total = (UINT32 *)VmxHostGetRelocatedSymbol ((UINTN)&mTotalExits);
  if (Total == NULL) {
    Total = &mTotalExits;
  }

#if SSE42HV_EXIT_BATCH
  VmxBatchReadTotals (&BatchExitsBefore, &BatchInstrBefore);
#endif
  ExitsBefore = *Total;
  DEBUG ((DEBUG_ERROR, "[THRU] BATCHSTART count=%lu insn=%lu\n",
          (UINT64)Count, (UINT64)Count * 4));
  T0 = AsmReadTsc ();
  (VOID)VmxAsmPcmpistriStorm4 (Count);
  T1 = AsmReadTsc ();
  ExitsAfter = *Total;
#if SSE42HV_EXIT_BATCH
  VmxBatchReadTotals (&BatchExitsAfter, &BatchInstrAfter);
  DEBUG ((DEBUG_ERROR,
          "[THRU] BATCHDONE t=%lu instr=%lu exits=%lu batch-exits=%lu "
          "batch-instr=%lu\n",
          T1 - T0, (UINT64)Count * 4, (UINT64)(ExitsAfter - ExitsBefore),
          BatchExitsAfter - BatchExitsBefore,
          BatchInstrAfter - BatchInstrBefore));
#else
  DEBUG ((DEBUG_ERROR,
          "[THRU] BATCHDONE t=%lu instr=%lu exits=%lu\n",
          T1 - T0, (UINT64)Count * 4, (UINT64)(ExitsAfter - ExitsBefore)));
#endif
}
#else
VOID
VmxBatchStorm (
  VOID
  )
{
}
#endif



/**
  V28: turn a firmware AP's interrupt-disabled HLT into the WAIT_FOR_SIPI park.

  Called from HandleHlt for a firmware-started AP whose VMCS has HLT exiting
  armed (VmxArmApHltExiting).  Only an HLT with RFLAGS.IF=0 is a park that can
  be woken only by INIT/NMI/SMI - exactly the shape the firmware's AP idle loop
  uses (`cli; hlt` in MpInitLib's PlaceAPInHltLoop, and `cli; hlt` in the
  relocated AsmRelocateApLoop).  Such a park is modelled faithfully by the
  WAIT_FOR_SIPI activity state: nothing executes, and the SIPI/INIT that would
  have woken it are exactly the events that leave that state.  This is also the
  park shape our own self-started APs already use, so HandleInit/HandleSipi
  need no new branch.

  An HLT with RFLAGS.IF=1 is an OS idle wait: it must stay in the HLT activity
  state so a maskable interrupt wakes it.  The trap is disarmed for that CPU the
  first time one is seen (`ApHltIdleSeen`); a firmware-started AP only reaches
  that state after the OS has started it, so no firmware park is lost.

  @param[in] CpuIndex  Logical CPU that took the HLT exit.

  @retval TRUE   converted (or already parked); the caller returns Resume.
  @retval FALSE  not an AP park HLT; the caller keeps its ordinary HLT path.
**/
STATIC
BOOLEAN
VmxApHltParkToWaitForSipi (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             Rflags = 0;
  UINTN             InsnLen = 0;

  if (CpuIndex == 0 || CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  Ctx = &gVmxContext[CpuIndex];
  if (!Ctx->ApHltWatch) {
    return FALSE;
  }
  //
  // V34 (audit 2.1) belt-and-braces: refuse to re-park a CPU the OS owns even
  // if the trap somehow survived (retired earlier, or the state machine says
  // "launched").  The launch path disarms the watch, so this should be
  // unreachable; it is the guard that makes the *consequence* impossible
  // rather than merely unlikely.  Letting the HLT behave architecturally is
  // always safe here - it is exactly what a non-watched CPU does.
  //
  if (VmxApHltParkIsOsOwned (Ctx->ApHltWatchRetired, Ctx->ApState)) {
    STATIC UINTN  mOsOwnedRefusals;
    mOsOwnedRefusals++;
    if (mOsOwnedRefusals <= 4 || (mOsOwnedRefusals % 256) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: IF=0 HLT on an OS-owned AP (apState=%lu "
              "retired=%u) - NOT parking it; the HLT keeps its architectural "
              "meaning and the CPU stays in the running set (%lu refused)\n",
              (UINT64)CpuIndex, (UINT64)Ctx->ApState,
              (UINT32)(Ctx->ApHltWatchRetired ? 1 : 0),
              (UINT64)mOsOwnedRefusals));
    }
    Ctx->ApHltWatchRetired = TRUE;
    Ctx->ApHltWatch        = FALSE;
    if (CpuIndex == VmxGetCurrentCpuIndex ()) {
      UINT32  QueuedInfo;

      if (!VmxPeekInterrupt ((UINT32)CpuIndex, &QueuedInfo)) {
        VmxSetHaltMwaitExiting (FALSE);
      }
    }
    return FALSE;
  }
  if (Ctx->GuestVm86Mode || Ctx->SipiVm86Guest || Ctx->WakeVm86Phase) {
    return FALSE;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Rflags))) {
    return FALSE;
  }
  if ((Rflags & BIT9) != 0) {
    //
    // Interrupt-enabled HLT: an OS idle wait, not a firmware park.  Leave it
    // in the HLT state for good and stop intercepting this CPU's HLTs, or an
    // interrupt-driven idle would pay a VM exit on every idle entry.  Clear
    // ApHltWatch first: VmxSetHaltMwaitExiting keeps the HLT bit while the
    // watch owns it.
    //
    Ctx->ApHltWatch = FALSE;
    if (!Ctx->ApHltIdleSeen) {
      Ctx->ApHltIdleSeen = TRUE;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU%lu: IF=1 HLT (interrupt wait, not a firmware "
              "park) - staying in the HLT state and disarming the AP HLT trap "
              "for this CPU\n", (UINT64)CpuIndex));
    }
    VmxSetHaltMwaitExiting (FALSE);
    return FALSE;
  }
  if (!gVmxHostBlock.VmxMiscWaitForSipiHw) {
    return FALSE;
  }

  //
  // The park VM entry cannot carry STI/MOV-SS blocking (SDM: a non-active
  // activity state requires those bits clear).  HandleHlt's ordinary park
  // path clears them too.
  //
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE,
                           GUEST_ACTIVITY_WAIT_FOR_SIPI))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: could not enter the WAIT_FOR_SIPI park - "
            "halting in the HLT state instead\n", (UINT64)CpuIndex));
    return FALSE;
  }

  //
  // Cold-boot park shape (S3ReArmApsForOs / Sse42HvApSelfStart): the SIPI is
  // the launch signal, an INIT that still produces an exit (real hardware;
  // Bochs masks it) keeps the park, and the next SIPI is claimed by HandleSipi.
  //
  Ctx->ApState       = 0;
  Ctx->WaitForSipi   = TRUE;
  Ctx->SipiPark      = TRUE;
  Ctx->SipiVector    = 0;
  Ctx->ApFreshLaunch = FALSE;

  //
  // Retire the HLT as HandleHlt's ordinary park does.  The SIPI launch rewrites
  // the guest state anyway, but keeping RIP past the HLT means a stray resume
  // can never re-execute it.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == EFI_SUCCESS &&
      InsnLen != 0 && InsnLen <= 15) {
    gGuestCurrent->OrigRip += InsnLen;
    (VOID)VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
  }

  Ctx->ApHltParkCount++;
  if (Ctx->ApHltParkCount <= 4 || (Ctx->ApHltParkCount % 64) == 0) {
    //
    // DEBUG_ERROR on purpose: this transition is the whole point of the park
    // and it must be visible in a RELEASE log at the shipped print level
    // (WARN is filtered on this platform).  Bounded to the first four and then
    // every 64th, so a park loop cannot flood the serial line.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: IF=0 HLT -> WAIT_FOR_SIPI park #%lu "
            "(firmware AP park; the next SIPI starts this CPU through "
            "Sipi.c)\n",
            (UINT64)CpuIndex, (UINT64)Ctx->ApHltParkCount));
  }
  return TRUE;
}

/**
  S3 PI: convert a firmware S3-resume AP's halt into the WAIT_FOR_SIPI park.

  The firmware's relocated AP loop side of the PI resume is:

      lock dec [mNumberToFinish]   ; satisfies NotifyOnEndOfS3Resume
      mov cr3, <firmware page table>
      mov rsp, <AP stack>
      cli / monitor / mwait        ; (or cli; hlt when MWAIT is unavailable)

  The `mov cr3` is honoured - guest physical equals host physical on this
  EPT-less part, so the firmware's own page table is what the CPU runs on, and
  the earlier exits show the loop really executes.  But that page table and the
  AP stack beside it are transient S3-resume PEI memory: the resumed OS does
  not own them, and an AP left natively halted under them faults on its first
  post-resume fetch (measured: triple fault at the MWAIT wake RIP, CR3[0]=0).

  Parking here instead keeps every architectural guarantee the firmware needs:

    * the firmware's wait is already satisfied - the `lock dec` precedes the
      `mov cr3` - so nothing here delays the BSP's transfer;
    * the CPU is parked in WAIT_FOR_SIPI, i.e. it executes nothing, so the
      firmware page table is never dereferenced again and no guest-visible
      state (CR3, CR0, RIP past the halt) is rewritten or falsified;
    * the state machine is put in the cold-boot park shape (ApState 0,
      SipiPark, WaitForSipi), so the OS's own INIT keeps the park and its
      INIT-SIPI-SIPI starts the CPU through the proven Sipi.c path.

  If the hardware cannot enter WAIT_FOR_SIPI the HLT park is used, which is
  the same fallback every other park path takes.

  @param[in] CpuIndex  Logical CPU taking the HLT/MWAIT exit.

  @retval TRUE   the exit was consumed by the S3 firmware-AP park.
  @retval FALSE  not an S3 firmware AP (ordinary HLT/MWAIT handling applies).
**/
STATIC
BOOLEAN
VmxParkS3FirmwareAp (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             InsnLen = 0;

  if (CpuIndex == 0 || CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  Ctx = &gVmxContext[CpuIndex];
  if (!Ctx->S3FirmwareAp) {
    return FALSE;
  }
  Ctx->S3FirmwareAp = FALSE;

  //
  // The halt is retired architecturally: RIP continues after it, exactly as
  // the CPU would leave it on a wake.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == EFI_SUCCESS &&
      InsnLen != 0 && InsnLen <= 15) {
    gGuestCurrent->OrigRip += InsnLen;
    (VOID)VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
  }
  //
  // A non-active activity state cannot carry STI/MOV-SS blocking.
  //
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  if (gVmxHostBlock.VmxMiscWaitForSipiHw) {
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE,
                             GUEST_ACTIVITY_WAIT_FOR_SIPI))) {
      VmxParkApInHlt (CpuIndex);
    }
  } else {
    VmxParkApInHlt (CpuIndex);
  }
  VmxClearEntryInterruptInfo (CpuIndex);

  //
  // Cold-boot park shape: the OS's INIT is a no-op that keeps the park, and
  // its SIPI is the launch signal.
  //
  Ctx->ApState           = 0;
  Ctx->WaitForSipi       = TRUE;
  Ctx->SipiPark          = TRUE;
  Ctx->SipiVector        = 0;
  Ctx->ApFreshLaunch     = FALSE;
  Ctx->ApHltWatch        = FALSE;
  Ctx->ApHltWatchRetired = FALSE;   // the OS retires it when IT launches the CPU
  //
  // Drop the per-VMCS trap now that the park is entered: ApHltWatch is clear,
  // so this clears HLT and MWAIT exiting both (see VmxSetHaltMwaitExiting).
  //
  VmxSetHaltMwaitExiting (FALSE);

  Ctx->ApHltParkCount++;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] CPU%lu: S3 firmware AP: firmware loop halted at rip=0x%lx "
          "-> WAIT_FOR_SIPI park (firmware wait satisfied; the OS's "
          "INIT-SIPI-SIPI owns this CPU from here, and the firmware page "
          "table is not executed again)\n",
          (UINT64)CpuIndex, (UINT64)gGuestCurrent->OrigRip));
  return TRUE;
}

STATIC
EXIT_ACTION
HandleHlt (
  VOID
  )
{
  UINTN   InsnLen = 0;
  UINTN   CpuIndex;
  UINT32  PendingInfo;
  UINT64  Interruptibility = 0;

  CpuIndex = VmxGetCurrentCpuIndex ();

  //
  // A queued (already LAPIC-ACKed) external interrupt must be delivered before
  // the CPU actually halts: a halted CPU never evaluates the interrupt-window
  // exit, so the vector would stay in the LAPIC's ISR forever and block every
  // later interrupt of that priority class (the PPR never drops).  Inject it
  // and leave RIP on the HLT so the guest re-executes it after the handler -
  // the architectural shape of "the interrupt woke the CPU from HLT".
  //
  if (VmxDeliverQueuedInterruptBeforeHalt ()) {
    return ExitActionResume;
  }

  if (CpuIndex < SSE42HV_MAX_VCPU &&
      VmxPeekInterrupt ((UINT32)CpuIndex, &PendingInfo)) {
    BOOLEAN  CanPark;

    if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) != EFI_SUCCESS) {
      Interruptibility = 0x7;                  // conservative: cannot park
    }
    //
    // V23-7: the queued vector was not delivered above, so the guest is not
    // interruptible for a lasting reason - IF=0, VIP, or SMI blocking - not
    // because of the transient STI/MOV-SS shadow (that case was cleared and
    // injected).  A real CPU that executed `cli; hlt` stays halted until an
    // NMI/INIT/SMI, so keep the HLT activity state with the vector queued: a
    // Windows AP trampoline parked in `cli; hlt` must not fall through to the
    // instruction after the HLT.  The interrupt-window exit stays armed, so
    // whichever event later makes this CPU run again delivers the vector from
    // HandleInterruptWindow/HandleExternalInterrupt.  (The S3 fix needed the
    // opposite shape only for the STI-shadow case, and that is now handled
    // without retiring the HLT - see VmxDeliverQueuedInterruptBeforeHalt.)
    //
    CanPark = ((Interruptibility & 0x4) == 0) &&
              !gVmxContext[CpuIndex].GuestVm86Mode &&
              !gVmxContext[CpuIndex].SipiVm86Guest &&
              !gVmxContext[CpuIndex].WakeVm86Phase;
    if (!CanPark) {
      //
      // SMI blocking, or a VM86 guest whose SS.DPL makes the HLT activity
      // state illegal: keep the pre-v23 shape - retire the HLT and let the
      // guest run on, with the window exit armed and the HLT exiting still
      // armed so the guest's next HLT re-enters here.
      //
      if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == EFI_SUCCESS &&
          InsnLen != 0 && InsnLen <= 15) {
        gGuestCurrent->OrigRip += InsnLen;
        VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
      }
      if (mHltRetireWithQueue < 4) {
        mHltRetireWithQueue++;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] HLT: vector 0x%x queued but no legal HLT state "
                "(interruptib=0x%lx) - retiring the HLT instead (%lu)\n",
                (UINT32)(PendingInfo & 0xFF),
                (UINT64)Interruptibility, (UINT64)mHltRetireWithQueue));
      }
      return ExitActionResume;
    }
    if (mHltParkedWithQueue < 4) {
      mHltParkedWithQueue++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] HLT: guest parked with vector 0x%x still queued "
              "(IF=0, interruptib=0x%lx) - staying halted; window exiting "
              "delivers it when the guest becomes interruptible (%lu)\n",
              (UINT32)(PendingInfo & 0xFF), (UINT64)Interruptibility,
              (UINT64)mHltParkedWithQueue));
    }
    //
    // Fall through to the common park path below: the HLT completed
    // architecturally, so retire its RIP and enter the HLT activity state.
    //
  }

  //
  // S3 PI: a firmware S3-resume AP that reached its relocated loop's halt.
  // This is the AP the firmware's NotifyOnEndOfS3Resume is waiting for; the
  // `lock dec` has already run, so park it for the OS's INIT-SIPI-SIPI instead
  // of leaving it natively halted under the firmware's transient page table.
  //
  if (VmxParkS3FirmwareAp (CpuIndex)) {
    return ExitActionResume;
  }

  //
  // V28: a firmware-started AP parked by its firmware's `cli; hlt` loop is
  // parked the way the SIPI model honours, not in the HLT state (see
  // VmxApHltParkToWaitForSipi).  Checked here, after the queued-interrupt
  // machinery has had its chance to deliver an ACKed vector.
  //
  if (VmxApHltParkToWaitForSipi (CpuIndex)) {
    return ExitActionResume;
  }

  //
  // Do NOT resume immediately.  The guest would re-execute the HLT, exit again,
  // and burn 100% of the host CPU for as long as it stays idle - which on a G41
  // board means heat and power for no reason.
  //
  // Instead put the guest into the HLT activity state: VM entry suspends the
  // guest (activity state HLT is universally supported - IA32_VMX_MISC bit 6),
  // the CPU genuinely waits, and the next external interrupt exits to us and is
  // delivered by HandleExternalInterrupt.  RIP must advance past the HLT so the
  // guest continues with the instruction after it when it wakes.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == EFI_SUCCESS &&
      InsnLen != 0 && InsnLen <= 15) {
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
  }

  //
  // A guest that executes `sti; hlt` exits with the STI shadow still recorded
  // in the interruptibility state.  VM entry rejects a non-active activity
  // state combined with STI/MOV-SS blocking ("invalid guest state"), so clear
  // the shadow bits: the HLT instruction is the end of that shadow.
  //
  if (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS &&
      (Interruptibility & 0x3) != 0) {
    (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY,
                    Interruptibility & ~(UINT64)0x3);
  }

  if (mHltLogged < 3) {
    mHltLogged++;
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] HLT: guest halted at rip=0x%lx (no busy-spin, wakes on interrupt)\n",
            (UINT64)gGuestCurrent->OrigRip));
    #endif
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_HLT))) {
    //
    // Cannot halt the guest cleanly; resuming would spin, so stop here rather
    // than burn the CPU.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] HLT: could not set the HLT activity state - halting\n"));
    return ExitActionHalt;
  }

  return ExitActionResume;
}

/**
  Triple fault (exit reason 2).  The guest has no valid IDT handler for a
  fault and the CPU has shut down - there is nothing to resume.  Report what
  the guest was doing, paint the panic screen, then halt.

  HARDWARE-PROFILE CHANGE (2026-12-05): this used to pulse the 8042 reset line
  (IoWrite8 (0x64, 0xFE)) for the BSP.  Bochs ignores that write, so the rigs
  stayed green; real hardware honours it, and the machine rebooted with every
  trace destroyed.  The reset now lives behind PcdSse42HvPanicReset (default
  FALSE) and is issued by the panic halt loop only after the screen is painted.
**/
STATIC
EXIT_ACTION
HandleTripleFault (
  VOID
  )
{
  UINT64  Cr0 = 0, Cr3 = 0, Cr4 = 0;
  UINTN   CsBase = 0;
  UINTN   CsSel = 0, CsAr = 0, VmcsRip = 0, Sh0 = 0;
  UINTN   Fcpu = VmxExitCpuIndex ();

  VmxRead (VMCS_GUEST_CR0, &Cr0);
  VmxRead (VMCS_GUEST_CR3, &Cr3);
  VmxRead (VMCS_GUEST_CR4, &Cr4);

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x%lx rsp=0x%lx "
          "cr0=0x%lx cr3=0x%lx cr4=0x%lx\n",
          (UINT64)gGuestCurrent->OrigRip, (UINT64)gGuestCurrent->OrigRsp,
          Cr0, Cr3, Cr4));
  //
  // The VMCS RIP is the architectural one (the instruction the processor was
  // executing when the last exception could not be delivered); the software
  // shadow in gGuestCurrent is what every handler wrote back.  If the two
  // disagree, a handler advanced RIP for an instruction the guest never
  // retired - print both, always, and the CS the CPU really used.
  //
  (VOID)VmxRead (VMCS_GUEST_RIP, &VmcsRip);
  (VOID)VmxRead (VMCS_GUEST_CS_SELECTOR, &CsSel);
  (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr);
  (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &Sh0);
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   VMCS rip=0x%lx cs=%lx ar=%lx base=0x%lx sh0=0x%lx "
          "sp=%u scr3=0x%lx cs.l/d=%u/%u\n",
          (UINT64)VmcsRip, (UINT64)CsSel, (UINT64)CsAr, (UINT64)CsBase,
          (UINT64)Sh0, (UINT32)(gVmxContext[Fcpu].ShadowPaging ? 1 : 0),
          gVmxContext[Fcpu].ShadowCr3,
          (UINT32)((CsAr >> 13) & 1), (UINT32)((CsAr >> 14) & 1)));
  if (Fcpu < SSE42HV_MAX_VCPU) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   trampoline insn bytes @rip: %02x %02x %02x %02x "
            "%02x %02x %02x %02x %02x %02x %02x %02x\n",
            (UINTN)gInsnBytes[Fcpu][0], (UINTN)gInsnBytes[Fcpu][1],
            (UINTN)gInsnBytes[Fcpu][2], (UINTN)gInsnBytes[Fcpu][3],
            (UINTN)gInsnBytes[Fcpu][4], (UINTN)gInsnBytes[Fcpu][5],
            (UINTN)gInsnBytes[Fcpu][6], (UINTN)gInsnBytes[Fcpu][7],
            (UINTN)gInsnBytes[Fcpu][8], (UINTN)gInsnBytes[Fcpu][9],
            (UINTN)gInsnBytes[Fcpu][10], (UINTN)gInsnBytes[Fcpu][11]));
  }
  //
  // The faulting instruction is the only clue a triple fault leaves: its #GP
  // or #PF was never delivered (the guest's IDT may be a null one), so print
  // the bytes at the faulting RIP.  Use CS.base explicitly - this is protected
  // mode, where GuestRipLinear() (which only adds the base for RFLAGS.VM) is
  // not enough.
  //
  if (VmxRead (VMCS_GUEST_CS_BASE, &CsBase) == EFI_SUCCESS) {
    UINT8   Bytes[16];
    UINT64  Linear = (UINT64)CsBase + (UINT64)gGuestCurrent->OrigRip;

    if (GetGuestBytes (Linear, Bytes, sizeof (Bytes), TRUE, NULL)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   faulting insn @0x%lx: %02x %02x %02x %02x %02x "
              "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
              Linear, (UINTN)Bytes[0], (UINTN)Bytes[1], (UINTN)Bytes[2],
              (UINTN)Bytes[3], (UINTN)Bytes[4], (UINTN)Bytes[5],
              (UINTN)Bytes[6], (UINTN)Bytes[7], (UINTN)Bytes[8],
              (UINTN)Bytes[9], (UINTN)Bytes[10], (UINTN)Bytes[11],
              (UINTN)Bytes[12], (UINTN)Bytes[13], (UINTN)Bytes[14],
              (UINTN)Bytes[15]));
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   faulting insn @0x%lx: unreadable\n", Linear));
    }
    //
    // Same bytes straight out of physical memory: the guest's own page tables
    // are exactly what is under suspicion here, so a paging-independent read
    // of the identity-mapped low RAM says whether the code is there at all.
    //
    // v56 (audit M-1): this used to raw-dereference the guest-derived linear
    // address as a host pointer, guarded only by "< 4 GiB".  The host identity
    // map deliberately leaves device apertures unmapped, so a triple fault
    // whose CS.base+RIP lands in MMIO turned the diagnostic itself into a
    // root #PF on the fatal path.  Use the bounded physical accessor, which
    // returns a status instead of faulting.
    //
    if ((UINT64)CsBase + (UINT64)VmcsRip < 0x100000000ULL) {
      UINT8   Raw[16];
      UINT64  RawAddr = (UINT64)CsBase + (UINT64)VmcsRip;

      if (!EFI_ERROR (VmxHostReadGuestPhysical (NULL, RawAddr, Raw,
                                                sizeof (Raw)))) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv]   phys @0x%lx: %02x %02x %02x %02x %02x %02x %02x "
                "%02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                RawAddr,
                (UINTN)Raw[0], (UINTN)Raw[1], (UINTN)Raw[2], (UINTN)Raw[3],
                (UINTN)Raw[4], (UINTN)Raw[5], (UINTN)Raw[6], (UINTN)Raw[7],
                (UINTN)Raw[8], (UINTN)Raw[9], (UINTN)Raw[10], (UINTN)Raw[11],
                (UINTN)Raw[12], (UINTN)Raw[13], (UINTN)Raw[14], (UINTN)Raw[15]));
      } else {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv]   phys @0x%lx: not mapped (read refused, no root "
                "fault)\n", RawAddr));
      }
    }
  }
  VmxDumpModeEvents ();
#if SSE42HV_AP_TRACE
  //
  // The AP/wake trampoline runs natively between its mode transitions, so the
  // exit ring plus the low-memory image is the only record of what it executed:
  // the 16-bit stub and its GDT (0x8E000), the SIPI page and the OS wake vector
  // (0x8F000 / 0x8F1D0), the 32-bit trampoline (0x90000), the stack it uses and
  // the bytes at the faulting RIP (0xFF65 on the 2-CPU S3 wake failure is data,
  // not code - this dump says which structure it is).
  //
  VmxApTraceDump (Fcpu);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: 16-bit stub 0x8E000\n"));
  VmxApTraceMem (0x8E000, 0x60);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: SIPI page 0x8F000\n"));
  VmxApTraceMem (0x8F000, 0x40);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: OS wake vector 0x8F1C0\n"));
  VmxApTraceMem (0x8F1C0, 0x40);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: 32-bit trampoline 0x90000\n"));
  VmxApTraceMem (0x90000, 0x160);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: trampoline data 0x93000\n"));
  VmxApTraceMem (0x93000, 0x20);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: trampoline stack 0x94000\n"));
  VmxApTraceMem (0x94000, 0x40);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: fault area 0xFF40\n"));
  VmxApTraceMem (0xFF40, 0x40);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: 0x2F00 (32-bit jmp target)\n"));
  VmxApTraceMem (0x2F00, 0x20);
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] APTRACE mem: GDT 0x8E030\n"));
  VmxApTraceMem (0x8E030, 0x20);
  //
  // The control fields the illusion's exit depends on.  A CR0 guest/host mask
  // without PE|PG means the guest's `mov cr0` that sets PG produces NO exit, so
  // the deferred-CR3 commit and the LMA derivation never run - the exact shape
  // of a lost S3 wake AP.
  //
  {
    UINTN  M0 = 0, M4 = 0, Ec = 0;

    (VOID)VmxRead (VMCS_CR0_GUEST_HOST_MASK, &M0);
    (VOID)VmxRead (VMCS_CR4_GUEST_HOST_MASK, &M4);
    (VOID)VmxRead (VMCS_CTRL_ENTRY, &Ec);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] APTRACE ctl: cr0mask=0x%lx cr4mask=0x%lx entry=0x%lx\n",
            (UINT64)M0, (UINT64)M4, (UINT64)Ec));
  }
#endif
  DumpGuestStateOnEntryFailure (VmxExitReasonTripleFault);

  //
  // Paint the panic screen BEFORE the AP/BSP split: every CPU that triple
  // faults gets a photographable record, and the BSP's screen is the last one
  // written (the BSP is the CPU whose screen the operator sees).  The paint is
  // idempotent, so the dispatcher's later VmxFatalSink cannot overwrite it.
  //
  {
    SSE42HV_PANIC_INFO  Info;

    VmxPanicFillFromVmcs (&Info, Sse42HvPanicPathTripleFault, 0xEE,
                          VmxExitReasonTripleFault, 0);
    Sse42HvPanicShow (&Info);
  }

  //
  // Contain the fault on an AP: a secondary CPU going down must not reset the
  // platform.  A parked AP is a host-thread halt from VMX root; the BSP and the
  // guest keep running, and the guest's CPU-up path times the AP out.  Without
  // this the SIPI launch's failure mode was a full reset loop (three boots in
  // one run) that never reaches /init.  With the panic path, the AP freezes on
  // the screen and the BSP's own screen remains the one on the monitor.
  //
  if (VmxGetCurrentCpuIndex () != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu triple fault contained: AP parked, platform NOT "
            "reset; the BSP keeps running\n", (UINT64)VmxGetCurrentCpuIndex ()));
  }
  return ExitActionHalt;
}

/**
  Machine check (exit reason 41).  Without MCA virtualization we cannot make a
  sensible delivery decision, and continuing after a check exception would
  corrupt guest state further.  Report and halt.
**/
STATIC
EXIT_ACTION
HandleMachineCheck (
  VOID
  )
{
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] *** GUEST MACHINE CHECK (exit 41) *** rip=0x%lx - halting\n",
          (UINT64)gGuestCurrent->OrigRip));
  //
  // No platform reset: the panic screen is painted by the dispatcher's halt
  // sink (path "guest machine check", POST 0xEE, reason 41).  PcdSse42HvPanicReset
  // is the only thing that can turn a fatal fault back into a reboot.
  //
  return ExitActionHalt;
}

//
// VMX-instruction exits (reasons 19..27: VMCLEAR, VMLAUNCH, VMPTRLD,
// VMPTRST, VMREAD, VMRESUME, VMWRITE, VMXOFF, VMXON).
//
// We hide VT-x from the guest via CPUID.01H:ECX[5]==0 (see Cpuid.c), so
// a well-behaved OS will never execute any of these instructions: its
// feature probe will report "no VMX" and Hyper-V / VBS / any other
// nested-virt caller will fail to initialise, gracefully and silently.
//
// This handler is defence-in-depth.  If a guest somehow executes a VMX
// instruction anyway - a kernel-mode driver probing directly without
// consulting CPUID, a bootloader that cached CPUID before our hook ran,
// or a future CPU that introduces a new VMX instruction we do not yet
// know about - the architecturally-correct response is to deliver #UD
// (Invalid Opcode, vector 6).  That is what the silicon itself would do
// if CR4.VMXE were 0 or if VMX were disabled by BIOS, and it is what
// KVM does in its handle_vmx_instruction() path for nested guests that
// lack the VMX capability.
//
// We inject #UD with instruction-length 0 so the guest's #UD handler
// sees RIP pointing at the faulting VMX instruction (it can then decide
// how to interpret the situation - typically by terminating the
// offending process or, for the kernel, bug-checking with
// INVALID_OPCODE_IN_VMX_ROOT_MODE or similar).
//
STATIC
EXIT_ACTION
HandleVmxInstruction (
  VOID
  )
{
  UINTN  ExitReason;

  VmxRead (VMCS_RO_EXIT_REASON, &ExitReason);

  #if SSE42HV_TRACE_EXITS
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VMX insn exit reason %u at RIP=0x%lx - injecting #UD "
          "(guest should not see VT-x; CPUID.01H:ECX[5] is masked)\n",
          (UINT32)VMCS_EXIT_REASON_BASIC (ExitReason),
          gGuestCurrent->OrigRip));
  #endif

  if (FeaturePcdGet (PcdSse42HvHaltOnUnhandledExit)) {
    return ExitActionHalt;
  }

  //
  // Build VM-entry interruption-info: valid, type=hardware exception
  // (3), vector=6 (#UD).  V2 (v0.25.10): the prior code used type=0
  // (external interrupt), which fails the VM-entry consistency check
  // on real silicon.  No error code is pushed for #UD.  Instruction
  // length 0 leaves RIP at the faulting instruction, so the guest's
  // #UD handler can read it for diagnostics.
  //
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          (VECTOR_UD & 0xFF));
  return ExitActionResume;
}

//
// V40: deferred INIT-exit evidence.
//
// The INIT exit is the ONE exit path where a blocking debug write is a
// correctness bug, not just a slowdown.  While HandleInit runs, this CPU is in
// VMX root with the guest activity state still ACTIVE, so a SIPI that arrives
// before the re-park VM entry is dropped by the processor (Bochs:
// "started up by APIC, but was not halted at that time").  The OS sends the
// matching SIPI ~100 us after the INIT, i.e. within one or two serial debug
// lines.  Measured on v39w1 (diag build, INFO enabled): the 2000-exit heartbeat
// that landed on the INIT exit plus the two INFO lines held the CPU in root for
// >10 ms, both SIPIs were dropped, and CPU1 stayed parked for the rest of the
// run.  The prod image (INFO filtered) relaunched CPU1 on the first SIPI.
//
// So the handler records the event here (a few stores, no I/O) and the next
// periodic heartbeat on a NON-INIT exit prints it.  The heartbeat path is
// already a deliberate, bounded diagnostic print, and deferring to it cannot
// race a SIPI: it runs after the park VM entry has been issued.
//
STATIC VOID
VmxInitLogDefer (
  IN UINTN    CpuIndex,
  IN UINT32   Kind,
  IN UINT32   State,
  IN BOOLEAN  WaitForSipi,
  IN BOOLEAN  SipiPark,
  IN BOOLEAN  FreshLaunch
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  gVmxContext[CpuIndex].InitLogFlags =
    (UINT32)((WaitForSipi ? 1u : 0u) |
             (SipiPark    ? 2u : 0u) |
             (FreshLaunch ? 4u : 0u));
  gVmxContext[CpuIndex].InitLogState = State;
  MemoryFence ();
  gVmxContext[CpuIndex].InitLogKind  = Kind;
  MemoryFence ();
}

STATIC VOID
VmxInitLogDrain (
  VOID
  )
{
  UINTN         Cpu;
  STATIC UINTN  mDrained;

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    UINT32  Kind = gVmxContext[Cpu].InitLogKind;
    UINT32  State;
    UINT32  Flags;

    if (Kind == 0) {
      continue;
    }
    State = gVmxContext[Cpu].InitLogState;
    Flags = gVmxContext[Cpu].InitLogFlags;
    gVmxContext[Cpu].InitLogKind = 0;
    if (mDrained >= 16) {
      continue;                     // bounded: the evidence is the first 16
    }
    mDrained++;
    switch (Kind) {
      case 1:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] AP %lu: INIT blocked in the wait-for-SIPI park "
                "(delivered after the SIPI launch) - AP keeps running (%lu) "
                "[deferred, state=%u flags=0x%x]\n",
                (UINT64)Cpu, (UINT64)mDrained, (UINT32)State, (UINT32)Flags));
        break;
      case 2:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] AP %lu: live INIT to a running AP - reset to "
                "wait-for-SIPI, ApState 3 -> 1 (%lu) [deferred, state=%u "
                "flags=0x%x]\n",
                (UINT64)Cpu, (UINT64)mDrained, (UINT32)State, (UINT32)Flags));
        break;
      case 3:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] INIT exit: CPU%lu state=%u waitSipi=%u -> park "
                "(%lu) [deferred]\n",
                (UINT64)Cpu, (UINT32)State,
                (UINT32)((Flags & 1) != 0), (UINT64)mDrained));
        break;
      default:
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] CPU%lu: INIT while parked in WAIT_FOR_SIPI - park "
                "kept (%lu) [deferred, state=%u]\n",
                (UINT64)Cpu, (UINT64)mDrained, (UINT32)State));
        break;
    }
  }
}

//
// v52 (audit M-6): is the SIPI vector's 4 KiB page inside conventional low
// RAM?  A SIPI vector is 8 bits, so the arithmetic (vector << 12) cannot
// overflow - but it can land in the VGA aperture or the option-ROM/shadow
// window, and the VM86 launch would then start the OS's trampoline at an
// address the driver never validated.  The OS vectors measured on this tree
// are 0x01 and 0x87 (both < 0xA0), and the real-mode trampoline contract puts
// the landing page below 1 MiB; refuse anything above the conventional RAM
// window (0x00000-0x9FFFF) and park the AP with a named log line instead of
// launching it into an aperture.
//
// Pure function, exported for the boot KAT.
//
BOOLEAN
SipiVectorPageIsLowRam (
  IN UINT8  Vector
  )
{
  UINT64  Start = (UINT64)Vector << 12;

  return (BOOLEAN)((Start + SIZE_4KB) <= 0xA0000);
}

//
// INIT-signal exit (reason 3).  An INIT delivered to a guest in VMX
// non-root ALWAYS exits (there is no opt-out bit in the pin-based
// controls - see the comment in Vmx.h).  The OS sends INIT as the
// first step of the standard INIT-SIPI-SIPI AP wake-up sequence.
//
// We model the architecturally-correct response: place this CPU into
// the WAIT-FOR-SIPI activity state (SDM -25.4.2 "Guest Activity
// State"), reset the per-CPU SipiVector, and resume.  The AP will
// remain in WAIT-FOR-SIPI - issuing no further exits - until a SIPI
// arrives and exits via HandleSipi.
//
// We do NOT touch guest RIP/RSP/CR state here: the architecture says
// INIT resets only the AP's internal state (which VMX models by
// entering WAIT-FOR-SIPI); the VMCS fields we already have remain
// valid.  In particular we leave CR0.PE alone so the eventual SIPI
// can start the AP in real mode at the SIPI vector.
//
STATIC
EXIT_ACTION
HandleInit (
  VOID
  )
{
  UINTN             CpuIndex;
  VMX_CPU_CONTEXT  *Ctx;
  UINT32            State0;
  BOOLEAN           Wait0;
  BOOLEAN           Park0;
  BOOLEAN           Fresh0;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }
  Ctx = &gVmxContext[CpuIndex];
  //
  // v49 (audit 3.8): a plain ++ on a field the exit path and the BSP's
  // diagnostics share can lose an increment.  It is a statistic (nothing
  // branches on it), but the fix is one locked operation and makes the count
  // trustworthy when it is used as evidence.
  //
  InterlockedIncrement (&Ctx->InitAckCount);

  //
  // V40: snapshot the state this exit found BEFORE any state transition, and
  // do not print it here.  See VmxInitLogDefer: any blocking debug write before
  // the re-park VM entry widens the window in which the OS's follow-up SIPI is
  // dropped (the CPU is in VMX root with activity state ACTIVE).  The line is
  // emitted from the next heartbeat on a non-INIT exit.
  //
  State0 = Ctx->ApState;
  Wait0  = Ctx->WaitForSipi;
  Park0  = Ctx->SipiPark;
  Fresh0 = Ctx->ApFreshLaunch;

  //
  // v37: INIT resets the processor's paging state (CR0/CR3/CR4), which the
  // park path reprograms directly in the VMCS.  That is a TLB invalidation no
  // guest instruction announces, so drop the fetch translations of every CPU.
  //
  VmxFetchCacheFlushAll ();

  //
  // Do NOT touch the guest's virtual XCR0 here.  INIT is not RESET: the SDM's
  // INIT description resets the processor's internal state (which this handler
  // models by entering the wait-for-SIPI park) but says nothing about XCR0, and
  // IA32_XSS is likewise untouched.  Only a power-on RESET resets XCR0 - Bochs
  // says so explicitly in init.cc, and its INIT path does not touch XCR0.
  //
  // V26-1: an earlier audit claimed "after an INIT/S3 XCR0 should be
  // architecturally XCR0_X87 (1)" and this handler demoted the shadow on that
  // claim.  That is wrong, and demoting it corrupts the guest: an AP that had
  // established XCR0 = 0x3 goes back to a shadow of 0x1 while the guest still
  // believes 0x3, so the next XSAVE computes RFBM = XCR0 & EDX:EAX = 1,
  // writes XSTATE_BV[1] = 0, and never saves or restores the XMM state on that
  // AP.  The resulting cross-thread SSE corruption faults in whichever driver
  // next uses XMM registers (observed as 0xD1s moving between WimFsf.sys and
  // CI.dll!SymCryptSha1AppendBlocks).  A wrong audit claim became shipped code
  // once; the XCR0 reset value is only correct where the platform really did
  // reset, i.e. the S3 resume paths in S3Resume.c.
  //

  //
  // S3 park request: the BSP is about to suspend and asked this AP to stop.
  // Do it here, on the AP, from the INIT exit - no SIPI is needed.  This takes
  // precedence over a pending SIPI launch: the machine is going to sleep, the
  // AP must be parked, and the resume path re-INITs every AP anyway.
  //
  if (Ctx->ParkRequested && Ctx->ParkFlagAddr != 0) {
    *(volatile UINT8 *)(UINTN)Ctx->ParkFlagAddr = 1;
    Ctx->ParkRequested = FALSE;
    VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_HLT);
    VmxClearEntryInterruptInfo (CpuIndex);
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP %lu: parked on INIT (flag set, HLT activity state)\n",
            (UINT64)CpuIndex));
    #endif
    return ExitActionResume;
  }

  //
  // A self-started CPU parked in WAIT_FOR_SIPI: an INIT is architecturally a
  // no-op transition here.  The CPU is already waiting for a SIPI - that is
  // exactly what an INIT would put an AP into - so the guest activity state
  // must stay WAIT_FOR_SIPI instead of being turned into HLT (which would need
  // a second, INIT-deliverable wake-up and would break the SIPI launch that
  // follows).  On real hardware an INIT in wait-for-SIPI is held pending; here
  // it is masked at delivery, and this branch is what keeps the park intact if
  // one does arrive.
  //
  // V31 (H-1): this "INIT is a no-op" branch is only true for a CPU that is
  // really in WAIT_FOR_SIPI, and that park is only legal when IA32_VMX_MISC
  // bit 8 is set.  On a CPU without the bit (Wolfdale/Penryn, i.e.
  // VmxMiscWaitForSipiHw == 0) VmxSetupVmcsGuest launches the self-started AP
  // ACTIVE and its stub HLT-parks it, so an INIT is NOT a no-op there: it is
  // the only thing that produces a VM exit for the sender-side SIPI launch
  // (the SIPI itself is masked in non-root and produces no exit on this CPU
  // class).  The old code swallowed that INIT and re-parked the AP in HLT,
  // which is exactly what the 2 -> 3 launch claim below must see: after an S3
  // resume the wake path INITs every AP and waits for each one to come back,
  // so every AP stayed parked and the OS waited forever.  Gate the branch on
  // the hardware capability and let the HLT-parked case fall through to the
  // claim CAS / SipiEmulateAndLaunch path.
  //
  if (Ctx->SipiPark && Ctx->ApState != 3 && gVmxHostBlock.VmxMiscWaitForSipiHw) {
    Ctx->WaitForSipi = TRUE;
    //
    // Keep the park - in an activity state this hardware can actually enter.
    // WAIT_FOR_SIPI (state 3) is only legal when IA32_VMX_MISC bit 8 is set;
    // on Penryn/Wolfdale a state-3 VM entry fails the guest-state consistency
    // check (VM-entry failure, insn-error), exactly as the generic INIT path
    // below documents, and that would hang the AP on the first INIT the OS
    // sends.  The raw hardware capability is the right gate here rather than
    // the VmxMiscWaitForSipiSupported policy switch that the generic path
    // uses: this branch only runs for a CPU a self-start parked, and
    // VmxSetupVmcsGuest only enters that park when the hardware bit is set.
    //
    (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
    VmxClearEntryInterruptInfo (CpuIndex);
    VmxInitLogDefer (CpuIndex, 4, State0, TRUE, Park0, FALSE);
    return ExitActionResume;
  }

  //
  // E1: sender-side SIPI launch.  A SIPI delivered to a CPU in VMX non-root
  // produces no VM exit on this CPU class, so the sender (Msr.c) records the
  // vector and kicks the AP with an INIT instead - an INIT always exits.  The
  // 2 -> 3 compare-exchange is the launch claim: if a SIPI VM exit ever does
  // occur (other VT-x parts), it takes the same transition first and this path
  // must not launch a second time.
  //
  if (InterlockedCompareExchange32 (&Ctx->ApState, 2, 3) == 2) {
    UINT8  Vector = (UINT8)Ctx->ApLastSipiVector;

    Ctx->WaitForSipi = FALSE;
    Ctx->SipiVector  = Vector;
    if (!SipiVectorPageIsLowRam (Vector)) {
      //
      // v52 (audit M-6): never launch the guest at a vector page outside
      // conventional low RAM.  Park the AP and name the vector.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] AP %lu: refusing SIPI vector 0x%02x (page 0x%lx) - "
              "outside conventional low RAM (0x00000-0x9FFFF); AP parked\n",
              (UINT64)CpuIndex, (UINT64)Vector, (UINT64)((UINT64)Vector << 12)));
      Ctx->WaitForSipi = TRUE;
      VmxParkApInHlt (CpuIndex);
      return ExitActionResume;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP %lu: SIPI vector=0x%02x (sender-side) -> launching "
            "through Sipi.c\n", (UINT64)CpuIndex, (UINT64)Vector));
    return SipiEmulateAndLaunch (Vector, CpuIndex);
  }

  //
  // State 3: the AP has already been launched and is running.  A live INIT is
  // a reset, not a no-op: on real hardware it puts the processor back into
  // wait-for-SIPI, and the INIT-SIPI-SIPI sequence that follows starts it
  // again.  Swallowing the INIT here (the pre-v24 behaviour) left the AP
  // running its OLD context while the guest's follow-up SIPI found it ACTIVE
  // and was discarded, so the re-started CPU never came up.  With xAPIC now
  // the default profile the guest's INIT is an MMIO ICR write that this driver
  // never sees on the sender side, so THIS exit is the only place the reset
  // can be modelled.
  //
  // Exception (measured): an INIT received while the AP is still in the
  // WAIT_FOR_SIPI park is architecturally blocked there - it does not leave
  // the state and does not reset the processor (the SIPI is the only event
  // that does).  Bochs latches the masked event and delivers it as the first
  // exit after the SIPI that started the AP, exactly as if it were a live
  // INIT to a running CPU; replaying that as a reset would tear down a CPU
  // the OS has just started.  ApFreshLaunch identifies that single exit.
  //
  if (Ctx->ApState == 3) {
    if (Ctx->ApFreshLaunch) {
      Ctx->ApFreshLaunch = FALSE;
      VmxInitLogDefer (CpuIndex, 1, State0, Wait0, Park0, TRUE);
      return ExitActionResume;
    }
    //
    // Tear the AP down to the post-INIT state and re-park it in a state this
    // hardware can enter, exactly like the generic INIT path below.  ApState
    // goes back to 1 so the guest's follow-up SIPI can claim 1 -> 2 and start
    // the CPU again; WaitForSipi makes HandleSipi take the launch branch.
    //
    {
      UINT32        PrevState;
      //
      // V34 (audit 2.5): publish the pre-launch state BEFORE the state-machine
      // transition, and make the transition a compare-exchange.  The SIPI
      // sender does CAS(ApState 1 -> 2) and the target then reads
      // ApLastSipiVector (which the sender publishes before its CAS); if the
      // 3 -> 1 re-park were a plain store that became visible first, the sender
      // could claim the launch while WaitForSipi/SipiVector still held the old
      // values, and the kick would launch the CPU with a stale (zero) vector -
      // the SIPI is lost and the AP never comes up.  The CAS also makes the
      // re-park harmless if the state moved for any other reason: it fails
      // instead of stomping another CPU's transition.
      //
      Ctx->WaitForSipi = TRUE;
      Ctx->SipiVector  = 0;
      if (gVmxHostBlock.VmxMiscWaitForSipiSupported) {
        (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
      } else {
        VmxParkApInHlt (CpuIndex);
      }
      VmxClearEntryInterruptInfo (CpuIndex);
      MemoryFence ();
      do {
        PrevState = Ctx->ApState;
        if (PrevState != 3) {
          break;
        }
      } while (InterlockedCompareExchange32 (&Ctx->ApState, PrevState, 1) != PrevState);
      if (PrevState != 3) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] AP %lu: INIT re-park lost the 3 -> 1 transition "
                "(state is %u now) - leaving the state machine to its owner\n",
                (UINT64)CpuIndex, (UINT32)PrevState));
      }
      //
      // V40: the evidence line is deferred (see VmxInitLogDefer).  Nothing on
      // this path may block: the OS's SIPI is ~100 us behind this INIT.
      //
      VmxInitLogDefer (CpuIndex, 2, State0, Wait0, Park0, Fresh0);
    }
    return ExitActionResume;
  }

  Ctx->WaitForSipi = TRUE;
  Ctx->SipiVector  = 0;

  //
  // Put the guest into a non-executing activity state until the SIPI
  // arrives.  The architecturally correct state is WAIT_FOR_SIPI
  // (value 3), but that activity state is only legal if
  // IA32_VMX_MISC (MSR 0x485) bit 8 is set.  This is a CAPABILITY:
  // on a part that clears bit 8, VM-entry with
  // GUEST_ACTIVITY_STATE = 3 fails the guest-state consistency check
  // (VM-entry failure, insn-error), which would hang the AP on the
  // first INIT the OS sends.  The comment here used to assert that
  // "Penryn / Wolfdale (Core 2 E8x00) advertises bit 8 = 0"; the
  // audit's reading of a real Wolfdale IA32_VMX_MISC = 0x403C0 has
  // bits 6/7/8 SET, so that per-part claim was wrong (or at least
  // unproven).  See docs/S3_REAL_HARDWARE_UNVALIDATED.md.
  //
  // The cached bit (read once in VmxHostPrepare) is the only source
  // of truth we have here - we do not assume either way.  When the
  // bit is clear we fall back to HLT (activity state 1), which is
  // universally supported on every VMX-capable CPU since Pentium 4
  // (VMX_MISC bit 6).  The AP halts cleanly; the software
  // WaitForSipi flag above still gates HandleSipi, so the real-mode
  // interpreter runs exactly as before when the SIPI arrives.
  //
  if (gVmxHostBlock.VmxMiscWaitForSipiSupported) {
    VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
    VmxClearEntryInterruptInfo (CpuIndex);
  } else {
    //
    // WIN-CRITICAL (#K): the WAIT_FOR_SIPI fallback park.  HLT alone is not a
    // park: RFLAGS.IF and NMI exiting determine whether a stray event resumes
    // the AP at the stale RIP after the HLT.  VmxParkApInHlt clears IF, arms
    // NMI exiting and halts; VmxApParkedInHlt/VmxReparkAp then drop and
    // re-park any event that still arrives.
    //
    VmxParkApInHlt (CpuIndex);
  }
  VmxInitLogDefer (CpuIndex, 3, State0, Wait0, Park0, Fresh0);
  return ExitActionResume;
}

//
// SIPI exit (reason 4).  The SIPI vector is in EXIT_QUALIFICATION
// bits 7:0.  Per the architecture the AP starts at:
//
//   CS  = SIPI_vector << 8     (selector, base = vector << 12 in real mode)
//   RIP = SIPI_vector << 12   (real-mode offset, 4 KiB per vector)
//
// If the CPU was in WAIT-FOR-SIPI (i.e. we had seen an INIT first),
// the SIPI transitions it to ACTIVE.  If it was already ACTIVE, the
// SIPI is treated as a second SIPI in the standard INIT-SIPI-SIPI
// sequence - the OS sends two as a belt-and-braces measure; the
// second one is architecturally a no-op for an AP that is already
// running, so we just resume.
//
STATIC
EXIT_ACTION
HandleSipi (
  VOID
  )
{
  UINTN   CpuIndex;
  UINTN   Qual;
  UINTN   Activity = 0;
  UINT8   Vector;
  UINT32  OldState;
  BOOLEAN ParkedInWaitForSipi;

  if (VmxRead (VMCS_EXIT_QUALIFICATION, &Qual) != EFI_SUCCESS) {
    return ExitActionHalt;
  }
  Vector = (UINT8)(Qual & 0xFF);

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }

  //
  // v37: the SIPI launch reprograms the AP's CR0/CR3/CR4 directly in the VMCS,
  // so it changes translations without a guest CR write for the fetch cache to
  // see.  Flush every CPU (rare, and correctness first).
  //
  VmxFetchCacheFlushAll ();

  //
  // Readiness probe for a self-started CPU (DxeMain.c's gate).  The BSP raised
  // ProbeSipiPending and sent exactly one SIPI; the fact that this CPU is
  // executing HandleSipi means the SIPI really produced the reason-4 exit -
  // which is precisely what the OS's own SIPI will do.  Acknowledge it and put
  // the CPU back into WAIT_FOR_SIPI, leaving its guest state untouched: the
  // probe must leave the park exactly as it found it.
  //
  if (gVmxContext[CpuIndex].ProbeSipiPending != 0) {
    gVmxContext[CpuIndex].ProbeSipiPending = 0;
    //
    // V34 (audit 2.1): the probe is a readiness handshake, not a launch: the
    // CPU goes back into the park, so drop the HLT trap (it must not survive
    // into a later state) but do NOT retire the watch - the OS still has to
    // launch this CPU and the firmware park it is parked in must keep working.
    //
    VmxDisarmApHltWatch (CpuIndex, FALSE);
    //
    // Re-park in the state the CPU was actually launched with.  Writing
    // activity state 3 unconditionally was the same defect as the SipiPark
    // branch of HandleInit (LV1): WAIT_FOR_SIPI is only legal when
    // IA32_VMX_MISC bit 8 is set, and on Penryn/Wolfdale an unconditional
    // state-3 write makes the resume itself a VM-entry failure.  There the
    // CPU was launched ACTIVE (VmxSetupVmcsGuest uses the raw hardware bit),
    // so HLT is the legal "not executing guest code" state to re-park it in.
    //
    if (gVmxHostBlock.VmxMiscWaitForSipiHw) {
      (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
    } else {
      VmxParkApInHlt (CpuIndex);
    }
    VmxClearEntryInterruptInfo (CpuIndex);
    MemoryFence ();
    gVmxContext[CpuIndex].SipiAckCount++;
    MemoryFence ();
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: SIPI probe vec=0x%02x acknowledged - re-parked "
            "in WAIT_FOR_SIPI\n", (UINT64)CpuIndex, (UINT64)Vector));
    return ExitActionResume;
  }

  //
  // The classic INIT-SIPI-SIPI sequence sends two SIPIs.  Only the first one
  // (when the AP is in WAIT_FOR_SIPI) actually starts code execution; the second
  // is a no-op.  The sender-side state machine already claims the launch on the
  // first SIPI (1 -> 2); a state of 3 means the AP has launched (through this
  // path or through the INIT kick), so nothing may run again.
  //
  if (gVmxContext[CpuIndex].ApState == 3) {
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: SIPI vec=0x%02x (already launched - no-op)\n",
            (UINT64)CpuIndex, (UINT64)Vector));
    #endif
    return ExitActionResume;
  }

  //
  // V28: the VMCS activity state is the authoritative record of "is this CPU in
  // wait-for-SIPI".  The software WaitForSipi flag only mirrors the path that
  // parked the CPU, and a CPU that reached the park through a firmware HLT
  // converted by HandleHlt can be seen here (e.g. after its state was inherited
  // across a re-launch) with the flag clear.  Architecturally a SIPI delivered
  // to a processor in wait-for-SIPI starts it, so launch on either signal -
  // otherwise the SIPI is dropped on the floor and the OS's CPU never reports
  // alive (measured: OVMF xAPIC Linux reported "CPU1 failed to report alive
  // state" with the AP sitting in WAIT_FOR_SIPI, reason-4 exits taken, and
  // WaitForSipi clear).
  //
  ParkedInWaitForSipi = FALSE;
  if (VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity) == EFI_SUCCESS) {
    ParkedInWaitForSipi = (BOOLEAN)(Activity == GUEST_ACTIVITY_WAIT_FOR_SIPI);
  }

  if (gVmxContext[CpuIndex].WaitForSipi || ParkedInWaitForSipi) {
    {
      //
      // Bounded, always-visible record of *why* this SIPI started the CPU: the
      // activity state and the software flags are independent evidence, and
      // the launch must be reproducible from the log alone.  DEBUG_ERROR so it
      // survives the shipped print level (WARN is filtered here).
      //
      STATIC UINTN  mSipiLaunchLogs = 0;
      if (mSipiLaunchLogs < 4) {
        mSipiLaunchLogs++;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] CPU%lu: SIPI vec=0x%02x -> launch (activity=%lu "
                "waitSipi=%u apState=%lu sipiPark=%u)\n",
                (UINT64)CpuIndex, (UINT64)Vector, (UINT64)Activity,
                (UINT32)(gVmxContext[CpuIndex].WaitForSipi ? 1 : 0),
                (UINT64)gVmxContext[CpuIndex].ApState,
                (UINT32)(gVmxContext[CpuIndex].SipiPark ? 1 : 0)));
      }
    }
    do {
      OldState = gVmxContext[CpuIndex].ApState;
    } while (InterlockedCompareExchange32 (&gVmxContext[CpuIndex].ApState,
                                          OldState, 3) != OldState);
    gVmxContext[CpuIndex].WaitForSipi = FALSE;
    gVmxContext[CpuIndex].SipiVector  = Vector;
    //
    // The CPU is leaving the WAIT_FOR_SIPI park: from here on it is an
    // ordinary running AP whose trampoline has been launched, so the sender
    // side must stop treating it as "parked, start with a SIPI".
    //
    gVmxContext[CpuIndex].SipiPark = FALSE;
    //
    // V34 (audit 2.1): the SIPI just started this CPU at the guest's
    // trampoline - the OS owns it from here on.  Retract the firmware HLT-park
    // watch (and the HLT exiting bit that makes an IF=0 HLT a WAIT_FOR_SIPI
    // park) before any guest code executes, or the OS's own `cli; hlt` on this
    // AP silently parks it and the CPU disappears.  SipiEmulateAndLaunch does
    // the same at its success points; this call covers the state publication
    // above and keeps the invariant true even if the launch path changes.
    //
    VmxDisarmApHltWatch (CpuIndex, TRUE);
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO, "[Sse42Hv] AP %lu: SIPI vector=0x%x parkSlot=0x%lx\n",
            (UINT64)CpuIndex, (UINT64)Vector,
            (UINT64)gVmxContext[CpuIndex].ParkSlotAddr));
    #endif

    //
    // The AP is in WAIT-FOR-SIPI and the SIPI transitions it to ACTIVE
    // at the SIPI vector in REAL MODE (CS.selector = vector << 8,
    // CS.base = vector << 12, IP = 0).  Without Unrestricted Guest
    // (which Wolfdale lacks), VMX cannot VM-entry a real-mode guest
    // - the VMCS guest-state checks fail on CR0.PE = 0.
    //
    // So instead of setting CR0.PE = 0 in the guest VMCS and trying
    // to VMRESUME (which would fail with "invalid guest state"), we
    // emulate the real-mode SIPI blob in software using the 16-bit
    // interpreter in Sipi.c.  The interpreter runs the trampoline's
    // LGDT / mov cr0 / jmp far sequence until the AP transitions to
    // protected mode, then loads the resulting protected-mode state
    // into the VMCS and VMRESUMEs.
    //
    // IMPORTANT: Windows kernels can issue INIT-SIPI-SIPI themselves
    // during KeStartAllProcessors, regardless of how UEFI MP Services
    // initially brought the processors online.  This path is therefore
    // a critical SMP boot path, not merely a firmware fallback.  The
    // software interpreter and VMCS transition must match the actual
    // guest trampoline before multicore Windows boot can be considered
    // supported (see Docs/REPAIR_STATUS_v0.26.0.md).
    //
    if (!SipiVectorPageIsLowRam (Vector)) {
      //
      // v52 (audit M-6): refuse a vector page outside conventional low RAM.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: refusing SIPI vector 0x%02x (page 0x%lx) - "
              "outside conventional low RAM (0x00000-0x9FFFF); AP parked\n",
              (UINT64)CpuIndex, (UINT64)Vector, (UINT64)((UINT64)Vector << 12)));
      gVmxContext[CpuIndex].WaitForSipi = TRUE;
      VmxParkApInHlt (CpuIndex);
      return ExitActionResume;
    }
    return SipiEmulateAndLaunch (Vector, CpuIndex);
  } else {
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: SIPI vec=0x%02x (already active - no-op)\n",
            CpuIndex, Vector));
    #endif
  }

  return ExitActionResume;
}

//
// CPUID exit.  Hand off to Cpuid.c, which issues the real CPUID on the
// host and patches the bits the guest must not see.  On success we
// write back the new RIP and resume.
//
STATIC
EXIT_ACTION
HandleCpuid (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // Diagnostics: when a guest dies shortly after a CPUID exit, the leaf it was
  // reading is the first thing worth knowing - a leaf we emulate incorrectly
  // (address sizes, feature bits, topology) becomes a bad pointer far from here.
  // Verbose-gated, so it costs nothing in a normal run.
  //
#if SSE42HV_TRACE_EXITS
  if (DebugPrintLevelEnabled (DEBUG_VERBOSE)) {
    DEBUG ((DEBUG_VERBOSE,
            "[Sse42Hv] CPUID leaf=0x%x sub=0x%x rip=0x%lx\n",
            (UINT32)gGuestCurrent->Rax, (UINT32)gGuestCurrent->Rcx,
            (UINT64)gGuestCurrent->OrigRip));
  }
#endif

  Status = CpuidHandle ();
  if (Status == EFI_SUCCESS) {
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] CPUID emulation failed (%r) at rip=0x%lx - injecting #UD "
          "with RIP unadvanced (the instruction did not retire)\n",
          Status, (UINT64)gGuestCurrent->OrigRip));

  //
  // v49 (audit 3.1): do NOT advance RIP here.  CPUID's only architectural
  // effect is EAX/EBX/ECX/EDX; resuming after adding the exit instruction
  // length makes an emulation failure indistinguishable from success, so the
  // guest consumes a partially-written register set and resumes at a
  // mid-instruction address when the exit length was wrong.  A fault that
  // leaves RIP on the CPUID is recoverable and honest; skipping the
  // instruction is not.  #UD is the conventional "this hypervisor cannot
  // execute the instruction" answer (CPUID itself never #UDs), and the guest's
  // #UD handler is the only entity that can decide to continue.
  //
  // PcdSse42HvHaltOnUnhandledExit is deliberately NOT consulted: it exists
  // for unmodelled exits, and CPUID *is* modelled - the emulation merely
  // failed, which must never be converted into a silent skip.
  //
  VmxSetReinjectRf ();
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          (VECTOR_UD & 0xFF));
  return ExitActionResume;
}

//
// XSETBV exit (reason 55).  Occurs on hosts that actually have XSAVE
// hardware, where the guest's XSETBV traps directly to VMX root
// rather than #UD-ing.  We delegate to the same XSAVE-emulator logic
// the #UD path uses, so the guest's view of XCR0 stays consistent
// regardless of host hardware.
//
STATIC
EXIT_ACTION
HandleXsetbv (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = XsaveHandleXsetbvExit ();
  if (Status == EFI_SUCCESS) {
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] XSETBV rejected (%r) at rip=0x%lx - injecting #GP(0) with "
          "RIP unadvanced, XCR0 unchanged\n",
          Status, (UINT64)gGuestCurrent->OrigRip));

  //
  // v49 (audit 3.2): the SDM requires XSETBV with an unsupported XCR0 value
  // (or selector, or at CPL != 0) to raise #GP(0) with the instruction
  // UNRETIRED and XCR0 unchanged.  XsaveXsetbvCore validates the whole value
  // before it stores mGuestXcr0, so there is nothing to roll back.  This is
  // the same shape as the WRMSR canonicality path (VmxInjectGuestGp0); the old
  // code advanced RIP by the exit instruction length, which told the guest
  // the state component had been enabled when it never was.  XSETBV is a
  // modelled instruction, so the halt-on-unhandled PCD must not turn a
  // guest-visible #GP into a machine halt.
  //
  return VmxInjectGuestGp0 ();
}

//
// v49 (audit 3.1/3.2): boot-KAT entry points for the two failure paths.  They
// call the real handlers (not a copy of their logic) with VMX off; VMCS writes
// fail harmlessly and VmxWriteEntryInterrupt still records the armed event, so
// the KAT can pin both invariants that matter: guest RIP is unchanged and the
// correct exception is armed.  Called only from EmulatorKAT.c.
//
EXIT_ACTION
EFIAPI
VmxTestHandleCpuid (
  VOID
  )
{
  return HandleCpuid ();
}

EXIT_ACTION
EFIAPI
VmxTestHandleXsetbv (
  VOID
  )
{
  return HandleXsetbv ();
}

UINT32
EFIAPI
VmxTestLastEntryInterruptInfo (
  VOID
  )
{
  UINTN  Cpu = VmxGetCurrentCpuIndex ();

  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = 0;
  }
  return mLastEntryIntrInfo[Cpu];
}

//
// Decode the recorded event for the boot KAT.  Keeps the VM-entry field layout
// (valid bit, type at 10:8, vector at 7:0, error-code-valid at 11) in the file
// that owns it, so the KAT asserts semantics rather than raw bit positions.
//
BOOLEAN
EFIAPI
VmxTestEntryInfoMatches (
  IN  UINT8    Vector,
  IN  BOOLEAN  HasErrorCode
  )
{
  UINT32  Info = VmxTestLastEntryInterruptInfo ();

  return (BOOLEAN)(((Info & VM_EXIT_INTR_VALID) != 0) &&
                   ((Info & VM_ENTRY_INTR_TYPE_MASK) ==
                    VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION) &&
                   ((Info & 0xFF) == (UINT32)Vector) &&
                   (((Info & VM_ENTRY_INTR_ERROR_CODE_VALID) != 0) == HasErrorCode));
}

//
// CR-access exit (reason 28).  We trap only CR4 writes that touch
// CR4.OSXSAVE - the one bit marked host-owned in the CR4 guest/host mask
// (the host has no XSAVE, so a root-mode CR4 with it set would #GP).  The
// guest-visible CR4 is the read shadow: a guest `mov cr4` update its
// guest-owned bits there, and CPUID.01H:ECX[27] (OSXSAVE) is derived from
// that same shadow, so "set it, read it back, CPUID agrees" holds.  The real
// VMCS_GUEST_CR4 below never receives the bit.
//
// Exit-qualification format for control-register accesses
//
// ===========================================================================
// BSP real-mode thunk emulation (PcdSse42HvVm86RealModeThunks)
// ===========================================================================
//
// CloverEFI's BiosVideo.efi / BiosBlockIO.efi still make real-mode BIOS calls
// while they are UEFI applications: they clear CR0.PE, far-jump into a 16-bit
// stub, run INT 10h / INT 13h, then set PE=1 again.  On a CPU without
// Unrestricted Guest a VMX guest may not run with PE=0 (CR0_FIXED0 forces PE
// and PG), which is why the driver used to defer VMXON to ExitBootServices -
// and why an unconsumed ExitBootServices notification left the OS on bare
// metal.
//
// VM86 provides the same 16-bit environment legally: PE=1 + PG=1 (fixed bits
// satisfied), LMA=0, RFLAGS.VM=1, flat 16-bit DPL-3 segments.  The 20-bit VM86
// addresses map 1:1 through the identity PDPT, so the stub sees exactly the
// memory it expects.  CR4.VME lets hardware walk the V86 IVT for `int n` and
// virtualise cli/sti via VIF, so the BIOS entry/iret path is not emulated.
//
// The long-mode guest state is snapshotted on the way in and restored when the
// stub sets PE=1 again (VmxLeaveVm86RealMode).
//
// VMCS access-rights encoding for the six segments while in VM86 is the
// architectural 0xF3 (P=1 DPL=3 S=1 type=3), exactly as SipiSetupVm86Guest
// uses for the AP path.
//

//
// Nested protected mode inside a firmware thunk: the POST/latch helper is used
// by VmxEnterVm86RealMode below and defined with the rest of the nested-PM code
// further down.
//
STATIC
VOID
VmxThunkPostOnce (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT8             Bit,
  IN UINT8             PostCode
  );

typedef struct {
  UINT32  SelField;
  UINT32  BaseField;
  UINT32  LimitField;
  UINT32  ArField;
  UINT32  *SavedSel;
  UINT64  *SavedBase;
  UINT32  *SavedLimit;
  UINT32  *SavedAr;
} VM86_SEG_DESC;

STATIC
VOID
VmxSnapshotLongMode (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINTN             Sel, Ar, Limit;
  UINTN             Base;

  (VOID)VmxRead (VMCS_GUEST_CR0, &Ctx->Vm86SavedCr0);
  (VOID)VmxRead (VMCS_GUEST_CR4, &Ctx->Vm86SavedCr4);
  (VOID)VmxRead (VMCS_GUEST_CR3, &Ctx->Vm86SavedCr3);
  //
  // The guest-visible (read-shadow) CR0/CR4, for the LEAVE path.  With the
  // PG=0 illusion armed the real fields above carry bits VM entry requires
  // (PE|PG forced, PAE) and, for CR4, OSXSAVE is host-owned so the real field
  // can never carry the guest's write.  The real values must be restored to
  // the VMCS fields - that is what keeps the illusion/VM entry legal - but the
  // READ SHADOWS must be restored from what the guest itself could see, or a
  // 64-bit guest that used OSXSAVE would resume with the bit apparently
  // cleared, and a shadow-paging guest would be told PG=1 after writing PG=0.
  //
  Ctx->Vm86SavedGuestCr0 = Ctx->Vm86SavedCr0;
  Ctx->Vm86SavedGuestCr4 = Ctx->Vm86SavedCr4;
  (VOID)VmxRead (VMCS_CR0_READ_SHADOW, &Ctx->Vm86SavedGuestCr0);
  (VOID)VmxRead (VMCS_CR4_READ_SHADOW, &Ctx->Vm86SavedGuestCr4);
  (VOID)VmxRead (VMCS_GUEST_RIP, &Ctx->Vm86SavedRip);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Ctx->Vm86SavedRsp);
  (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Ctx->Vm86SavedRflags);
  (VOID)VmxRead (VMCS_CTRL_ENTRY, &Ctx->Vm86SavedEntryCtls);
  //
  // Save the guest's *shadow* EFER, not the live MSR: in VMX root the MSR holds
  // the host's value, while the shadow is what VmxPrepareGuestEntryMode uses to
  // program the IA-32e entry control.  A VM86 guest must enter with EFER.LMA=0,
  // so LME/LMA are cleared here and restored in VmxLeaveVm86RealMode.
  //
  Ctx->Vm86SavedEfer = Ctx->GuestEfer;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_GDTR_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_GDTR_LIMIT, &Limit);
  Ctx->Vm86SavedGdtrBase = Base; Ctx->Vm86SavedGdtrLimit = Limit;
  Base = 0; Limit = 0;
  (VOID)VmxRead (VMCS_GUEST_IDTR_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_IDTR_LIMIT, &Limit);
  Ctx->Vm86SavedIdtrBase = Base; Ctx->Vm86SavedIdtrLimit = Limit;
  //
  // N8: seed the deferred descriptor-table shadow from the real, pre-thunk
  // GDTR/IDTR.  SGDT/SIDT executed in VM86 report this shadow (the hardware
  // tables are pinned to the IVT there), so without seeding a thunk that
  // queries the tables *before* its own LGDT/LIDT was answered with the
  // previous thunk's values - the shadow was only ever written by LGDT/LIDT.
  //
  Ctx->Vm86ShadowGdtrBase  = Ctx->Vm86SavedGdtrBase;
  Ctx->Vm86ShadowGdtrLimit = Ctx->Vm86SavedGdtrLimit;
  Ctx->Vm86ShadowIdtrBase  = Ctx->Vm86SavedIdtrBase;
  Ctx->Vm86ShadowIdtrLimit = Ctx->Vm86SavedIdtrLimit;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_TR_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_TR_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_TR_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_TR_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedTrSel = Sel; Ctx->Vm86SavedTrBase = Base;
  Ctx->Vm86SavedTrLimit = Limit; Ctx->Vm86SavedTrAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_CS_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_CS_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedCsSel = Sel; Ctx->Vm86SavedCsBase = Base;
  Ctx->Vm86SavedCsLimit = Limit; Ctx->Vm86SavedCsAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_SS_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_SS_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_SS_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_SS_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedSsSel = Sel; Ctx->Vm86SavedSsBase = Base;
  Ctx->Vm86SavedSsLimit = Limit; Ctx->Vm86SavedSsAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_DS_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_DS_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_DS_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_DS_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedDsSel = Sel; Ctx->Vm86SavedDsBase = Base;
  Ctx->Vm86SavedDsLimit = Limit; Ctx->Vm86SavedDsAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_ES_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_ES_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_ES_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_ES_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedEsSel = Sel; Ctx->Vm86SavedEsBase = Base;
  Ctx->Vm86SavedEsLimit = Limit; Ctx->Vm86SavedEsAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_FS_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_FS_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_FS_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_FS_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedFsSel = Sel; Ctx->Vm86SavedFsBase = Base;
  Ctx->Vm86SavedFsLimit = Limit; Ctx->Vm86SavedFsAr = Ar;

  Sel = 0; Base = 0; Limit = 0; Ar = 0;
  (VOID)VmxRead (VMCS_GUEST_GS_SELECTOR, &Sel);
  (VOID)VmxRead (VMCS_GUEST_GS_BASE, &Base);
  (VOID)VmxRead (VMCS_GUEST_GS_LIMIT, &Limit);
  (VOID)VmxRead (VMCS_GUEST_GS_ACCESS_RIGHTS, &Ar);
  Ctx->Vm86SavedGsSel = Sel; Ctx->Vm86SavedGsBase = Base;
  Ctx->Vm86SavedGsLimit = Limit; Ctx->Vm86SavedGsAr = Ar;
}

STATIC
EFI_STATUS
VmxWriteVm86Tr (
  IN UINTN  Selector
  )
{
  //
  // TR for a VM86 guest.  VM86 code cannot use a TSS, but two things do look
  // at it:
  //   * VM entry validates it (present, busy TSS, sane limit), so inheriting
  //     whatever the firmware left is a VM-entry failure waiting to happen;
  //   * with CR4.VME the CPU walks the VME interrupt redirection bitmap, which
  //     lives in this TSS: 32 bytes at (I/O map base - 32), where the I/O map
  //     base is the word at TR.base + 102.  Point TR at the hypervisor's own
  //     zero-filled 64-bit TSS (IomapBase = 0x68, limit 0x67): the bitmap then
  //     occupies TSS+0x48..0x67 - inside the limit - and is all zeroes, i.e.
  //     "redirect every vector through the V86 IVT", which is exactly what the
  //     real-mode stub needs.  Base 0 would make those bytes the IVT's INT 19h
  //     segment and the byte it happens to select, so the redirection would
  //     depend on unrelated low memory.
  //
  // AR 0x8B = present, DPL 0, system, 32-bit busy TSS (type 0xB); limit 0x67
  // is sizeof(VMX_TSS_64)-1 and, as it happens, exactly the 103 the VME
  // redirection fetch requires.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_TR_SELECTOR, Selector & 0xFFF8)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_BASE,
                           (UINTN)VmxHostTssForCpu (VmxExitCpuIndex (), TRUE))) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_LIMIT, 0x67)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_ACCESS_RIGHTS, 0x8B))) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
VmxWriteSeg16 (
  IN UINT32  SelField,
  IN UINT32  BaseField,
  IN UINT32  LimitField,
  IN UINT32  ArField,
  IN UINT32  Sel,
  IN UINT64  Base,
  IN UINT32  Ar
  )
{
  if (EFI_ERROR (VmxWrite (SelField, Sel)) ||
      EFI_ERROR (VmxWrite (BaseField, Base)) ||
      EFI_ERROR (VmxWrite (LimitField, 0xFFFF)) ||
      EFI_ERROR (VmxWrite (ArField, Ar))) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

/**
  Switch the current CPU into VM86 mode for a real-mode thunk.

  Called when the guest writes CR0 with PE cleared.  The guest's own long-mode
  state is snapshotted first; VmxLeaveVm86RealMode() restores it.

  @retval EFI_SUCCESS  the guest now runs in VM86 at its current CS:IP.
**/
STATIC
EFI_STATUS
VmxEnterVm86RealMode (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            Cr0Fixed0 = AsmReadMsr64 (0x486);
  UINT64            Cr0Fixed1 = AsmReadMsr64 (0x487);
  UINT64            Cr4Fixed0 = AsmReadMsr64 (0x488);
  UINT64            Cr4Fixed1 = AsmReadMsr64 (0x489);
  UINT64            GuestCr0;
  UINT64            GuestCr4;
  UINTN             EntryCtls = 0;
  UINT64            PdptPhys = 0;
  UINT32            Vm86Ar = 0x0000F3;
  UINTN             Bitmap = 0;

  //
  // The first thing this function does is take &gVmxContext[CpuIndex] and hand
  // it to VmxSnapshotLongMode(), which fills ~40 fields through it.  The one
  // caller checks the index, but the guard lives here too: this is the widest
  // per-CPU write reachable from a guest-controlled exit, and a sentinel index
  // would run off the end of gVmxContext[] instead of failing.
  //
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  Ctx = &gVmxContext[CpuIndex];

  //
  // A new VM86 thunk starts with a fresh HLT no-op streak.  A leftover count
  // from a previous thunk would make the storm report fire early (or never, if
  // the counter was above the summary period).
  //
  Ctx->Vm86HltNoopCount = 0;

  //
  // v37: entering VM86 reprograms CR0/CR3/CR4 directly and changes the paging
  // mode, which is a TLB invalidation the guest never announced as a CR write.
  // Drop every CPU's fetch translations (mode transitions are rare).
  //
  VmxFetchCacheFlushAll ();

  VmxSnapshotLongMode (CpuIndex);

  GuestCr0 = (Ctx->Vm86SavedCr0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(CR0_CD | CR0_NW));
  //
  GuestCr4 = (Ctx->Vm86SavedCr4 | Cr4Fixed0 | BIT5 | BIT0) & Cr4Fixed1;  // PAE|VME

  //
  // IA-32e guest must be OFF: RFLAGS.VM and the long-mode entry control cannot
  // coexist.  With IA-32e off the CPU reads CR3 as a 4-entry PDPT, so point it
  // at the 32-bit identity PDPT rather than the PML4.
  //
  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY, (UINT32)EntryCtls & ~VM_ENTRY_LONG_MODE);
  }
  if (gVmxHostBlock.Pdpt32Phys != 0) {
    PdptPhys = gVmxHostBlock.Pdpt32Phys;
  } else if (gVmxHostBlock.Pml4Phys != 0) {
    //
    // Driver-owned identity PML4 (arena).  DIAG assert: this must never be a
    // guest-supplied address.
    //
    VMX_HOST_OWNED_ASSERT (gVmxHostBlock.Pml4Phys, SIZE_4KB);
    PdptPhys = *(volatile UINT64 *)(UINTN)gVmxHostBlock.Pml4Phys & ~(UINT64)0xFFF;
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, GuestCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR4, GuestCr4)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR3, (UINTN)PdptPhys)) ||
      //
      // Read shadows: what the guest itself can see while it runs in VM86.
      // It wrote PE=0, so that is what a `mov r, cr0` must return; the forced
      // PE|PG in GuestCr0 exist only to keep VM entry legal.  CR4 is the
      // guest's own view, which is where a virtual OSXSAVE lives (the real
      // CR4 cannot carry it on this host).
      //
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, Ctx->Vm86SavedGuestCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_CR4_READ_SHADOW, Ctx->Vm86SavedGuestCr4))) {
    return EFI_DEVICE_ERROR;
  }
  //
  // Verify that CR4.VME actually survived the CR4_FIXED1 mask - "| BIT0 then
  // & Fixed1" hides the loss completely.  The consequence is not cosmetic:
  // with VME the CPU vectors a VM86 `INT n` through the V86 IVT itself, but
  // without it every INT n is a #GP, which the #GP handler used to "skip",
  // silently dropping the BIOS call and its stack frame.  Read CR4 back from
  // the VMCS (that is what the CPU will run with) and record the answer for
  // the #GP handler, which then emulates the vectoring.
  //
  {
    UINTN  Cr4Back = 0;

    if (!EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Cr4Back)) && (Cr4Back & BIT0) != 0) {
      Ctx->Vm86Vme = TRUE;
    } else {
      Ctx->Vm86Vme = FALSE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] thunk: CR4.VME lost in the CR4_FIXED1 mask "
              "(requested 0x%lx, CR4 0x%lx, Fixed0 0x%lx, Fixed1 0x%lx) - "
              "every VM86 INT n will #GP; using the software INT fallback\n",
              GuestCr4, (UINT64)Cr4Back, Cr4Fixed0, Cr4Fixed1));
    }
  }

  //
  // TR: program it rather than inheriting whatever the firmware/handler left.
  // See VmxWriteVm86Tr for the values and why they matter to VME.
  //
  if (EFI_ERROR (VmxWriteVm86Tr ((UINTN)gVmxHostBlock.GuestTrSelector))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // Flat 16-bit DPL-3 segments covering the low 64 KiB-addressable space: with
  // VM86 the 20-bit linear address is segment_base + offset, and our identity
  // tables map it 1:1, so the stub reaches the IVT/BDA/video memory unchanged.
  //
  // CS needs its real-mode segment value, not 0: in VM86 the linear address is
  // selector<<4 + IP, and the thunk's code lives at selector 0x9800 (the guest
  // was running it through a 16-bit compatibility-mode descriptor with base
  // 0x98000 and IP 0xCE).  The other segments legitimately start at 0 - real
  // mode code loads DS/ES itself, and SS=0 puts the low-16-bit stack in low
  // memory where the thunk expects it.
  //
  // VM-entry also checks the descriptor-table registers.  In VM86 the GDTR and
  // IDTR must cover the 1 MiB real-mode address space (base 0, limit 0xFFFF);
  // inheriting the long-mode tables (this firmware's GDT limit is 0x1F) is an
  // invalid guest state and the entry fails before executing a single byte.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0xFFFF)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_LIMIT, 0xFFFF))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // A VM86 guest-state check (SDM Vol. 3C 26.3.1.1, and Bochs's
  // VMenterLoadCheckGuestState) requires each segment's base to equal
  // selector << 4 - the CPU does not derive it from the selector the way real
  // mode does.  CS therefore needs both the real-mode selector and the base it
  // implies; the other segments sit at selector 0 / base 0, which is
  // self-consistent (and real-mode code loads them itself).
  //
  {
    UINT32  CsSel = (UINT32)((Ctx->Vm86SavedCsBase >> 4) & 0xFFFF);

    if (EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_CS_SELECTOR, VMCS_GUEST_CS_BASE,
                                  VMCS_GUEST_CS_LIMIT, VMCS_GUEST_CS_ACCESS_RIGHTS,
                                  CsSel, (UINT64)(CsSel << 4), Vm86Ar))) {
      return EFI_DEVICE_ERROR;
    }
  }
  if (EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_SS_SELECTOR, VMCS_GUEST_SS_BASE,
                                VMCS_GUEST_SS_LIMIT, VMCS_GUEST_SS_ACCESS_RIGHTS,
                                0, 0, Vm86Ar)) ||
      EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_DS_SELECTOR, VMCS_GUEST_DS_BASE,
                                VMCS_GUEST_DS_LIMIT, VMCS_GUEST_DS_ACCESS_RIGHTS,
                                0, 0, Vm86Ar)) ||
      EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_ES_SELECTOR, VMCS_GUEST_ES_BASE,
                                VMCS_GUEST_ES_LIMIT, VMCS_GUEST_ES_ACCESS_RIGHTS,
                                0, 0, Vm86Ar)) ||
      EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_FS_SELECTOR, VMCS_GUEST_FS_BASE,
                                VMCS_GUEST_FS_LIMIT, VMCS_GUEST_FS_ACCESS_RIGHTS,
                                0, 0, Vm86Ar)) ||
      EFI_ERROR (VmxWriteSeg16 (VMCS_GUEST_GS_SELECTOR, VMCS_GUEST_GS_BASE,
                                VMCS_GUEST_GS_LIMIT, VMCS_GUEST_GS_ACCESS_RIGHTS,
                                0, 0, Vm86Ar))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // RFLAGS.VM=1, RF=1 (we are past the `mov cr0`, not retrying it).  RIP is the
  // guest's own next instruction, so its far jump decodes as a real-mode CS:IP.
  // The 16-bit architecture has no upper RSP, so keep the low 16 bits.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS, 0x20002)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RSP, Ctx->Vm86SavedRsp & 0xFFFE)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // #GP interception is per-VMCS: enable it only while this CPU is in VM86.
  //
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap | EXCEPTION_BITMAP_GP));
  }

  //
  // Advance past the `mov cr0` we just emulated so the guest's far jump is the
  // first instruction executed in VM86.
  //
  {
    UINTN   ExitInsnLen = 0;
    UINT64  Vm86Rip     = Ctx->Vm86SavedRip;
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &ExitInsnLen) == EFI_SUCCESS &&
        ExitInsnLen != 0 && ExitInsnLen <= 15) {
      Vm86Rip += ExitInsnLen;
    }
    (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)Vm86Rip);
  }

  //
  // The thunk runs as a legacy VM86 guest: EFER.LMA must be 0, both for the
  // VM86 guest-state checks and because VM-entry's "IA-32e mode guest" control
  // is derived from the shadow by VmxPrepareGuestEntryMode.  Without this the
  // dispatcher's resume tail re-armed IA-32e and every entry failed with
  // InvalidGuestState (basic=33) before the stub executed a single instruction.
  //
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));   // clear LME|LMA

  Ctx->GuestVm86Mode = TRUE;
  //
  // Nested-PM bookkeeping (PcdSse42HvThunkNestedPm).  A new thunk starts in
  // VM86 with the caller's PG=0 illusion exactly as the caller left it, and the
  // WHOLE thunk - VM86 and every protected-mode excursion inside it - must hand
  // it back unchanged.  The snapshot itself (Vm86Saved*) is taken above and is
  // not touched by any of the nested transitions.
  //
  Ctx->ThunkGuest             = TRUE;
  Ctx->ThunkPm                = FALSE;
  Ctx->ThunkSavedShadowPaging = Ctx->ShadowPaging;
  Ctx->ThunkSavedShadowCr3    = Ctx->ShadowCr3;
  Ctx->ThunkVm86EntryRip      = Ctx->Vm86SavedRip;
  Ctx->ThunkVm86Entries++;
  VmxThunkPostOnce (Ctx, BIT0, 0xD0);
  if ((Ctx->ThunkVm86Entries <= 8) || ((Ctx->ThunkVm86Entries % 1024) == 0)) {
    UINTN   EntryCsAr = 0;
    UINTN   EntryCsLim = 0;

    (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &EntryCsAr);
    (VOID)VmxRead (VMCS_GUEST_CS_LIMIT, &EntryCsLim);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] thunk: ENTER VM86 #%lu at %04x:%04x cs.ar=0x%lx "
            "cs.lim=0x%lx cs.base=0x%lx cr0.real=0x%lx cr0.view=0x%lx "
            "shadowPaging=%u cr3=0x%lx efer=0x%lx - nested PM %a\n",
            (UINT64)Ctx->ThunkVm86Entries,
            (UINT32)((Ctx->Vm86SavedCsBase >> 4) & 0xFFFF),
            (UINT32)(Ctx->Vm86SavedRip & 0xFFFF),
            (UINT64)EntryCsAr, (UINT64)EntryCsLim, Ctx->Vm86SavedCsBase,
            Ctx->Vm86SavedCr0, Ctx->Vm86SavedGuestCr0,
            (UINT32)(Ctx->ShadowPaging ? 1 : 0), Ctx->Vm86SavedCr3,
            Ctx->Vm86SavedEfer,
            FeaturePcdGet (PcdSse42HvThunkNestedPm) ? "enabled" : "disabled"));
  }
  //
  // DEBUG_INFO, not WARN: PcdDebugPrintErrorLevel is ERROR|INFO, so a WARN
  // here never reaches the log - which is how the CR4.VME loss below stayed
  // invisible for three batches.  Two lines per thunk is affordable.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] thunk: CR0.PE=0 -> VM86 entry (rip=0x%lx rsp=0x%lx "
          "CR0=0x%lx CR4=0x%lx CR3=0x%lx VM86Vme=%u TR=0x%lx)\n",
          Ctx->Vm86SavedRip, Ctx->Vm86SavedRsp & 0xFFFE,
          GuestCr0, GuestCr4, (UINT64)PdptPhys,
          (UINT32)(Ctx->Vm86Vme ? 1 : 0), (UINT64)gVmxHostBlock.GuestTrSelector));
  return EFI_SUCCESS;
}

/**
  Undo VmxEnterVm86RealMode: restore the long-mode guest state when a thunk
  sets CR0.PE=1 again.
**/
STATIC
VOID
VmxLeaveVm86RealMode (
  IN UINTN   CpuIndex,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINTN             Bitmap = 0;
  UINT64            GuestCr0View;
  UINT64            GuestCr4View;

  //
  // Leaving VM86 ends the thunk: no HLT no-op streak survives into long mode
  // (the next thunk's VmxEnterVm86RealMode resets it again).
  //
  Ctx->Vm86HltNoopCount = 0;

  //
  // v37: leaving VM86 restores the long-mode CR0/CR3/CR4 directly in the VMCS,
  // a paging-mode change the fetch cache cannot see as a guest CR write.  Drop
  // every CPU's translations before the restore (rare mode transition).
  //
  VmxFetchCacheFlushAll ();

  //
  // The guest wrote CR0 as part of leaving VM86 (PE=1).  That value - not the
  // pre-thunk snapshot - is what a `mov r, cr0` has to return afterwards; the
  // snapshot's CR0 is the REAL one, which carries the PE|PG the PG=0 illusion
  // forces.  CD/NW are guest-owned but host-preserved across the thunk, so
  // merge them exactly the way HandleCrAccess does.  CR4 comes from the
  // guest's own view captured at entry, which is the only place a virtual
  // OSXSAVE can live (the real CR4 never carries it on this host).
  //
  GuestCr0View = (Ctx->Vm86SavedGuestCr0 & (UINT64)(CR0_CD | CR0_NW)) |
                 (RequestedCr0 & ~(UINT64)(CR0_CD | CR0_NW));
  GuestCr4View = Ctx->Vm86SavedGuestCr4;

  (VOID)VmxWrite (VMCS_GUEST_CS_SELECTOR, Ctx->Vm86SavedCsSel);
  (VOID)VmxWrite (VMCS_GUEST_CS_BASE, Ctx->Vm86SavedCsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, Ctx->Vm86SavedCsLimit);
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, Ctx->Vm86SavedCsAr);
  (VOID)VmxWrite (VMCS_GUEST_SS_SELECTOR, Ctx->Vm86SavedSsSel);
  (VOID)VmxWrite (VMCS_GUEST_SS_BASE, Ctx->Vm86SavedSsBase);
  (VOID)VmxWrite (VMCS_GUEST_SS_LIMIT, Ctx->Vm86SavedSsLimit);
  (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, Ctx->Vm86SavedSsAr);
  (VOID)VmxWrite (VMCS_GUEST_DS_SELECTOR, Ctx->Vm86SavedDsSel);
  (VOID)VmxWrite (VMCS_GUEST_DS_BASE, Ctx->Vm86SavedDsBase);
  (VOID)VmxWrite (VMCS_GUEST_DS_LIMIT, Ctx->Vm86SavedDsLimit);
  (VOID)VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, Ctx->Vm86SavedDsAr);
  (VOID)VmxWrite (VMCS_GUEST_ES_SELECTOR, Ctx->Vm86SavedEsSel);
  (VOID)VmxWrite (VMCS_GUEST_ES_BASE, Ctx->Vm86SavedEsBase);
  (VOID)VmxWrite (VMCS_GUEST_ES_LIMIT, Ctx->Vm86SavedEsLimit);
  (VOID)VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, Ctx->Vm86SavedEsAr);
  (VOID)VmxWrite (VMCS_GUEST_FS_SELECTOR, Ctx->Vm86SavedFsSel);
  (VOID)VmxWrite (VMCS_GUEST_FS_BASE, Ctx->Vm86SavedFsBase);
  (VOID)VmxWrite (VMCS_GUEST_FS_LIMIT, Ctx->Vm86SavedFsLimit);
  (VOID)VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, Ctx->Vm86SavedFsAr);
  (VOID)VmxWrite (VMCS_GUEST_GS_SELECTOR, Ctx->Vm86SavedGsSel);
  (VOID)VmxWrite (VMCS_GUEST_GS_BASE, Ctx->Vm86SavedGsBase);
  (VOID)VmxWrite (VMCS_GUEST_GS_LIMIT, Ctx->Vm86SavedGsLimit);
  (VOID)VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, Ctx->Vm86SavedGsAr);
  //
  // TR was reprogrammed for VM86 (see VmxWriteVm86Tr); put the long-mode
  // values back so the guest's own TR is exactly what it was.
  //
  (VOID)VmxWrite (VMCS_GUEST_TR_SELECTOR, Ctx->Vm86SavedTrSel);
  (VOID)VmxWrite (VMCS_GUEST_TR_BASE, (UINTN)Ctx->Vm86SavedTrBase);
  (VOID)VmxWrite (VMCS_GUEST_TR_LIMIT, Ctx->Vm86SavedTrLimit);
  (VOID)VmxWrite (VMCS_GUEST_TR_ACCESS_RIGHTS, Ctx->Vm86SavedTrAr);
  //
  // The VM86 entry forced GDTR/IDTR to the real-mode 1 MiB window; long mode
  // needs the firmware's own tables back or the first far transfer / LGDT
  // after the thunk faults on a truncated limit.
  //
  (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, (UINTN)Ctx->Vm86SavedGdtrBase);
  (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, Ctx->Vm86SavedGdtrLimit);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_BASE, (UINTN)Ctx->Vm86SavedIdtrBase);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_LIMIT, Ctx->Vm86SavedIdtrLimit);
  (VOID)VmxWrite (VMCS_GUEST_CR0, Ctx->Vm86SavedCr0);
  (VOID)VmxWrite (VMCS_GUEST_CR4, Ctx->Vm86SavedCr4);
  (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)Ctx->Vm86SavedCr3);
  (VOID)VmxWrite (VMCS_CR0_READ_SHADOW, GuestCr0View);
  (VOID)VmxWrite (VMCS_CR4_READ_SHADOW, GuestCr4View);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Ctx->Vm86SavedRflags);
  (VOID)VmxWrite (VMCS_GUEST_RSP, Ctx->Vm86SavedRsp);
  if (Ctx->Vm86SavedEntryCtls != 0) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY, Ctx->Vm86SavedEntryCtls);
  }
  //
  // V34 (audit 2.11): derive the IA-32e mode guest control from EFER.LMA
  // UNCONDITIONALLY here.  The snapshot save can fail (Vm86SavedEntryCtls == 0
  // in VMCS_CTRL_ENTRY), and then the control keeps whatever value the VM86
  // entry programmed - IA-32e off - while the line below restores an EFER with
  // LMA=1.  The processor rejects that mismatch on the next entry ("invalid
  // guest state", reason 33) and the vCPU stops.  VmxPrepareGuestEntryMode does
  // re-derive it in the dispatcher tail, but doing it here means the state is
  // already consistent at the point of the restore, and a VM86 leave that is
  // followed by any path that enters without the tail (a nested exit, a park)
  // cannot see the mixed state.  One VMREAD/VMWRITE pair on a rare transition.
  //
  {
    UINTN  LmEntryCtls = 0;

    if (!EFI_ERROR (VmxRead (VMCS_CTRL_ENTRY, &LmEntryCtls))) {
      UINTN  NewCtls = (UINTN)(((Ctx->Vm86SavedEfer & EFER_LMA) != 0)
                                 ? (LmEntryCtls | VM_ENTRY_LONG_MODE)
                                 : (LmEntryCtls & ~(UINTN)VM_ENTRY_LONG_MODE));

      if (NewCtls != LmEntryCtls) {
        (VOID)VmxWrite (VMCS_CTRL_ENTRY, NewCtls);
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] thunk: VM86 leave re-derived IA-32e entry control "
                "from EFER.LMA=%u (saved snapshot %a, ctrls 0x%lx -> 0x%lx)\n",
                (UINT32)(((Ctx->Vm86SavedEfer & EFER_LMA) != 0) ? 1 : 0),
                (Ctx->Vm86SavedEntryCtls != 0) ? "present" : "MISSING",
                (UINT64)LmEntryCtls, (UINT64)NewCtls));
      }
    } else if (Ctx->Vm86SavedEntryCtls == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] thunk: VM86 leave could not read the IA-32e entry "
              "control - the next entry may fail reason 33 (LMA=%u)\n",
              (UINT32)(((Ctx->Vm86SavedEfer & EFER_LMA) != 0) ? 1 : 0)));
    }
  }
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    //
    // #GP is a VM86-only intercept.  Dropping it here is what keeps every
    // CPU's bitmap identical to the launch-time baseline (#UD only) once its
    // thunk has finished - the entry path below is the only place that adds
    // it, and VmxSetupVmcsControls deliberately no longer arms it at launch.
    //
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap & ~(UINTN)EXCEPTION_BITMAP_GP));
  }
  //
  // Restore the long-mode EFER shadow (and therefore the IA-32e entry control,
  // which VmxPrepareGuestEntryMode derives from it on the next resume).
  //
  VmxSetGuestEfer (Ctx, Ctx->Vm86SavedEfer);
  Ctx->GuestVm86Mode = FALSE;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] thunk: left VM86, long-mode state restored "
          "(cr0.real=0x%lx shadow=0x%lx requested=0x%lx cr4.shadow=0x%lx "
          "shadowPaging=%u cr3=0x%lx)\n",
          Ctx->Vm86SavedCr0, GuestCr0View, RequestedCr0, GuestCr4View,
          (UINT32)(Ctx->ShadowPaging ? 1 : 0), Ctx->Vm86SavedCr3));
}

// ===========================================================================
// Nested 32-bit protected mode inside a firmware thunk
// (PcdSse42HvThunkNestedPm)
// ===========================================================================
//
// A real BIOS interrupt handler is not required to stay in real mode.  SeaBIOS
// (the firmware this driver is bring-up-tested on) runs every fixed entry point
// through romlayout.S's transition32:
//
//   lidt pmode_IDT_info / lgdt rombios32_gdt_48   (16-bit, real mode)
//   mov ecx,cr0 / and ~(PG|CD|NW) / or PE / mov cr0,ecx
//   ljmpl SEG32_MODE32_CS, (BUILD_BIOS_ADDR+1f)   -> 32-bit flat code
//
// then transition16 goes back:
//
//   ljmpw SEG32_MODE16_CS, 1f                     (16-bit, base 0xF0000)
// 1: mov ecx,cr0 / and ~PE / mov cr0,ecx
//   ljmpw SEG_F000, 2f                            (real mode again)
//
// A later AMI BIOS may do the same, or an SMI-based USB-legacy handler may
// perform its own mode transitions.  Before this, the thunk model treated the
// FIRST `mov cr0` with PE=1 as "the thunk is returning", restored the UEFI
// long-mode snapshot in the middle of the BIOS's protected-mode code, and the
// guest then executed its 32-bit flat code in the wrong context (measured on
// DUET+CSM: Bochs `>>PANIC<< prefetch ... pAddr=0x000aaFA1`).
//
// The model implemented here is deliberately not SeaBIOS-specific:
//
//   * The thunk guest may switch between VM86 (16-bit real mode) and 32-bit
//     protected mode with paging OFF at any point and any number of times.
//     Every switch is MODELLED, with the guest's own GDT/IDT applied:
//       VmxEnterThunkPm()      VM86 -> PM  (its GDT/IDT go live)
//       VmxReenterThunkVm86()  PM   -> VM86 (its GDTR/IDTR are preserved)
//   * The pre-thunk snapshot stays untouched for the whole thunk, so the
//     caller's context is what the completion path restores.
//   * Completion is the guest returning to its caller, NOT a `mov cr0`:
//       - the thunk's own epilogue restores the CR0 value it saved at entry
//         (EDK2 Thunk16: `mov rax,cr0` ... `mov cr0,eax`) with PG=1, or
//       - the caller itself re-enables paging after an unpaged excursion
//         (the architectural 32->64-bit transition the PG=0 illusion exists
//         for).
//     Anything else that turns paging ON inside the thunk is REFUSED with a
//     POST code and a panic instead of being guessed at.
//   * Every switch is counted and logged, so a board that never does this
//     reports zero and a board that does shows the counts.
//
// The re-entry rule for VM86 is architectural, not a convention: real mode
// addresses memory as paragraph<<4:offset, so a protected-mode CS:IP can only
// be re-expressed in VM86 when CS.base is a 16-byte-aligned value below 1 MiB
// and RIP fits in 16 bits.  Anything else stops the CPU loudly.
//

/**
  Classify a guest `mov cr0` taken while a firmware thunk guest is running.

  Pure: no VMCS access, so the boot KAT pins the whole table.

  @param[in] RequestedCr0      Exactly what the guest wrote to CR0.
  @param[in] PreThunkGuestCr0  The caller's CR0 (read shadow) at thunk entry.
  @param[in] FromVm86          TRUE when the write came from the VM86 phase.
  @param[in] InThunk           TRUE when a thunk guest is running.

  @retval VmxThunkCr0NotThunk       no thunk guest: the caller's normal path.
  @retval VmxThunkCr0Vm86Stay       PE=0 in VM86: the write is already true.
  @retval VmxThunkCr0ToPm           PE=1/PG=0: the nested protected-mode phase.
  @retval VmxThunkCr0ToVm86         PE=0 from the nested PM phase.
  @retval VmxThunkCr0Return         PG=1 with the caller's own CR0: completion.
  @retval VmxThunkCr0EndPaging      PG=1 after an unpaged caller: its commit.
  @retval VmxThunkCr0RejectPaging   PG=1 and not the caller's CR0: refused.
**/
VMX_THUNK_CR0_ACTION
VmxThunkCr0Action (
  IN UINT64   RequestedCr0,
  IN UINT64   PreThunkGuestCr0,
  IN BOOLEAN  FromVm86,
  IN BOOLEAN  InThunk
  )
{
  BOOLEAN  ReqPe;
  BOOLEAN  ReqPg;
  BOOLEAN  PrePg;

  if (!InThunk) {
    return VmxThunkCr0NotThunk;
  }

  ReqPe = (BOOLEAN)((RequestedCr0 & CR0_PE) != 0);
  ReqPg = (BOOLEAN)((RequestedCr0 & CR0_PG) != 0);
  PrePg = (BOOLEAN)((PreThunkGuestCr0 & CR0_PG) != 0);

  if (!ReqPe) {
    //
    // Clearing PE means "real mode".  In VM86 that is already the truth (the
    // guest is running with PE=0 as far as it can see); in the nested PM phase
    // it is the BIOS coming back from its 32-bit excursion.
    //
    return FromVm86 ? VmxThunkCr0Vm86Stay : VmxThunkCr0ToVm86;
  }

  if (!ReqPg) {
    //
    // PE=1 with paging off: the state this model owns.  From VM86 it enters
    // the nested PM phase; from the PM phase it is a normal CR0 update.
    //
    return VmxThunkCr0ToPm;
  }

  //
  // PG=1: paging.  The one paging transition that belongs to the thunk is the
  // caller's own CR0 being restored: EDK2's Thunk16 reads CR0 at entry
  // (`mov rax, cr0`), strips PE|PG, and the epilogue writes the saved value
  // back unchanged.  CD/NW are host-owned (cache control must stay with the
  // hypervisor) so they are compared out; every other bit must match exactly.
  //
  if (((RequestedCr0 ^ PreThunkGuestCr0) & ~(UINT64)(CR0_CD | CR0_NW)) == 0) {
    return VmxThunkCr0Return;
  }

  //
  // PE=1, PG=1 from the nested protected-mode phase, and not the caller's CR0:
  // the thunk's own 32-bit code turned paging on.  Model it by leaving the
  // PG=0 illusion - the guest's deferred CR3 (ShadowCr3) and its CR4.PAE
  // become live - which the normal paging commit in HandleCrAccess performs.
  //
  if (!FromVm86 && PrePg) {
    return VmxThunkCr0ToPaged;
  }

  //
  // Not the caller's CR0.  If the caller entered the thunk UNPAGED it has to
  // re-enable paging itself on the way back to its own (32- or 64-bit) code -
  // that is the architectural 32->64-bit transition the PG=0 illusion exists
  // for, and it must take the normal shadow-paging commit path.  The guest's
  // own CR3 is installed there (ShadowCr3 was preserved across the thunk).
  //
  if (!FromVm86 && !PrePg) {
    return VmxThunkCr0EndPaging;
  }

  //
  // A BIOS handler that turns paging on inside the thunk is the one transition
  // this model does not implement (it would need the guest's own page tables
  // under the identity map).  Refuse it loudly rather than restore a snapshot
  // and hope.
  //
  return VmxThunkCr0RejectPaging;
}

/**
  Can a protected-mode CS:IP be re-expressed as a VM86 guest state?

  Real mode forms the linear address as (CS << 4) + IP with a 64 KiB segment and
  a 16-bit IP, so VM86 - which the CPU validates as base == selector << 4 - can
  only represent a CS whose base is a 16-byte-aligned paragraph below 1 MiB and
  an IP that fits in 16 bits.  This is an architectural limit, not a policy.

  @param[in] CsBase  The protected-mode CS base.
  @param[in] Rip     The protected-mode RIP to resume at.

  @retval TRUE   representable in VM86.
  @retval FALSE  must be refused (the caller stops the CPU loudly).
**/
BOOLEAN
VmxThunkVm86ReentryOk (
  IN UINT64  CsBase,
  IN UINT64  Rip
  )
{
  return (BOOLEAN)(((CsBase & 0xF) == 0) &&
                   (CsBase < 0x100000) &&
                   (Rip <= 0xFFFF));
}

/**
  Emit the one-shot POST code that marks a thunk transition class.

  The hardware profile runs with the serial log OFF, so the POST port is the
  only channel that reports "the BIOS really nested" on the target board.  Each
  class is posted once per CPU: a normal boot posts nothing new after the first
  occurrence, and a board whose BIOS never leaves real mode never posts at all.
**/
STATIC
VOID
VmxThunkPostOnce (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT8             Bit,
  IN UINT8             PostCode
  )
{
  if ((Ctx->ThunkPostedMask & Bit) != 0) {
    return;
  }
  Ctx->ThunkPostedMask |= Bit;
  IoWrite8 (0x80, PostCode);
}

/**
  Log a refused thunk transition and paint the panic screen (fail-closed).

  Called from the two CR0 paths when the guest asks for a transition this model
  does not implement (paging on inside the thunk, or a real-mode re-entry that
  CS:IP cannot express).  The guest is NOT resumed: the callers return
  ExitActionHalt / never return.
**/

STATIC
VOID
VmxThunkRejectLoud (
  IN UINTN         CpuIndex,
  IN CONST CHAR8  *Why,
  IN UINT64        Rip,
  IN UINT64        RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];

  Ctx->ThunkRejects++;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] thunk: REFUSED mode transition at rip=0x%lx (%a): "
          "cr0=0x%lx pre-thunk.cr0=0x%lx pm=%u - nested PM models PE=1/PG=0 "
          "only; stopping instead of guessing (POST 0xE4)\n",
          Rip, Why, RequestedCr0, Ctx->ThunkCallerCr0,
          (UINT32)(Ctx->ThunkPm ? 1 : 0)));
  VmxFatalSink (0xE4, (UINT32)VmxExitReasonControlRegister, 0);
}

/**
  VM86 -> nested protected mode: the thunk guest set CR0.PE with PG=0.

  The guest keeps the CS base it was running at (real mode's hidden descriptor)
  and its own GDT/IDT, which is what makes its own far jump to a flat 32-bit
  descriptor resolve.  Paging stays OFF for the guest: the real CR0 keeps PG=1
  on the identity tables (CR0_FIXED0 has no Unrestricted Guest here) and the
  read shadow reports what the guest wrote.

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest RIP to resume at (after the `mov cr0`).
  @param[in] RequestedCr0 Exactly what the guest wrote to CR0.
**/
STATIC
EFI_STATUS
VmxEnterThunkPm (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            Cr0Fixed0;
  UINT64            Cr0Fixed1;
  UINT64            RealCr0;
  UINT64            PdptPhys = 0;
  UINTN             CsBase = 0;
  UINTN             Rsp = 0;
  UINTN             Rflags = 0;
  UINTN             EntryCtls = 0;
  UINTN             Bitmap = 0;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  Ctx = &gVmxContext[CpuIndex];

  //
  // The transition changes the paging mode the guest runs under (VM86's 16-bit
  // segment model -> PAE identity), which no guest CR write announced.
  //
  VmxFetchCacheFlushAll ();

  //
  // The descriptor tables the guest programmed in VM86 ARE its tables now.  A
  // VM86 guest has none of its own (its vectors are the IVT), so LGDT/LIDT were
  // recorded in the shadow instead of applied; publishing them here is what
  // makes the guest's `ljmpl` into its own flat 32-bit code resolve.  A guest
  // that never loaded one keeps the values the caller had (real hardware keeps
  // GDTR/IDTR across a PE toggle), which the snapshot seeded.
  //
  if ((Ctx->Vm86ShadowGdtrBase != 0) || (Ctx->Vm86ShadowGdtrLimit != 0)) {
    (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, (UINTN)Ctx->Vm86ShadowGdtrBase);
    (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, Ctx->Vm86ShadowGdtrLimit);
  }
  if ((Ctx->Vm86ShadowIdtrBase != 0) || (Ctx->Vm86ShadowIdtrLimit != 0)) {
    (VOID)VmxWrite (VMCS_GUEST_IDTR_BASE, (UINTN)Ctx->Vm86ShadowIdtrBase);
    (VOID)VmxWrite (VMCS_GUEST_IDTR_LIMIT, Ctx->Vm86ShadowIdtrLimit);
  }

  Cr0Fixed0 = AsmReadMsr64 (0x486);
  Cr0Fixed1 = AsmReadMsr64 (0x487);
  RealCr0   = (RequestedCr0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  RealCr0  &= ~((UINT64)(CR0_CD | CR0_NW));

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, RealCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, RequestedCr0))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // The paging-off view.  Save the CALLER's illusion bookkeeping only once (at
  // VM86 entry, VmxEnterVm86RealMode) and put it back on every completion path,
  // so a thunk can never change how the caller sees its own paging.
  //
  if (!Ctx->ShadowPaging) {
    Ctx->ShadowPaging = TRUE;
    Ctx->ShadowCr3    = Ctx->Vm86SavedCr3;
    VmxRefreshEferMsrList (Ctx);
  }
  if (gVmxHostBlock.Pdpt32Phys != 0) {
    PdptPhys = gVmxHostBlock.Pdpt32Phys;
  } else if (gVmxHostBlock.Pml4Phys != 0) {
    VMX_HOST_OWNED_ASSERT (gVmxHostBlock.Pml4Phys, SIZE_4KB);
    PdptPhys = *(volatile UINT64 *)(UINTN)gVmxHostBlock.Pml4Phys & ~(UINT64)0xFFF;
  }
  if (PdptPhys != 0) {
    (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)PdptPhys);
  }

  //
  // Execution view: ring-0 16-bit code at the base the guest was already
  // running at, and ring-0 data segments for the rest.  Real mode's hidden
  // descriptor is base=selector<<4, limit 0xFFFF, D=0, which is exactly what
  // this programs; the guest's own far jump then loads its flat 32-bit CS from
  // its GDT, the way the architecture does it.
  //
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_BASE, CsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);   // 16-bit code, DPL 0
  (VOID)VmxWrite (VMCS_GUEST_SS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_DS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_ES_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_FS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_GS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x0093);   // data RW, DPL 0
  (VOID)VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, 0x0093);

  //
  // RFLAGS.VM must go (that is what "left VM86" means) together with the VM86
  // flag virtualisation bits; bit 1 is reserved-1.  RSP keeps the 16-bit stack
  // the guest was using - a protected-mode caller that needs a 32-bit stack
  // computes its own linear ESP before it switches (SeaBIOS transition32 does).
  //
  (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Rflags);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);
  Rflags &= ~(UINTN)(BIT17 | BIT16 | BIT19 | BIT20);      // VM, RF, VIF, VIP
  Rflags |= BIT1;
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Rflags);
  (VOID)VmxWrite (VMCS_GUEST_RSP, Rsp);
  (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)RipAfterMov);
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  (VOID)VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);

  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY,
                    (UINTN)EntryCtls & ~(UINTN)VM_ENTRY_LONG_MODE);
  }
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));  // LME|LMA
  //
  // #GP interception is a VM86-only facility: in protected mode a #GP belongs
  // to the guest's own IDT (the BIOS installed one before switching), not to
  // the VM86 instruction emulator.
  //
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINTN)Bitmap & ~(UINTN)EXCEPTION_BITMAP_GP);
  }

  //
  // The dispatcher's resume tail writes Orig* back whenever no VM86 phase is
  // active, so these must be the protected-mode values.
  //
  gGuestCurrent->OrigRip    = RipAfterMov;
  gGuestCurrent->OrigRsp    = (UINT64)Rsp;
  gGuestCurrent->OrigRflags = (UINT64)Rflags;

  Ctx->GuestVm86Mode   = FALSE;
  Ctx->ThunkPm         = TRUE;
  Ctx->ThunkPmEntryCr0 = RequestedCr0;
  Ctx->ThunkPmEntryRip = RipAfterMov;
  Ctx->Vm86HltNoopCount = 0;
  Ctx->ThunkPmEntries++;
  VmxThunkPostOnce (Ctx, BIT1, 0xD1);
  if ((Ctx->ThunkPmEntries <= 8) || ((Ctx->ThunkPmEntries % 1024) == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] thunk: VM86 -> nested 32-bit PM at rip=0x%lx "
            "(cr0=0x%lx real=0x%lx gdtr=0x%lx/0x%lx idtr=0x%lx/0x%lx, "
            "%lu PM entries)\n",
            RipAfterMov, RequestedCr0, RealCr0,
            (UINT64)Ctx->Vm86ShadowGdtrBase, (UINT64)Ctx->Vm86ShadowGdtrLimit,
            (UINT64)Ctx->Vm86ShadowIdtrBase, (UINT64)Ctx->Vm86ShadowIdtrLimit,
            (UINT64)Ctx->ThunkPmEntries));
  }
  return EFI_SUCCESS;
}

/**
  Nested protected mode -> VM86: the thunk guest cleared CR0.PE.

  Re-enters VM86 at the guest's CURRENT CS:IP with no snapshot restore - the
  pre-thunk snapshot belongs to the caller and must survive the whole thunk.  A
  protected-mode CS:IP that real mode cannot express is refused (see
  VmxThunkVm86ReentryOk), not approximated.

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest RIP to resume at (after the `mov cr0`).
  @param[in] RequestedCr0 Exactly what the guest wrote to CR0.

  @retval EFI_SUCCESS      the guest now runs in VM86 at that CS:IP.
  @retval EFI_UNSUPPORTED  CS:IP is not representable in real mode.
**/
STATIC
EFI_STATUS
VmxReenterThunkVm86 (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  VM86_SEG_DESC     Segs[5];
  UINT64            Cr0Fixed0;
  UINT64            Cr0Fixed1;
  UINT64            Cr4Fixed0;
  UINT64            Cr4Fixed1;
  UINT64            RealCr0;
  UINT64            RealCr4;
  UINT64            CurCr4 = 0;
  UINT64            PdptPhys = 0;
  UINTN             CsBase = 0;
  UINTN             Rsp = 0;
  UINTN             EntryCtls = 0;
  UINTN             Bitmap = 0;
  UINTN             i;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  Ctx = &gVmxContext[CpuIndex];

  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  if (!VmxThunkVm86ReentryOk ((UINT64)CsBase, RipAfterMov)) {
    return EFI_UNSUPPORTED;
  }

  VmxFetchCacheFlushAll ();

  //
  // Preserve the guest's protected-mode tables: real hardware keeps GDTR/IDTR
  // across a PE toggle, and a later PM re-entry must publish exactly these.  A
  // VM86 LIDT/LGDT overwrites the shadow, so the guest's own view stays
  // coherent in both directions.
  //
  (VOID)VmxRead (VMCS_GUEST_GDTR_BASE, &Ctx->Vm86ShadowGdtrBase);
  (VOID)VmxRead (VMCS_GUEST_GDTR_LIMIT, &Ctx->Vm86ShadowGdtrLimit);
  (VOID)VmxRead (VMCS_GUEST_IDTR_BASE, &Ctx->Vm86ShadowIdtrBase);
  (VOID)VmxRead (VMCS_GUEST_IDTR_LIMIT, &Ctx->Vm86ShadowIdtrLimit);
  (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_LIMIT, 0xFFFF);

  //
  // Segment values.  Clearing PE makes each selector a plain paragraph again
  // (base = selector << 4, limit 0xFFFF), exactly as the architecture does -
  // VM entry additionally requires base == selector << 4 for all six.
  //
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);
  {
    UINTN  CsSel = (CsBase >> 4) & 0xFFFF;

    (VOID)VmxWrite (VMCS_GUEST_CS_SELECTOR, CsSel);
    (VOID)VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)(CsSel << 4));
    (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
    (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x0000F3);
  }
  Segs[0].SelField = VMCS_GUEST_SS_SELECTOR;
  Segs[0].BaseField = VMCS_GUEST_SS_BASE; Segs[0].LimitField = VMCS_GUEST_SS_LIMIT;
  Segs[0].ArField = VMCS_GUEST_SS_ACCESS_RIGHTS;
  Segs[1].SelField = VMCS_GUEST_DS_SELECTOR;
  Segs[1].BaseField = VMCS_GUEST_DS_BASE; Segs[1].LimitField = VMCS_GUEST_DS_LIMIT;
  Segs[1].ArField = VMCS_GUEST_DS_ACCESS_RIGHTS;
  Segs[2].SelField = VMCS_GUEST_ES_SELECTOR;
  Segs[2].BaseField = VMCS_GUEST_ES_BASE; Segs[2].LimitField = VMCS_GUEST_ES_LIMIT;
  Segs[2].ArField = VMCS_GUEST_ES_ACCESS_RIGHTS;
  Segs[3].SelField = VMCS_GUEST_FS_SELECTOR;
  Segs[3].BaseField = VMCS_GUEST_FS_BASE; Segs[3].LimitField = VMCS_GUEST_FS_LIMIT;
  Segs[3].ArField = VMCS_GUEST_FS_ACCESS_RIGHTS;
  Segs[4].SelField = VMCS_GUEST_GS_SELECTOR;
  Segs[4].BaseField = VMCS_GUEST_GS_BASE; Segs[4].LimitField = VMCS_GUEST_GS_LIMIT;
  Segs[4].ArField = VMCS_GUEST_GS_ACCESS_RIGHTS;
  for (i = 0; i < 5; i++) {
    UINTN  Sel = 0;

    (VOID)VmxRead (Segs[i].SelField, &Sel);
    Sel &= 0xFFFF;
    (VOID)VmxWrite (Segs[i].SelField, Sel);
    (VOID)VmxWrite (Segs[i].BaseField, (UINTN)(Sel << 4));
    (VOID)VmxWrite (Segs[i].LimitField, 0xFFFF);
    (VOID)VmxWrite (Segs[i].ArField, 0x0000F3);
  }

  Cr0Fixed0 = AsmReadMsr64 (0x486);
  Cr0Fixed1 = AsmReadMsr64 (0x487);
  Cr4Fixed0 = AsmReadMsr64 (0x488);
  Cr4Fixed1 = AsmReadMsr64 (0x489);
  RealCr0   = (RequestedCr0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  RealCr0  &= ~((UINT64)(CR0_CD | CR0_NW));
  (VOID)VmxRead (VMCS_GUEST_CR4, &CurCr4);
  RealCr4   = (CurCr4 | Cr4Fixed0 | BIT5 | BIT0) & Cr4Fixed1;   // PAE | VME
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, RealCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, RequestedCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR4, RealCr4))) {
    return EFI_DEVICE_ERROR;
  }
  Ctx->Vm86Vme = (BOOLEAN)((RealCr4 & BIT0) != 0);
  if (!Ctx->Vm86Vme) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] thunk: CR4.VME lost on the VM86 re-entry - every VM86 "
            "INT n will #GP (software vectoring fallback)\n"));
  }

  if (gVmxHostBlock.Pdpt32Phys != 0) {
    PdptPhys = gVmxHostBlock.Pdpt32Phys;
  } else if (gVmxHostBlock.Pml4Phys != 0) {
    VMX_HOST_OWNED_ASSERT (gVmxHostBlock.Pml4Phys, SIZE_4KB);
    PdptPhys = *(volatile UINT64 *)(UINTN)gVmxHostBlock.Pml4Phys & ~(UINT64)0xFFF;
  }
  if (PdptPhys != 0) {
    (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)PdptPhys);
  }

  //
  // The caller's illusion bookkeeping comes back exactly as it was before this
  // thunk: the VM86 phase does not need it (VM86 has real PG=1 and an IVT).
  //
  if (Ctx->ShadowPaging != Ctx->ThunkSavedShadowPaging) {
    Ctx->ShadowPaging = Ctx->ThunkSavedShadowPaging;
    VmxRefreshEferMsrList (Ctx);
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS, 0x20002)) ||        // VM=1, IF=0
      EFI_ERROR (VmxWrite (VMCS_GUEST_RIP, (UINTN)(RipAfterMov & 0xFFFF))) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RSP, (UINTN)(Rsp & 0xFFFE)))) {
    return EFI_DEVICE_ERROR;
  }
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  (VOID)VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);

  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY,
                    (UINTN)EntryCtls & ~(UINTN)VM_ENTRY_LONG_MODE);
  }
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));  // LME|LMA
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINTN)Bitmap | (UINTN)EXCEPTION_BITMAP_GP);
  }
  if (EFI_ERROR (VmxWriteVm86Tr ((UINTN)gVmxHostBlock.GuestTrSelector))) {
    return EFI_DEVICE_ERROR;
  }

  gGuestCurrent->OrigRip    = (UINT64)(RipAfterMov & 0xFFFF);
  gGuestCurrent->OrigRsp    = (UINT64)(Rsp & 0xFFFE);
  gGuestCurrent->OrigRflags = 0x20002;

  Ctx->GuestVm86Mode    = TRUE;
  Ctx->ThunkPm          = FALSE;
  Ctx->Vm86HltNoopCount = 0;
  Ctx->ThunkVm86Returns++;
  VmxThunkPostOnce (Ctx, BIT2, 0xD2);
  if ((Ctx->ThunkVm86Returns <= 8) || ((Ctx->ThunkVm86Returns % 1024) == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] thunk: nested 32-bit PM -> VM86 at %04x:%04x "
            "(cr0=0x%lx, %lu VM86 returns)\n",
            (UINT32)(CsBase >> 4), (UINT32)(RipAfterMov & 0xFFFF),
            RequestedCr0, (UINT64)Ctx->ThunkVm86Returns));
  }
  return EFI_SUCCESS;
}

/**
  Thunk completion: the guest restored the caller's CR0 with PG=1.

  Restores the pre-thunk snapshot exactly (VmxLeaveVm86RealMode), publishes the
  GDT/IDT the thunk installed (its far jump back to the caller resolves through
  them), puts the caller's shadow-paging bookkeeping back and resumes in
  compatibility mode at the instruction after the `mov cr0` - whose far jump
  loads the caller's own CS.

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest RIP to resume at.
  @param[in] RequestedCr0 The CR0 the guest wrote (the caller's own value).
**/
STATIC
VOID
VmxThunkReturnToCaller (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINT64            ExitRflags;

  //
  // RFLAGS at the return is the flags the guest had when it executed this
  // `mov cr0` - captured BEFORE VmxLeaveVm86RealMode restores the pre-thunk
  // snapshot (which carries Vm86SavedRflags = the callers IF=1, 0x202).  The
  // thunk's epilogue runs with `cli` (EDK2 Thunk16: `pushfd; cli` in
  // _BackFromUserCode), so the current flags are IF=0 (measured 0x30046 for
  // the VM86 guest, i.e. 0x10046 once VM is cleared).
  //
  ExitRflags = gGuestCurrent->OrigRflags;

  VmxLeaveVm86RealMode (CpuIndex, RequestedCr0);

  //
  // The next instruction is the thunk epilogue's far jump back to the caller's
  // CS (EDK2 Thunk16: `jmp <saved cs>:<linear>`, or the IA32 variant's `retf`).
  // It runs in compatibility mode with a 16-bit CS, so make CS one - the
  // snapshot's CS may be a 64-bit descriptor - and publish the thunk's GDT: the
  // far jump resolves its selector through it.
  //
  (VOID)VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)Ctx->Vm86SavedCsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);
  if (Ctx->Vm86ShadowGdtrLimit != 0) {
    (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, (UINTN)Ctx->Vm86ShadowGdtrBase);
    (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, Ctx->Vm86ShadowGdtrLimit);
  }
  //
  // The deferred tables must not outlive the thunk: a later SGDT/SIDT has to
  // report the caller's own tables, and the next VM86 entry re-seeds the shadow
  // from the live GDTR/IDTR in VmxSnapshotLongMode.
  //
  Ctx->Vm86ShadowGdtrBase  = 0;
  Ctx->Vm86ShadowGdtrLimit = 0;
  Ctx->Vm86ShadowIdtrBase  = 0;
  Ctx->Vm86ShadowIdtrLimit = 0;

  gGuestCurrent->OrigRip    = RipAfterMov;
  gGuestCurrent->OrigRsp    = Ctx->Vm86SavedRsp;
  //
  // RFLAGS at the return must be the flags the guest actually had when it
  // executed this `mov cr0` - NOT the pre-thunk snapshot Vm86SavedRflags.
  // The thunk's epilogue runs with `cli` (EDK2 Thunk16: `pushfd; cli` in
  // _BackFromUserCode), so the current flags are IF=0 (measured 0x30046 for
  // the VM86 guest, i.e. 0x10046 once VM is cleared).  Restoring the
  // snapshot's IF=1 here re-enabled interrupts in the middle of the return
  // sequence, and a vector queued during the VM86 phase (external-interrupt
  // exiting, ACKed on exit) was then injected by the interrupt-window exit
  // while SS/DS were still the thunk's 16-bit selectors (0x10, valid only in
  // the thunk GDT) and GDTR was already the firmware GDT -> iretq #GP.
  // Measured: guest #GP at CpuDxe DoIret (RIP 0x3FAB57E4), ExceptionData 8,
  // RFLAGS 0x10046; clearing IF at the return makes the menu continue.
  //
  gGuestCurrent->OrigRflags = ExitRflags & ~(UINT64)BIT17;
  (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)gGuestCurrent->OrigRip);
  (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)gGuestCurrent->OrigRsp);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)gGuestCurrent->OrigRflags);

  //
  // The caller's PG=0 illusion comes back exactly as it was: a thunk must not
  // change whether (or on which CR3) the caller believes paging is off.
  //
  Ctx->ShadowPaging = Ctx->ThunkSavedShadowPaging;
  Ctx->ShadowCr3    = Ctx->ThunkSavedShadowCr3;
  VmxRefreshEferMsrList (Ctx);

  //
  // The epilogue after this `mov cr0` is EDK2 Thunk16's:
  //   <rip>:   jmp far <caller CS>:<low-mem .X64JmpEnd>
  //   .X64JmpEnd:  nop; mov rsp, imm64; nop; ret     -> .RetFromRealMode
  //   .RetFromRealMode: popfq; lgdt [rsp+60h]; lidt [rsp+50h]; ...; mov ss,...
  //
  // The popfq restores IF=1 while SS/DS are still the thunk GDT's 16-bit
  // selectors (0x10, which the firmware GDT at GDTR=0x91130 describes as a
  // code descriptor) and GDTR is already the firmware GDT.  An interrupt
  // delivered in that ~10-instruction window can only be iret'ed back with a
  // #GP: measured guest #GP at CpuDxe DoIret (RIP 0x3FAB57E4), ExceptionData
  // 8, RFLAGS 0x10046.  Natively the window is a handful of instructions and
  // the thunk is short; under VMX the VM86 phase takes far longer (#GP exits
  // for every privileged instruction), so a timer vector is pending exactly
  // then and is delivered right after the popfq.
  //
  // Keep the window interrupt-disabled: clear IF in the pushed flags image the
  // epilogue's popfq reads (the guest's own RFLAGS stays at the current value
  // - IF=0 at the mov cr0, the thunk's cli - up to that point).  The resume
  // bytes are checked first so a different epilogue shape is left alone.
  //
  {
    CONST UINT8  *Resume = (CONST UINT8 *)(UINTN)(Ctx->Vm86SavedCsBase + RipAfterMov);

    if ((Resume[8] == 0x90) && (Resume[9] == 0x48) && (Resume[10] == 0xBC)) {
      UINT64  Sp = *(CONST UINT64 *)(UINTN)(Resume + 11);

      if ((Sp != 0) && (Sp < 0x100000000ULL)) {
        UINT64  *FlagsSlot = (UINT64 *)(UINTN)(Sp + 8);
        UINT64  Fl = *FlagsSlot;

        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] thunk: epilogue rsp=0x%lx pushed flags=0x%lx (IF=%u) "
                "- IF cleared across the return window\n",
                Sp, Fl, (UINT32)((Fl >> 9) & 1)));
        *FlagsSlot = Fl & ~(UINT64)0x200;
      }
    }
  }

  Ctx->GuestVm86Mode = FALSE;
  Ctx->ThunkPm       = FALSE;
  Ctx->ThunkGuest    = FALSE;
  Ctx->ThunkReturnCount++;
  VmxThunkPostOnce (Ctx, BIT3, 0xD3);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] thunk: RETURN to caller at rip=0x%lx (cr0=0x%lx, "
          "%lu thunk returns, %lu PM entries, %lu VM86 returns)\n",
          RipAfterMov, RequestedCr0, (UINT64)Ctx->ThunkReturnCount,
          (UINT64)Ctx->ThunkPmEntries, (UINT64)Ctx->ThunkVm86Returns));
}

//
// VM86 HLT park accounting: the idle loop halts once per timer tick, so both
// the park and the wake are reported like the #GP skips - first few in full,
// then a periodic line with the running total.  (The counters live before
// HandleVm86Privileged, which is where the park is entered from.)
//

//
// ---------------------------------------------------------------------------
// Wake-guest mode: the FORWARD-CONTINUATION leave path (design finding F4).
//
// The OS wake vector enters as a VM86 guest (VmxSetupWakeVm86Guest in
// S3Resume.c).  Within a few hundred instructions it sets CR0.PE - three times,
// in Linux's case:
//
//   1. wakeup_asm.S   : real mode -> 16-bit protected mode (its own GDT)
//   2. wakeup_asm.S   : back to real mode to repair the segment registers
//   3. trampoline_64.S: real mode -> protected mode with CR0_STATE & ~PG,
//                       then its own CR3, EFER.LME and finally CR0_STATE
//
// VmxLeaveVm86RealMode (the firmware-thunk path) cannot serve this: it RESTORES
// the long-mode snapshot, so the guest would continue at the hypervisor's
// saved CS/RIP/CR3 in the middle of the OS's resume.  The wake guest must
// continue FORWARD instead: keep its CR0, its CS base and its RIP, and let it
// build its own protected mode, its own page tables and its own long mode.
//
// That is exactly the shape the SIPI trampoline path already uses (the
// non-GuestVm86Mode branch of the MOV CR0 emulation), and it is deliberately
// implemented here as a separate function rather than by touching that branch:
// the SIPI path carries every 2-CPU OVMF boot and must not change.
//
// The firmware-thunk path is untouched: it is selected by Ctx->GuestVm86Mode,
// which the wake guest never sets.
//

/**
  Forward-continuation leave: the wake guest set CR0.PE=1 while in VM86.

  No snapshot is restored.  The guest keeps its own CS base/limit and RIP (the
  instruction after the `mov cr0`), gets a legal 16-bit protected-mode CS, and
  the GDTR/IDTR it programmed while in VM86 become the live tables (the VM86
  #GP handler applies LGDT/LIDT to the VMCS directly on this path, which is what
  makes the OS's own far jump resolve).

  Paging: CR0.PE=1 with PG=0 in the guest's view is the normal case here.  The
  real CR0 must keep PG (CR0_FIXED0 has it and there is no Unrestricted Guest),
  so shadow paging takes over: the guest keeps running on the identity 32-bit
  PAE tables and its CR3 writes are deferred until it sets PG - the same
  machinery the firmware thunk and SIPI paths use (HandleCrAccess /
  VmxSyncGuestLma).

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest RIP to resume at (after the `mov cr0`).
  @param[in] RequestedCr0 Exactly what the guest wrote to CR0.
**/
STATIC
VOID
VmxLeaveWakeGuest (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINT64            Fixed0;
  UINT64            Fixed1;
  UINT64            GuestCr0;
  UINTN             Bitmap = 0;
  UINTN             CsBase = 0;
  UINTN             Rsp = 0;

  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);

  Fixed0 = AsmReadMsr64 (0x486);
  Fixed1 = AsmReadMsr64 (0x487);
  GuestCr0 = (RequestedCr0 | Fixed0 | BIT31) & Fixed1;
  //
  // Same AP-cache rule as the VM86/CR0 path above: RequestedCr0 is what the
  // guest read back through the shadow, which carries CD|NW from reset.
  // Publishing it unchanged into the real guest CR0 leaves the wake guest
  // running with caches disabled.
  //
  GuestCr0 &= ~((UINT64)(CR0_CD | CR0_NW));

  (VOID)VmxWrite (VMCS_GUEST_CR0, GuestCr0);
  (VOID)VmxWrite (VMCS_CR0_READ_SHADOW, RequestedCr0);

  //
  // 16-bit protected mode, CPL 0, at the same base the guest's CS already had:
  // its own `ljmpw $8,$2f` (or the far jump the OS writes) then reloads CS from
  // the GDT it installed, exactly like real hardware.
  //
  (VOID)VmxWrite (VMCS_GUEST_CS_BASE, CsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x009B);   // 16-bit code, DPL 0
  (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, 0x0093);
  (VOID)VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);
  (VOID)VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);

  //
  // RFLAGS.VM must go (that is what "left VM86" means) and bit 1 is reserved-1.
  // RSP keeps the 16-bit stack the guest was using: it set up its own stack in
  // real mode, and 16-bit protected mode uses SP exactly the same way.
  //
  gGuestCurrent->OrigRflags = (gGuestCurrent->OrigRflags & ~(UINT64)BIT17) | BIT1;
  gGuestCurrent->OrigRip    = RipAfterMov;
  gGuestCurrent->OrigRsp    = (UINT64)(Rsp & 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)gGuestCurrent->OrigRflags);
  (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)RipAfterMov);
  (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)(Rsp & 0xFFFF));

  //
  // Shadow paging while the guest believes paging is off.  PG=1 in the request
  // (a guest that sets PE and PG in one write, e.g. a 32-bit OS) needs no
  // illusion; PG=0 is the OS's real-mode -> protected-mode transition.
  //
  if ((RequestedCr0 & BIT31) == 0) {
    if (!Ctx->ShadowPaging) {
      UINTN  SpCr3 = 0;

      if (VmxRead (VMCS_GUEST_CR3, &SpCr3) == EFI_SUCCESS) {
        Ctx->ShadowCr3 = (UINT64)SpCr3;
      }
      Ctx->ShadowPaging = TRUE;
      //
      // Keep the identity 32-bit PAE tables the VM86 phase already ran on: the
      // guest's "unpaged" accesses must keep translating 1:1 while its own CR3
      // (a 4-level PML4 the kernel loads with paging off in its own view) waits
      // in ShadowCr3.
      //
      (VOID)VmxWrite (VMCS_GUEST_CR3,
                      (UINTN)((Ctx->S3WakePdpt32Phys != 0)
                                ? Ctx->S3WakePdpt32Phys
                                : gVmxHostBlock.Pdpt32Phys));
      VmxRefreshEferMsrList (Ctx);
    }
  } else if (Ctx->ShadowPaging) {
    Ctx->ShadowPaging = FALSE;
    if (Ctx->ShadowCr3 != 0) {
      (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)Ctx->ShadowCr3);
    }
    VmxRefreshEferMsrList (Ctx);
  }

  //
  // Not in long mode (LME/LMA clear) - the guest sets EFER itself when its own
  // long-mode path runs, and VmxSyncGuestLma derives LMA from CR0/EFER at every
  // CR0 write from here on.
  //
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));

  //
  // #GP interception was only needed for the VM86 phase.  Leave it armed and a
  // genuine ring-0 #GP would be routed into the VM86 instruction emulator.
  //
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap & ~(UINTN)EXCEPTION_BITMAP_GP));
  }

  Ctx->WakeVm86Phase = FALSE;
  VmxSyncGuestLma (Ctx);

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: forward continuation - CR0.PE=1 at rip=0x%lx "
          "(cr0 0x%lx -> real 0x%lx, shadow paging %u, cr3=0x%lx, cs.base=0x%lx)\n",
          RipAfterMov, RequestedCr0, GuestCr0,
          (UINT32)(Ctx->ShadowPaging ? 1 : 0),
          (UINT64)(Ctx->ShadowPaging ? Ctx->ShadowCr3 : 0), (UINT64)CsBase));
}

/**
  Forward-continuation entry: the wake guest cleared CR0.PE while in 16-bit
  protected mode, i.e. it wants real mode again (Linux does this to repair the
  segment registers).

  Re-enters VM86 at the guest's CURRENT CS:IP with no long-mode snapshot.  The
  firmware-thunk entry (VmxEnterVm86RealMode) cannot be used: it snapshots the
  long-mode state and rebuilds the guest from it, which would throw away the
  OS's own CS/RIP.

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest IP to resume at (offset in its own segment).
**/
STATIC
EFI_STATUS
VmxEnterWakeVm86 (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov
  )
{
  UINTN   CsBase = 0;
  UINT32  CsSel;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);

  CsSel = (UINT32)((CsBase >> 4) & 0xFFFF);
  if ((UINT64)(CsSel << 4) != (UINT64)CsBase) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: CS base 0x%lx is not a real-mode segment - "
            "cannot re-enter VM86\n", (UINT64)CsBase));
    return EFI_DEVICE_ERROR;
  }
  return VmxEnterWakeVm86Vector (CpuIndex, CsSel,
                                 (UINT32)(RipAfterMov & 0xFFFF), FALSE);
}

/**
  The ONE VM86 wake-guest entry, at an explicit real-mode CS:IP.

  Both entries into the OS's real-mode wake code share this construction, so
  their guest state cannot drift apart:

    * the LEGACY FACS chain (S3WakeChainEntry) hands the OS vector to
      VmxEnterWakeVm86 above, which derives the selector from the guest's own
      CS base;
    * the PI chain's 16-bit transfer reaches the OS vector through
      VmxWakeRealModeGp when the firmware's far jump - a real-mode transfer that
      protected mode cannot resolve - raises #GP inside the ring-0 real-mode
      view.  It passes the selector and offset from the far jump itself.

  VM86 is correct for THIS phase and only this phase: the OS's real-mode code
  is exactly what VM86 models (segment base = selector << 4, 64 KiB segments,
  a real-mode IVT, and the privileged instructions it does use - LGDT/LIDT,
  `mov cr0`, CLI/STI, POPF - are the ones the #GP handler already emulates and
  the legacy chain has been proving with a real Linux kernel).  It is NOT
  correct for the firmware's ring-0 transfer that precedes it, which is why
  that part runs in VmxEnterWakeReal instead).

  @param[in] CpuIndex       CPU taking the exit.
  @param[in] CsSelector     Real-mode CS value (base = CsSelector << 4).
  @param[in] CsOffset       Instruction pointer inside that segment.
  @param[in] FromRing0View  TRUE when the ring-0 real-mode view handed over;
                            clears WakeRealMode and logs the handoff.

  @retval EFI_SUCCESS  the guest now runs in VM86 at CsSelector:CsOffset.
**/
STATIC
EFI_STATUS
VmxEnterWakeVm86Vector (
  IN UINTN   CpuIndex,
  IN UINT32  CsSelector,
  IN UINT32  CsOffset,
  IN BOOLEAN FromRing0View
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];
  UINT64            Cr0Fixed0 = AsmReadMsr64 (0x486);
  UINT64            Cr0Fixed1 = AsmReadMsr64 (0x487);
  UINT64            Cr4Fixed0 = AsmReadMsr64 (0x488);
  UINT64            Cr4Fixed1 = AsmReadMsr64 (0x489);
  UINT64            GuestCr0;
  UINT64            GuestCr4;
  UINT64            Pdpt;
  UINT64            CsBase;
  UINTN             Rsp = 0;
  UINTN             EntryCtls = 0;
  UINTN             Bitmap = 0;
  UINT32            CsSel;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  if ((CsSelector > 0xFFFF) || (CsOffset > 0xFFFF)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: real-mode vector %x:%x is not representable in "
            "VM86 - refusing\n", CsSelector, CsOffset));
    return EFI_DEVICE_ERROR;
  }
  CsBase = (UINT64)CsSelector << 4;
  if ((CsBase + CsOffset) > 0x10FFEF) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: real-mode vector %04x:%04x (linear 0x%lx) is "
            "outside the 1 MiB+64K real-mode space - refusing\n",
            CsSelector, CsOffset, CsBase + CsOffset));
    return EFI_DEVICE_ERROR;
  }
  CsSel = CsSelector;

  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);

  GuestCr0 = (SSE42HV_S3_WAKE_REAL_CR0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(BIT30 | BIT29));
  GuestCr4 = (Cr4Fixed0 | BIT5 | BIT0) & Cr4Fixed1;      // PAE | VME
  Pdpt = (Ctx->S3WakePdpt32Phys != 0) ? Ctx->S3WakePdpt32Phys
                                      : gVmxHostBlock.Pdpt32Phys;
  if (Pdpt == 0) {
    return EFI_DEVICE_ERROR;
  }

  (VOID)VmxWrite (VMCS_GUEST_CR0, GuestCr0);
  (VOID)VmxWrite (VMCS_GUEST_CR4, GuestCr4);
  (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)Pdpt);
  (VOID)VmxWrite (VMCS_CR0_READ_SHADOW, SSE42HV_S3_WAKE_REAL_CR0);
  (VOID)VmxWrite (VMCS_CR4_READ_SHADOW, GuestCr4);

  (VOID)VmxWrite (VMCS_GUEST_CS_SELECTOR, (UINTN)CsSel);
  (VOID)VmxWrite (VMCS_GUEST_CS_BASE, (UINTN)CsBase);
  (VOID)VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x0000F3);
  (VOID)VmxWrite (VMCS_GUEST_SS_SELECTOR, 0);
  (VOID)VmxWrite (VMCS_GUEST_SS_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_SS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x0000F3);
  (VOID)VmxWrite (VMCS_GUEST_DS_SELECTOR, 0);
  (VOID)VmxWrite (VMCS_GUEST_DS_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_DS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, 0x0000F3);
  (VOID)VmxWrite (VMCS_GUEST_ES_SELECTOR, 0);
  (VOID)VmxWrite (VMCS_GUEST_ES_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_ES_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, 0x0000F3);
  (VOID)VmxWrite (VMCS_GUEST_FS_SELECTOR, 0);
  (VOID)VmxWrite (VMCS_GUEST_FS_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_FS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, 0x0000F3);
  (VOID)VmxWrite (VMCS_GUEST_GS_SELECTOR, 0);
  (VOID)VmxWrite (VMCS_GUEST_GS_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_GS_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, 0x0000F3);

  //
  // In VM86 the vectors are the real-mode IVT: GDTR/IDTR must be 0/0xFFFF or VM
  // entry rejects the guest.  The descriptor tables the OS installed for its
  // protected-mode excursion are re-loaded by its own LGDT in the next phase,
  // which the #GP handler records.
  //
  (VOID)VmxWrite (VMCS_GUEST_GDTR_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_BASE, 0);
  (VOID)VmxWrite (VMCS_GUEST_IDTR_LIMIT, 0xFFFF);

  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, 0x20002);            // VM=1, IF=0, bit1
  (VOID)VmxWrite (VMCS_GUEST_RIP, (UINTN)CsOffset);
  (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)(Rsp & 0xFFFF));
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  (VOID)VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);

  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY, (UINT32)EntryCtls & ~VM_ENTRY_LONG_MODE);
  }
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));
  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap | EXCEPTION_BITMAP_GP));
  }

  gGuestCurrent->OrigRflags = 0x20002;
  gGuestCurrent->OrigRip    = (UINT64)CsOffset;
  gGuestCurrent->OrigRsp    = (UINT64)(Rsp & 0xFFFF);
  Ctx->WakeVm86Phase = TRUE;
  if (FromRing0View) {
    //
    // The transfer's own far jump handed over: this is the ONE place where the
    // two S3 wake chains converge on the same entry construction.
    //
    Ctx->WakeRealMode = FALSE;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 WAKE: ring-0 real-mode transfer -> VM86 wake guest at "
            "%04x:%04x (linear 0x%lx), cr0=0x%lx cr3=0x%lx\n",
            CsSel, CsOffset, CsBase + CsOffset, GuestCr0, Pdpt));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 WAKE: CR0.PE=0 -> back to VM86 at %04x:%04x "
            "(linear 0x%lx), cr0=0x%lx cr3=0x%lx\n",
            CsSel, CsOffset, CsBase + CsOffset, GuestCr0, Pdpt));
  }
  return EFI_SUCCESS;
}

/**
  Enter the RING-0 REAL-MODE VIEW for a 16-bit OS waking-vector transfer.

  WHY THIS EXISTS (the defect it fixes)
  =====================================
  Un-virtualized, a firmware's transfer to a FACS FirmwareWakingVector is
  ordinary ring-0 real mode.  BootScriptExecutorDxe's AsmTransferControl clears
  CR0.PE and then executes

      mov ecx,0xC0000080 / rdmsr / and ah,~1 / wrmsr   (EFER.LME <- 0)
      mov cr4, ebx                                     (PAE <- 0)

  before its `jmp <vector>`.  On hardware those are legal: clearing PE returns
  the CPU to real mode, and real mode is CPL 0.  A VM86 guest is CPL 3, so the
  same instructions #GP there.  Routing this transfer through the firmware-thunk
  VM86 entry (VmxEnterVm86RealMode) did exactly that and was measured on the
  real Linux guest: 721,800 #GP skips in 550 s, each one a single byte of
  OVMF's own transfer, and the kernel never executed a wake instruction.

  So the transfer is NOT put in VM86.  It runs in the same 16-bit protected-mode
  guest VmxLeaveWakeGuest already builds for the OTHER direction (PE=1), used
  here with a PE=0 read shadow:

    * real CR0 = RequestedCr0 | PE | PG | CR0_FIXED0 - VM entry needs PE|PG on a
      part without Unrestricted Guest,
    * CR0 read shadow = exactly what the guest wrote (PE=0, PG=0), so its own
      `mov r,cr0` returns the architectural real-mode value,
    * real CR4 keeps PAE (the 32-bit identity tables are PAE), CR3 is the
      identity PDPT, and the guest's own CR3 waits in ShadowCr3 - the same
      "paging is off" illusion the thunk and SIPI paths use,
    * CS is left exactly as the guest had it: the S3Resume GDT's 0x28
      descriptor is 16-bit code at CPL 0 (base 0, limit 4 GiB), so the transfer
      continues at its own linear RIP and its privileged instructions run in
      ring 0 with the CPU's own privilege rules.

  What this state cannot model is a real-mode SELECTOR: protected mode resolves
  one through the GDT, which is deliberately emptied below.  The guest's far
  transfer to the wake vector therefore #GPs, and VmxWakeRealModeGp() hands it
  to VmxEnterWakeVm86Vector - the same VM86 wake-guest construction, proven with
  this kernel by the legacy FACS chain - at the vector itself.  Nothing is
  skipped.

  @param[in] CpuIndex     CPU taking the exit.
  @param[in] RipAfterMov  Guest linear RIP to resume at (after `mov cr0`).
  @param[in] RequestedCr0 Exactly what the guest wrote to CR0 (PE=0, PG=0).

  @retval EFI_SUCCESS  the guest now runs ring-0 real mode.
**/
STATIC
EFI_STATUS
VmxEnterWakeReal (
  IN UINTN   CpuIndex,
  IN UINT64  RipAfterMov,
  IN UINT64  RequestedCr0
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            Cr0Fixed0;
  UINT64            Cr0Fixed1;
  UINT64            Cr4Fixed0;
  UINT64            Cr4Fixed1;
  UINT64            GuestCr0;
  UINT64            GuestCr4;
  UINT64            Cr3;
  UINT64            Pdpt;
  UINT64            Rflags;
  UINTN             Rsp = 0;
  UINTN             CsAr = 0;
  UINTN             CsBase = 0;
  UINTN             EntryCtls = 0;
  UINTN             Bitmap = 0;
  UINTN             Cr4Mask = 0;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  Ctx = &gVmxContext[CpuIndex];

  //
  // This view only makes sense for 16-bit code at CPL 0 - that is what "real
  // mode" means to the instructions the transfer executes.  Refuse anything
  // else loudly rather than run a 32/64-bit guest under a PE=0 read shadow it
  // never asked for.
  //
  (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr);
  (VOID)VmxRead (VMCS_GUEST_CS_BASE, &CsBase);
  if (((CsAr & 0x2000) != 0) ||                    // L: not 64-bit
      (((CsAr >> 5) & 3) != 0) ||                  // DPL 0
      ((CsAr & 0x18) != 0x18)) {                   // S=1, code, accessed/readable
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 WAKE: the 16-bit transfer would run with cs.ar=0x%lx "
            "(cs.base=0x%lx) - that is not 16-bit CPL-0 code, refusing\n",
            (UINT64)CsAr, (UINT64)CsBase));
    return EFI_DEVICE_ERROR;
  }

  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);

  Pdpt = (Ctx->S3WakePdpt32Phys != 0) ? Ctx->S3WakePdpt32Phys
                                      : gVmxHostBlock.Pdpt32Phys;
  if (Pdpt == 0) {
    return EFI_DEVICE_ERROR;
  }

  GuestCr0 = (RequestedCr0 | Cr0Fixed0 | (UINT64)(CR0_PE | BIT31)) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(CR0_CD | CR0_NW));

  if (VmxRead (VMCS_GUEST_CR4, &GuestCr4) != EFI_SUCCESS) {
    return EFI_DEVICE_ERROR;
  }
  GuestCr4 = (GuestCr4 | Cr4Fixed0 | (UINT64)BIT5 /*PAE*/) & Cr4Fixed1;

  //
  // The guest believes paging is off from here, so it must keep running on the
  // identity tables; its own CR3 waits in ShadowCr3 until it sets PG again -
  // exactly the rule VmxLeaveWakeGuest and the firmware-thunk path use.
  //
  if (!Ctx->ShadowPaging) {
    if (VmxRead (VMCS_GUEST_CR3, &Cr3) == EFI_SUCCESS) {
      Ctx->ShadowCr3 = Cr3;
    }
    Ctx->ShadowPaging = TRUE;
  }
  //
  // Own CR4.PAE while the illusion is armed: the transfer's own `mov cr4`
  // clears PAE, which must not reach the real CR4 (PG=1 with PAE=0 is an
  // invalid paging state and the next instruction would triple fault).  With
  // PAE in the guest/host mask the write exits, HandleCrAccess keeps the real
  // bit, and the read shadow still reports the guest's own value.  Same rule,
  // and the same measured failure, as the S3/OVMF shadow-paging block in
  // HandleCrAccess.
  //
  if (VmxRead (VMCS_CR4_GUEST_HOST_MASK, &Cr4Mask) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CR4_GUEST_HOST_MASK, (UINTN)(Cr4Mask | (UINTN)BIT5));
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, (UINTN)GuestCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR4, (UINTN)GuestCr4)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR3, (UINTN)Pdpt)) ||
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, (UINTN)RequestedCr0))) {
    return EFI_DEVICE_ERROR;
  }
  //
  // CR4 read shadow: leave the guest's own view alone.  The transfer read CR4
  // into a GPR before its `mov cr0`; that value is what it writes back a few
  // instructions later.
  //

  //
  // No descriptor table, so a real-mode selector operation cannot silently
  // resolve as a protected-mode one: every segment load / far transfer #GPs
  // into VmxWakeRealModeGp.  Between this `mov cr0` and the transfer's far jump
  // the guest executes register-only instructions (rdmsr/wrmsr/mov cr4), so an
  // empty GDT changes nothing it needs.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // RFLAGS: real-mode view (VM=0), RF cleared (we are past the `mov cr0`, not
  // retrying it), bit 1 set.  IF is forced to 0: this window hands control to a
  // 16-bit OS wake vector, which the platform enters with interrupts disabled,
  // and real-mode vectoring through the IVT is not modelled here (a native
  // interrupt would be taken through the 64-bit firmware IDT).  Linux's
  // wakeup_start opens with `cli`.
  //
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);
  Rflags = (UINT64)gGuestCurrent->OrigRflags;
  if ((Rflags & BIT9) != 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 WAKE: the 16-bit transfer ran with IF=1; the ring-0 "
            "view enters it with IF=0 (IVT delivery is not modelled here)\n"));
  }
  Rflags &= ~((UINT64)(BIT17 | BIT9 | BIT16));
  Rflags |= BIT1;

  gGuestCurrent->OrigRip    = RipAfterMov;
  gGuestCurrent->OrigRsp    = (UINT64)(Rsp & 0xFFFF);
  gGuestCurrent->OrigRflags = Rflags;
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_RIP, (UINTN)RipAfterMov)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)Rflags)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RSP, (UINTN)(Rsp & 0xFFFF))) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0))) {
    return EFI_DEVICE_ERROR;
  }

  //
  // Not in long mode.  The transfer's own read-modify-write of EFER.LME lands
  // on exactly the state hardware reaches; presenting LME=0 here is the same
  // choice the thunk and wake-VM86 entries make (no Unrestricted Guest means
  // the real CR0.PG cannot be 0, so the long-mode entry control has to be off
  // while the guest's view says "not paged").  See the "known gaps" note in
  // docs/S3_WAKE_CHAIN_DESIGN.md.
  //
  if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_ENTRY, (UINT32)EntryCtls & ~VM_ENTRY_LONG_MODE);
  }
  VmxSetGuestEfer (Ctx, Ctx->GuestEfer & ~(UINT64)(BIT8 | BIT10));

  if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) == EFI_SUCCESS) {
    (VOID)VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                    (UINT32)(Bitmap | EXCEPTION_BITMAP_GP));
  }

  //
  // Reprogramming CR0/CR3/CR4 here is a paging-mode change the fetch cache
  // cannot see as a guest CR write (same reason as the thunk entry).
  //
  VmxFetchCacheFlushAll ();

  Ctx->WakeRealMode  = TRUE;
  Ctx->WakeGuestMode = TRUE;    // from here on this is a wake guest: a PE=1
                                // write must continue FORWARD
                                // (VmxLeaveWakeGuest), not restore a snapshot
  Ctx->WakeVm86Phase = FALSE;   // ... and it is not in VM86

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 WAKE: 16-bit FACS transfer -> RING-0 real-mode view at "
          "cs.base=0x%lx rip=0x%lx: cr0.real=0x%lx cr0.view=0x%lx "
          "cr4.real=0x%lx cr3=0x%lx (guest cr3 0x%lx deferred) efer=0x%lx - "
          "rdmsr/wrmsr/mov cr4 run at CPL 0, as on hardware\n",
          (UINT64)CsBase, RipAfterMov, GuestCr0, RequestedCr0, GuestCr4,
          Pdpt, (UINT64)Ctx->ShadowCr3, Ctx->GuestEfer));
  return EFI_SUCCESS;
}

/**
  Undo the VM86 HLT park: make the CPU a VM86 guest again and set it active.

  Called from the dispatcher for EVERY exit taken while a halted thunk is
  parked - the interrupt that wakes the CPU, an INIT, a triple fault - so no
  exit handler can observe the synthetic ring-0 protected-mode state.
**/
STATIC
VOID
VmxUnparkVm86Halt (
  IN UINTN  CpuIndex
  )
{
  VMX_CPU_CONTEXT  *Ctx = &gVmxContext[CpuIndex];

  if (!Ctx->Vm86HaltParked) {
    return;
  }
  Ctx->Vm86HaltParked = FALSE;
  //
  // The HLT instruction was already retired (RIP was advanced before the park),
  // so this resumes exactly after it - what the CPU does when HLT completes.
  //
  (VOID)VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x00F3);
  (VOID)VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x00F3);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)Ctx->Vm86HaltRflags);
  (VOID)VmxWrite (VMCS_GUEST_RSP, (UINTN)Ctx->Vm86HaltRsp);
  (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
  gGuestCurrent->OrigRflags = Ctx->Vm86HaltRflags;
  gGuestCurrent->OrigRsp    = (gGuestCurrent->OrigRsp & ~0xFFFFull) |
                              (Ctx->Vm86HaltRsp & 0xFFFF);
  mVm86HaltWakeCount++;
  if (mVm86HaltWakeCount <= SSE42HV_VM86_HALT_DETAILS ||
      (mVm86HaltWakeCount % SSE42HV_VM86_HALT_SUMMARY) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM86: halt woken (%lu wakes) rip=0x%lx\n",
            (UINT64)mVm86HaltWakeCount,
            (UINT64)(gGuestCurrent->OrigRip & 0xFFFF)));
  }
}

//
// (SDM Vol. 3C -27.2.1, Table 27-3):
//   bits 3:0   CR number (0, 1, 4, 8)
//   bits 5:4   access type: 0 = mov to cr, 1 = mov from cr,
//                           2 = clts, 3 = lmsw
//   bits 9:8   (mov to/from cr) source/dest GPR index
//   bit  10    LMSW operand reg (always 0 for our case)
//
// On a successful CR4 write we advance guest RIP by the instruction
// length reported by the VMCS and resume.
//
STATIC
EXIT_ACTION
HandleCrAccess (
  VOID
  )
{
  UINT64  Qual;
  UINTN   CrNum;
  UINTN   AccessType;
  UINTN   SrcReg;
  UINT64  NewCr4;
  UINT64  OldShadow;
  UINTN   InsnLen;
  UINT64  HostOwned;

  if (VmxRead (VMCS_EXIT_QUALIFICATION, &Qual) != EFI_SUCCESS) {
    return ExitActionHalt;
  }

  CrNum      = Qual & 0xF;
  AccessType = (Qual >> 4) & 0x3;
  SrcReg     = (Qual >> 8) & 0xF;

  //
  // v37: a guest write to CR0, CR3 or CR4 is one of the architectural TLB
  // invalidation events.  The instruction-fetch translation cache keys on CR3
  // and CR4 (so an un-intercepted CR4 change could not produce a stale hit
  // either) and is flushed here; CR8/TPR changes no translation, reads do not
  // invalidate, and CLTS only changes CR0.TS.  AccessType 0 = MOV to CRn,
  // 3 = LMSW.
  //
  if (((CrNum == 0) || (CrNum == 3) || (CrNum == 4)) &&
      ((AccessType == 0) || (AccessType == 3))) {
    VmxFetchCacheFlushCpu (VmxGetCurrentCpuIndex ());
  }

  //
  // AP bring-up diagnostic: the SIPI trampoline performs a short sequence of
  // CR accesses (CR4.PAE, CR3 page table, CR0.PG).  A bounded trace of them is
  // the cheapest way to see where a secondary CPU stops, and it cannot flood:
  // 24 lines per AP at most, and only for non-BSP CPUs.
  //
  if (VmxGetCurrentCpuIndex () != 0 && mApCrAccessLogged < 24) {
    mApCrAccessLogged++;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP%lu: CR%lu access=%lu reg=%lu value=0x%lx rip=0x%lx\n",
            (UINT64)VmxGetCurrentCpuIndex (), (UINT64)CrNum, (UINT64)AccessType,
            (UINT64)SrcReg,
            (UINT64)((AccessType == 0) ? X86GetGpr64 ((X86_GPR)SrcReg) : 0),
            (UINT64)gGuestCurrent->OrigRip));
  }

  //
  // N1 (v0.25.10): with the CR0 guest/host mask now host-owning
  // PE/PG/CD/NW, guest writes to CR0 (mov cr0, reg / CLTS / LMSW)
  // trap here too.  We update the read shadow's guest-owned bits so
  // guest reads see what it wrote, but the host-owned bits (PE/PG/
  // CD/NW) are preserved at the host's values - the guest cannot
  // actually clear CR0.PG (which would make the host run unpaged and
  // triple-fault).  This is the standard CR0 shadow-page approach.
  //
  if (CrNum == 0 && (AccessType == 0 || AccessType == 1)) {
    //
    // AccessType 0 = MOV CR0,reg / LMSW (writes); 1 = MOV reg,CR0 (reads).
    // For reads (AccessType 1) the VMCS read shadow is already returned
    // by hardware; nothing to do but advance RIP.  For writes, mirror
    // the guest-owned bits into the shadow.
    //
    if (AccessType == 0) {
      UINT64  NewCr0;
      UINT64  OldShadow0;
      UINT64  PrevShadow0;
      UINT64  CurGuestCr0;
      // PE and PG belong to the GUEST: the SIPI path launches an AP in 32-bit
        // protected mode with paging off, and the guest's own 'mov cr0' that sets
        // PG is how it enters long mode.  Keeping them host-owned dropped that
        // write, so the AP far-jumped at a 64-bit descriptor from a non-paged
        // 32-bit context and #GP'd - every Windows SMP bring-up.
        UINT64  HostOwned0 = CR0_CD | CR0_NW;

      NewCr0 = X86GetGpr64 ((X86_GPR)SrcReg);
      //
      // S3 PI 16-bit FACS transfer (VmxEnterWakeReal / Internal.h).
      //
      // The ring-0 real-mode view is ARMED by the PI re-arm and ENTERED by the
      // first CR0 write after it that clears PE: that write is
      // BootScriptExecutorDxe's AsmTransferControl, whose rdmsr/wrmsr/mov cr4
      // are ring-0 instructions in real mode and must not be turned into a
      // CPL-3 VM86 guest.  The flag is consumed by this first write either way,
      // so a 32/64-bit transfer (which keeps PE=1) cannot leave it set for a
      // later firmware thunk.
      //
      if (gVmxContext[VmxExitCpuIndex ()].S3WakeTransferArmed &&
          !gVmxContext[VmxExitCpuIndex ()].WakeGuestMode &&
          ((NewCr0 & CR0_PE) == 0)) {
        UINTN   TrCpu = VmxExitCpuIndex ();
        UINT64  TrRip = gGuestCurrent->OrigRip;
        UINTN   TrLen = 0;

        gVmxContext[TrCpu].S3WakeTransferArmed = FALSE;
        if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &TrLen) == EFI_SUCCESS &&
            TrLen != 0 && TrLen <= 15) {
          TrRip += TrLen;
        } else {
          TrRip += 3;                     // mov cr0, r32
        }
        if (EFI_ERROR (VmxEnterWakeReal (TrCpu, TrRip, NewCr0))) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] S3 WAKE: the ring-0 real-mode transfer state could "
                  "not be built - halting (never run the OS bare)\n"));
          return ExitActionHalt;
        }
        return ExitActionResume;
      }
      gVmxContext[VmxExitCpuIndex ()].S3WakeTransferArmed = FALSE;
      //
      // The ring-0 real-mode view returns to protected mode: PE=1 continues
      // FORWARD exactly as the wake guest does when it leaves VM86 - keep the
      // guest's own CS base and RIP, give it a legal 16-bit CPL-0 code segment,
      // keep the identity tables (its view still says PG=0) and let it build
      // its own protected mode, page tables and long mode from there.
      //
      if (gVmxContext[VmxExitCpuIndex ()].WakeRealMode &&
          ((NewCr0 & CR0_PE) != 0)) {
        UINTN   PeCpu = VmxExitCpuIndex ();
        UINT64  PeRip = gGuestCurrent->OrigRip;
        UINTN   PeLen = 0;

        if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &PeLen) == EFI_SUCCESS &&
            PeLen != 0 && PeLen <= 15) {
          PeRip += PeLen;
        } else {
          PeRip += 3;
        }
        gVmxContext[PeCpu].WakeRealMode = FALSE;
        VmxLeaveWakeGuest (PeCpu, PeRip, NewCr0);
        return ExitActionResume;
      }
      //
      // Nested protected mode inside a firmware thunk
      // (PcdSse42HvThunkNestedPm): while the thunk guest is in its protected
      // mode phase every CR0 write is a mode switch or the caller's paging
      // transition, not an ordinary guest write.  VM86 is not reachable from
      // here (a VM86 `mov cr0` is a #GP handled by HandleVm86Privileged).
      //
      if (FeaturePcdGet (PcdSse42HvThunkNestedPm) &&
          gVmxContext[VmxExitCpuIndex ()].ThunkGuest) {
        VMX_CPU_CONTEXT      *ThunkCtx = &gVmxContext[VmxExitCpuIndex ()];
        VMX_THUNK_CR0_ACTION  ThunkAct;
        UINTN                 ThunkInsnLen = 0;
        UINT64                ThunkRip;

        if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &ThunkInsnLen) != EFI_SUCCESS ||
            ThunkInsnLen == 0 || ThunkInsnLen > 15) {
          ThunkInsnLen = 3;
        }
        ThunkRip = gGuestCurrent->OrigRip + ThunkInsnLen;
        ThunkAct = VmxThunkCr0Action (NewCr0, ThunkCtx->ThunkCallerCr0,
                                      FALSE, TRUE);
        switch (ThunkAct) {
        case VmxThunkCr0ToVm86:
          if (EFI_ERROR (VmxReenterThunkVm86 (VmxExitCpuIndex (), ThunkRip,
                                              NewCr0))) {
            VmxThunkRejectLoud (VmxExitCpuIndex (),
                                "mov cr0 PE=0 at a CS:IP real mode cannot "
                                "represent", gGuestCurrent->OrigRip, NewCr0);
            return ExitActionHalt;
          }
          return ExitActionResume;
        case VmxThunkCr0Return:
          VmxThunkReturnToCaller (VmxExitCpuIndex (), ThunkRip, NewCr0);
          return ExitActionResume;
        case VmxThunkCr0EndPaging:
          //
          // The caller (unpaged when it entered the thunk) is re-enabling
          // paging for itself: the thunk is over, and the normal PG=1 commit
          // below installs the caller's own deferred CR3.
          //
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] thunk: caller resumed paging at rip=0x%lx "
                  "(cr0=0x%lx, %lu PM entries, %lu VM86 returns) - thunk "
                  "complete, normal paging commit\n",
                  ThunkRip, NewCr0, (UINT64)ThunkCtx->ThunkPmEntries,
                  (UINT64)ThunkCtx->ThunkVm86Returns));
          ThunkCtx->ThunkGuest       = FALSE;
          ThunkCtx->ThunkPm          = FALSE;
          ThunkCtx->ThunkReturnCount++;
          break;
        case VmxThunkCr0ToPaged:
          //
          // The thunk's own 32-bit protected-mode code turned paging on: fall
          // through to the normal CR0 merge, whose PG=1 commit (the SPof block
          // below) installs the guest's ShadowCr3 and gives CR4.PAE back from
          // the guest's shadow.  The thunk continues in paged 32-bit mode on
          // its own page tables; a later PG=0 write re-arms the PG=0 illusion
          // (the SPon block), and PE=0 still goes back to VM86.
          //
          break;
        case VmxThunkCr0ToPm:
          //
          // PE=1/PG=0 in the PM phase: an ordinary CR0 update that keeps the
          // paging-off view.  Fall through to the normal merge below.
          //
          break;
        default:
          VmxThunkRejectLoud (VmxExitCpuIndex (),
                              "mov cr0 with PG=1 inside the thunk",
                              gGuestCurrent->OrigRip, NewCr0);
          return ExitActionHalt;
        }
      }
      if (VmxRead (VMCS_CR0_READ_SHADOW, &OldShadow0) != EFI_SUCCESS) {
        return ExitActionHalt;
      }
      PrevShadow0 = OldShadow0;
      //
      // A guest `mov cr0` that changes the PE or PG bit it can see is a mode
      // transition: log the whole triplet (this is where the Windows boot's
      // PG=0 / PG=1 writes show up).  Everything else about the CR0 path is
      // routine and stays silent.
      //
      if (((PrevShadow0 ^ NewCr0) & (CR0_PE | BIT31)) != 0) {
        VmxTraceModeEvent ("CR0w", NewCr0, PrevShadow0, 0);
      }
      //
      // K2 (v0.25.10 fix): the prior code updated ONLY the read shadow.
      // The CPU uses VMCS_GUEST_CR0 (not the shadow) to drive the
      // guest's actual execution - CR0.TS (FPU trap), CR0.EM (x87
      // emulate), CR0.MP (WAIT alignment), CR0.AM, CR0.WP.  Guest
      // writes to those bits were silently dropped from the live
      // guest CR0, so the guest's CLTS / MOV CR0 had no effect on
      // execution.  Now merge the guest-owned bits from NewCr0 into
      // both the shadow AND VMCS_GUEST_CR0 (preserving the host-
      // owned bits in GUEST_CR0).
      //
      //
      // V32/C2.3: the READ SHADOW is the guest's own view and must be exactly
      // what the guest wrote - CD/NW included.  Those two bits are host-owned
      // in the REAL CR0 (caching must stay on for the hypervisor's identity
      // map, so GUEST_CR0 keeps the host value), but dropping them from the
      // shadow as well makes a guest read back a CR0 that differs from the one
      // it just wrote.  Windows' MTRR/PAT sequence writes CR0.CD, reads CR0
      // back and branches on the value; the old merge below silently reverted
      // CD/NW in the shadow.
      //
      OldShadow0 = NewCr0;
      VmxWrite (VMCS_CR0_READ_SHADOW, OldShadow0);
      if (VmxRead (VMCS_GUEST_CR0, &CurGuestCr0) != EFI_SUCCESS) {
        return ExitActionHalt;
      }
      CurGuestCr0 = (CurGuestCr0 & HostOwned0) | (NewCr0 & ~HostOwned0);
        //
        // The REAL state must stay legal: CR0_FIXED0 requires PG, and there is no
        // Unrestricted Guest here, so a guest CR0 with PG=0 fails VM entry.  The
        // read shadow above already carries what the guest asked for, so forcing
        // PE|PG here only affects what the CPU executes.  CR3 is switched to the
        // identity tables in the shadow-paging block below, which keeps the
        // guest's "unpaged" accesses translating 1:1.
        //
        CurGuestCr0 |= CR0_PE | BIT31;
      //
      // V23-5: the value the processor actually loads must satisfy the
      // IA32_VMX_CR0_FIXED0/FIXED1 contract, whichever path composed it.
      // Apply the architectural formula - (Value | Fixed0) & Fixed1 - to the
      // REAL guest CR0 only: the read shadow above deliberately keeps the
      // guest's own view (the PG=0/PAE=0 illusion).  Without this, a guest
      // value that is legal in the shadow but not in the live CR0 turns into
      // a reason-33 VM-entry failure instead of a defined guest state.
      //
      {
        UINT64  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
        UINT64  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);

        CurGuestCr0 = (CurGuestCr0 | Cr0Fixed0) & Cr0Fixed1;
      }
      VmxWrite (VMCS_GUEST_CR0, CurGuestCr0);
        //
        // Real-mode thunk: the guest cleared CR0.PE.  A UG-less CPU cannot run
        // a guest with PE=0 (CR0_FIXED0), so hand it the same 16-bit environment
        // through VM86 (PE=1/PG=1 on the identity tables).  The VM86 path owns
        // the whole guest state including the RIP advance, so resume directly
        // and skip the shadow-paging block - that one is for PE=1/PG=0 loaders.
        //
        if ((NewCr0 & CR0_PE) == 0) {
          //
          // S3 wake chain: the OS's wake code goes back to real mode here (Linux
          // repairs DS/ES/SS this way), so it must re-enter VM86 with the
          // FORWARD-CONTINUATION entry - the guest's own CS base and RIP, no
          // long-mode snapshot.  VmxEnterVm86RealMode would snapshot the
          // hypervisor's long-mode state and rebuild the guest from it.
          //
          {
            UINTN  CrCpu = VmxExitCpuIndex ();

            if (gVmxContext[CrCpu].WakeGuestMode) {
              UINTN   CrInsnLen = 0;
              UINT64  CrRip     = gGuestCurrent->OrigRip;

              if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &CrInsnLen) != EFI_SUCCESS ||
                  CrInsnLen == 0 || CrInsnLen > 15) {
                CrInsnLen = 3;
              }
              CrRip += CrInsnLen;
              if (EFI_ERROR (VmxEnterWakeVm86 (CrCpu, CrRip))) {
                DEBUG ((DEBUG_ERROR,
                        "[Sse42Hv] S3 WAKE: VM86 re-entry failed - halting\n"));
                return ExitActionHalt;
              }
              return ExitActionResume;
            }
          }
          //
          // Bounds-check the index before it becomes an array subscript: a
          // processor whose APIC ID is not in the MP map has no vCPU slot, and
          // VmxEnterVm86RealMode() dereferences (and VmxSnapshotLongMode()
          // fills) &gVmxContext[CpuIndex], so the sentinel would write ~40
          // fields past the end of the array.
          //
          UINTN  ThunkCpu = VmxGetCurrentCpuIndex ();

          if (ThunkCpu >= SSE42HV_MAX_VCPU) {
            return ExitActionHalt;
          }
          //
          // Nested-PM bookkeeping: the caller's CR0 is what the shadow held
          // BEFORE this write.  It is what the thunk's entry code saved and what
          // its epilogue will write back, so it is the value the completion test
          // compares against (see ThunkCallerCr0 in Internal.h).
          //
          gVmxContext[ThunkCpu].ThunkCallerCr0 = PrevShadow0;
          if (EFI_ERROR (VmxEnterVm86RealMode (ThunkCpu))) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] thunk: VM86 entry failed - halting\n"));
            return ExitActionHalt;
          }
          return ExitActionResume;
        }
        //
        // Shadow paging (always compiled in; the PcdSse42HvShadowPaging this
        // path used to name was removed as a dead PCD -
        // docs/V48_AUDIT_FIXES.md L-13).
        //
        // A legal guest here always has PG=1: CR0_FIXED0 contains PG and this CPU
        // has no Unrestricted Guest.  A guest that wants paging off (legacy boot
        // protocols, 16/32-bit loaders) therefore cannot be given it literally.
        // We keep the real state legal - PG=1, PAE=1, CR3 -> identity tables -
        // and let the read shadow report PG=0/PAE=0, so the guest believes what
        // it asked for while its "unpaged" accesses translate 1:1.
        //
        // The decision MUST come from NewCr0 (what the guest wrote).  Using the
        // merged value never fires: PG is not host-owned, so the merge keeps the
        // real PG=1.
        //
        {
          UINTN  SpCpu = VmxGetCurrentCpuIndex ();
          if (SpCpu < SSE42HV_MAX_VCPU) {
            if ((NewCr0 & BIT31) == 0 && !gVmxContext[SpCpu].ShadowPaging) {
              UINTN   SpCr3 = 0;
              UINT64  SpCr4 = 0;
              UINTN   SpIdent = 0;
              if (VmxRead (VMCS_GUEST_CR3, &SpCr3) == EFI_SUCCESS) {
                gVmxContext[SpCpu].ShadowCr3 = (UINT64)SpCr3;
              }
              gVmxContext[SpCpu].ShadowPaging = TRUE;
              SpIdent = (gVmxHostBlock.Pdpt32Phys != 0) ? gVmxHostBlock.Pdpt32Phys
                                                        : gVmxHostBlock.Pml4Phys;
              VmxWrite (VMCS_GUEST_CR3, SpIdent);
              if (VmxRead (VMCS_GUEST_CR4, &SpCr4) == EFI_SUCCESS) {
                VmxWrite (VMCS_GUEST_CR4, SpCr4 | BIT5);
              }
              //
              // S3/OVMF: own CR4.PAE while the illusion is armed.  Every
              // 64->32-bit transition thunk clears PG first and PAE later
              // (`AsmDisablePaging64`: mov cr0 PG=0 / wrmsr LME=0 / mov cr4
              // PAE=0).  PAE is NOT in the base guest/host mask, so the
              // processor applies that CR4 write NATIVELY: real PAE=0 while
              // real CR0.PG is forced to 1 is an invalid paging state, and
              // the next instruction triple-faults.  Measured on OVMF's S3
              // resume (AsmDisablePaging64 at 0x3FF8D397, triple fault at
              // 0x3FF8D39A, VMCS CR4=0x2640 - PAE gone).  With PAE masked,
              // the write exits, HandleCrAccess forces the real bit and the
              // read shadow still reports the guest's own value.
              //
              {
                UINTN  SpCr4Mask = 0;

                if (VmxRead (VMCS_CR4_GUEST_HOST_MASK, &SpCr4Mask) == EFI_SUCCESS) {
                  (VOID)VmxWrite (VMCS_CR4_GUEST_HOST_MASK,
                                  (UINTN)(SpCr4Mask | BIT5));
                }
              }
              VmxRefreshEferMsrList (&gVmxContext[SpCpu]);
              //
              // The moment the "PG=0 illusion" arms.  It used to be a
              // DEBUG_WARN line, which this firmware's debug mask filters
              // out, so the WinPE log showed the deferred CR3 being
              // committed with no record of the illusion ever being armed.
              //
              VmxTraceModeEvent ("SPon", NewCr0,
                                 gVmxContext[SpCpu].ShadowCr3, (UINT64)SpIdent);
              //
              // The guest has already executed the thunk's pushes (they precede
              // the CR0 write), so this prints RSP and the slot the matching
              // pop will consume.  Bounded; see VmxTraceIllusionStack().
              //
              VmxTraceIllusionStack ("PUSH");
#if SSE42HV_WINPE_THUNK_SRC
              //
              // Rig-specific: where the value the thunk is about to call comes
              // from (null BIOS-call gate in the Windows OS loader).  One-shot.
              //
              VmxTraceWinpeThunkSource ();
#endif
#if SSE42HV_STEP_TRACE
              //
              // Diagnostic: follow the guest's first instructions in the
              // illusion - this is exactly the mode switch that ends in a wild
              // branch on the Windows boot path.
              //
              VmxStepTraceArm (SSE42HV_STEP_TRACE_COUNT);
#endif
            } else if ((NewCr0 & BIT31) != 0 && gVmxContext[SpCpu].ShadowPaging) {
              gVmxContext[SpCpu].ShadowPaging = FALSE;
              if (gVmxContext[SpCpu].ShadowCr3 != 0) {
                VmxWrite (VMCS_GUEST_CR3, (UINTN)gVmxContext[SpCpu].ShadowCr3);
              }
              //
              // Stop owning CR4.PAE now that the real paging state is the
              // guest's again, and give the live field back the PAE the guest
              // itself asked for (legacy 32-bit paging with PG=1 is legal with
              // PAE clear).  Leaving PAE masked would keep silently overriding
              // every later CR4 write of a normal long-mode guest.
              //
              {
                UINTN  SpCr4Mask = 0;
                UINTN  SpCr4Real = 0;
                UINTN  SpCr4Shadow = 0;

                if (VmxRead (VMCS_CR4_GUEST_HOST_MASK, &SpCr4Mask) == EFI_SUCCESS) {
                  (VOID)VmxWrite (VMCS_CR4_GUEST_HOST_MASK,
                                  (UINTN)(SpCr4Mask & ~(UINTN)BIT5));
                }
                if ((VmxRead (VMCS_GUEST_CR4, &SpCr4Real) == EFI_SUCCESS) &&
                    (VmxRead (VMCS_CR4_READ_SHADOW, &SpCr4Shadow) == EFI_SUCCESS)) {
                  (VOID)VmxWrite (VMCS_GUEST_CR4,
                                  (UINTN)((SpCr4Real & ~(UINTN)BIT5) |
                                          (SpCr4Shadow & BIT5)));
                }
              }
              VmxRefreshEferMsrList (&gVmxContext[SpCpu]);
              VmxTraceModeEvent ("SPof", NewCr0,
                                 gVmxContext[SpCpu].ShadowCr3, 0);
            }
          }
        }

      //
      // Re-derive EFER.LMA from the CR0 the processor will actually load
      // (VMCS_GUEST_CR0, PG included) and EFER.LME.  LMA is read-only
      // architecturally: it follows CR0.PG & EFER.LME, and our VM-entry
      // MSR-load list reloads EFER on every entry, so a stale LMA bit either
      // clears the IA-32e entry control for a long-mode guest or leaves it set
      // for a guest that turned paging off - both fail VM entry with invalid
      // guest state.  This covers the PG=1 case too: a guest that left LME set
      // while paging was off gets LMA=1 back the moment it sets PG (the old
      // code only ever CLEARED LMA, so such a guest could never enter long
      // mode).  Note the "PG cleared" test uses VMCS_GUEST_CR0, not
      // CurGuestCr0: with shadow paging the real PG stays 1 on purpose.
      //
      VmxSyncGuestLma (&gVmxContext[VmxExitCpuIndex ()]);
    }
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS) {
      InsnLen = 3;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  //
  // CLTS (access type 2, CR0) and LMSW (access type 3, CR0): both touch
  // only CR0.TS (a guest-owned bit we don't host-own), so they would
  // not normally trap.  Handle them defensively anyway - mirror the
  // shadow and advance RIP.
  //
  if (CrNum == 0 && (AccessType == 2 || AccessType == 3)) {
    UINT64  Shadow0;
    UINT64  CurGuestCr0;
    if (VmxRead (VMCS_CR0_READ_SHADOW, &Shadow0) != EFI_SUCCESS) {
      Shadow0 = 0;
    }
    if (AccessType == 2) {
      Shadow0 &= ~BIT3;            // CR0.TS = 0 (CLTS)
      } else {
        //
        // LMSW: the SDM puts the source operand in exit-qualification bits
        // 31:16, so the low 4 bits of CR0 come from there - not from a GPR
        // (the register field is meaningless for the memory form) and not from
        // GUEST_LINEAR_ADDR, which in this VMM is a host pointer.
        //
        UINTN  LmswQual = 0;
        if (VmxRead (VMCS_EXIT_QUALIFICATION, &LmswQual) == EFI_SUCCESS) {
          Shadow0 = (Shadow0 & ~(UINT64)0xF) | ((LmswQual >> 16) & 0xF);
        }
        //
        // Nested PM inside a firmware thunk: LMSW can clear CR0.PE, and this
        // path has no VM86 transition (it just masks PE back on through
        // CR0_FIXED0, i.e. it would silently ignore the guest's real-mode
        // request).  Refuse it instead: a BIOS that leaves protected mode with
        // LMSW is a transition this model does not implement.
        //
        if (FeaturePcdGet (PcdSse42HvThunkNestedPm) &&
            (VmxExitCpuIndex () < SSE42HV_MAX_VCPU) &&
            gVmxContext[VmxExitCpuIndex ()].ThunkGuest &&
            (Shadow0 & CR0_PE) == 0) {
          VmxThunkRejectLoud (VmxExitCpuIndex (),
                              "LMSW cleared CR0.PE inside the thunk",
                              gGuestCurrent->OrigRip, Shadow0);
          return ExitActionHalt;
        }
      }
    VmxWrite (VMCS_CR0_READ_SHADOW, Shadow0);
    //
    // K2 (v0.25.10 fix): CLTS clears CR0.TS, which the CPU reads from
    // VMCS_GUEST_CR0 to decide whether to trap FPU instructions.  The
    // prior code updated only the shadow, so the guest's CLTS had no
    // effect on FPU trapping - the CPU kept injecting #NM.  Mirror
    // the TS change into VMCS_GUEST_CR0.
    //
    if (VmxRead (VMCS_GUEST_CR0, &CurGuestCr0) == EFI_SUCCESS) {
      if (AccessType == 2) {
        CurGuestCr0 &= ~BIT3;
      } else {
        CurGuestCr0 = (CurGuestCr0 & ~(UINT64)0xF) | (Shadow0 & 0xF);   // LMSW: same value as the shadow
      }
      //
      // V34 (audit 2.9): apply the same IA32_VMX_CR0_FIXED0/FIXED1 hardening
      // the MOV CR0 path applies.  LMSW can clear CR0.PE (bit 0) and PE is in
      // CR0_FIXED0 on this CPU class - writing the guest's value through
      // unmasked turns the next VM entry into a reason-33 "invalid guest
      // state" (or, on a part that accepts it, leaves the live CR0 disagreeing
      // with the read shadow).  (Value | FIXED0) & FIXED1 is exactly what the
      // guest's `mov cr0, reg` produces, so the two write paths cannot
      // disagree about the live state.
      //
      {
        UINT64  LmswFixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
        UINT64  LmswFixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);

        CurGuestCr0 = (CurGuestCr0 | LmswFixed0) & LmswFixed1;
      }
      VmxWrite (VMCS_GUEST_CR0, CurGuestCr0);
    }
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS ||
        InsnLen == 0 || InsnLen > 15) {
      //
      // v52 (audit H-3): never guess an instruction length and then use it to
      // advance guest RIP - the old `InsnLen = 2` fallback could skip into the
      // middle of the next instruction.  The field is always valid on a CR
      // access exit; failing to read it is a hypervisor bug, so fail loudly.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CLTS/LMSW: unreadable exit instruction length - "
              "halting instead of guessing\n"));
      return ExitActionHalt;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  //
  // FIX (audit #3): CR3 load/store exiting is mandatory on Penryn (no
  // TRUE_PROCBASED_CTLS), so every guest MOV to/from CR3 lands here.
  // CR8 is handled the same way for completeness.
  //
  if (CrNum == 3 && (AccessType == 0 || AccessType == 1)) {
    UINTN   SpCpu  = VmxGetCurrentCpuIndex ();
    BOOLEAN Shadow = SpCpu < SSE42HV_MAX_VCPU &&
                     gVmxContext[SpCpu].ShadowPaging;
    //
    // CR3 read/write trace (bounded).  The audit question this answers is
    // whether a guest `mov reg, cr3` ever returns something other than what the
    // VMCS holds (a stale shadow) - the "KSPECIAL.Cr3 reads 0x1AD000" lead.
    // First 8 of each direction in full, then every 4096th, so it stays
    // bounded on a 700 s boot that switches CR3 tens of thousands of times.
    //
    // V32/A2: this is DEBUG_ERROR, i.e. it printed in every shipped build.  A
    // ~100 character line at 115200 baud is ~8.7 ms inside VMX root with IF=0,
    // so it is now behind PcdSse42HvHotPathTrace (default FALSE) and a
    // production build contains no trace code at all.
    //
    if (FeaturePcdGet (PcdSse42HvHotPathTrace)) {
      mCrAccessLogged++;
      if (mCrAccessLogged <= 8 || (mCrAccessLogged % 4096) == 0) {
        UINTN  LiveNow = 0;
        (VOID)VmxRead (VMCS_GUEST_CR3, &LiveNow);
        if (AccessType == 0) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] CR3w #%u cpu%lu rip=0x%lx reg=%lu new=0x%lx "
                  "liveBefore=0x%lx shadowPaging=%u shadowCr3=0x%lx\n",
                  (UINT32)mCrAccessLogged, (UINT64)SpCpu,
                  (UINT64)gGuestCurrent->OrigRip, (UINT64)SrcReg,
                  (UINT64)X86GetGpr64 ((X86_GPR)SrcReg), (UINT64)LiveNow,
                  (UINT32)(Shadow ? 1 : 0),
                  (UINT64)((SpCpu < SSE42HV_MAX_VCPU) ? gVmxContext[SpCpu].ShadowCr3 : 0)));
        } else {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] CR3r #%u cpu%lu rip=0x%lx reg=%lu live=0x%lx "
                  "shadowPaging=%u shadowCr3=0x%lx -> returned=0x%lx\n",
                  (UINT32)mCrAccessLogged, (UINT64)SpCpu,
                  (UINT64)gGuestCurrent->OrigRip, (UINT64)SrcReg,
                  (UINT64)LiveNow, (UINT32)(Shadow ? 1 : 0),
                  (UINT64)((SpCpu < SSE42HV_MAX_VCPU) ? gVmxContext[SpCpu].ShadowCr3 : 0),
                  (UINT64)((Shadow && SpCpu < SSE42HV_MAX_VCPU)
                             ? gVmxContext[SpCpu].ShadowCr3 : LiveNow)));
        }
      }
    }
    if (AccessType == 0) {
      UINT64   NewCr3 = X86GetGpr64 ((X86_GPR)SrcReg);
      UINTN    Cr3CsAr = 0;
      BOOLEAN  Cr3LongMode = FALSE;

      //
      // v46: the guest value must be valid BEFORE it is written to the VMCS.
      // MOV CR3 faults with #GP(0) at the instruction when a reserved bit is
      // set; writing it through instead makes the NEXT VM entry fail with
      // reason 33 (invalid guest state), and the repair ladder then injects a
      // #GP at the RIP AFTER the instruction (the handler had already advanced
      // it).  Native silicon leaves the instruction unretired, so validate and
      // raise #GP(0) from here with RIP untouched.
      //
      // Operand width: MOV to CR3 is 64-bit only when CS.L = 1.  In
      // compatibility mode and legacy protected mode it is a 32-bit operand,
      // so the upper half of the GPR must be discarded - writing a dirty RAX
      // upper half into the 64-bit GUEST_CR3 field is itself a reason-33
      // source on a 32-bit AP trampoline.
      //
      if (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &Cr3CsAr) == EFI_SUCCESS) {
        Cr3LongMode = (BOOLEAN)((Cr3CsAr & BIT13) != 0);
      }
      if (!Cr3LongMode) {
        NewCr3 &= (UINT64)0xFFFFFFFFu;
      } else {
        UINT32  Cr3MaxPhy = 0;
        UINT32  Cr3MaxPhyAddr;

        AsmCpuid (0x80000008, &Cr3MaxPhy, NULL, NULL, NULL);
        Cr3MaxPhyAddr = Cr3MaxPhy & 0xFFu;
        //
        // 0 means the leaf is unimplemented; the driver's CPUID contract
        // (CpuidClampMaxPhyaddr) is 36 bits, and every supported part is at
        // least 32, so clamp into [36,52] rather than trusting a garbage 0.
        //
        if ((Cr3MaxPhyAddr < 32u) || (Cr3MaxPhyAddr > 52u)) {
          Cr3MaxPhyAddr = 36;
        }
        if (!VmxCr3ValueIsLegal (NewCr3, TRUE, Cr3MaxPhyAddr)) {
          STATIC UINTN  mCr3ReservedLogs;
          mCr3ReservedLogs++;
          if (mCr3ReservedLogs <= 4 || (mCr3ReservedLogs % 256) == 0) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] MOV CR3: value 0x%lx has reserved bits set above "
                    "MAXPHYADDR=%u at rip=0x%lx - injecting #GP(0) with RIP "
                    "unadvanced (native semantic; %lu)\n",
                    NewCr3, Cr3MaxPhyAddr,
                    (UINT64)gGuestCurrent->OrigRip, (UINT64)mCr3ReservedLogs));
          }
          return VmxInjectGuestGp0 ();
        }
      }
      if (Shadow) {
        //
        // Shadow paging is active: the live CR3 is the identity table.  Keep
        // the guest's real page-table base in the shadow so it is restored
        // when the guest re-enables PG, instead of clobbering the identity
        // CR3 the PG=0 illusion depends on.
        //
        {
          UINT64  PrevSaved = gVmxContext[SpCpu].ShadowCr3;
          gVmxContext[SpCpu].ShadowCr3 = (UINT64)NewCr3;
          VmxTraceModeEvent ("CR3s", (UINT64)NewCr3, PrevSaved, 0);
        }
      } else {
        UINTN  OldLive = 0;
        BOOLEAN HaveOld = (VmxRead (VMCS_GUEST_CR3, &OldLive) == EFI_SUCCESS);
        if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR3, NewCr3))) {
          return ExitActionHalt;
        }
        //
        // S3 PI: the firmware AP has just installed its own page table - this
        // is the last VM exit before its `mov rsp` / `cli` / `monitor` /
        // `mwait`.  The VM86 phase's interrupt arming and a drained
        // interrupt-window queue both call VmxSetHaltMwaitExiting(FALSE), and
        // that helper keeps only the HLT bit while ApHltWatch owns the CPU
        // (the firmware loop takes the MWAIT path, not the HLT one), so the
        // bit this launch armed can be gone by the time the loop halts.
        // Re-arm both here: the very next halt must come back to
        // VmxParkS3FirmwareAp instead of executing natively under a page
        // table the resumed OS is about to overwrite.
        //
        if (gVmxContext[SpCpu].S3FirmwareAp) {
          VmxSetHaltMwaitExiting (TRUE);
        }
        if (!HaveOld || (UINTN)OldLive != NewCr3) {
          VmxTraceModeEvent ("CR3w", (UINT64)NewCr3,
                             HaveOld ? (UINT64)OldLive : 0xFFFFFFFFFFFFFFFFULL, 0);
        }
      }
    } else {
      UINTN  Cur = 0;
      if (Shadow) {
        Cur = (UINTN)gVmxContext[SpCpu].ShadowCr3;
      } else if (EFI_ERROR (VmxRead (VMCS_GUEST_CR3, &Cur))) {
        return ExitActionHalt;
      }
      X86SetGpr64 ((X86_GPR)SrcReg, (UINT64)Cur);
    }
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
      InsnLen = 3;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  if (CrNum == 8 && (AccessType == 0 || AccessType == 1)) {
    UINT64  V;
    UINTN   Cr8Cpu = VmxGetCurrentCpuIndex ();
    if (AccessType == 0) {
      V = X86GetGpr64 ((X86_GPR)SrcReg);
      //
      // CR8 contains only the 4-bit TPR: bits 63:4 are reserved and a write
      // with any of them set raises #GP(0) in 64-bit mode (SDM Vol. 2B, MOV to
      // CR8, "If an attempt is made to write a 1 to any reserved bit in CR8").
      // The previous code masked the value with 0xF, silently accepting an
      // illegal write instead of faulting; a guest probing the TPR width would
      // see the wrong architecture and a real mode-setting bug would be hidden.
      //
      if ((V & ~(UINT64)0xF) != 0) {
        return VmxInjectGuestGp0 ();
      }
      //
      // V30-C: this path only runs if CR8-load exiting is ever armed.  Publish
      // the guest's new TPR into the exit-path shadow as well, or the restore
      // at the end of VmxExitDispatch would undo the write the guest just made.
      //
      if (Cr8Cpu < SSE42HV_MAX_VCPU) {
        mGuestCr8[Cr8Cpu] = V;
      }
      VmxWriteCr8 (V);
      //
      // V34 (audit 2.1): a TPR change can make a queued (VM86-era) vector
      // deliverable again - or block it.  Re-evaluate the queue here so the
      // window is armed exactly when the LAPIC would deliver: the window exit
      // is the retry point that keeps a blocked vector from waiting for an
      // unrelated VM exit.
      //
      {
        UINT32  Cr8Queued;

        if ((Cr8Cpu < SSE42HV_MAX_VCPU) &&
            VmxPeekInterrupt ((UINT32)Cr8Cpu, &Cr8Queued)) {
          if (VmxVectorAllowedByTpr (Cr8Queued)) {
            VmxSetInterruptWindowExiting (TRUE);
            VmxSetHaltMwaitExiting (TRUE);
          } else {
            VmxSetInterruptWindowExiting (FALSE);
          }
        }
      }
    } else {
      //
      // The architectural value is the shadow taken at exit entry: physical CR8
      // is shared with root and may already have been changed by a root-mode
      // call in this exit.
      //
      V = (Cr8Cpu < SSE42HV_MAX_VCPU) ? mGuestCr8[Cr8Cpu] : VmxReadCr8 ();
      X86SetGpr64 ((X86_GPR)SrcReg, V);
    }
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
      InsnLen = 3;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  if (CrNum != 4 || AccessType != 0) {
    //
    // Not a `mov cr4, reg` - we don't expect to trap anything else,
    // since only CR4.OSXSAVE is host-owned.  Fall through to the
    // unhandled-exit policy.
    //
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CR access: unexpected CR%lu access type %lu\n",
            CrNum, AccessType));
    #endif
    if (FeaturePcdGet (PcdSse42HvHaltOnUnhandledExit)) {
      return ExitActionHalt;
    }
    return ExitActionResume;
  }

  //
  // Read the source GPR the guest wrote.  SrcReg indexes the same
  // X86_GPR enum (RAX=0, RCX=1, ...).  We only need the low 32 bits
  // of CR4.
  //
  NewCr4 = X86GetGpr32 ((X86_GPR)SrcReg);

  //
  // Read the current CR4 read shadow and update it with the guest's new
  // value.  Only VMXE is excluded here (host state the guest must never see);
  // OSXSAVE is guest-owned IN THE SHADOW and must track the guest's write,
  // because CPUID.01H:ECX[27] reports it and Windows verifies that 0 -> 1
  // transition before enabling XSAVE.  The real CR4 below is a different
  // story: there OSXSAVE stays host-owned because the hardware cannot load it.
  //
  if (VmxRead (VMCS_CR4_READ_SHADOW, &OldShadow) != EFI_SUCCESS) {
    return ExitActionHalt;
  }

    //
    // CR4.VMXE belongs to the host: if the guest is allowed to clear it, the
    // very next VM entry fails with "invalid guest state" (CR4_FIXED0 has
    // VMXE) and the machine dies.  Every other bit - OSXSAVE included - is
    // reflected into the shadow so the guest reads back exactly what it wrote.
    //
    HostOwned = CR4_VMXE;
  OldShadow = (OldShadow & HostOwned) | (NewCr4 & ~HostOwned);

  VmxWrite (VMCS_CR4_READ_SHADOW, OldShadow);

  //
  // K2 (v0.25.10 fix): the prior code updated ONLY the CR4 read shadow.
  // VMCS_GUEST_CR4 drives the guest's actual execution - CR4.PAE (paging
  // mode), CR4.PSE (4 MB pages), CR4.PGE (global pages), CR4.SMEP/SMAP,
  // CR4.OSFXSR.  Guest writes to those bits were silently dropped from
  // the live guest CR4, so the guest's CR4 writes had no effect on
  // execution.  Now merge the guest-owned bits into VMCS_GUEST_CR4
  // (preserving the host-owned OSXSAVE bit).
  //
  {
    UINT64  CurGuestCr4;
    UINT64  RealHostOwned = CR4_OSXSAVE | CR4_VMXE;

    if (VmxRead (VMCS_GUEST_CR4, &CurGuestCr4) == EFI_SUCCESS) {
      //
      // The live CR4 keeps OSXSAVE and VMXE host-owned: OSXSAVE because the
      // host has no XSAVE (CR4_FIXED1[18]=0 on a Core 2) and loading it would
      // #GP in root mode, VMXE because VM entry fails without it.  The read
      // shadow is where the guest's own OSXSAVE write is reported (above), so
      // the two intentionally differ.
      //
      CurGuestCr4 = (CurGuestCr4 & RealHostOwned) |
                    ((UINT64)NewCr4 & ~RealHostOwned);
        //
        // While shadow paging is active the REAL CR4 must keep PAE set: the
        // identity tables are 4-level and PG is forced on, so PAE=0 would be an
        // inconsistent guest state.  The guest's own view is in the read shadow.
        //
        if (gVmxContext[VmxExitCpuIndex ()].ShadowPaging) {
          CurGuestCr4 |= BIT5;
        }
      //
      // V23-5: same FIXED0/FIXED1 hardening as CR0.  This is what keeps a
      // guest bit the processor does not actually support (e.g. an OSXSAVE
      // the VMM advertises only in the read shadow, or a VMXE the guest tried
      // to clear) from turning the next entry into a reason-33 failure: the
      // live CR4 gets the architectural mask, the guest's view stays in the
      // read shadow.
      //
      // v49 (audit 3.10): the architecture raises #GP(0) when a write clears a
      // FIXED0 bit or sets a FIXED1-clear bit; this code MASKS instead.  That
      // is deliberate and load-bearing for exactly one bit: CR4.OSXSAVE.  The
      // driver advertises CPUID.1:ECX.XSAVE/OSXSAVE (Windows 11 requires
      // them) while the real Wolfdale CR4_FIXED1[18] is 0, so the guest's
      // legal OSXSAVE=1 must be accepted into the read shadow and dropped from
      // the live field - a #GP there would break the OSXSAVE contract.  VMXE
      // is host-owned for the same entry-validity reason.  Every other CR4 bit
      // the guest can write is already inside the fixed set, so a conforming
      // guest never observes the difference; a guest inventing a
      // non-advertised bit gets it silently merged rather than #GP, which is
      // the accepted "be liberal" deviation documented in the audit.
      //
      {
        UINT64  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
        UINT64  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);

        CurGuestCr4 = (CurGuestCr4 | Cr4Fixed0) & Cr4Fixed1;
      }
      VmxWrite (VMCS_GUEST_CR4, CurGuestCr4);
    }
  }

  //
  // Advance guest RIP past the `mov cr4, rax` (3 bytes: 0F 22 E0..).
  // Use the instruction length the VMCS reports rather than decoding.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS) {
    InsnLen = 3;
  }
  gGuestCurrent->OrigRip += InsnLen;

  VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
  VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
  VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
  return ExitActionResume;
}

//
// Deliver the architectural fault that the guest-memory walker recorded
// (see Emulator.h).  Used by the string-I/O path: if the guest buffer is
// not mapped, the guest must observe #PF with the right CR2 and error
// code instead of the host halting.
//
STATIC
EXIT_ACTION
InjectEmulatorFault (
  VOID
  )
{
  UINT8   Vector;
  UINT32  ErrorCode;
  UINT64  Cr2;

  if (!EmulatorGetPendingFault (&Vector, &ErrorCode, &Cr2)) {
    //
    // The memory helper failed without classifying a guest fault - most
    // likely a host-side physical read failure.  Nothing sensible can be
    // injected.
    //
    return ExitActionHalt;
  }
  if (Vector == VECTOR_PF) {
    //
    // Same per-CPU CR2 shadow as the generic re-injection path; the index is
    // checked because the write is a raw array subscript, not a masked one.
    //
    UINTN  FaultCpu = VmxGetCurrentCpuIndex ();

    if (FaultCpu >= SSE42HV_MAX_VCPU) {
      return ExitActionHalt;
    }
    mGuestCr2PerCpu[FaultCpu] = Cr2;
    AsmWriteCr2 (Cr2);
  }
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          VM_ENTRY_INTR_ERROR_CODE_VALID | (UINTN)Vector);
  VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, ErrorCode);
  return ExitActionResume;
}

//
// Width of the count register (CX / ECX / RCX) of a REP string-I/O
// instruction.  Unlike SVM, a VMX I/O exit does not report the address size in
// the exit qualification, so it has to be derived: the code segment's L/D bits
// give the default, and an address-size override (0x67) is the only thing that
// changes it.  The instruction is still at RIP (the exit happens before it
// retires), so the legacy prefix bytes are read there; if that read fails the
// default is used, which is exactly what the caller did unconditionally before
// (64-bit only).
//
STATIC
UINT64
StringIoCountMask (
  VOID
  )
{
  UINTN    CsAr      = 0;
  BOOLEAN  LongMode  = FALSE;
  BOOLEAN  Default32 = FALSE;
  UINT8    Bytes[4];
  UINTN    i;
  UINT64   Linear;
  BOOLEAN  AddrSize67 = FALSE;

  if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr))) {
    LongMode  = (BOOLEAN)((CsAr & BIT13) != 0);      // L
    Default32 = (BOOLEAN)((CsAr & BIT14) != 0);      // D/B
  }

  //
  // Long mode: CS base is 0 by architecture.  Elsewhere RIP is an offset into
  // the code segment and the base has to be added to find the instruction.
  //
  Linear = gGuestCurrent->OrigRip;
  if (!LongMode) {
    UINTN  CsBase = 0;

    if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_BASE, &CsBase))) {
      Linear += (UINT64)CsBase;
    }
  }

  if (!EFI_ERROR (EmulatorFetchGuestInstruction (Linear, Bytes, sizeof (Bytes)))) {
    for (i = 0; i < sizeof (Bytes); i++) {
      if (Bytes[i] == 0x67) {
        AddrSize67 = TRUE;
        break;
      }
      //
      // Any byte that is not a legacy prefix ends the prefix run: a REX
      // prefix or the 0x6C..0x6F opcode itself.
      //
      if ((Bytes[i] != 0x66) && (Bytes[i] != 0xF2) && (Bytes[i] != 0xF3) &&
          (Bytes[i] != 0x26) && (Bytes[i] != 0x2E) && (Bytes[i] != 0x36) &&
          (Bytes[i] != 0x3E) && (Bytes[i] != 0x64) && (Bytes[i] != 0x65)) {
        break;
      }
    }
    //
    // A failed read is not a guest fault here: drop whatever the walker
    // recorded and use the architectural default.
    //
    EmulatorClearPendingFault ();
  }

  if (LongMode) {
    return AddrSize67 ? 0xFFFFFFFFull : ~(UINT64)0;
  }
  if (Default32) {
    return AddrSize67 ? 0xFFFFull : 0xFFFFFFFFull;
  }
  return AddrSize67 ? 0xFFFFFFFFull : 0xFFFFull;
}

//
// v52 (audit H-3): decode an I/O instruction's length from its bytes.
//
// The VMCS exit-instruction-length field is valid on an I/O exit, but the old
// code substituted the constant 2 when the read failed.  That is a guess, and
// for a bare 6C/6E/EC/EE (architecturally one byte) it skips the following
// opcode.  This decoder replaces the guess: count the legacy/REX prefixes and
// then the opcode, adding the imm8 byte for the E4-E7 forms.
//
// Pure function, exported for the boot KAT.
//
// @param[in]  Bytes      Instruction bytes.
// @param[in]  Available  Number of valid bytes.
// @param[out] Length     Decoded total instruction length.
//
// @retval TRUE   an I/O instruction was decoded and Length is set.
// @retval FALSE  the bytes are not one of the I/O forms (or run out).
//
BOOLEAN
VmxIoInsnLengthFromBytes (
  IN  CONST UINT8  *Bytes,
  IN  UINTN        Available,
  OUT UINTN        *Length
  )
{
  UINTN  i = 0;
  UINT8  Opcode;

  if ((Bytes == NULL) || (Length == NULL)) {
    return FALSE;
  }
  while (i < Available) {
    UINT8  B = Bytes[i];

    if ((B == 0x26) || (B == 0x2E) || (B == 0x36) || (B == 0x3E) ||
        (B == 0x64) || (B == 0x65) || (B == 0x66) || (B == 0x67) ||
        (B == 0xF0) || (B == 0xF2) || (B == 0xF3) ||
        ((B >= 0x40) && (B <= 0x4F))) {
      i++;
      continue;
    }
    break;
  }
  if (i >= Available) {
    return FALSE;
  }
  Opcode = Bytes[i];
  if ((Opcode >= 0xE4) && (Opcode <= 0xE7)) {
    *Length = i + 2;                       // opcode + imm8
    return (BOOLEAN)(i + 2 <= Available);
  }
  if (((Opcode >= 0xEC) && (Opcode <= 0xEF)) ||
      ((Opcode >= 0x6C) && (Opcode <= 0x6F))) {
    *Length = i + 1;
    return TRUE;
  }
  return FALSE;
}

/**
  The exit instruction length for an I/O exit, or 0 if it cannot be established.

  Primary source is the VMCS field (architecturally valid on every I/O exit);
  the decode above is the fallback, and 0 means "unknown - the caller must
  halt loudly rather than guess".
**/
STATIC
UINTN
VmxIoInsnLengthOrZero (
  VOID
  )
{
  UINTN   InsnLen = 0;
  UINT8   Bytes[15];
  UINT64  Lin;

  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == EFI_SUCCESS &&
      (InsnLen >= 1) && (InsnLen <= sizeof (Bytes))) {
    return InsnLen;
  }
  Lin = GuestRipLinear ((UINT64)gGuestCurrent->OrigRip);
  if (EFI_ERROR (EmulatorFetchGuestInstruction (Lin, Bytes, sizeof (Bytes)))) {
    EmulatorClearPendingFault ();
    return 0;
  }
  if (!VmxIoInsnLengthFromBytes (Bytes, sizeof (Bytes), &InsnLen)) {
    return 0;
  }
  return InsnLen;
}

/**
  v52 (audit M-3): step a string index register at the in-force address size.

  The index register's width follows the address size (16/32/64), so the new
  value must wrap at that width.  The old code always wrote the full 64-bit
  sum, so an element ending exactly on a 64 KiB or 4 GiB boundary moved SI/DI
  to 2^32+k instead of k and the next element landed outside the guest's
  buffer.  Pure function, exported for the boot KAT.

  @param[in] Index  Current (already masked) index.
  @param[in] Step   +operand-size or -operand-size.
  @param[in] Mask   0xFFFF / 0xFFFFFFFF / ~0.

  @return Index + Step wrapped at Mask's width.
**/
UINT64
StringIoStepIndex (
  IN UINT64  Index,
  IN UINT64  Step,
  IN UINT64  Mask
  )
{
  return (Index + Step) & Mask;
}

/**
  v53 (audit F-11): write a stepped string index back at the in-force address
  size.  A 32-bit address-size operation zero-extends the result to 64 bits
  (the upper half is NOT preserved), while a 16-bit operation updates only the
  low 16 bits and preserves the upper 48.  The old code always preserved the
  upper bits, so a 0x67 string instruction left ESI/EDI inconsistent with the
  architecture.

  Pure function, exported for the boot KAT.
**/
UINT64
StringIoStoreIndex (
  IN UINT64  Old,
  IN UINT64  New,
  IN UINT64  Mask
  )
{
  if (Mask == 0xFFFFull) {
    return (Old & ~0xFFFFull) | (New & 0xFFFFull);
  }
  return New & Mask;                 // 32-bit: zero-extend; 64-bit: full value
}

//
// v53 (audit F-11): the architectural guest address of a string-I/O element.
//
// A VMX I/O exit does not report the address size or the segment override, so
// both have to be decoded from the instruction bytes at RIP (the exit happens
// before it retires).  The effective address rules:
//
//   long mode:  DS/ES base is ignored (0).  INS always uses ES:RDI (base 0);
//               OUTS uses DS:RSI unless an FS/GS override names a base.
//   non-long:   the selected segment's base is added (DS for OUTS, ES for INS,
//               or the override).
//
// 32-bit address size zero-extends the index to 64 bits and the updated index
// is written back zero-extended; 16-bit address size updates only the low 16
// bits and preserves the upper 48.
//
STATIC
VOID
StringIoGuestState (
  OUT BOOLEAN  *LongMode,
  OUT UINT8    *SegOverride
  )
{
  UINTN   CsAr = 0;
  UINT8   Bytes[8];
  UINTN   i;
  UINT64  Lin;

  *LongMode    = FALSE;
  *SegOverride = 0;

  if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr))) {
    *LongMode = (BOOLEAN)((CsAr & BIT13) != 0);      // CS.L
  }
  Lin = GuestRipLinear ((UINT64)gGuestCurrent->OrigRip);
  if (EFI_ERROR (EmulatorFetchGuestInstruction (Lin, Bytes, sizeof (Bytes)))) {
    EmulatorClearPendingFault ();
    return;
  }
  for (i = 0; i < sizeof (Bytes); i++) {
    UINT8  B = Bytes[i];

    if ((B == 0x26) || (B == 0x2E) || (B == 0x36) || (B == 0x3E) ||
        (B == 0x64) || (B == 0x65)) {
      *SegOverride = B;
      continue;
    }
    if ((B == 0x66) || (B == 0x67) || (B == 0xF2) || (B == 0xF3)) {
      continue;
    }
    break;
  }
  EmulatorClearPendingFault ();
}

STATIC
UINT64
StringIoSegmentBase (
  IN BOOLEAN  IsIn,
  IN UINT8    SegOverride,
  IN BOOLEAN  LongMode
  )
{
  UINTN  Field = 0;
  UINTN  Base  = 0;

  if (LongMode) {
    if (IsIn) {
      return 0;                                  // ES base is 0 in long mode
    }
    if (SegOverride == 0x64) {
      Field = VMCS_GUEST_FS_BASE;
    } else if (SegOverride == 0x65) {
      Field = VMCS_GUEST_GS_BASE;
    } else {
      return 0;
    }
  } else if (IsIn) {
    Field = VMCS_GUEST_ES_BASE;
  } else if (SegOverride == 0x26) {
    Field = VMCS_GUEST_ES_BASE;
  } else if (SegOverride == 0x2E) {
    Field = VMCS_GUEST_CS_BASE;
  } else if (SegOverride == 0x36) {
    Field = VMCS_GUEST_SS_BASE;
  } else if (SegOverride == 0x64) {
    Field = VMCS_GUEST_FS_BASE;
  } else if (SegOverride == 0x65) {
    Field = VMCS_GUEST_GS_BASE;
  } else {
    Field = VMCS_GUEST_DS_BASE;
  }

  if (EFI_ERROR (VmxRead (Field, &Base))) {
    return 0;
  }
  return (UINT64)Base;
}

//
// INS / OUTS handling.
//
// With unconditional I/O exiting the processor exits before *each*
// iteration of a REP string access.  RCX/RSI/RDI have not been updated
// yet and guest RIP still points at the instruction, so we perform one
// element, advance the index register by +/- operand size (RFLAGS.DF
// selects the direction), decrement RCX for a REP form, and advance
// guest RIP only when the count reaches zero.  Doing one element per
// exit keeps every guest fault restartable and makes the register
// updates identical to what the processor would have done.
//
// This path matters on the target platform: an ICH7 SATA controller in
// legacy IDE mode is driven with `rep insw` for PIO commands such as
// IDENTIFY DEVICE.
//
STATIC
EXIT_ACTION
HandleStringIo (
  IN UINT16   Port,
  IN UINT8    Size,
  IN BOOLEAN  IsIn,
  IN BOOLEAN  HasRep
  )
{
  UINT8   Buffer[4];
  UINT64  Step;
  UINT64  Index;
  UINT64  Count;
  UINT64  CountMask;
  UINT64  AddrMask;
  UINTN   InsnLen;
  UINT16  Value16;
  UINT32  Value32;
  UINT8   SegOverride;
  UINT64  SegBase;
  BOOLEAN LongMode;

  if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
            "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
    return ExitActionHalt;
  }

  //
  // The address size decides both the count register's width and the width
  // the string index register (RSI/RDI) is updated at.  v52 (audit M-3): the
  // old code stepped the index as a 64-bit value even when the in-force
  // address size was 16 or 32 bits, so an access ending exactly on a 64 KiB
  // or 4 GiB boundary moved the guest's SI/DI to 2^32+k instead of k and the
  // next element wrote outside the guest's buffer.  Mask the new index with
  // the same width-encoding StringIoCountMask() already provides for RCX.
  //
  AddrMask = StringIoCountMask ();
  //
  // v53 (audit F-11): decode the segment override and long-mode bit, then the
  // architectural segment base for this element.  The old code passed raw
  // RSI/RDI to the walker: no address-size mask, no segment base.
  //
  StringIoGuestState (&LongMode, &SegOverride);
  SegBase = StringIoSegmentBase (IsIn, SegOverride, LongMode);

  //
  // Only a REP form has a count at all.
  //
  CountMask = 0;
  if (HasRep) {
    CountMask = AddrMask;
    if ((X86GetGpr64 (REG_RCX) & CountMask) == 0) {
      //
      // REP with a zero count performs no iteration.  Bochs never reports an
      // I/O exit for it, but real silicon can produce one, and the code below
      // would then decrement 0 to 2^64-1 and take ~2^64 more exits, one per
      // element, with the guest unable to make progress.  Retire the
      // instruction without touching the device or memory.
      //
      gGuestCurrent->OrigRip += InsnLen;
      VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
      VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
      VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
      return ExitActionResume;
    }
  }

  Step = ((gGuestCurrent->OrigRflags & BIT10) != 0)   // RFLAGS.DF
           ? (UINT64)(0 - (UINT64)Size)
           : (UINT64)Size;

  if (mStringIoLogged < 5) {
    mStringIoLogged++;
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] STRING-IO: cpu%lu port=0x%x size=%u %a rep=%u rcx=0x%lx rip=0x%lx\n",
            (UINT64)VmxGetCurrentCpuIndex (), (UINT64)Port, (UINT64)Size,
            IsIn ? "IN" : "OUT", (UINT64)HasRep,
            (UINT64)X86GetGpr64 (REG_RCX), (UINT64)gGuestCurrent->OrigRip));
    #endif
  }

  EmulatorClearPendingFault ();

  if (IsIn) {
    Index = X86GetGpr64 (REG_RDI) & AddrMask;
    switch (Size) {
      case 1:
        Buffer[0] = IoRead8 (Port);
        break;
      case 2:
        Value16 = IoRead16 (Port);
        CopyMem (Buffer, &Value16, sizeof (Value16));
        break;
      default:
        Value32 = IoRead32 (Port);
        CopyMem (Buffer, &Value32, sizeof (Value32));
        break;
    }
    if (EFI_ERROR (EmulatorWriteGuestMemory (SegBase + Index, Buffer, Size))) {
      //
      // The store faulted after the device was already read, so that
      // element is lost.  This requires the guest to have handed us an
      // unmapped buffer; reporting the fault is still correct.
      //
      return InjectEmulatorFault ();
    }
    X86SetGpr64 (REG_RDI,
                 StringIoStoreIndex (X86GetGpr64 (REG_RDI),
                                     StringIoStepIndex (Index, Step, AddrMask),
                                     AddrMask));
  } else {
    Index = X86GetGpr64 (REG_RSI) & AddrMask;
    if (EFI_ERROR (EmulatorReadGuestMemory (SegBase + Index, Buffer, Size))) {
      //
      // Nothing has been consumed from the device yet: fully restartable.
      //
      return InjectEmulatorFault ();
    }
    //
    // v53 (audit F-03): a string OUT that overlaps a PM1_CNT register goes
    // through the same sleep classifier as the single-access forms.  This path
    // used to reach the hardware BEFORE any S3 policy check, so `rep outs`
    // to PM1a was a complete bypass.  A string-form sleep write is not a form
    // any supported OS uses, so the safe answer is to refuse it outright
    // (including the armed S3 case): dropping it can only prevent a suspend,
    // never produce a bare-metal resume.
    //
    {
      UINTN            StrCpu = VmxExitCpuIndex ();
      VMX_CPU_CONTEXT  *StrCtx = (StrCpu < SSE42HV_MAX_VCPU)
                                 ? &gVmxContext[StrCpu] : NULL;
      UINT16           SleepValue;
      UINT64           AccessValue = 0;
      UINT32           SleepClass;

      CopyMem (&AccessValue, Buffer, Size);
      if ((StrCtx != NULL) &&
          Sse42HvAcpiNormalizeSleepWrite (
            Port, Size, AccessValue,
            Sse42HvAcpiResolveSleepPort (StrCtx->Pm1aCntPort),
            StrCtx->Pm1bCntPort, &SleepValue)) {
        SleepClass = Sse42HvAcpiClassifySleepWrite (
                       SleepValue, StrCtx->S3Armed, StrCtx->S3Found,
                       StrCtx->S3SlpTypValid, StrCtx->S3SlpTyp,
                       StrCtx->S5SlpTypValid, StrCtx->S5SlpTyp,
                       StrCtx->SleepTrusted);
        if (SleepClass != SSE42HV_SLEEP_NONE) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] S3 IO: REFUSED string-form OUT 0x%x <- 0x%x "
                  "(size %u) to PM1_CNT port 0x%x: class=%lu - a REP OUTS "
                  "sleep write is not a supported suspend form\n",
                  (UINT32)SleepValue, (UINT32)AccessValue, (UINT32)Size,
                  (UINT32)Port, (UINT64)SleepClass));
          //
          // Cancel the rest of the REP and retire the instruction without
          // touching the device.
          //
          if (HasRep) {
            X86SetGpr64 (REG_RCX,
                         X86GetGpr64 (REG_RCX) & ~AddrMask);
          }
          gGuestCurrent->OrigRip += InsnLen;
          VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
          VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
          VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
          return ExitActionResume;
        }
      }
    }
    switch (Size) {
      case 1:
        IoWrite8 (Port, Buffer[0]);
        break;
      case 2:
        CopyMem (&Value16, Buffer, sizeof (Value16));
        IoWrite16 (Port, Value16);
        break;
      default:
        CopyMem (&Value32, Buffer, sizeof (Value32));
        IoWrite32 (Port, Value32);
        break;
    }
    X86SetGpr64 (REG_RSI,
                 StringIoStoreIndex (X86GetGpr64 (REG_RSI),
                                     StringIoStepIndex (Index, Step, AddrMask),
                                     AddrMask));
  }

  if (HasRep) {
    Count = (X86GetGpr64 (REG_RCX) & CountMask) - 1;
    X86SetGpr64 (REG_RCX,
                 (X86GetGpr64 (REG_RCX) & ~CountMask) | (Count & CountMask));
    if (Count != 0) {
      //
      // More elements to go: leave guest RIP at the instruction so the
      // next resume repeats it (and takes another exit).
      //
      VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
      return ExitActionResume;
    }
  }

  gGuestCurrent->OrigRip += InsnLen;
  VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
  VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
  VmxWrite (VMCS_GUEST_RSP, gGuestCurrent->OrigRsp);
  return ExitActionResume;
}

//
// I/O instruction exit (reason 30).  The exit qualification layout
// (SDM Vol. 3C -27.2.1, Table 27-5):
//
//   bits 31:16  I/O port number
//   bits   2:0  access size code: 0 = 1 byte, 1 = 2 bytes, 3 = 4 bytes
//               (2 and 4-7 are reserved; this is NOT a byte count)
//   bit    3    direction (0 = OUT, 1 = IN)
//   bit    4    string I/O (INS/OUTS)
//   bit    5    REP prefix present
//   bit    6    immediate-encoding form (IN/OUT imm8)
//
// For the SSE4.2 hypervisor the only port we care about is PM1a_CNT -
// the FADT power-management control register - because writes there
// with SLP_EN set are how every OS suspends, hibernates, and shuts
// down.  The S3 policy is enforced here:
//
//   * SLP_EN clear, or port != PM1a_CNT:  forward the I/O to the
//     real hardware and resume.  This is the path the guest self-
//     test exercises (writes 0x0000 to PM1a_CNT and then a marker
//     to COM1) to prove the trap+forward+resume cycle works.
//
//   * SLP_EN set and SLP_TYP == learned S5:  clean teardown + real
//     OUT.  S5 (soft off) is a full power loss: the next boot is a
//     cold boot, the firmware re-runs DXE, Sse42Hv re-loads.  Safe
//     to VMXOFF here unconditionally - APs are reset by the power
//     loss so their VMX state does not matter.
//
//   * SLP_EN set and SLP_TYP == learned S3, S3 DISARMED (default):
//     REFUSE the write.  Drop it, advance RIP, resume.  Without
//     this the OS would suspend-to-RAM, the firmware would skip DXE
//     on resume, and the OS would wake on bare metal where every
//     emulated instruction in the restored image #UDs and the
//     machine bugchecks.
//
//   * SLP_EN set and SLP_TYP == learned S3, S3 ARMED (v0.19.0
//     dispatch hook installed):  perform the clean teardown + real
//     OUT via. S3PerformArmedSleep().  The firmware's boot script
//     re-arms the hypervisor before the wake vector on resume.
//
//
// Non-static: the dispatcher calls it from the switch in this file,
// and the prototype is declared in VmxExit.h.
//
EXIT_ACTION
HandleIoInstruction (
  VOID
  )
{
  UINTN   Qual;
  UINT16  Port;
  UINT8   Size;        // decoded operand size in bytes: 1, 2, or 4
  BOOLEAN IsIn;        // TRUE = IN, FALSE = OUT
  BOOLEAN IsStringIo;  // INS/OUTS (qualification bit 4)
  BOOLEAN HasRep;      // REP prefix present (qualification bit 5)
  UINTN   CpuIndex;
  UINT16  Value16;
  UINT32  Value32;
  UINT8   Value8;
  UINT16  SlpTypField;
  UINT32  SleepClass;
  UINTN   InsnLen;
  UINT16  Pm1aPort;
  BOOLEAN IsS3;
  BOOLEAN IsS5;
  VMX_CPU_CONTEXT  *Ctx;

  if (VmxRead (VMCS_EXIT_QUALIFICATION, &Qual) != EFI_SUCCESS) {
    return ExitActionHalt;
  }

  Port       = (UINT16)((Qual >> 16) & 0xFFFF);
  IsIn       = ((Qual >> 3) & 0x1) != 0;
  IsStringIo = ((Qual >> 4) & 0x1) != 0;
  HasRep     = ((Qual >> 5) & 0x1) != 0;

  //
  // Bits 2:0 are a *size code*, not a byte count (SDM Vol. 3C, Table
  // 27-5): 0 = 1 byte, 1 = 2 bytes, 3 = 4 bytes.  Encodings 2 and 4-7
  // are reserved and cannot be produced by the processor.  The previous
  // code compared the field against 1/2/4 directly, so every 1-byte and
  // 4-byte port access was dropped as "reserved" (PCI config cycles at
  // 0xCF8/0xCFC, CMOS, the KBC, serial, VGA) and every 2-byte access was
  // performed as a single byte.  On this platform that meant Windows
  // never enumerated PCI and therefore never found a boot disk.
  //
  switch (Qual & 0x7) {
    case 0:  Size = 1; break;
    case 1:  Size = 2; break;
    case 3:  Size = 4; break;
    default: Size = 0; break;
  }

  //
  // DIAGNOSTIC (S3 wake chain bring-up): the first few I/O exits, with the
  // resolved sleep port and the bitmap byte that should have trapped it.  An
  // OS suspend whose PM1a_CNT write does not show up here means the bitmap
  // does not cover the port the OS used.
  //
  {
    STATIC UINTN  IoDiag;
    if (IoDiag < 12) {
      UINTN  BmA = 0;
      UINTN  SleepPortD = Sse42HvAcpiResolveSleepPort (
                            gVmxContext[VmxExitCpuIndex ()].Pm1aCntPort);
      UINT8  BmByte = 0;

      if (VmxRead (VMCS_ADDR_IO_BITMAP_A, &BmA) == EFI_SUCCESS && BmA != 0) {
        //
        // Driver-owned: the A bitmap is an arena page named by the VMCS, not
        // by the guest.
        //
        VMX_HOST_OWNED_ASSERT (BmA, SIZE_4KB);
        BmByte = *(volatile UINT8 *)(BmA + (SleepPortD & 0x7FFF) / 8);
      }
      IoDiag++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] IO exit #%lu: port=0x%x size=%u %a sleepPort=0x%x "
              "bitmapA=0x%lx byte=0x%02x bit=%u ctxPort=0x%x\n",
              (UINT64)IoDiag, (UINT32)Port, (UINT32)Size, IsIn ? "IN" : "OUT",
              (UINT32)SleepPortD, (UINT64)BmA, (UINT32)BmByte,
              (UINT32)((BmByte >> (SleepPortD & 7)) & 1),
              (UINT32)gVmxContext[VmxExitCpuIndex ()].Pm1aCntPort));
    }
  }

  if (IsIoLogged < 8) {
    IsIoLogged++;
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] IO: cpu%lu port=0x%x size=%u %a rep=%u str=%u rip=0x%lx\n",
            (UINT64)VmxGetCurrentCpuIndex (), (UINT64)Port, (UINT64)Size,
            IsIn ? "IN" : "OUT", (UINT64)HasRep, (UINT64)IsStringIo,
            (UINT64)gGuestCurrent->OrigRip));
    #endif
  }

  if (Size == 0) {    //
    // Reserved encoding - we cannot tell what the guest meant.  Skip the
    // access (advance RIP) rather than looping on it, and make the event
    // visible in the log: this should never happen on real silicon.
    //
    #if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] IO: reserved size code %u at port 0x%x (qual=0x%lx)\n",
            (UINT32)(Qual & 0x7), Port, (UINT64)Qual));
    #endif
    if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
              "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
      return ExitActionHalt;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP, gGuestCurrent->OrigRip);
    return ExitActionResume;
  }

  if (IsStringIo) {
    //
    // INS/OUTS.  Handled separately because the processor exits once per
    // element and leaves RIP at the instruction (see HandleStringIo).
    //
    return HandleStringIo (Port, Size, IsIn, HasRep);
  }

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }
  Ctx = &gVmxContext[CpuIndex];

  //
  // A 0 field means "the ACPI scan did not learn the port yet" (it defers
  // to ReadyToBoot if the config table was not installed at driver entry),
  // NOT "nothing is trapped": the bitmaps are armed with the PCD fallback in
  // that case.  Resolve it exactly as the arming did - the build-time PCD
  // default (0x0604 on most x86 firmware, 0xB004 on Bochs/OVMF).
  //
  Pm1aPort = Sse42HvAcpiResolveSleepPort (Ctx->Pm1aCntPort);

  //
  // Decode the value being written (OUT direction only - INs to
  // PM1a_CNT are not sleep writes; pass them through to hardware).
  //
  // v53 (audit F-03): EVERY access that overlaps a PM1a/PM1b control register
  // goes through the normalizer, so the classifier sees byte writes to the high
  // byte as well as the 8/16/32-bit forms at the base.  A byte write to
  // PM1a_CNT+1 carries SLP_TYP (bits 10:12) and SLP_EN (bit 13) in its high
  // byte; the old `Port == Pm1aPort` test forwarded it to the chipset.
  //
  {
    UINT16  Pm1bPort = Ctx->Pm1bCntPort;
    UINT16  SleepPort;
    UINT64  AccessValue;

    switch (Size) {
      case 1:  AccessValue = (UINT8) gGuestCurrent->Rax;  break;
      case 2:  AccessValue = (UINT16)gGuestCurrent->Rax;  break;
      default: AccessValue = (UINT32)gGuestCurrent->Rax;  break;
    }

    if (!IsIn &&
        Sse42HvAcpiNormalizeSleepWrite (Port, Size, AccessValue, Pm1aPort,
                                        Pm1bPort, &Value16)) {
      //
      // The register the write is actually aimed at: PM1b when the access
      // starts at its base or its high byte, PM1a otherwise.
      //
      SleepPort = ((Pm1bPort != 0) &&
                   ((Port == Pm1bPort) ||
                    (Port == (UINT16)(Pm1bPort + 1))))
                    ? Pm1bPort : Pm1aPort;

      SlpTypField = (UINT16)((Value16 >> 10) & 0x7);
      //
      // v42 (audit I): one classifier decides S3 / S5 / drop.  The previous
      // inline logic dropped only an SLP_EN write on an armed platform whose
      // \_S3 type had NEVER parsed; a write whose type matched neither learned
      // value (with \_S3 parsed) fell through to the generic pass-through with
      // SLP_EN set - a real suspend forwarded to the chipset with VMX armed.
      //
      SleepClass = Sse42HvAcpiClassifySleepWrite (
                     Value16,
                     Ctx->S3Armed,
                     Ctx->S3Found,
                     Ctx->S3SlpTypValid,
                     Ctx->S3SlpTyp,
                     Ctx->S5SlpTypValid,
                     Ctx->S5SlpTyp,
                     Ctx->SleepTrusted
                     );
      IsS3 = (BOOLEAN)(SleepClass == SSE42HV_SLEEP_S3);
      IsS5 = (BOOLEAN)(SleepClass == SSE42HV_SLEEP_S5);

    //
    // DIAGNOSTIC (S3 wake chain bring-up): one line per write to the sleep port,
    // with every input of the decision.  A guest suspend that reaches the
    // hardware without this line means the port never matched - i.e. the I/O
    // bitmap was armed for a different port than the one the OS uses.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 IO: OUT 0x%x <- 0x%x (size %u) SLP_TYP=%u S3=%u S5=%u "
            "armed=%u chain=%u slptyp=%u/%u class=%lu facs=0x%lx page=0x%lx\n",
            (UINT32)Port, (UINT32)Value16, (UINT32)Size, (UINT32)SlpTypField,
            (UINT32)(IsS3 ? 1 : 0), (UINT32)(IsS5 ? 1 : 0),
            (UINT32)(Ctx->S3Armed ? 1 : 0), (UINT32)(Ctx->S3WakeChain ? 1 : 0),
            (UINT32)Ctx->S3SlpTyp, (UINT32)(Ctx->S3SlpTypValid ? 1 : 0),
            (UINT64)SleepClass, Ctx->S3FacsPhys, Ctx->S3WakePagePhys));

    //
    // M-7 / v42-I: on an S3-armed platform, an SLP_EN write whose SLP_TYP is
    // neither the learned \_S3 nor the learned \_S5 value is refused.  Passing
    // it through would suspend the real chipset with VMX armed and the APs
    // unparked; the resume then runs the OS on bare metal where every emulated
    // instruction #UDs.  S5 remains the only forwarded power-loss case (below).
    // The same drop covers "armed but \_S3 never parsed", which is the
    // original M-7 case: its class is also REFUSE because no learned type can
    // match.
    //
    if (SleepClass == SSE42HV_SLEEP_REFUSE) {
      mUnknownSlpTypWrites++;
      if (mUnknownSlpTypWrites <= 8 || (mUnknownSlpTypWrites % 256) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] S3 IO: REFUSED SLP_EN write 0x%04x to port 0x%x - "
                "%a; written SLP_TYP (%u), learned \\_S3 (%u/%u), \\_S5 "
                "(%u/%u), scan-trusted=%u.  Passing it through could suspend "
                "with VMX armed and resume on bare metal (%lu refused)\n",
                (UINT32)Value16, (UINT32)Port,
                (!Ctx->SleepTrusted) ? "the ACPI sleep state is UNTRUSTED"
                                     : "the platform is S3-armed",
                (UINT32)SlpTypField,
                (UINT32)Ctx->S3SlpTyp, (UINT32)(Ctx->S3SlpTypValid ? 1 : 0),
                (UINT32)Ctx->S5SlpTyp, (UINT32)(Ctx->S5SlpTypValid ? 1 : 0),
                (UINT32)(Ctx->SleepTrusted ? 1 : 0),
                (UINT64)mUnknownSlpTypWrites));
      }
      if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
                "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
        return ExitActionHalt;
      }
      gGuestCurrent->OrigRip += InsnLen;
      VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
      VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
      VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
      return ExitActionResume;
    }

    if (IsS3 && Ctx->S3Armed) {
      //
      // Armed S3: perform the clean teardown + real sleep.  This
      // never returns - the machine suspends to RAM.
      //
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] IO: armed S3 sleep write 0x%04x -> port 0x%x "
              "(teardown + real OUT)\n", Value16, Port));
      #endif
      if (S3PerformArmedSleep (SleepPort, Value16)) {
        //
        // REFUSED: the armed path had nothing serviceable to chain to (no
        // 32-bit FACS waking vector, or no wake block).  Drop the write and
        // resume the guest - the same safe behaviour as the disarmed path
        // below.  Sleeping would land on a wake vector we cannot service.
        //
        if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
                  "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
          return ExitActionHalt;
        }
        gGuestCurrent->OrigRip += InsnLen;
        VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
        VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
        VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
        return ExitActionResume;
      }
      //
      // If S3PerformArmedSleep returned FALSE (it should not - the platform
      // should have suspended), halt to avoid running guest code with
      // VMX off.
      //
      return ExitActionHalt;
    }

    if (IsS3 && !Ctx->S3Armed) {
      //
      // Disarmed S3: refuse.  Drop the write, advance RIP, resume.
      // The guest never sees the suspend actually happen.
      //
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] IO: refused disarmed S3 write 0x%04x -> port 0x%x\n",
              Value16, Port));
      #endif
      if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
                "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
        return ExitActionHalt;
      }
      gGuestCurrent->OrigRip += InsnLen;
      VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
      VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
      VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
      return ExitActionResume;
    }

    if (IsS5) {
      //
      // S5 (soft off): full power loss, next boot is cold.  Safe to
      // VMXOFF the BSP and issue the real OUT - APs' VMX state is
      // irrelevant after the power cycle.  We do NOT call the full
      // S3PerformArmedSleep machinery (no need to park APs; they get
      // reset).
      //
      // For now we re-use the same path: VMXOFF BSP, clear CR4.VMXE,
      // do the real OUT.
      //
      #if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] IO: S5 power-off write 0x%04x -> port 0x%x "
              "(BSP VMXOFF + real OUT)\n", Value16, Port));
      #endif
      AsmVmxoff ();
      //
      // Clear this CPU's VmxOn flag through a checked index: with the sentinel
      // this wrote gVmxContext[64], i.e. past the end of the array.
      //
      {
        UINTN  OffCpu = VmxGetCurrentCpuIndex ();

        if (OffCpu >= SSE42HV_MAX_VCPU) {
          return ExitActionHalt;
        }
        gVmxContext[OffCpu].VmxOn = FALSE;
      }
      {
        UINTN  Cr4 = AsmReadCr4 ();
        AsmWriteCr4 (Cr4 & ~CR4_VMXE);
      }
      //
      // Replay the guest's access EXACTLY (port, width, value): a byte write
      // to the high byte must not be widened into a word write at the base.
      //
      switch (Size) {
        case 1:  IoWrite8  (Port, (UINT8) AccessValue);  break;
        case 2:  IoWrite16 (Port, (UINT16)AccessValue);  break;
        default: IoWrite32 (Port, (UINT32)AccessValue);  break;
      }
      //
      // If the platform did not power off (it should have), halt.
      //
      return ExitActionHalt;
    }
  }

  }

  //
  // All other I/O: forward to the real hardware and resume.  We read
  // or write the port from the host side at the same width and the
  // same direction the guest intended, then advance guest RIP by
  // the instruction length the VMCS reports and resume.
  //
  // v56 (audit M-2): go through the width-correct helper, exactly as the VM86
  // path does.  x86 permits an unaligned INW/INL/OUTW/OUTL with a
  // guest-controlled DX (DX odd), and EDK2's IoLib asserts natural alignment;
  // PcdDebugPropertyMask keeps ASSERT enabled even in RELEASE, so the old
  // direct IoRead16/32 here was a guest-triggerable ASSERT - i.e. a dead vCPU
  // in VMX root.  The helper splits unaligned accesses into byte cycles.
  //
  if (IsIn) {
    switch (Size) {
      case 1:
        Value8 = (UINT8)VmxPortRead (Port, 1);
        gGuestCurrent->Rax = (gGuestCurrent->Rax & ~0xFFULL) | (UINT64)Value8;
        break;
      case 2:
        Value16 = (UINT16)VmxPortRead (Port, 2);
        gGuestCurrent->Rax = (gGuestCurrent->Rax & ~0xFFFFULL) | (UINT64)Value16;
        break;
      default:
        Value32 = VmxPortRead (Port, 4);
        gGuestCurrent->Rax = (gGuestCurrent->Rax & ~0xFFFFFFFFULL) | (UINT64)Value32;
        break;
    }
  } else {
    switch (Size) {
      case 1:  VmxPortWrite (Port, 1, (UINT32)gGuestCurrent->Rax); break;
      case 2:  VmxPortWrite (Port, 2, (UINT32)gGuestCurrent->Rax); break;
      default: VmxPortWrite (Port, 4, (UINT32)gGuestCurrent->Rax); break;
    }
  }

  if ((InsnLen = VmxIoInsnLengthOrZero ()) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] IO: unreadable instruction length at rip=0x%lx - "
            "halting instead of guessing\n", (UINT64)gGuestCurrent->OrigRip));
    return ExitActionHalt;
  }
  gGuestCurrent->OrigRip += InsnLen;
  VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
  VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
  VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
  return ExitActionResume;
}


//
// Keep VM-entry's IA32e-mode control synchronized with the guest's
// saved EFER.LMA.  The SIPI path deliberately enters a 32-bit protected
// mode guest (EFER.LMA=0); Windows later enables paging/LME and reaches
// long mode.  Since VM-entry controls are sampled on every VM-entry,
// this bit must be updated after each VM-exit, not just at VMCS setup.
//
//
// Diagnostic: how often the VM86 CR3 re-assert ran on this CPU.  Dumped with
// the VM-entry failure so a stale CR3 can be told apart from a re-assert that
// never executed.
//
STATIC UINT32 mCr3Reasserts[SSE42HV_MAX_VCPU];

//
// Legacy-PAE PDPTE hygiene, required before entering a non-IA-32e guest with
// CR4.PAE and CR0.PG.  See the call site for the measurement.
//
// A legacy-PAE PDPTE is a qword in a 32-byte aligned table (SDM Vol. 3A 4.4.1).
// VM entry re-loads the four PDPTEs from the table CR3 names and rejects the
// entry when a *present* entry has any of bits 1-2 / 5-8 set.  The guest's own
// page walk sets A (bit 5) in memory, so without this hygiene the *second*
// entry with the same CR3 is rejected even though the guest changed nothing.
//
// Clearing those bits is invisible to the paging walk (which ignores them), so
// it is safe ONCE the page is known to be the guest's current PDPT.  It is NOT
// safe merely because CR3 points at it: a 32-bit PAE CR3 can name any page in
// RAM, so an unrelated data page whose qwords happen to have bit 0 set would be
// silently rewritten - guest memory corruption by the hypervisor, at an
// arbitrary point in the exit path.
//
// The sanitizer therefore has to *decode* the page as a PDPT first:
//
//   * every qword is either exactly 0 (a not-present entry) or a well-formed
//     present PDPTE: bit 0 set, PS (bit 7) clear (PS is reserved in a PDPTE
//     and a set PS means the page is not a PDPT), bits 62:52 clear (reserved
//     on every MAXPHYADDR), bits 51:MAXPHYADDR clear (base below the 4 GiB
//     MMIO hole), a non-zero page-aligned base, and bit 63 clear unless
//     EFER.NXE is enabled;
//   * all four entries must pass.  A 32-byte window of arbitrary guest data
//     that satisfies this four times in a row is a PDPT for every practical
//     purpose: each qword has to be zero or a page-aligned RAM pointer with
//     only the flag bits set.
//
// With that proof the reserved-bit clear is performed (and only then).  If the
// proof fails the write is NOT performed and VM entry fails with invalid guest
// state, which the entry-failure ladder reports and converts into a forced #GP
// for the guest - a loud failure instead of silent corruption.
//
// The decoder itself is exported to the boot KAT (VmxSanitizeLegacyPdptBuffer).
//
#define PDPT_RESERVED_MASK   0x1E6ULL                       // bits 1,2,5,6,7,8
#define PDPT_ADDR_MASK       0x000FFFFFFFFFF000ULL          // bits 51:12
//
// v61: the exclusive upper bound of guest RAM below 4 GiB.  This used to be
// the fixed 0xE0000000 "below the PCI/LAPIC MMIO hole" - a property of one
// board's memory map, not of x86.  A real 4 GiB G41 board places TOLUD at
// 0xC0000000-0xE0000000, so a 32-bit PAE CR3 in the PCI window *below* the old
// bound would have been treated as a PDPT page and rewritten (and a valid
// PDPT above the old bound rejected).  The bound is now the top of RAM the
// firmware memory map reports, captured at boot by Sse42HvCapturePdptRamMax()
// in DxeMain.c.  The fallback is the historical value, and the LAPIC's MMIO
// page is never RAM, so the bound is capped below it.
//
#define PDPT_RAM_MAX_FALLBACK  0xE0000000ULL
#define PDPT_RAM_MAX_HARD_CAP  0xFEE00000ULL

STATIC UINT64 mPdptRamMax = PDPT_RAM_MAX_FALLBACK;

/**
  Set the exclusive upper bound of guest RAM below 4 GiB.

  Called once at driver entry from the UEFI memory map (see
  Sse42HvCapturePdptRamMax in DxeMain.c).  Values below 1 MiB are ignored (the
  fallback stays); values above the LAPIC page are capped to it.

  @param[in] RamMax  Exclusive upper bound of RAM, from the firmware map.
**/
VOID
VmxSetPdptRamMax (
  IN UINT64  RamMax
  )
{
  if (RamMax < 0x100000ULL) {
    return;
  }
  if (RamMax > PDPT_RAM_MAX_HARD_CAP) {
    RamMax = PDPT_RAM_MAX_HARD_CAP;
  }
  mPdptRamMax = RamMax;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] PDPT RAM bound: 0x%lx exclusive (firmware memory map, "
          "top of RAM below 4 GiB)\n", mPdptRamMax));
}

STATIC UINT32 mPdptSanitized[SSE42HV_MAX_VCPU];
//
// v48 (audit L-03): a VMREAD failure here used to return silently and leave
// the PDPTEs unsanitized, which presents later as a reason-33 entry failure
// with no clue.  Count and name it once, like the other fail-closed counters.
//
STATIC UINT32 mVmxSanitizePdptFailures;

//
// Below-1MiB legacy-PAE CR3s and pages that do not decode as a PDPT are
// skipped; report each CPU's first such skip once so a reason-33 entry failure
// has a clue instead of being silent.
//
STATIC BOOLEAN mLowPdptSkipped[SSE42HV_MAX_VCPU];
STATIC BOOLEAN mPdptNotDecoded[SSE42HV_MAX_VCPU];
//
// V41/H: the sanitizer's write-back lost a compare-and-exchange because the
// guest replaced an entry between the snapshot and the repair.  Reported once
// per CPU; the guest's newer entry is left in place.
//
STATIC BOOLEAN mPdptRaceLost[SSE42HV_MAX_VCPU];

/**
  Decide whether one qword is a well-formed PDPTE (or an absent entry).

  Pure predicate: no VMCS access, no writes.  Exported through
  VmxSanitizeLegacyPdptBuffer so the KAT can pin the decision table.

  @param[in] Entry  The qword read from the candidate PDPT.
  @param[in] Nxe    TRUE when the guest's EFER.NXE is set (XD bit legal).

  @retval TRUE   Entry is 0 or a present PDPTE the CPU could accept.
  @retval FALSE  Entry cannot be a PDPTE; the page must not be rewritten.
**/
STATIC
BOOLEAN
VmxLegacyPdpteIsDecoded (
  IN UINT64   Entry,
  IN BOOLEAN  Nxe
  )
{
  UINT64  Base;

  if (Entry == 0) {
    return TRUE;                  // not present: nothing to validate
  }
  if ((Entry & BIT0) == 0) {
    return FALSE;                 // a nonzero non-present qword is not a PDPTE
  }
  if ((Entry & BIT7) != 0) {
    return FALSE;                 // PS is reserved in a PDPTE (SDM Vol. 3A 4.4.1)
  }
  if ((Entry & 0x7FF0000000000000ULL) != 0) {
    return FALSE;                 // bits 62:52 are reserved
  }
  //
  // V41/H: a legacy-PAE PDPTE has no NX function.  SDM Vol. 3A Table 4-8:
  // "bits 2:1, 8:5, and 63:MAXPHYADDR are reserved in the PDPTEs" - bit 63 is
  // reserved even when EFER.NXE is enabled (NX applies to PDEs and PTEs, not
  // to the PDPTE).  The old predicate accepted it with NXE=1.
  //
  (VOID)Nxe;
  if ((Entry & BIT63) != 0) {
    return FALSE;
  }
  Base = Entry & PDPT_ADDR_MASK;
  //
  // The page directory must be a real RAM page.  Do NOT require it to be above
  // 1 MiB: a legacy guest may legitimately keep a page directory in low
  // memory, and excluding it would only turn a valid PDPT into a refused
  // sanitization (and a reason-33 entry failure).  The PDPT page itself keeps
  // the below-1MiB exclusion because that is where the driver's own reserved
  // pages live; a page directory is only inspected, never written, by this
  // function.
  //
  if (Base == 0 || (Base >= mPdptRamMax)) {
    return FALSE;                 // a page directory must be in guest RAM
  }
  return TRUE;
}

/**
  Validate and, only if the whole page decodes as a legacy-PAE PDPT, clear the
  reserved bits in its four entries.

  In/out: Entries[0..3] is the 32-byte PDPT image.  On an accepted page it is
  updated in place and *Cleared receives the number of entries whose reserved
  bits were cleared.  On a rejected page it is left untouched and the return
  value is FALSE.

  @param[in,out] Entries  Four PDPTE qwords.
  @param[in]     Nxe      Guest EFER.NXE.
  @param[out]    Cleared  Number of entries sanitized (may be NULL).

  @retval TRUE   The page decodes as a PDPT; Entries holds the sanitized image.
  @retval FALSE  Not a PDPT: do not write it.
**/
BOOLEAN
VmxSanitizeLegacyPdptBuffer (
  IN OUT UINT64   *Entries,
  IN     BOOLEAN   Nxe,
  OUT    UINT32   *Cleared
  )
{
  UINTN   i;
  UINT64  Entry;
  UINT32  Count = 0;

  if (Cleared != NULL) {
    *Cleared = 0;
  }
  if (Entries == NULL) {
    return FALSE;
  }
  for (i = 0; i < 4; i++) {
    if (!VmxLegacyPdpteIsDecoded (Entries[i], Nxe)) {
      return FALSE;
    }
  }
  for (i = 0; i < 4; i++) {
    Entry = Entries[i];
    if ((Entry != 0) && ((Entry & PDPT_RESERVED_MASK) != 0)) {
      Entries[i] = Entry & ~(UINT64)PDPT_RESERVED_MASK;
      Count++;
    }
  }
  if (Cleared != NULL) {
    *Cleared = Count;
  }
  return TRUE;
}

STATIC
VOID
VmxSanitizeLegacyPdpt (
  VOID
  )
{
  UINTN             Cr0 = 0;
  UINTN             Cr3 = 0;
  UINTN             Cr4 = 0;
  volatile UINT64  *Pdpt;
  UINT64            Entries[4];
  UINT64            Original[4];
  UINT64            Current;
  UINTN             i;
  UINTN             CpuIdx;
  UINT32            Cleared = 0;
  BOOLEAN           Nxe;
  BOOLEAN           LostRace = FALSE;

  if (VmxRead (VMCS_GUEST_CR0, &Cr0) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_CR4, &Cr4) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_CR3, &Cr3) != EFI_SUCCESS) {
    //
    // v48 (audit L-03): fail loudly instead of silently leaving a PDPT with
    // reserved bits set.  This is the legacy-PAE equivalent of the
    // VmxSyncGuestLma failure above; there is no valid state to fall back on,
    // so count it and let the entry-failure dump (diagnostic builds) or the
    // reason-33 sink carry the rest.
    //
    mVmxSanitizePdptFailures++;
    if (mVmxSanitizePdptFailures <= 8) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxSanitizeLegacyPdpt: CR0/CR4/CR3 VMREAD failed - "
              "legacy-PAE PDPTE reserved bits left in place (failure #%lu)\n",
              (UINT64)mVmxSanitizePdptFailures));
    }
    return;
  }
  if (((Cr0 & CR0_PG) == 0) || ((Cr4 & BIT5) == 0)) {
    return;         // legacy PAE paging is not in use
  }

  CpuIdx = VmxGetCurrentCpuIndex ();

  //
  // A legacy-PAE CR3 is 32 bits wide: bits 63:32 are not part of the address.
  // Mask them off before forming the PDPT pointer and before the MMIO/low-RAM
  // range checks below.  A stale high half would otherwise produce a huge
  // address that silently takes the "not RAM" early return (so the real PDPT
  // is never sanitized and VM entry fails reason 33), or worse, alias into a
  // device window.
  //
  Pdpt = (volatile UINT64 *)(UINTN)((UINT32)Cr3 & ~(UINT32)0x1F);
  //
  // A legacy-PAE CR3 has to name RAM.  The 3.5 GiB-4 GiB window on this
  // platform is the PCI/LAPIC MMIO hole (LAPIC at 0xFEE00000), and anything
  // above 4 GiB cannot be a 32-bit PAE CR3 at all; writing four qwords at
  // such an address could reprogram a device instead of clearing PDPTE
  // reserved bits.  Skip it and let the entry check fail normally.
  //
  if ((UINTN)Pdpt >= mPdptRamMax) {
    return;
  }
  if ((UINTN)Pdpt < 0x100000) {
    //
    // A 32-bit PAE PDPT may legally live below 1 MiB, but so do the IVT/BDA/
    // EBDA, VGA/option-ROM, and this driver's own reserved low pages (the S3
    // wake stub, the S3 park slots and the AP SIPI slots).  Rewriting four
    // qwords at a stale guest CR3 would corrupt those, so keep the guard.
    // If a real guest ever reaches here in legacy PAE, its entry will fail
    // reason 33 with no other clue - report each CPU's first occurrence once
    // so the failure is diagnosable instead of silent.  Do not widen this
    // window without excluding the driver's own low pages first.
    //
    if (CpuIdx < SSE42HV_MAX_VCPU && !mLowPdptSkipped[CpuIdx]) {
      mLowPdptSkipped[CpuIdx] = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] legacy-PAE guest CR3=0x%lx is below 1 MiB - PDPTE "
              "sanitization skipped; VM entry may fail reason 33\n",
              (UINT64)Cr3));
    }
    return;
  }

  for (i = 0; i < 4; i++) {
    Original[i] = Pdpt[i];
    Entries[i]  = Original[i];
  }
  Nxe = (CpuIdx < SSE42HV_MAX_VCPU) &&
        ((gVmxContext[CpuIdx].GuestEfer & BIT11) != 0);   // EFER.NXE
  if (!VmxSanitizeLegacyPdptBuffer (Entries, Nxe, &Cleared)) {
    if (CpuIdx < SSE42HV_MAX_VCPU && !mPdptNotDecoded[CpuIdx]) {
      mPdptNotDecoded[CpuIdx] = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] legacy-PAE CR3=0x%lx does not decode as a PDPT "
              "(entries %016lx %016lx %016lx %016lx) - NOT rewriting guest "
              "memory; VM entry will fail loudly if the guest really is in "
              "legacy PAE\n",
              (UINT64)Cr3, Entries[0], Entries[1], Entries[2], Entries[3]));
    }
    return;
  }
  if (Cleared != 0) {
    //
    // Write back ONLY the entries this function changed, and only if the guest
    // has not replaced them since the snapshot (V41/H).  The previous loop
    // compared the sanitized image against a FRESH read and wrote on any
    // difference, so a concurrent guest update - which is exactly what a
    // running AP's page walk does - was silently overwritten with the stale
    // sanitized value.  A compare-and-exchange against the snapshot either
    // installs our repair on the value we validated or leaves the guest's
    // newer entry alone; it never clobbers one with the other.
    //
    for (i = 0; i < 4; i++) {
      if (Entries[i] == Original[i]) {
        continue;                   // the sanitizer did not change this entry
      }
      Current = InterlockedCompareExchange64 (
                  (volatile UINT64 *)&Pdpt[i],
                  Original[i], Entries[i]);
      if (Current != Original[i]) {
        LostRace = TRUE;
      }
    }
    if (LostRace && CpuIdx < SSE42HV_MAX_VCPU && !mPdptRaceLost[CpuIdx]) {
      mPdptRaceLost[CpuIdx] = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] legacy-PAE PDPT at CR3=0x%lx was modified by the "
              "guest concurrently - kept the guest's newer entry\n",
              (UINT64)Cr3));
    }
    if (CpuIdx < SSE42HV_MAX_VCPU) {
      mPdptSanitized[CpuIdx]++;
      if (mPdptSanitized[CpuIdx] == 1) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] legacy-PAE PDPT at CR3=0x%lx decoded (%lu entr%s "
                "sanitized this time) - reserved bits cleared in the guest's "
                "own table\n",
                (UINT64)Cr3, (UINT64)Cleared, (Cleared == 1) ? "y" : "ies"));
      }
    }
  }
}

EFI_STATUS
EFIAPI
VmxPrepareGuestEntryMode (
  VOID
  )
{
    UINTN   EntryControls;
    UINTN   CpuIdx;
    UINT64  GuestEfer;
    UINT32  NewControls;
    EFI_STATUS  Status;

    CpuIdx = VmxGetCurrentCpuIndex ();
    if (CpuIdx >= SSE42HV_MAX_VCPU) {
      return EFI_DEVICE_ERROR;
    }

    //
    // Safety net: re-derive EFER.LMA from the CR0 this entry will load and
    // EFER.LME before deciding the IA-32e mode guest control.  Every path
    // that changes CR0.PG or EFER.LME already calls VmxSyncGuestLma, but the
    // VMCS can also be edited directly (VM86 leave, S3 park, SIPI launch),
    // and a VM entry with the MSR-load EFER and this control disagreeing is
    // rejected by the processor.
    //
    VmxSyncGuestLma (&gVmxContext[CpuIdx]);

    //
    // Cheap invariant: the VM-entry MSR-load value for IA32_EFER must be the
    // loadable form of the shadow (no LME/LMA while the PG=0 illusion forces
    // CR0.PG=1), or the processor fails this entry with reason 34.  Every path
    // that flips ShadowPaging refreshes it; doing it here as well makes a
    // missed path a no-op instead of a dead machine.
    //
    VmxRefreshEferMsrList (&gVmxContext[CpuIdx]);

    Status = VmxRead (VMCS_CTRL_ENTRY, &EntryControls);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    //
    // IA-32e mode guest must match EFER.LMA exactly, or VM entry fails with
    // "invalid guest state" (exit 33).
    //
    // Take EFER from the software shadow, NOT from the VMCS field: on this
    // class of CPU the field does not exist (the value travels through the
    // VM-entry MSR-load list instead), so a VMREAD of it fails and - in the
    // previous shape of this function - the whole adjustment was skipped.
    // That is what broke the moment a guest cleared CR0.PG to leave long mode:
    // we cleared LMA in the MSR list but left the entry control set, and the
    // next entry was rejected.
    //
    GuestEfer = gVmxContext[CpuIdx].GuestEfer;

    NewControls = (UINT32)EntryControls;
    if (gVmxContext[CpuIdx].GuestVm86Mode) {
      //
      // A thunk is running as a legacy VM86 guest: IA-32e mode guest must be
      // off no matter what the EFER shadow said a moment ago.  The shadow is
      // cleared on VM86 entry, but this makes the invariant hold even if a
      // path forgets it.
      //
      NewControls &= ~VM_ENTRY_LONG_MODE;
      //
      // ... and the guest must keep running on the 32-bit PAE PDPT while it is
      // in VM86.  A #GP handled on the thunk's behalf (or any other path that
      // re-syncs CR3 from the long-mode shadow) would otherwise re-enter with
      // the firmware's page tables, which are not a valid PAE PDPT and fail
      // the VM-entry PDPTR check.  Re-assert it on every resume; it is one
      // VMWRITE and it is idempotent.
      //
      if (gVmxHostBlock.Pdpt32Phys != 0) {
        //
        // v48 (audit H-03): REBUILD the four PDPTEs from the host identity
        // PDPT on every VM86 entry.  The old code preserved the address bits
        // already in the table ((entry & ~0xFFF) | P), which trusted a page
        // the CPL3 guest could write: the page used to be allocated outside
        // the arena (so the N9 U/S=0 hardening missed it), and a guest that
        // pointed PDPTE[0] at its own page directory obtained CPL3 access to
        // every physical page below 4 GiB, including the relocated image, the
        // VMCS and the host stacks.  The page is arena-backed now, and this
        // rewrite discards any guest-written address before the entry.
        //
        // The host PDPT itself lives in the arena (U/S=0), and its PDEs point
        // at page directories in the arena, so a CPL3 guest can neither read
        // nor modify the source of this projection.
        //
        volatile UINT64  *Pdpt32 = (volatile UINT64 *)(UINTN)gVmxHostBlock.Pdpt32Phys;
        UINTN             i;
        UINT64            HostPdptPhys = 0;

        if (gVmxHostBlock.Pml4Phys != 0) {
          HostPdptPhys = *(volatile UINT64 *)(UINTN)gVmxHostBlock.Pml4Phys;
          HostPdptPhys &= ~(UINT64)0xFFF;
        }
        for (i = 0; i < 4; i++) {
          UINT64  Source;

          if (HostPdptPhys != 0) {
            Source = *(volatile UINT64 *)(UINTN)(HostPdptPhys + i * 8);
          } else {
            //
            // No identity map published?  This cannot happen after
            // VmxHostPrepare, but never trust the guest-supplied table:
            // build an absent entry rather than preserving its address.
            //
            Source = 0;
          }
          Pdpt32[i] = (Source & ~(UINT64)0xFFF) | (UINT64)1;   // address | P
        }
        (VOID)VmxWrite (VMCS_GUEST_CR3, (UINTN)gVmxHostBlock.Pdpt32Phys);
        mCr3Reasserts[CpuIdx]++;
      }
    } else if ((GuestEfer & BIT10) != 0) {         // EFER.LMA
      NewControls |= VM_ENTRY_LONG_MODE;
    } else {
      NewControls &= ~VM_ENTRY_LONG_MODE;
      //
      // Legacy (non-IA-32e) PAE guest: the processor re-loads the four PDPTEs
      // from CR3 on every VM entry and rejects the entry with invalid guest
      // state when a *present* PDPTE has bits 1-2 or 5-8 set (SDM Vol. 3C
      // 26.3.1, "VM-entry checks on guest state").  A CPU that has walked
      // those tables sets A (bit 5) in memory, so the second entry with the
      // same CR3 is rejected even though the guest changed nothing.
      //
      // Measured on the Windows 11 25H2 boot path: bootmgfw drops the CPU to
      // 32-bit PAE paging (EFER=0, CR0=0x80010033, CR4.PAE=1) at RIP
      // 0x6D0FA5 with CR3=0x1AB000 whose PDPTE0 reads 0x1AE023 (P|A), and
      // Bochs then reports "VMENTER: Guest State PDPTRs Checks Failed" and
      // the machine stops.  Clearing the reserved bits in place is invisible
      // to the guest - the paging walk ignores bits 1-2 and 5-8 - and makes
      // the state re-enterable.
      //
      VmxSanitizeLegacyPdpt ();
    }

    if (NewControls != (UINT32)EntryControls) {
      return VmxWrite (VMCS_CTRL_ENTRY, NewControls);
    }
    return EFI_SUCCESS;
  }

//
// Dump the VMCS guest state when VM entry fails the consistency checks.
// InvalidGuestState with no other clue is almost always a mismatch between a
// field written once at launch and what the guest has since done (segments,
// EFER, CR0/CR4).  Printing the fields makes the offending one obvious.
//
STATIC UINT32 mPrevExitReason[SSE42HV_MAX_VCPU];   // per CPU: exit reason handled just before this one

//
// v52 (audit L-5): per-CPU deferral counter (was an unsynchronised
// function-scope static shared by every CPU).
//
STATIC UINTN  mBlockedArmDeferrals[SSE42HV_MAX_VCPU];

/**
  v52 (audit H-3b): reset one CPU's exit-path diagnostics and ratchets.

  The VMCS is torn down and rebuilt at every launch (the S3 park/re-arm path
  and every re-launch), but the C-side trackers used to survive that: after an
  S3 resume `DumpGuestStateOnEntryFailure` reported a "previous exit reason"
  from before the sleep, the per-CPU entry-repair/fault ratchets carried an
  exhausted boot budget, and every bounded logger had already spent its
  "first few in full" allowance - so the highest-risk path in the driver was
  the one with the least observability.

  Called (through VmxHostGetRelocatedSymbol - the counters live in the
  relocated image, which is the copy the exit path updates) at the start of
  every VmxSetupVmcsGuest, i.e. for the BSP launch, every AP launch, and both
  S3 re-launches.  CpuIndex < SSE42HV_MAX_VCPU resets just that CPU; the
  global log budgets are reset by VmxExitResetAllDiagnostics().

  @param[in] CpuIndex  CPU whose per-CPU state is cleared.
**/
VOID
VmxExitResetDiagnostics (
  IN UINTN  CpuIndex
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  mPrevExitReason[CpuIndex]      = 0;
  mParkedEventDrops[CpuIndex]    = 0;
  mCr3Reasserts[CpuIndex]        = 0;
  mPdptSanitized[CpuIndex]       = 0;
  mBlockedArmDeferrals[CpuIndex] = 0;
  mEntryRepairUsed[CpuIndex]     = 0;
  mGuestFaultForced[CpuIndex]    = FALSE;
  mEntryFailPost[CpuIndex]       = 0;
  mEntryFailField[CpuIndex]      = 0;
  mVm86SkipStreak[CpuIndex]      = 0;
  mVm86SkipPending[CpuIndex]     = 0;
  ZeroMem (mFaultDumpPerVector[CpuIndex], sizeof (mFaultDumpPerVector[CpuIndex]));
  mFaultDumpTotal[CpuIndex]      = 0;
  ZeroMem (mRipSamples[CpuIndex], sizeof (mRipSamples[CpuIndex]));
  mRipSampleCount[CpuIndex]      = 0;
  mRipSamplePrints[CpuIndex]     = 0;
#if SSE42HV_STEP_TRACE
  mStepLeft[CpuIndex]            = 0;
  mStepOneShot[CpuIndex]         = 0;
#endif
}

/**
  v52 (audit H-3b): reset every CPU and the file-scope diagnostic log budgets.

  Called for the BSP launch (CpuIndex 0), which covers the cold boot and the
  S3 resume tail; AP launches then reset only their own per-CPU state.
**/
VOID
VmxExitResetAllDiagnostics (
  VOID
  )
{
  UINTN  i;

  mVm86SkipCount          = 0;
  mVm86SkipDetails        = 0;
  mWakeHltIdleLogged      = 0;
  mVm86HaltCount          = 0;
  mVm86HaltWakeCount      = 0;
  mVm86IntrDeliveries     = 0;
  mVm86StringIoCount      = 0;
  mVm86MsrUnhandled       = 0;
  mVm86RejectCount        = 0;
  mGdtrLogged             = 0;
  mDtOperandLogged        = 0;
  mApCrAccessLogged       = 0;
  mCrAccessLogged         = 0;
  mA20ClearPort92Logged   = FALSE;
  mA20ClearKbcLogged      = FALSE;
  mStringIoLogged         = 0;
  mUnknownSlpTypWrites    = 0;
  mSpStkPrints            = 0;
#if SSE42HV_WINPE_THUNK_SRC
  mWinpeSrcPrints         = 0;
#endif
#if SSE42HV_STEP_TRACE
  mStepPrints             = 0;
#endif
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    VmxExitResetDiagnostics (i);
  }
}

/**
  v52 (audit H-3b): boot self-test for the diagnostic reset.

  Dirties a representative set of the counters/ratchets the reset is supposed
  to clear - a per-CPU ratchet (mEntryRepairUsed), a per-CPU log budget
  (mBlockedArmDeferrals), the "previous exit reason" field the VM-entry dump
  reads, and a file-scope budget - then calls the same function every launch
  calls and checks all of them are zero.  A regression that leaves one of
  them alive across a VMCS rebuild is a boot KAT failure, not a stale value
  discovered on an S3 resume.

  @retval TRUE   every sampled field was cleared.
**/
BOOLEAN
EFIAPI
VmxExitDiagnosticsResetSelfTest (
  VOID
  )
{
  UINTN  Cpu = 1;

  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = 0;
  }
  mVm86SkipCount          = 0x5A5A;
  mVm86MsrUnhandled       = 7;
  mVm86RejectCount        = 9;
  mPrevExitReason[Cpu]    = 40;
  mBlockedArmDeferrals[Cpu] = 11;
  mEntryRepairUsed[Cpu]   = 3;
  mGuestFaultForced[Cpu]  = TRUE;
  mEntryFailPost[Cpu]     = 0x77;
  mEntryFailField[Cpu]    = 6;

  VmxExitResetAllDiagnostics ();

  if ((mVm86SkipCount != 0) || (mVm86MsrUnhandled != 0) ||
      (mVm86RejectCount != 0) || (mPrevExitReason[Cpu] != 0) ||
      (mBlockedArmDeferrals[Cpu] != 0) || (mEntryRepairUsed[Cpu] != 0) ||
      mGuestFaultForced[Cpu] || (mEntryFailPost[Cpu] != 0) ||
      (mEntryFailField[Cpu] != 0)) {
    return FALSE;
  }
  return TRUE;
}

STATIC
VOID
DumpGuestStateOnEntryFailure (
  IN UINT32  ExitReason
  )
{
  UINT64  V;

#define DUMP_FIELD(name, field)                                          \
  do {                                                                   \
    V = 0;                                                               \
    VmxRead ((field), &V);                                               \
    DEBUG ((DEBUG_ERROR, "[Sse42Hv]   %a = 0x%lx\n", (name), V));        \
  } while (0)

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VM-entry failed; previous exit reason %u, this one %u\n",
          (UINT32)mPrevExitReason[VmxExitCpuIndex ()], (UINT32)ExitReason));
  DUMP_FIELD ("entry ctls   ", VMCS_CTRL_ENTRY);
  DUMP_FIELD ("guest CR0    ", VMCS_GUEST_CR0);
  DUMP_FIELD ("guest CR3    ", VMCS_GUEST_CR3);
  //
  // A non-IA-32e guest needs CR3 to be the 32-bit PAE PDPT.  Print what the
  // VMCS holds against what it should hold, whether the VM86 CR3 re-assert ran
  // before this entry, and the PDPTE values themselves: the VM-entry PDPTR
  // check looks only at those, so a stale CR3 and a malformed PDPT look
  // identical from the exit reason alone.
  //
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   Pdpt32Phys   = 0x%lx   GuestVm86Mode = %u   Cr3Reasserts = %lu\n",
          (UINT64)gVmxHostBlock.Pdpt32Phys,
          (UINT32)(gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode ? 1 : 0),
          (UINT64)mCr3Reasserts[VmxExitCpuIndex ()]));
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv]   legacy-PAE PDPTE sanitizations on this CPU = %lu\n",
          (UINT64)mPdptSanitized[VmxExitCpuIndex ()]));
  if (gVmxHostBlock.Pdpt32Phys != 0) {
    UINTN  i;
    for (i = 0; i < 4; i++) {
      UINT64  P;
      UINT64  Cr3Now = 0;
      V = 0;
      P = 0;
      if (VmxRead (VMCS_GUEST_CR3, &Cr3Now) == EFI_SUCCESS &&
          (Cr3Now & 0xFFF) == 0) {
        //
        // v49 (audit 3.11): go through the root guest-physical accessor, not a
        // raw dereference.  The accessor enforces the identity map's physical
        // bound, so a guest CR3 that is not a mapped frame prints 0 instead of
        // turning a diagnostic into a second fault while the first is being
        // reported.  (The identity map covers all of MAXPHYADDR and CR3 is
        // range-checked on write, so this is defence in depth; the read of a
        // device-window page has no #PF but can have side effects, and this
        // helper makes the access explicit.)
        //
        if (EFI_ERROR (VmxHostReadGuestPhysical (NULL, Cr3Now + i * 8, &P,
                                                 sizeof (P)))) {
          P = 0;
        }
      }
      {
        UINT64  Pdpt32Entry = 0;

        //
        // Driver-owned: the 32-bit PAE PDPT lives in the arena.  DIAG assert
        // pins that it can never become a guest-supplied address.
        //
        VMX_HOST_OWNED_ASSERT (gVmxHostBlock.Pdpt32Phys, SIZE_4KB);
        Pdpt32Entry = *(volatile UINT64 *)(UINTN)((UINTN)gVmxHostBlock.Pdpt32Phys + i * 8);
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv]   CR3[%lu]       = 0x%lx   Pdpt32[%lu] = 0x%lx\n",
                (UINT64)i, P, (UINT64)i, Pdpt32Entry));
      }
    }
  }
  DUMP_FIELD ("guest CR4    ", VMCS_GUEST_CR4);
  DUMP_FIELD ("guest EFER   ", VMCS_GUEST_IA32_EFER);
  DUMP_FIELD ("guest RFLAGS ", VMCS_GUEST_RFLAGS);
  DUMP_FIELD ("guest RIP    ", VMCS_GUEST_RIP);
  DUMP_FIELD ("guest RSP    ", VMCS_GUEST_RSP);
  DUMP_FIELD ("activity     ", VMCS_GUEST_ACTIVITY_STATE);
  DUMP_FIELD ("interruptib  ", VMCS_GUEST_INTERRUPTIBILITY);
  DUMP_FIELD ("CS sel       ", VMCS_GUEST_CS_SELECTOR);
  DUMP_FIELD ("CS base      ", VMCS_GUEST_CS_BASE);
  DUMP_FIELD ("CS limit     ", VMCS_GUEST_CS_LIMIT);
  DUMP_FIELD ("CS access    ", VMCS_GUEST_CS_ACCESS_RIGHTS);
  DUMP_FIELD ("SS sel       ", VMCS_GUEST_SS_SELECTOR);
  DUMP_FIELD ("SS access    ", VMCS_GUEST_SS_ACCESS_RIGHTS);
  DUMP_FIELD ("DS sel       ", VMCS_GUEST_DS_SELECTOR);
  DUMP_FIELD ("ES sel       ", VMCS_GUEST_ES_SELECTOR);
  DUMP_FIELD ("FS sel       ", VMCS_GUEST_FS_SELECTOR);
  DUMP_FIELD ("GS sel       ", VMCS_GUEST_GS_SELECTOR);
  DUMP_FIELD ("LDTR sel     ", VMCS_GUEST_LDTR_SELECTOR);
  DUMP_FIELD ("LDTR access  ", VMCS_GUEST_LDTR_ACCESS_RIGHTS);
  DUMP_FIELD ("TR sel       ", VMCS_GUEST_TR_SELECTOR);
  DUMP_FIELD ("TR base      ", VMCS_GUEST_TR_BASE);
  DUMP_FIELD ("TR limit     ", VMCS_GUEST_TR_LIMIT);
  DUMP_FIELD ("TR access    ", VMCS_GUEST_TR_ACCESS_RIGHTS);
  DUMP_FIELD ("GDTR base    ", VMCS_GUEST_GDTR_BASE);
  DUMP_FIELD ("GDTR limit   ", VMCS_GUEST_GDTR_LIMIT);
  DUMP_FIELD ("IDTR base    ", VMCS_GUEST_IDTR_BASE);
  DUMP_FIELD ("IDTR limit   ", VMCS_GUEST_IDTR_LIMIT);
#undef DUMP_FIELD
}

/**
  Classify a VM-entry failure into the one field most likely responsible
  (V23-2).  The processor does not report a field for a reason-33 guest-state
  failure, so the driver derives a stable small code from the VMCS state it
  was about to load.  Codes:

    0  no classification attempted / not a guest-state failure
    1  armed entry interruption-information the guest cannot accept
    2  non-active activity state combined with STI/MOV-SS/SMI blocking
    3  guest CR0 outside IA32_VMX_CR0_FIXED0/FIXED1
    4  guest CR4 outside IA32_VMX_CR4_FIXED0/FIXED1
    5  IA-32e entry control disagrees with EFER.LMA
    6  64-bit-only RIP/RSP content in a non-64-bit entry
    7  unclassified guest-state failure
    15 MSR-load failure (reason 34; the exit qualification names the MSR)

  The function only READS state: it is called on a path that is about to halt
  or retry, never on the hot path.

  @param[in] ArmedInfo  Current VMCS_CTRL_ENTRY_INTERRUPT_INFO value.
  @return  The field class above.
**/
STATIC
UINT32
VmxEntryFailureField (
  IN UINTN  ArmedInfo
  )
{
  UINTN   Activity = 0;
  UINTN   Interruptibility = 0;
  UINTN   Rflags = 0;
  UINTN   Cr0 = 0;
  UINTN   Cr4 = 0;
  UINTN   EntryCtl = 0;
  UINTN   Rip = 0;
  UINTN   Rsp = 0;
  UINTN   CpuIndex;
  UINT64  Efer = 0;
  UINT64  Fixed0;
  UINT64  Fixed1;
  UINT8   IType;

  (VOID)VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity);
  (VOID)VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility);
  (VOID)VmxRead (VMCS_GUEST_RFLAGS, &Rflags);
  (VOID)VmxRead (VMCS_GUEST_CR0, &Cr0);
  (VOID)VmxRead (VMCS_GUEST_CR4, &Cr4);
  (VOID)VmxRead (VMCS_CTRL_ENTRY, &EntryCtl);
  (VOID)VmxRead (VMCS_GUEST_RIP, &Rip);
  (VOID)VmxRead (VMCS_GUEST_RSP, &Rsp);

  //
  // 1: an armed entry-interruption-information that VM entry will refuse.
  // For external interrupts and NMIs the checks are "guest interruptibility
  // bits 0:1 clear and RFLAGS.IF=1" (NMIs only need the blocking bits).
  //
  if (ArmedInfo != 0) {
    IType = (UINT8)((ArmedInfo >> 8) & 0x7);
    if ((IType == 0) || (IType == 2)) {
      if (((Interruptibility & 0x3) != 0) ||
          ((IType == 0) && ((Rflags & BIT9) == 0))) {
        return 1;
      }
    }
  }
  //
  // 2: only ACTIVE may be entered with STI/MOV-SS/SMI blocking set.
  //
  if ((Activity != 0) && ((Interruptibility & 0x7) != 0)) {
    return 2;
  }
  //
  // 3/4: CR0/CR4 must contain FIXED0 and no bit outside FIXED1.
  //
  Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  if ((((UINT64)Cr0 & Fixed0) != Fixed0) || (((UINT64)Cr0 & ~Fixed1) != 0)) {
    return 3;
  }
  Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  if ((((UINT64)Cr4 & Fixed0) != Fixed0) || (((UINT64)Cr4 & ~Fixed1) != 0)) {
    return 4;
  }
  //
  // 5: IA-32e mode guest control must match EFER.LMA.  EFER has no VMCS
  // field on this CPU class; the VM-entry MSR-load list carries it, so use
  // the software shadow.
  //
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex < SSE42HV_MAX_VCPU) {
    Efer = gVmxContext[CpuIndex].GuestEfer;
  }
  if (((EntryCtl & VM_ENTRY_LONG_MODE) != 0) != ((Efer & BIT10) != 0)) {
    return 5;
  }
  //
  // 6: a non-64-bit entry may not load RIP/RSP bits 63:32.
  //
  if (((EntryCtl & VM_ENTRY_LONG_MODE) == 0) &&
      ((((UINT64)Rip >> 32) != 0) || (((UINT64)Rsp >> 32) != 0))) {
    return 6;
  }
  return 7;
}

//
// P1.3 (v33): repair a VM-entry failure (reason 33) instead of halting the
// vCPU.  The audit's finding: a legacy transition such as a resume trampoline
// or EFI SetVirtualAddressMap can leave the VMCS guest state internally
// inconsistent; the old code retried once (stale entry info only) and then
// halted that CPU with POST 0xDE while the other CPUs kept running, so Windows
// saw a dead processor (watchdog) instead of a diagnosable fault.
//
// The processor does not report which field failed (VM-instruction error 8 is
// just "invalid guest state"), but VmxEntryFailureField classifies the state
// the driver was about to load.  This pass repairs the inconsistencies that
// classification can name, using exactly the transformations the rest of this
// file already applies when it builds guest state:
//
//   2  non-ACTIVE activity with STI/MOV-SS/SMI blocking
//      -> clear the blocking bits: the HLT/WAIT_FOR_SIPI is the instruction
//         the shadow protected, so the shadow has expired by definition.
//   3/4 CR0/CR4 outside IA32_VMX_CRx_FIXED0/FIXED1
//      -> (Cr | FIXED0) & FIXED1, the same mask the SIPI launch applies.
//   5  IA-32e entry control vs EFER.LMA (the EFER MSR-load list/value can be
//      stale after a direct VMCS edit by a park/SIPI/S3 path)
//      -> re-derive LMA, refresh the MSR-load list and rewrite the control.
//   6  RIP/RSP bits 63:32 in a non-64-bit entry
//      -> truncate to 32 bits (a visible fault beats a dead CPU).
//
// Always applied as preconditions, because any of them can itself be the
// reason the entry failed:
//   * CR4.PCIDE with CR0.PG=0 is illegal; clear PCIDE (this is the
//     "PCIDE vs PGD" inconsistency in the audit - x86 calls the disabled-
//     paging state CR0.PG=0, not a PGD bit).
//   * CS.L (64-bit code segment) requires long mode: force CR0.PE|PG and
//     CR4.PAE so the selector the guest is actually executing is enterable.
//
// Returns TRUE when it changed state (the caller retries the entry), FALSE
// when nothing it knows how to repair was wrong.
//
#define CR4_PCIDE     BIT17
#define CR4_PAE       BIT5
#define SEG_AR_CS_L   BIT13

STATIC
BOOLEAN
VmxRepairEntryState (
  IN UINT32  Field
  )
{
  UINTN   CpuIndex;
  UINTN   Cr0 = 0;
  UINTN   Cr4 = 0;
  UINTN   CsAr = 0;
  UINTN   EntryCtl = 0;
  UINTN   Rflags = 0;
  UINTN   Rip = 0;
  UINTN   Rsp = 0;
  UINT64  Fixed0;
  UINT64  Fixed1;
  UINT64  Efer;
  BOOLEAN Changed = FALSE;
  BOOLEAN WantLong;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR0, &Cr0)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Cr4)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr)) ||
      EFI_ERROR (VmxRead (VMCS_CTRL_ENTRY, &EntryCtl)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Rflags))) {
    return FALSE;
  }

  //
  // 2: a non-ACTIVE activity state cannot be entered with any blocking bit.
  //
  if (Field == 2) {
    UINTN  Activity = 0;
    UINTN  Interruptibility = 0;

    if ((VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity) == EFI_SUCCESS) &&
        (Activity != GUEST_ACTIVITY_ACTIVE) &&
        (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &Interruptibility) == EFI_SUCCESS) &&
        (Interruptibility != 0)) {
      (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
      Changed = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM-entry repair cpu%lu: cleared interruptibility 0x%lx "
              "for non-active activity %lu\n",
              (UINT64)CpuIndex, (UINT64)Interruptibility, (UINT64)Activity));
    }
  }

  //
  // 3/4: CR0/CR4 fixed bits.  These are the values VMX itself requires, and
  // the SIPI launch path already builds its guest CR0/CR4 this way.
  //
  if (Field == 3 || Field == 4) {
    Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
    Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
    if (((((UINT64)Cr0 & Fixed0) != Fixed0) || (((UINT64)Cr0 & ~Fixed1) != 0)) &&
        (Fixed0 != 0)) {
      UINTN  NewCr0 = (UINTN)(((UINT64)Cr0 | Fixed0) & Fixed1);

      if (NewCr0 != Cr0) {
        (VOID)VmxWrite (VMCS_GUEST_CR0, NewCr0);
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VM-entry repair cpu%lu: CR0 0x%lx -> 0x%lx "
                "(fixed0=0x%lx fixed1=0x%lx)\n",
                (UINT64)CpuIndex, (UINT64)Cr0, (UINT64)NewCr0, Fixed0, Fixed1));
        Cr0 = NewCr0;
        Changed = TRUE;
      }
    }
    Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
    Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
    if (((((UINT64)Cr4 & Fixed0) != Fixed0) || (((UINT64)Cr4 & ~Fixed1) != 0)) &&
        (Fixed0 != 0)) {
      UINTN  NewCr4 = (UINTN)(((UINT64)Cr4 | Fixed0) & Fixed1);

      if (NewCr4 != Cr4) {
        (VOID)VmxWrite (VMCS_GUEST_CR4, NewCr4);
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VM-entry repair cpu%lu: CR4 0x%lx -> 0x%lx "
                "(fixed0=0x%lx fixed1=0x%lx)\n",
                (UINT64)CpuIndex, (UINT64)Cr4, (UINT64)NewCr4, Fixed0, Fixed1));
        Cr4 = NewCr4;
        Changed = TRUE;
      }
    }
  }

  //
  // Precondition: PCIDE needs paging.  (The audit calls this "PCIDE vs
  // CR0.PGD"; x86 has no PGD bit in CR0 - the illegal combination is
  // CR4.PCIDE=1 with CR0.PG=0, SDM Vol. 3A 2.5.)
  //
  if (((Cr4 & CR4_PCIDE) != 0) && ((Cr0 & CR0_PG) == 0)) {
    (VOID)VmxWrite (VMCS_GUEST_CR4, Cr4 & ~(UINTN)CR4_PCIDE);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM-entry repair cpu%lu: cleared CR4.PCIDE with CR0.PG=0 "
            "(CR4 0x%lx -> 0x%lx)\n",
            (UINT64)CpuIndex, (UINT64)Cr4, (UINT64)(Cr4 & ~(UINTN)CR4_PCIDE)));
    Cr4 &= ~(UINTN)CR4_PCIDE;
    Changed = TRUE;
  }

  //
  // Precondition: a 64-bit code segment (CS.L=1) and EFER.LMA both require
  // long mode, i.e. CR0.PG and CR4.PAE.  Forcing them on is the same
  // transformation the PG=0 illusion uses (real CR0.PG forced to 1 while the
  // read shadow reports the guest's value), so the guest's view is unchanged.
  //
  Efer = gVmxContext[CpuIndex].GuestEfer;
  WantLong = (BOOLEAN)((((CsAr & SEG_AR_CS_L) != 0) ||
                        ((Efer & EFER_LMA) != 0) ||
                        ((EntryCtl & VM_ENTRY_LONG_MODE) != 0)));
  if (WantLong &&
      (((Cr0 & CR0_PG) == 0) || ((Cr4 & CR4_PAE) == 0))) {
    UINTN  NewCr0 = Cr0 | CR0_PE | CR0_PG;
    UINTN  NewCr4 = Cr4 | CR4_PAE;

    if (NewCr0 != Cr0) {
      (VOID)VmxWrite (VMCS_GUEST_CR0, NewCr0);
      Cr0 = NewCr0;
    }
    if (NewCr4 != Cr4) {
      (VOID)VmxWrite (VMCS_GUEST_CR4, NewCr4);
      Cr4 = NewCr4;
    }
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM-entry repair cpu%lu: long-mode state needs paging - "
            "forced CR0.PE|PG (0x%lx) and CR4.PAE (0x%lx) for CS.L=%u LMA=%u "
            "entry_long=%u\n",
            (UINT64)CpuIndex, (UINT64)Cr0, (UINT64)Cr4,
            (UINT32)(((CsAr & SEG_AR_CS_L) != 0) ? 1 : 0),
            (UINT32)(((Efer & EFER_LMA) != 0) ? 1 : 0),
            (UINT32)(((EntryCtl & VM_ENTRY_LONG_MODE) != 0) ? 1 : 0)));
    Changed = TRUE;
  }

  //
  // 5: EFER.LMA / entry control / MSR-list agreement.  VmxPrepareGuestEntryMode
  // is the single owner of that derivation; call it after the CR edits above.
  //
  if (Field == 5) {
    VmxSyncGuestLma (&gVmxContext[CpuIndex]);
    if (!EFI_ERROR (VmxPrepareGuestEntryMode ())) {
      Changed = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM-entry repair cpu%lu: re-derived EFER.LMA=0x%lx and "
              "the IA-32e entry control\n",
              (UINT64)CpuIndex,
              (UINT64)(gVmxContext[CpuIndex].GuestEfer & EFER_LMA)));
    }
  }

  //
  // 6: a non-64-bit entry may not carry 64-bit RIP/RSP.
  //
  // V34 (audit 2.2): do NOT "repair" this by truncating.  Truncating fabricates
  // an address the guest never executed: the vCPU resumes at (RIP & 0xFFFFFFFF)
  // with the high half silently discarded, so a broken AP keeps running at a
  // garbage address and its later fault names the garbage, not the defect.  A
  // halt (or a forced guest #GP reported against the real state) that names the
  // full RIP/RSP is strictly more useful.  Returning FALSE without changing
  // anything routes this into VmxForceGuestFaultOnEntryFailure, which reports
  // the original 64-bit RIP/RSP before it builds the legal entry state.
  //
  if ((Field == 6) && ((EntryCtl & VM_ENTRY_LONG_MODE) == 0)) {
    if (VmxRead (VMCS_GUEST_RIP, &Rip) == EFI_SUCCESS &&
        VmxRead (VMCS_GUEST_RSP, &Rsp) == EFI_SUCCESS &&
        ((((UINT64)Rip >> 32) != 0) || (((UINT64)Rsp >> 32) != 0))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM-entry repair cpu%lu: REFUSED to truncate a "
              "non-64-bit entry with 64-bit RIP 0x%lx / RSP 0x%lx - the entry "
              "will be reported at the real state instead of resumed at a "
              "fabricated address\n",
              (UINT64)CpuIndex, (UINT64)Rip, (UINT64)Rsp));
    }
  }

  //
  // RFLAGS[1] is architecturally always 1; a guest shadow that lost it makes
  // every VM entry fail ("RFLAGS[1] cleared") and is trivially repairable.
  //
  if ((Rflags & BIT1) == 0) {
    (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Rflags | BIT1);
    Changed = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VM-entry repair cpu%lu: set RFLAGS[1] (0x%lx -> 0x%lx)\n",
            (UINT64)CpuIndex, (UINT64)Rflags, (UINT64)(Rflags | BIT1)));
  }

  return Changed;
}

/**
  P1.3 fallback: when no repair can make the VMCS enterable, enter with the
  least-hostile legal state and inject a guest-visible #GP(0) instead of
  halting the vCPU.  A bugcheck that names the faulting guest RIP is
  diagnosable; a POST 0xDE dead processor is not.

  @retval TRUE   a #GP has been armed and the entry may be retried.
  @retval FALSE  even the synthetic state cannot be built (VM86 guest, or a
                 VMREAD failed): the caller halts.
**/
STATIC
BOOLEAN
VmxForceGuestFaultOnEntryFailure (
  VOID
  )
{
  UINTN   CpuIndex;
  UINTN   Cr0 = 0;
  UINTN   Cr4 = 0;
  UINTN   EntryCtl = 0;
  UINTN   Rflags = 0;
  UINTN   Rip = 0;
  UINTN   Rsp = 0;
  UINTN   Activity = 0;
  UINT64  Fixed0;
  UINT64  Fixed1;
  UINT64  Efer;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return FALSE;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR0, &Cr0)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Cr4)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Rflags)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RIP, &Rip)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_RSP, &Rsp)) ||
      EFI_ERROR (VmxRead (VMCS_CTRL_ENTRY, &EntryCtl)) ||
      EFI_ERROR (VmxRead (VMCS_GUEST_ACTIVITY_STATE, &Activity))) {
    return FALSE;
  }
  //
  // A VM86 guest has the real-mode IVT as its IDTR: an injected #GP would
  // fail delivery.  Do not pretend.
  //
  if ((Rflags & BIT17) != 0) {
    return FALSE;
  }

  Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr0 = (UINTN)(((UINT64)Cr0 | Fixed0) & Fixed1);
  Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  Cr4 = (UINTN)(((UINT64)Cr4 | Fixed0) & Fixed1);
  Cr4 &= ~(UINTN)CR4_PCIDE;

  Efer = gVmxContext[CpuIndex].GuestEfer;
  if (((EntryCtl & VM_ENTRY_LONG_MODE) != 0) || ((Efer & EFER_LMA) != 0)) {
    Cr0 |= CR0_PE | CR0_PG;
    Cr4 |= CR4_PAE;
  } else {
    //
    // V34 (audit 2.2): the forced-fault entry must be legal, so a 64-bit state
    // is reduced to 32 bits here - but never silently: record the ORIGINAL
    // values first, because the guest-visible #GP will be reported against the
    // truncated RIP and this line is the only place the real address survives.
    //
    if ((((UINT64)Rip >> 32) != 0) || (((UINT64)Rsp >> 32) != 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VM-entry repair cpu%lu: forced-#GP entry truncates "
              "the real state for legality - original RIP 0x%lx RSP 0x%lx "
              "(the injected #GP will report 0x%x/0x%x)\n",
              (UINT64)CpuIndex, (UINT64)Rip, (UINT64)Rsp,
              (UINT32)Rip, (UINT32)Rsp));
    }
    Rip = (UINTN)(UINT32)Rip;
    Rsp = (UINTN)(UINT32)Rsp;
  }
  Rflags |= BIT1;
  (VOID)VmxWrite (VMCS_GUEST_CR0, Cr0);
  (VOID)VmxWrite (VMCS_GUEST_CR4, Cr4);
  (VOID)VmxWrite (VMCS_GUEST_RIP, Rip);
  (VOID)VmxWrite (VMCS_GUEST_RSP, Rsp);
  (VOID)VmxWrite (VMCS_GUEST_RFLAGS, Rflags);
  (VOID)VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0);
  if (Activity != GUEST_ACTIVITY_ACTIVE) {
    (VOID)VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
  }
  gGuestCurrent->OrigRip    = (UINT64)Rip;
  gGuestCurrent->OrigRsp    = (UINT64)Rsp;
  gGuestCurrent->OrigRflags = (UINT64)Rflags;

  //
  // Guest-visible #GP(0) at the RIP the broken entry would have resumed at.
  //
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
  VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                          VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                          VM_ENTRY_INTR_ERROR_CODE_VALID |
                          (VECTOR_GP & 0xFF));
  (VOID)VmxWrite (VMCS_CTRL_ENTRY_EXCEPTION_ERROR, 0);
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VM-entry repair cpu%lu: no repair possible - forcing a "
          "guest-visible #GP(0) at rip=0x%lx instead of halting the vCPU\n",
          (UINT64)CpuIndex, (UINT64)Rip));
  return TRUE;
}


//------------------------------------------------------------------------------
// 0xD1 flight recorder.
//
// WHY THIS EXISTS (evidence chain, see symbols\kd\D1_VERDICT.txt):
//   * The 0xD1 record's p2/p3 are the guest's R8/R9 as seen at KeBugCheckEx
//     entry: nt+0x487CCA/0x487CCF spill r8/r9 into the home space and
//     nt+0x487DB3..0x487DBD reload them for KeBugCheck2, which fills
//     KiBugCheckData[2]/[3].
//   * MiLogBadMapper sets exactly those two registers four instructions
//     earlier (nt+0x294520 `movzx r8d, al`, nt+0x29452E `mov r9d, 1`) and
//     neither instruction can cause a VM exit, so on a correct hypervisor the
//     record MUST read p2 = (CR8 & 0xF) <= 15 and p3 = 1.
//   * It reads p2 = 0xFF instead, which is not a value any CR8 read can
//     produce: the rig's CPU model returns `(APIC.TPR >> 4) & 0xF`
//     (edkenv\Bochs\bochs\cpu\crregs.cc, BX_CPU_C::get_cr8).
// So a guest GPR (R8, and R9 too) was changed by the hypervisor itself.
//
// The recorder keeps the last SSE42HV_FLIGHT_DEPTH exits per CPU - reason,
// RIP and the guest GPRs the trampoline spilled - and dumps that history when
// something points at the bugcheck: an I/O exit (the blue-screen banner is
// printed to COM1 with port I/O and the boot itself performs almost none), a
// CR8 access, or a mismatch between the slot the trampoline spilled into and
// the slot the C side resolves for register writes.  Every dump is bounded, so
// the log cannot run away.
//------------------------------------------------------------------------------
#define SSE42HV_FLIGHT_DEPTH   32
#define SSE42HV_FLIGHT_DUMPS   6
//
// Self-trigger budget: exactly one bounded dump per CPU (the ring itself caps
// the dump at 32 entries + header, i.e. 33 lines).  A second and later
// candidate is counted, not dumped, so a guest that holds 0xFF in R8 cannot
// flood COM2.
//
#define SSE42HV_FLIGHT_TRIGGERS  1
//
// The 0x1E record's p1: ExceptionCode 0xC00000FF sign-extended.  No Windows
// kernel path puts that in a GPR at a VM exit; seeing it is the same class of
// impossible value as R8 == 0xFF.
//
#define SSE42HV_FLIGHT_1E_P1  0xFFFFFFFFC00000FFULL

typedef struct {
  UINT32  Reason;
  UINT32  Reserved;
  UINT64  Rip;
  UINT64  Rax;
  UINT64  Rcx;
  UINT64  Rdx;
  UINT64  Rdi;
  UINT64  R8;
  UINT64  R9;
} SSE42HV_FLIGHT_REC;

STATIC SSE42HV_FLIGHT_REC  mFlight[SSE42HV_MAX_VCPU][SSE42HV_FLIGHT_DEPTH];
STATIC UINT32              mFlightNext[SSE42HV_MAX_VCPU];
STATIC UINT32              mFlightDumps[SSE42HV_MAX_VCPU];
STATIC UINT32              mFlightTrigger[SSE42HV_MAX_VCPU];
STATIC UINT32              mFlightTriggerSuppressed;
STATIC UINT32              mFlightMismatch;
STATIC UINT32              mCr8AccessSeen;

//
// Slot the asm trampoline spilled this exit into.  Set at dispatch entry from
// the pointer the trampoline passed (that is exactly the structure it will
// restore from), so a divergence from VmxGetCurrentGuestState() is a real
// gGuest/gGuestCurrent mix-up: the C handlers would edit a different slot than
// the one that becomes the guest's registers.
//
STATIC GUEST_CPU_STATE     *mInFlightGuest[SSE42HV_MAX_VCPU];

//
// One-time-per-CPU self-check of the HOST_RSP fast index (see VmxExitDispatch).
// FALSE until that CPU's first exit has compared the pointer-derived index with
// the CPUID-derived one.
//
STATIC BOOLEAN             mIndexFastChecked[SSE42HV_MAX_VCPU];

STATIC
VOID
VmxFlightDumpRaw (
  IN UINTN   CpuIndex,
  IN UINT16  Basic,
  IN CONST CHAR8  *Why,
  IN UINT32  DumpNumber
  )
{
  UINT32  Count;
  UINT32  Start;
  UINT32  i;

  Count = mFlightNext[CpuIndex];
  if (Count > SSE42HV_FLIGHT_DEPTH) {
    Count = SSE42HV_FLIGHT_DEPTH;
  }
  Start = (mFlightNext[CpuIndex] + SSE42HV_FLIGHT_DEPTH - Count) % SSE42HV_FLIGHT_DEPTH;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] FLIGHT dump cpu%lu why=%a #%u reason=%u "
          "(oldest first; r8/r9 are the guest's values at that exit)\n",
          (UINT64)CpuIndex, Why, (UINT32)DumpNumber, (UINT32)Basic));
  for (i = 0; i < Count; i++) {
    SSE42HV_FLIGHT_REC  *R = &mFlight[CpuIndex][(Start + i) % SSE42HV_FLIGHT_DEPTH];
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv]   F%02u r=%u rip=0x%lx rax=0x%lx rcx=0x%lx rdx=0x%lx "
            "rdi=0x%lx r8=0x%lx r9=0x%lx\n",
            (UINT64)i, (UINT32)R->Reason, R->Rip, R->Rax, R->Rcx, R->Rdx,
            R->Rdi, R->R8, R->R9));
  }
}

STATIC
VOID
VmxFlightDump (
  IN UINTN   CpuIndex,
  IN UINT16  Basic,
  IN CONST CHAR8  *Why
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU || mFlightDumps[CpuIndex] >= SSE42HV_FLIGHT_DUMPS) {
    return;
  }
  mFlightDumps[CpuIndex]++;
  VmxFlightDumpRaw (CpuIndex, Basic, Why, mFlightDumps[CpuIndex]);
}

STATIC
VOID
VmxFlightRecord (
  IN UINTN   CpuIndex,
  IN UINT16  Basic,
  IN GUEST_CPU_STATE  *Guest
  )
{
  SSE42HV_FLIGHT_REC  *R;

  //
  // v37: flight recorder, diagnostic only (4.2 us/exit measured).  Compiled out
  // of a shipped image; diagnostic builds keep the ring for forensics.  See
  // PcdSse42HvExitDiag in Sse42HvDxe.dec.
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  R = &mFlight[CpuIndex][mFlightNext[CpuIndex] % SSE42HV_FLIGHT_DEPTH];
  R->Reason  = (UINT32)Basic;
  R->Reserved = 0;
  R->Rip     = Guest->OrigRip;
  R->Rax     = Guest->Rax;
  R->Rcx     = Guest->Rcx;
  R->Rdx     = Guest->Rdx;
  R->Rdi     = Guest->Rdi;
  R->R8      = Guest->R8;
  R->R9      = Guest->R9;
  mFlightNext[CpuIndex]++;
}

//
// Candidate-corruption predicate.  Deliberately pure (no log, no budget
// consumption) so the DEBUG-build KAT can force-test it.
//
STATIC
BOOLEAN
VmxFlightHas1EShape (
  IN CONST GUEST_CPU_STATE  *Guest
  )
{
  return (BOOLEAN)(Guest->R8  == SSE42HV_FLIGHT_1E_P1 ||
                   Guest->R9  == SSE42HV_FLIGHT_1E_P1 ||
                   Guest->Rcx == SSE42HV_FLIGHT_1E_P1 ||
                   Guest->Rax == SSE42HV_FLIGHT_1E_P1 ||
                   Guest->Rdx == SSE42HV_FLIGHT_1E_P1 ||
                   Guest->Rdi == SSE42HV_FLIGHT_1E_P1);
}

STATIC
BOOLEAN
VmxFlightIsCandidate (
  IN CONST GUEST_CPU_STATE  *Guest
  )
{
  if (Guest == NULL) {
    return FALSE;
  }
  //
  // The 0xD1 signature: p2 is R8 at KeBugCheckEx entry and the only producer
  // at the MiLogBadMapper site is `movzx r8d, al` of CR8 (architectural range
  // 0..15).  0xFF therefore cannot come from any guest instruction there.
  //
  if (Guest->R8 == 0xFF) {
    return TRUE;
  }
  //
  // The 0x1E signature in a GPR: ExceptionCode 0xC00000FF sign-extended.
  //
  return VmxFlightHas1EShape (Guest);
}

//
// Called once per exit, after the reason is known.  Bounded diagnostics only.
//
STATIC
VOID
VmxFlightProbe (
  IN UINTN   CpuIndex,
  IN UINT16  Basic,
  IN GUEST_CPU_STATE  *Guest,
  IN UINTN   SlotIdx
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }

  //
  // v37: the flight probe (slot-mismatch check plus the self-trigger scan) is
  // diagnostic-only work on every exit, counted in the flight-recorder item.
  // Compiled out in a shipped image; see PcdSse42HvExitDiag.
  //
  if (!FeaturePcdGet (PcdSse42HvExitDiag)) {
    return;
  }

  //
  // The C-side resolution of "this CPU's guest state" must be the same slot the
  // trampoline just spilled into and will restore from.  If it is not, every
  // handler that writes a guest register (X86SetGpr64 - CPUID, POPCNT, CRC32,
  // CR reads ...) edits one structure while the guest resumes from another.
  // Report the first few and every 4096th after that, so a per-exit divergence
  // cannot flood the log.
  //
  // V28-2: index mInFlightGuest[] with the POINTER-derived SlotIdx that the
  // dispatcher just published, not with the CPUID-derived CpuIndex.  Those two
  // are exactly the pair that can disagree, and gating the check on
  // mInFlightGuest[CpuIndex] disabled it in precisely that case (the array
  // entry at CpuIndex was never written by this exit).  That is the failure the
  // probe exists to catch.
  //
  if (SlotIdx < SSE42HV_MAX_VCPU && mInFlightGuest[SlotIdx] == Guest) {
    GUEST_CPU_STATE  *Resolved = gGuestCurrent;

    if (Resolved != Guest) {
      mFlightMismatch++;
      if (mFlightMismatch <= 8 || (mFlightMismatch % 4096) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] GPR SLOT MISMATCH #%u cpu%lu slot%lu: trampoline "
                "slot=0x%lx resolved=0x%lx (delta=0x%lx) rip=0x%lx reason=%u - "
                "handler register writes go to the WRONG slot\n",
                (UINT32)mFlightMismatch, (UINT64)CpuIndex, (UINT64)SlotIdx,
                (UINT64)(UINTN)Guest, (UINT64)(UINTN)Resolved,
                (UINT64)((UINTN)Resolved - (UINTN)Guest),
                Guest->OrigRip, (UINT32)Basic));
        VmxFlightDump (CpuIndex, Basic, "slot-mismatch");
      }
    }
  }

  //
  // SELF-TRIGGER (CR_STATE_VERDICT section 9).  The 0xD1/0x1E crash path makes
  // no I/O exit (KeBugCheckEx writes the banner only after the record is
  // already corrupt), so the old "dump on the bugcheck banner's I/O exit" hook
  // stayed silent.  Instead, dump the instant a candidate value appears in a
  // guest GPR at an exit: the just-recorded ring entry carries it, and the
  // entry before it names the exit whose resume path produced it.
  //
  // Bounded twice: the ring caps a dump at 33 lines, and this fires at most
  // SSE42HV_FLIGHT_TRIGGERS (1) time per CPU.  Later candidates are counted
  // only.  The plain R8 == 0xFF test waits for 20,000 exits because firmware
  // legitimately uses 0xFF as a byte constant; the exact 0x1E shape is never
  // legitimate and is not gated.
  //
  if (VmxFlightIsCandidate (Guest)) {
    BOOLEAN  Exact1E = VmxFlightHas1EShape (Guest);

    if (!Exact1E && mFlightNext[CpuIndex] <= 20000) {
      //
      // Early boot: not the Windows-kernel signature yet.  Stay silent; the
      // ring keeps filling and the post-boot candidate will still be caught.
      //
    } else if (mFlightTrigger[CpuIndex] < SSE42HV_FLIGHT_TRIGGERS) {
      mFlightTrigger[CpuIndex]++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] FLIGHT SELF-TRIGGER cpu%lu exit#%u reason=%u "
              "rip=0x%lx r8=0x%lx r9=0x%lx rcx=0x%lx rax=0x%lx rdx=0x%lx "
              "rdi=0x%lx exact1e=%u - candidate guest-state corruption, "
              "bounded history follows\n",
              (UINT64)CpuIndex, (UINT32)mFlightNext[CpuIndex], (UINT32)Basic,
              Guest->OrigRip, Guest->R8, Guest->R9, Guest->Rcx, Guest->Rax,
              Guest->Rdx, Guest->Rdi, (UINT32)Exact1E));
      VmxFlightDumpRaw (CpuIndex, Basic, "self-trigger", mFlightTrigger[CpuIndex]);
    } else {
      mFlightTriggerSuppressed++;
      if (mFlightTriggerSuppressed <= 4 || (mFlightTriggerSuppressed % 1024) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] FLIGHT self-trigger suppressed #%u cpu%lu exit#%u "
                "reason=%u rip=0x%lx r8=0x%lx (dump budget spent)\n",
                (UINT32)mFlightTriggerSuppressed, (UINT64)CpuIndex,
                (UINT32)mFlightNext[CpuIndex], (UINT32)Basic,
                Guest->OrigRip, Guest->R8));
      }
    }
  }

  //
  // I/O exits are the blue-screen banner's serial output (and near-zero
  // otherwise once Windows is up): dump the history that leads into it.  A
  // CR8 access is likewise a bugcheck-path marker and must never be silent.
  //
  if (Basic == VmxExitReasonIoInstruction && mFlightNext[CpuIndex] > 20000) {
    //
    // The 20000-exit gate keeps the firmware's early port I/O from spending the
    // dump budget: the dumps are reserved for post-boot console traffic, which
    // is where the blue-screen banner appears.  On the instrumented 0xD1 boot
    // the whole firmware + guest bring-up produced three I/O exits in 292000
    // VM exits, so this gate does not lose the event it is aimed at.
    //
    VmxFlightDump (CpuIndex, Basic, "io-exit(bugcheck-banner)");
  } else if (Basic == VmxExitReasonControlRegister) {
    UINTN  Qual = 0;
    if (VmxRead (VMCS_EXIT_QUALIFICATION, &Qual) == EFI_SUCCESS &&
        (Qual & 0xF) == 8) {
      mCr8AccessSeen++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CR8 EXIT #%u cpu%lu qual=0x%lx rip=0x%lx rax=0x%lx "
              "r8=0x%lx r9=0x%lx (CR8 exiting is not armed - this line means "
              "something changed)\n",
              (UINT32)mCr8AccessSeen, (UINT64)CpuIndex, Qual, Guest->OrigRip,
              Guest->Rax, Guest->R8, Guest->R9));
      VmxFlightDump (CpuIndex, Basic, "cr8-access");
    }
  }
}

//
// DEBUG-build force test for the self-trigger (called from the KAT harness).
// Pure aside from one real bounded dump with the ring as it stands (< 33 lines).
// Returns FALSE if the predicate misses either corruption shape or accepts a
// benign register set.
//
BOOLEAN
EFIAPI
VmxFlightSelfTest (
  VOID
  )
{
  GUEST_CPU_STATE  Guest;

  ZeroMem (&Guest, sizeof (Guest));
  Guest.R8 = 0xFF;
  if (!VmxFlightIsCandidate (&Guest)) {
    return FALSE;
  }
  ZeroMem (&Guest, sizeof (Guest));
  Guest.Rcx = SSE42HV_FLIGHT_1E_P1;
  if (!VmxFlightIsCandidate (&Guest)) {
    return FALSE;
  }
  ZeroMem (&Guest, sizeof (Guest));
  Guest.R8 = 0xFE;
  Guest.R9 = 1;
  if (VmxFlightIsCandidate (&Guest)) {
    return FALSE;
  }
  VmxFlightDumpRaw (0, 0, "self-test(r8=0xff)", 1000);
  return TRUE;
}

//
// ---- GPR bracket across exception exits ------------------------------------
//
// Why: the 0xD1/0x1E/0xA "impossible 0xFF" corruption window
// (movzx r8d,al ... call KeBugCheckEx) contains no VM exit, so exit-boundary
// triggers cannot see it.  But the window is entered from the #PF that produced
// the pageable-prototype fault, and that fault *is* a VM exit we handle by
// re-injecting it.  If our exception path changes a guest GPR, or the VMCS
// guest RIP/RSP/RFLAGS it will resume with, the guest continues with the
// corrupted value and the bugcheck parameters later carry it.
//
// The invariant is simple: on every exception path except the software
// emulator (and the VM86/single-step/park paths, which emulate instructions by
// definition), the guest's sixteen GPRs and RIP/RSP/RFLAGS must be bit-identical
// from handler entry to the last C point before VMRESUME.  Anything else is our
// bug and the before/after pair names the register and the handler path.
//
// Snapshot source: the GUEST_CPU_STATE slot the trampoline spilled into and
// will restore from (the dispatcher's `Guest` argument), plus the three VMCS
// fields it will reload.  The asm between the last C point and VMRESUME only
// copies those slots back to the registers, so this is the complete guest
// state at the boundary.
//
// Bounded: the first SSE42HV_GPR_BRACKET_REPORTS *unexpected* events are dumped
// in full (one line per changed register), expected (emulator) changes only
// count, and each CPU prints one summary line every
// SSE42HV_GPR_BRACKET_PERIOD bracketed exceptions.  ~1 line per 4096 faults
// worst case, and the changed-register dump cannot exceed ~2 KB per event.
//
#define SSE42HV_GPR_BRACKET_REPORTS           24
#define SSE42HV_GPR_BRACKET_EXPECTED_REPORTS  8
#define SSE42HV_GPR_BRACKET_PERIOD            4096

typedef struct {
  BOOLEAN  Active;
  BOOLEAN  AllowWrites;
  UINT8    Vector;
  UINT16   Basic;
  UINT32   Reserved;
  UINT64   Cr2;
  UINT64   Qual;
  UINT64   Gpr[16];     // X86_GPR order; [REG_RSP] holds the VMCS guest RSP
  UINT64   Rip;
  UINT64   Rsp;
  UINT64   Rflags;
} SSE42HV_GPR_SNAP;

typedef struct {
  SSE42HV_GPR_SNAP  Snap;
  GPR_BRACKET_PATH  Path;
  UINT32            Checks;       // exception exits bracketed on this CPU
  UINT32            PfChecks;     // of those, #PF
  UINT32            Resumed;      // bracketed exits that reached VMRESUME
  UINT32            Expected;     // changes on a path allowed to write guest state
  UINT32            Unexpected;   // changes on a path that must NOT write guest state
  UINT32            Reports;      // full change reports printed
  UINT32            Suppressed;   // unexpected changes past the report budget
  UINT32            Armed;        // first-#PF "bracket is live" line printed
} SSE42HV_GPR_BRACKET;

STATIC SSE42HV_GPR_BRACKET  mGprBracket[SSE42HV_MAX_VCPU];

STATIC CONST CHAR8 *CONST  mGprNames[16] = {
  "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
  "R8",  "R9",  "R10", "R11", "R12", "R13", "R14", "R15"
};

//
// Guest GPR accessor in architectural (ModR/M) order.  RSP is the one register
// the trampoline does not keep in the GPR array (the CPU swaps it on exit), so
// its authoritative value is the VMCS guest RSP read by the caller.
//
STATIC
UINT64
VmxGprBracketGetGpr (
  IN CONST GUEST_CPU_STATE  *Guest,
  IN UINTN                   Index
  )
{
  switch (Index) {
    case REG_RAX: return Guest->Rax;
    case REG_RCX: return Guest->Rcx;
    case REG_RDX: return Guest->Rdx;
    case REG_RBX: return Guest->Rbx;
    case REG_RSP: return 0;             // caller substitutes the VMCS value
    case REG_RBP: return Guest->Rbp;
    case REG_RSI: return Guest->Rsi;
    case REG_RDI: return Guest->Rdi;
    case REG_R8:  return Guest->R8;
    case REG_R9:  return Guest->R9;
    case REG_R10: return Guest->R10;
    case REG_R11: return Guest->R11;
    case REG_R12: return Guest->R12;
    case REG_R13: return Guest->R13;
    case REG_R14: return Guest->R14;
    case REG_R15: return Guest->R15;
    default:      return 0;
  }
}

//
// Handler entry.  Called from VmxExitDispatch for every reason-0 (exception/NMI)
// exit, before the handler runs.  A snapshot that cannot be read is recorded as
// inactive: the bracket never guesses.
//
STATIC
VOID
VmxGprBracketBegin (
  IN UINTN             Cpu,
  IN UINT16            Basic,
  IN GUEST_CPU_STATE  *Guest
  )
{
  SSE42HV_GPR_BRACKET  *B;
  UINTN                 Info;
  UINTN                 Rip;
  UINTN                 Rsp;
  UINTN                 Rfl;
  UINTN                 Qual;
  UINTN                 i;

  //
  // v37: the exception/VM86 GPR bracket is the single most expensive
  // diagnostic in the handler - 8 VMREADs and 16 GPR copies per exception exit,
  // measured at 25.5 us/exit (12.5% of the emulated PCMPISTRI exit).  It only
  // *checks* guest state and never changes it, so a shipped image compiles it
  // out (PcdSse42HvGprBracket = FALSE); diagnostic builds keep it TRUE.
  //
  if (!FeaturePcdGet (PcdSse42HvGprBracket)) {
    return;
  }

  if (Cpu >= SSE42HV_MAX_VCPU || Guest == NULL) {
    return;
  }
  B = &mGprBracket[Cpu];
  B->Snap.Active    = FALSE;
  B->Snap.AllowWrites = FALSE;
  B->Path           = GprBracketPathReinject;
  B->Snap.Basic     = Basic;

  if (VmxRead (VMCS_RO_EXIT_INTERRUPT_INFO, &Info) != EFI_SUCCESS ||
      (Info & VM_EXIT_INTR_VALID) == 0) {
    return;
  }
  if (VmxRead (VMCS_GUEST_RIP, &Rip) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_RSP, &Rsp) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_RFLAGS, &Rfl) != EFI_SUCCESS) {
    return;
  }
  Qual = 0;
  (VOID)VmxRead (VMCS_EXIT_QUALIFICATION, &Qual);

  B->Snap.Vector = (UINT8)(Info & 0xFF);
  B->Snap.Cr2    = mGuestCr2PerCpu[Cpu];
  B->Snap.Qual   = (UINT64)Qual;
  B->Snap.Rip    = (UINT64)Rip;
  B->Snap.Rsp    = (UINT64)Rsp;
  B->Snap.Rflags = (UINT64)Rfl;
  for (i = 0; i < 16; i++) {
    B->Snap.Gpr[i] = VmxGprBracketGetGpr (Guest, i);
  }
  B->Snap.Gpr[REG_RSP] = (UINT64)Rsp;
  B->Snap.Active = TRUE;

  B->Checks++;
  if (B->Snap.Vector == 14) {
    B->PfChecks++;
    //
    // One line per CPU proves the bracket is actually being exercised: a
    // #PF reinjection with no change is exactly the control datum the task
    // needs ("our #PF handling does not touch guest state").
    //
    if (B->Armed == 0) {
      B->Armed++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] GPR-BRACKET armed cpu%lu: #PF reinjection at rip=0x%lx "
              "cr2=0x%lx qual=0x%lx - all 16 GPRs + RIP/RSP/RFLAGS will be "
              "compared before VMRESUME\n",
              (UINT64)Cpu, (UINT64)Rip, B->Snap.Cr2, (UINT64)Qual));
    }
  }
}

//
// A handler path is about to write guest registers on purpose (instruction
// emulation, VM86 thunk, single-step tracer, AP re-park).  Changes are still
// counted and the first few are printed, but they are not corruption.
//
STATIC
VOID
VmxGprBracketExpectWrites (
  IN GPR_BRACKET_PATH  Path
  )
{
  UINTN  Cpu = VmxExitCpuIndex ();

  if (!FeaturePcdGet (PcdSse42HvGprBracket)) {
    return;
  }
  if (Cpu >= SSE42HV_MAX_VCPU) {
    return;
  }
  if (mGprBracket[Cpu].Snap.Active) {
    mGprBracket[Cpu].Snap.AllowWrites = TRUE;
    mGprBracket[Cpu].Path            = Path;
  }
}

STATIC
CONST CHAR8 *
VmxGprBracketPathName (
  IN GPR_BRACKET_PATH  Path
  )
{
  switch (Path) {
    case GprBracketPathUdEmulated: return "ud-emulated";
    case GprBracketPathVm86:       return "vm86-emulated";
    case GprBracketPathDbTrace:    return "db-trace";
    case GprBracketPathApPark:     return "ap-repark";
    case GprBracketPathReinject:
    default:                       return "reinjection";
  }
}

//
// Last C point before VMRESUME.  Re-read the same state and report exactly the
// slots that differ.  Only a resume can reach VMRESUME, so a halt path just
// disarms the bracket.
//
STATIC
VOID
VmxGprBracketEnd (
  IN UINTN             Cpu,
  IN GUEST_CPU_STATE  *Guest,
  IN EXIT_ACTION       Action
  )
{
  SSE42HV_GPR_BRACKET  *B;
  UINT64                After[16];
  UINTN                 Rip;
  UINTN                 Rsp;
  UINTN                 Rfl;
  BOOLEAN               Changed[16];
  BOOLEAN               RipChanged;
  BOOLEAN               RflagsChanged;
  UINTN                 Count;
  UINTN                 i;

  //
  // v37: paired with VmxGprBracketBegin - diagnostic only, compiled out of a
  // shipped image (PcdSse42HvGprBracket = FALSE).
  //
  if (!FeaturePcdGet (PcdSse42HvGprBracket)) {
    return;
  }

  if (Cpu >= SSE42HV_MAX_VCPU || Guest == NULL) {
    return;
  }
  B = &mGprBracket[Cpu];
  if (!B->Snap.Active) {
    return;
  }
  B->Snap.Active = FALSE;
  if (Action != ExitActionResume) {
    return;
  }

  if (VmxRead (VMCS_GUEST_RIP, &Rip) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_RSP, &Rsp) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_RFLAGS, &Rfl) != EFI_SUCCESS) {
    return;
  }
  B->Resumed++;

  for (i = 0; i < 16; i++) {
    After[i] = VmxGprBracketGetGpr (Guest, i);
  }
  After[REG_RSP] = (UINT64)Rsp;

  Count = 0;
  for (i = 0; i < 16; i++) {
    Changed[i] = (BOOLEAN)(After[i] != B->Snap.Gpr[i]);
    if (Changed[i]) {
      Count++;
    }
  }
  RipChanged    = (BOOLEAN)((UINT64)Rip != B->Snap.Rip);
  RflagsChanged = (BOOLEAN)((UINT64)Rfl != B->Snap.Rflags);
  if (RipChanged) {
    Count++;
  }
  if (RflagsChanged) {
    Count++;
  }

  if (Count == 0) {
    if ((B->Checks == 64) || ((B->Checks % SSE42HV_GPR_BRACKET_PERIOD) == 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] GPR-BRACKET cpu%lu: %u exception exits bracketed "
              "(%u #PF), %u resumed, %u unexpected change(s), %u expected "
              "(emulation) - no guest GPR/RIP/RSP/RFLAGS changed across our "
              "exception handling\n",
              (UINT64)Cpu, (UINT32)B->Checks, (UINT32)B->PfChecks,
              (UINT32)B->Resumed, (UINT32)B->Unexpected, (UINT32)B->Expected));
    }
    return;
  }

  if (B->Snap.AllowWrites) {
    B->Expected++;
    if (B->Expected <= SSE42HV_GPR_BRACKET_EXPECTED_REPORTS) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] GPR-BRACKET cpu%lu: %u expected change(s) on path=%a "
              "reason=%u vec=%u rip=0x%lx cr2=0x%lx qual=0x%lx (emulation is "
              "allowed to write guest state; counted, not treated as corruption)\n",
              (UINT64)Cpu, (UINT32)Count,
              VmxGprBracketPathName (B->Path), (UINT32)B->Snap.Basic,
              (UINT32)B->Snap.Vector, B->Snap.Rip, B->Snap.Cr2, B->Snap.Qual));
    }
    return;
  }

  B->Unexpected++;
  if (B->Reports < SSE42HV_GPR_BRACKET_REPORTS ||
      (B->Unexpected % 4096) == 0) {
    B->Reports++;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] GPR-BRACKET CHANGE #%u cpu%lu reason=%u vec=%u "
            "path=%a rip=0x%lx cr2=0x%lx qual=0x%lx: %u guest state slot(s) "
            "differ across OUR exception handling\n",
            (UINT32)B->Unexpected, (UINT64)Cpu, (UINT32)B->Snap.Basic,
            (UINT32)B->Snap.Vector, VmxGprBracketPathName (B->Path),
            B->Snap.Rip, B->Snap.Cr2, B->Snap.Qual, (UINT32)Count));
    for (i = 0; i < 16; i++) {
      if (Changed[i]) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv]   %a: 0x%lx -> 0x%lx\n",
                mGprNames[i], B->Snap.Gpr[i], After[i]));
      }
    }
    if (RipChanged) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   RIP(VMCS): 0x%lx -> 0x%lx\n",
              B->Snap.Rip, (UINT64)Rip));
    }
    if (RflagsChanged) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv]   RFLAGS(VMCS): 0x%lx -> 0x%lx\n",
              B->Snap.Rflags, (UINT64)Rfl));
    }
  } else {
    B->Suppressed++;
  }
}

//
// v46 (audit): RIP-PROGRESS DETECTOR (SSE42HV_DEBUG_CHECKS only).
//
// Every exit whose handler is supposed to retire an instruction must leave the
// guest's next RIP ahead of the exit-entry RIP.  A handler that forgets turns
// into an infinite VM-exit loop - one instruction re-executed forever - which on
// this platform is indistinguishable from a hang (no output, no fault).  Track
// (entry RIP, exit reason, qualification) and halt loudly on the Nth identical
// no-advance repeat.  The check reads the VMCS RIP after the handler, not the
// Orig* shadow, because the VM86 handlers write the VMCS directly.
//
// Deliberately excluded: I/O (REP OUTS repeats at one RIP by design), HLT/MWAIT
// (the MWAIT path can legitimately leave RIP on the instruction), exception/NMI
// and all non-instruction exits.
//
#if SSE42HV_DEBUG_CHECKS
typedef struct {
  UINT64  EntryRip;
  UINT64  Qual;
  UINT32  Basic;
  UINT32  Repeat;
} RIP_PROGRESS_REC;

STATIC RIP_PROGRESS_REC  mRipProgress[SSE42HV_MAX_VCPU];
STATIC UINTN             mRipProgressChecks;
STATIC UINTN             mRipProgressStalls;



STATIC
BOOLEAN
VmxRipMustAdvance (
  IN UINT16  Basic
  )
{
  switch (Basic) {
    case VmxExitReasonCpuId:            // 10
    case VmxExitReasonInvlpg:           // 14
    case VmxExitReasonControlRegister:  // 28
    case VmxExitReasonRdmsr:            // 31
    case VmxExitReasonWrmsr:            // 32
    case VmxExitReasonXsetbv:           // 55
      return TRUE;
    default:
      return FALSE;
  }
}

//
// Returns TRUE when the Nth identical no-advance repeat has been reached; the
// caller halts.  Also counts the checks so ReadyToBoot can prove the detector
// ran (a silent detector is indistinguishable from a disabled one).
//
STATIC
BOOLEAN
VmxRipProgressCheck (
  IN UINTN   Cpu,
  IN UINT16  Basic,
  IN UINT64  EntryRip
  )
{
  RIP_PROGRESS_REC  *R;
  UINTN              Qual = 0;
  UINTN              NowRip = 0;

  if ((Cpu >= SSE42HV_MAX_VCPU) || !VmxRipMustAdvance (Basic)) {
    return FALSE;
  }
  if (VmxRead (VMCS_EXIT_QUALIFICATION, &Qual) != EFI_SUCCESS) {
    Qual = 0;
  }
  if (VmxRead (VMCS_GUEST_RIP, &NowRip) != EFI_SUCCESS) {
    return FALSE;
  }
  mRipProgressChecks++;
  R = &mRipProgress[Cpu];
  if ((UINT64)NowRip != EntryRip) {
    R->Repeat   = 0;
    R->EntryRip = EntryRip;
    R->Basic    = Basic;
    R->Qual     = (UINT64)Qual;
    return FALSE;
  }
  if ((R->Repeat != 0) &&
      (R->EntryRip == EntryRip) && (R->Basic == Basic) &&
      (R->Qual == (UINT64)Qual)) {
    R->Repeat++;
  } else {
    R->Repeat   = 1;
    R->EntryRip = EntryRip;
    R->Basic    = Basic;
    R->Qual     = (UINT64)Qual;
  }
  if (R->Repeat < SSE42HV_RIP_REPEAT_LIMIT) {
    return FALSE;
  }
  mRipProgressStalls++;
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] RIP-PROGRESS: cpu%lu exit reason %u at rip=0x%lx qual=0x%lx "
          "did not advance RIP on %u consecutive identical exits - the vCPU is "
          "in an infinite VM-exit loop that looks like a hang; halting "
          "(SSE42HV_DEBUG_CHECKS build)\n",
          (UINT64)Cpu, (UINT32)Basic, EntryRip, (UINT64)Qual, R->Repeat));
  return TRUE;
}
#endif   // SSE42HV_DEBUG_CHECKS

/**
  v46: ReadyToBoot evidence line for the RIP-progress detector.  Prints a KAT
  line when the debug check ran (so its absence is distinguishable from "it ran
  and found nothing"), and an error if a stall was detected.
**/
VOID
VmxRipProgressSummary (
  VOID
  )
{
#if SSE42HV_DEBUG_CHECKS
  UINTN   Checks;
  UINTN   Stalls;
  VOID   *RelocChecks;
  VOID   *RelocStalls;

  //
  // The counters live in the image that RUNS THE EXIT PATH (the relocated
  // copy after VmxHostPrepare).  This function is called from guest-mode
  // firmware code in the original image, whose copies of the statics are
  // never touched by the exit handler - reading them directly would always
  // report zero.  Resolve the copy's instances through the same symbol map
  // VmxHostSyncScalar uses.
  //
  Checks      = mRipProgressChecks;
  Stalls      = mRipProgressStalls;
  RelocChecks = (VOID *)VmxHostGetRelocatedSymbol ((UINTN)&mRipProgressChecks);
  RelocStalls = (VOID *)VmxHostGetRelocatedSymbol ((UINTN)&mRipProgressStalls);
  if ((RelocChecks != NULL) && (RelocChecks != (VOID *)&mRipProgressChecks)) {
    Checks = *(volatile UINTN *)RelocChecks;
  }
  if ((RelocStalls != NULL) && (RelocStalls != (VOID *)&mRipProgressStalls)) {
    Stalls = *(volatile UINTN *)RelocStalls;
  }

  if (Stalls == 0) {
    DEBUG ((DEBUG_INFO,
            "[KAT] PASS RIP_PROGRESS (%lu tracked instruction-retiring exits, "
            "0 no-advance stalls)\n", (UINT64)Checks));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL RIP_PROGRESS (%lu stall(s) in %lu tracked exits)\n",
            (UINT64)Stalls, (UINT64)Checks));
  }
#endif
}

//
// Main entry.  Called from the asm trampoline.
//
EXIT_ACTION
EFIAPI
VmxExitDispatch (
  GUEST_CPU_STATE  *Guest
  )
{
  UINTN  ExitReason;
  UINT16  Basic;
  UINTN   InsnLen = 0;
  UINTN   SlotIdx = SSE42HV_MAX_VCPU;   // pointer-derived slot of this exit

  VMX_BENCH_OP (VmxBenchOpVmExit);
  VMX_BENCH_START (VmxBenchSlotDispatch);
  if (Guest == NULL) {
    VmxFatalSink (0xE1, 0, 0);
    return ExitActionHalt;
  }

  {
    UINTN  CpuIndex = VmxGetCurrentCpuIndex ();
    VMX_BENCH_START (VmxBenchSlotDispEntry);
    if (CpuIndex >= SSE42HV_MAX_VCPU) {
      VmxFatalSink (0xE2, 1, 0);
      return ExitActionHalt;
    }
    //
    // v64: the runaway-skip tripwire counts CONSECUTIVE skips.  A skip sets the
    // pending byte; any other exit clears the streak.  Two load/stores per
    // exit, and they are the only new state on the hot path.
    //
    if (mVm86SkipPending[CpuIndex] != 0) {
      mVm86SkipPending[CpuIndex] = 0;
    } else {
      mVm86SkipStreak[CpuIndex] = 0;
    }
    //
    // v48 (audit H-01): an AP whose launch was refused after it had already
    // entered VMX non-root leaves VMX operation here, on its own CPU, and
    // stops.  The BSP is waiting for the mailbox ack.
    //
    if (CpuIndex != 0 && VmxApTeardownRequested ()) {
      VmxApTeardownSelf (CpuIndex);
    }
    //
    // v48 (audit F-01): VM-entry interruption information is consumed once.
    // An NMI armed by the previous exit's tail must be cleared before any
    // handler arms this exit's own event; otherwise VMRESUME injects it again.
    // Only the NMI path sets mNmiEntryInfoArmed, so a handler-armed vector is
    // untouched here.
    //
    if (VmxConsumeConsumedNmiEntryInfo (CpuIndex)) {
      (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
      (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
    }
    //
    // Publish the trampoline's slot for this CPU.  Derived from the pointer
    // itself (never from CPUID), so it is exact even if the APIC map and the
    // VMCS CPU index have drifted apart.
    //
    SlotIdx = ((UINTN)Guest - (UINTN)&gGuest[0]) / sizeof (GUEST_CPU_STATE);
    if (SlotIdx < SSE42HV_MAX_VCPU) {
      mInFlightGuest[SlotIdx] = Guest;
    }
    //
    // ONE-TIME self-check of the HOST_RSP fast index (VmxCpuIndexFromHostStack).
    //
    // The fast path answers "which CPU am I" from the address of a local, which
    // is sound only while the host stack really is this CPU's pool slot.  It
    // must agree with CPUID - if a future platform numbered the CPUs
    // differently (or a launch path placed the stacks elsewhere), resolving the
    // wrong per-CPU slot would corrupt another CPU's guest state silently, and
    // that is the one failure mode this design must not have.  Compare once per
    // CPU; on a mismatch, disable the fast path for good and keep the slow path
    // that has always been correct.
    //
    if (!mIndexFastChecked[CpuIndex]) {
      UINTN  Sp   = (UINTN)&CpuIndex;
      UINTN  CpuidIndex = VmxGetCurrentCpuIndexByCpuid ();
      UINTN  GuestCur   = (UINTN)gGuestCurrent;

      mIndexFastChecked[CpuIndex] = TRUE;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] index-check cpu=%lu cpuid=%lu rsp=0x%lx pool=0x%lx "
              "slots=%lu gGuestCur=0x%lx slotOff=%lu\n",
              (UINT64)CpuIndex, (UINT64)CpuidIndex, (UINT64)Sp,
              (UINT64)mVmxHostStackPoolBase,
              (UINT64)(mVmxHostStackPoolBase != 0
                       ? (UINTN)gVmxContext[CpuIndex].HostStack : 0),
              (UINT64)GuestCur,
              (UINT64)((GuestCur - (UINTN)&gGuest[0]) / sizeof (GUEST_CPU_STATE))));
      if (CpuidIndex != CpuIndex) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] host-stack CPU index %lu disagrees with the CPUID index "
                "%lu - disabling the fast exit-path index on this platform\n",
                (UINT64)CpuIndex, (UINT64)CpuidIndex));
        mVmxHostStackPoolBase = 0;
      }
    }
    //
    // V32 premise evidence (diagnostic build only): a VM exit loads RFLAGS
    // with 0x2, and nothing in the root image executes STI, so root always runs
    // with IF=0 - which is why a maskable interrupt that arrives in root stays
    // pending in the LAPIC IRR and needs no exit.  Sample it instead of
    // trusting the argument.  Compile-time constant, so a shipped build has no
    // code here at all.
    //
    if (FeaturePcdGet (PcdSse42HvExitStats)) {
      if ((VmxRootRflags () & BIT9) != 0) {
        mRootIfSeen++;
      }
    }
    // CR2 still contains the guest's architectural value at VM-exit.
    mGuestCr2PerCpu[CpuIndex] = AsmReadCr2 ();
    //
    // V30-C: CR8 is shared between root and non-root (no TPR shadow on this
    // CPU class), so take the guest's TPR now, before any root-mode code runs,
    // and put it back before VMRESUME.  See the state comment at mGuestCr8.
    //
    mGuestCr8[CpuIndex] = VmxReadCr8 ();
    //
    // V30-F: the values the trampoline just read out of the VMCS.  The
    // write-back at the end of this function is the only place these three
    // fields are written, so any change to the VMCS after this point is a
    // handler writing it directly - which the check there reports when the
    // write-back is about to discard it.
    //
    mWriteBackEntryRip[CpuIndex]    = gGuestCurrent->OrigRip;
    mWriteBackEntryRflags[CpuIndex] = gGuestCurrent->OrigRflags;
    mWriteBackEntryRsp[CpuIndex]    = gGuestCurrent->OrigRsp;
    //
    // 5a: report a root-mode NMI taken since this CPU's last exit.  The NMI
    // handler only records; the line is printed here, from ordinary exit
    // context, where DEBUG() is safe.  v33: the event is no longer ignored -
    // VmxDeliverPendingRootNmi (end of this function) injects it into the guest
    // or keeps it pending until the guest can take it.
    //
    {
      UINT64  NmiCount = gVmxRootNmiCount;
      if (NmiCount != mRootNmiReported[CpuIndex]) {
        mRootNmiReported[CpuIndex] = NmiCount;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] root NMI: cpu%lu count=%lu rip=0x%lx - queued for "
                "delivery to the guest at this exit boundary\n",
                (UINT64)CpuIndex, NmiCount, gVmxRootNmiLastRip));
      }
    }
    VMX_BENCH_STOP (VmxBenchSlotDispEntry);
  }

  //
  // Snapshot the guest's live FPU/SSE state (VMX does not swap x87/SSE, so
  // the live FPU is the guest's) before any root-mode code runs.  XMM is
  // spilled to/restored from gGuest by the trampoline, but x87/MXCSR is not,
  // and handler code (and library code it calls) may use SSE/MMX.  The
  // snapshot is reinstated at the VMRESUME return paths below.  This is not a
  // host-state save - see the state-model comment in Xsave.c.
  //
  if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FPU)) {
    VMX_BENCH_START (VmxBenchSlotFpuSave);
    XsaveGuestFpuSave ();
    VMX_BENCH_STOP (VmxBenchSlotFpuSave);
  }

  VMX_BENCH_START (VmxBenchSlotExitReason);
  if (VmxRead (VMCS_RO_EXIT_REASON, &ExitReason) != EFI_SUCCESS) {
    if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FPU)) {
      XsaveGuestFpuRestore ();   // best-effort even on the error path
    }
    VmxFatalSink (0xE3, 2, 0);
    return ExitActionHalt;
  }
  Basic = VMCS_EXIT_REASON_BASIC (ExitReason);
  VmxExitAccount (Basic);

  //
  // PANIC-PATH TEST (PcdSse42HvPanicTest, TEST ONLY, default 0).
  //
  // Force the real HandleTripleFault() on the first VM exit after the guest
  // launch.  The handler reads the live VMCS, paints the panic screen and
  // halts; the machine must freeze, not reboot.  This is how the panic screen
  // is proven in Bochs without waiting for a guest defect.
  //
  if ((FixedPcdGet8 (PcdSse42HvPanicTest) == 1) && !mPanicTestFired &&
      (VmxGetCurrentCpuIndex () == 0)) {
    mPanicTestFired = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] PANIC TEST (PcdSse42HvPanicTest=1): forcing "
            "HandleTripleFault() on cpu=%lu reason=%u\n",
            (UINT64)VmxGetCurrentCpuIndex (), (UINT32)Basic));
    return HandleTripleFault ();
  }

#if SSE42HV_AP_TRACE
  VmxApTraceRecord (Basic, Guest);
#endif

  //
  // Nested-PM bring-up trace (PcdSse42HvThunkNestedPm): the first exits taken
  // while the thunk guest is in its protected-mode phase, with the RIP/CS the
  // guest will resume at.  This is what shows whether the BIOS's own far jump
  // into its flat 32-bit code resolved where it meant to.  Bounded hard (64 per
  // boot): a normal thunk takes a handful of exits here, and a wrong GDT/CS
  // shows up as an immediate run of exits at a nonsense RIP.
  //
  if (FeaturePcdGet (PcdSse42HvThunkNestedPm) &&
      (VmxGetCurrentCpuIndex () < SSE42HV_MAX_VCPU) &&
      gVmxContext[VmxGetCurrentCpuIndex ()].ThunkPm &&
      (mThunkPmExitTrace < 64)) {
    UINTN  TrCsBase = 0;
    UINTN  TrRip    = 0;
    UINTN  TrCsAr   = 0;

    mThunkPmExitTrace++;
    (VOID)VmxRead (VMCS_GUEST_CS_BASE, &TrCsBase);
    (VOID)VmxRead (VMCS_GUEST_RIP, &TrRip);
    (VOID)VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &TrCsAr);
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] THUNKPM exit #%lu reason=%u rip=0x%lx cs.base=0x%lx "
            "cs.ar=0x%lx\n",
            (UINT64)mThunkPmExitTrace, (UINT32)Basic, (UINT64)TrRip,
            (UINT64)TrCsBase, (UINT64)TrCsAr));
  }
  if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FLIGHT)) {
    VmxFlightRecord (VmxExitCpuIndex (), Basic, Guest);
    VmxFlightProbe (VmxExitCpuIndex (), Basic, Guest, SlotIdx);
  }
  VMX_BENCH_STOP (VmxBenchSlotExitReason);

  //
  // V24-2: the "just launched by a SIPI out of WAIT_FOR_SIPI" window closes on
  // the first VM exit taken after the launch.  If that exit is the INIT,
  // HandleInit consumes the flag itself (it is the architecturally blocked
  // INIT that was latched while the AP was parked); any other exit means the
  // AP has executed and moved on, so a later INIT is a live one.
  //
  {
    UINTN  FreshCpu = VmxGetCurrentCpuIndex ();

    VMX_BENCH_START (VmxBenchSlotMiscPre);
    if (FreshCpu < SSE42HV_MAX_VCPU &&
        gVmxContext[FreshCpu].ApFreshLaunch &&
        Basic != VmxExitReasonInitSignal) {
      gVmxContext[FreshCpu].ApFreshLaunch = FALSE;
    }
  }

#if SSE42HV_POST_EBS_TRACE
  //
  // Bounded handoff trace: the first exits after the OS loader left boot
  // services.  Prints nothing until ExitBootServices arms it.
  //
  VmxTracePostBootExit (Basic, (UINTN)Guest->OrigRip);
#endif

  //
  // A VM86 thunk halted by HandleVm86Privileged is parked in the HLT activity
  // state with RFLAGS.VM cleared and CS/SS promoted to ring 0 (the HLT activity
  // state is only legal with SS.DPL == 0, which a VM86 guest can never have).
  // Whatever exit this is - the interrupt that woke it, an INIT, a fault - put
  // VM86 back before any handler reads or builds guest state.
  //
  {
    UINTN  ParkCpu = VmxGetCurrentCpuIndex ();

    if (ParkCpu < SSE42HV_MAX_VCPU) {
      VmxUnparkVm86Halt (ParkCpu);
    }
  }
  VMX_BENCH_STOP (VmxBenchSlotMiscPre);

  //
  // Verbose-only per-exit trace (gated on DEBUG_VERBOSE so a RELEASE
  // build doesn't flood the serial log - the guest's firmware calls
  // CPUID frequently during normal boot).  Enable with the verbose
  // debug print error level to confirm VM-exits are firing.
  //
#if SSE42HV_TRACE_EXITS
  if (DebugPrintLevelEnabled (DEBUG_VERBOSE)) {
    DEBUG ((DEBUG_VERBOSE, "[Sse42Hv] VM-EXIT: cpu%lu reason=%u (basic=%u) RIP=0x%Lx\n",
            (UINT64)VmxGetCurrentCpuIndex (), (UINT32)ExitReason, (UINT32)Basic, (UINT64)Guest->OrigRip));
  }
#endif

  {
    EXIT_ACTION  Action;
    BOOLEAN      EntryInfoArmedThisExit = FALSE;
    BOOLEAN      ThunkRsmRecovered = FALSE;

    //
    // A guest-mode RSM can restore a 16-bit real-mode context.  SeaBIOS's
    // call32_smm RETURNID does exactly that: the SMM handler copies the
    // backup2 state it saved at ENTERID and points EIP at the 16-bit epilogue.
    // Bochs resumes it with CR0.PE=0, but the hypervisor's ThunkPm flag still
    // describes the nested protected-mode phase that was interrupted.  The
    // first VM exit after RSM would therefore be decoded as a protected-mode
    // fault and re-enter the same loop (measured: repeated #DE at 0xDAA6).
    //
    // Detect that mode change on the first exit and re-enter the outer thunk
    // as VM86 at the restored CS:IP.  VmxReenterThunkVm86 is the same routine
    // the CR0 handler uses for nested-PM -> VM86; here the transition happened
    // inside SMM, so no CR0 VM exit announced it.  Retrying the faulting
    // instruction in VM86 lets the normal VM86 exception path service it.
    //
    {
      UINTN            RsmCpu = VmxGetCurrentCpuIndex ();

      if (RsmCpu < SSE42HV_MAX_VCPU) {
        VMX_CPU_CONTEXT  *RsmCtx = &gVmxContext[RsmCpu];
        UINTN             RsmCr0 = 0;
        UINTN             RsmRsp = 0;

        if (RsmCtx->ThunkGuest && RsmCtx->ThunkPm &&
            !RsmCtx->GuestVm86Mode &&
            (VmxRead (VMCS_GUEST_CR0, &RsmCr0) == EFI_SUCCESS) &&
            ((RsmCr0 & CR0_PE) == 0)) {
          (VOID)VmxRead (VMCS_GUEST_RSP, &RsmRsp);
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] thunk: RSM returned to real mode at rip=0x%lx "
                  "(cr0=0x%lx, reason=%u) - re-entering VM86\n",
                  (UINT64)gGuestCurrent->OrigRip, (UINT64)RsmCr0,
                  (UINT32)Basic));
          if (EFI_ERROR (VmxReenterThunkVm86 (
                           RsmCpu, (UINT64)gGuestCurrent->OrigRip,
                           (UINT64)RsmCr0))) {
            VmxThunkRejectLoud (RsmCpu,
                                "RSM return to real mode is not representable "
                                "in VM86",
                                gGuestCurrent->OrigRip, (UINT64)RsmCr0);
            Action = ExitActionHalt;
          } else {
            //
            // The SMM context is real-mode code compiled with 32-bit stack
            // arithmetic: ESP was flattened with SS<<4 at SMI entry, so its
            // high 16 bits are part of the address.  VmxReenterThunkVm86 is
            // written for an ordinary firmware thunk (16-bit SP) and masks
            // RSP to 0xffff.  Preserve the restored flat ESP here.
            //
            RsmRsp &= ~(UINTN)1;
            (VOID)VmxWrite (VMCS_GUEST_RSP, RsmRsp);
            gGuestCurrent->OrigRsp = (UINT64)RsmRsp;
            Action = ExitActionResume;
          }
          ThunkRsmRecovered = TRUE;
        }
      }
    }

    if (!ThunkRsmRecovered) {

    //
    // GPR bracket (campaign "impossible 0xFF"): snapshot all guest GPRs and the
    // VMCS RIP/RSP/RFLAGS at handler entry for every exception/NMI exit, then
    // compare again at the last C point before VMRESUME.  The re-injection path
    // must not change any of them.
    //
    if (Basic == VmxExitReasonExceptionNmi) {
      VMX_BENCH_START (VmxBenchSlotBracketBegin);
      if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_BRACKET)) {
        VmxGprBracketBegin (VmxExitCpuIndex (), Basic, Guest);
      }
      VMX_BENCH_STOP (VmxBenchSlotBracketBegin);
    }

    VMX_BENCH_START (VmxBenchSlotHandler);
    switch (Basic) {
      case VmxExitReasonExceptionNmi:
        Action = HandleException ();
        break;

      case VmxExitReasonTripleFault:
        Action = HandleTripleFault ();
        break;

      case VmxExitReasonMachineCheck:
        Action = HandleMachineCheck ();
        break;

      case VmxExitReasonExternalInterrupt:
        Action = HandleExternalInterrupt ();
        break;

      case VmxExitReasonInterruptWindow:
        Action = HandleInterruptWindow ();
        break;

      case VmxExitReasonInitSignal:
        Action = HandleInit ();
        break;

      case VmxExitReasonInvlpg:
        //
        // INVLPG exiting (reason 14) is mandatory on Penryn-class VMX: the
        // control is allowed-0, so every INVLPG the guest executes arrives
        // here.  There was no case for it, and the default path resumed
        // without writing the VMCS - the first INVLPG in ntoskrnl would have
        // hung the machine.
        //
        // Emulation is a no-op on purpose.  Without VPID, every VM exit and
        // VM entry flushes the TLB, so there is no stale translation for the
        // guest's linear address to survive into the resumed context; the
        // only thing left to do is retire the instruction.  The generic
        // write-back at the end of the dispatcher publishes the new RIP.
        //
        //
        // v37: the v37 instruction-fetch translation cache is a software TLB,
        // so an INVLPG is exactly one of its invalidation events - and the
        // control is now requested (Vmx.c), which is what makes the cache's
        // invalidation set complete.  Flush this CPU before retiring.
        //
        VmxFetchCacheFlushCpu (VmxExitCpuIndex ());
        if (AsmVmread (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == 0 && InsnLen != 0 &&
            InsnLen <= 15) {
          gGuestCurrent->OrigRip += InsnLen;
        } else {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] INVLPG with no instruction length - halting\n"));
          Action = ExitActionHalt;
          break;
        }
        Action = ExitActionResume;
        break;

      case VmxExitReasonSipi:
        Action = HandleSipi ();
        break;

      case VmxExitReasonHlt:
        //
        // HLT suspends the processor until an interrupt arrives, so the HLT
        // activity state is the right model.
        //
        Action = HandleHlt ();
        break;

      case VmxExitReasonMwait:
      case VmxExitReasonMonitor:
      case VmxExitReasonPause:
        //
        // MWAIT wakes on a monitored-address write OR an interrupt - not just an
        // interrupt - so the HLT activity state would park a CPU that is merely
        // waiting on a flag written by the other CPU.  MONITOR only arms an
        // address monitor and PAUSE is a spin-wait hint.  Retire all three as
        // no-ops so the guest's poll loop re-evaluates immediately.
        //
        // #H (Windows-critical): resuming without advancing RIP when the exit
        // instruction length is unreadable or zero is an infinite exit loop -
        // the guest re-executes the same MONITOR/MWAIT/PAUSE and exits again
        // forever.  Fall back to the architectural encoding lengths: MONITOR
        // (0F 01 C8) and MWAIT (0F 01 C9) are 3 bytes, PAUSE (F3 90) is 2.
        //
        {
          UINTN  FallbackLen = (Basic == VmxExitReasonPause) ? 2 : 3;

          //
          // MWAIT has the same "halted CPU never evaluates the window exit"
          // hole as HLT (it enters the MWAIT activity state).  When this exit
          // exists because the driver armed MWAIT exiting for a queued
          // LAPIC-ACKed interrupt, deliver that interrupt and leave RIP on the
          // MWAIT so the guest re-executes it once the handler returns.
          //
          if (Basic == VmxExitReasonMwait &&
              VmxDeliverQueuedInterruptBeforeHalt ()) {
            Action = ExitActionResume;
            break;
          }

          //
          // S3 PI: the firmware's relocated AP loop ends in
          // `cli; monitor; mwait`, so on this CPU class (CPUID.01H:ECX.MONITOR
          // = 1, MpLib RelocateApLoop picks MWAIT regardless of the configured
          // HLT loop mode) this is the halt the OS's INIT-SIPI-SIPI must
          // claim.  Park it here rather than resuming the loop under the
          // firmware's transient page table (VmxParkS3FirmwareAp).
          //
          if (Basic == VmxExitReasonMwait &&
              VmxParkS3FirmwareAp (VmxGetCurrentCpuIndex ())) {
            Action = ExitActionResume;
            break;
          }

          if (AsmVmread (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != 0 ||
              InsnLen == 0 || InsnLen > 15) {
            DEBUG ((DEBUG_WARN,
                    "[Sse42Hv] MWAIT/MONITOR/PAUSE: exit insn length unusable "
                    "(reason %lu) at rip=0x%lx - using architectural length %lu\n",
                    (UINT64)Basic, (UINT64)gGuestCurrent->OrigRip,
                    (UINT64)FallbackLen));
            InsnLen = FallbackLen;
          }
          gGuestCurrent->OrigRip += InsnLen;
        }
        Action = ExitActionResume;
        break;

      //
      // VMX-instruction exits (VMCLEAR/VMLAUNCH/VMPTRLD/VMPTRST/VMREAD/
      // VMRESUME/VMWRITE/VMXOFF/VMXON).  See HandleVmxInstruction() -
      // these should never fire because CPUID hides VMX, but if they do
      // we inject #UD rather than halting or silently resuming into an
      // infinite VMXON loop.
      //
      case VmxExitReasonVmclear:
      case VmxExitReasonVmlaunch:
      case VmxExitReasonVmptrld:
      case VmxExitReasonVmptrst:
      case VmxExitReasonVmread:
      case VmxExitReasonVmresume:
      case VmxExitReasonVmwrite:
      case VmxExitReasonVmxoff:
      case VmxExitReasonVmxon:
        Action = HandleVmxInstruction ();
        break;

      case VmxExitReasonCpuId:
        Action = HandleCpuid ();
        break;

      case VmxExitReasonIoInstruction:
        Action = HandleIoInstruction ();
        break;

      case VmxExitReasonRdmsr:
        Action = HandleMsrRead ();
        break;

      case VmxExitReasonWrmsr:
        Action = HandleMsrWrite ();
        break;

        //
        // VMX-preemption timer expired.  This is our RIP sampler: it fires for a
        // guest that is spinning with interrupts disabled, which no other exit
        // reason can observe.  The timer is not an instruction, so RIP is left
        // alone; the value is re-armed for the next sample.
        //
        case VmxExitReasonPreemptionTimer:
          {
            UINTN  SampleRip = 0;
            if (VmxRead (VMCS_GUEST_RIP, &SampleRip) == EFI_SUCCESS) {
              #if SSE42HV_TRACE_EXITS
              DEBUG ((DEBUG_WARN,
                      "[Sse42Hv] sample: rip=0x%lx rsp=0x%lx rflags=0x%lx\n",
                      (UINT64)SampleRip, (UINT64)gGuestCurrent->OrigRsp,
                      (UINT64)gGuestCurrent->OrigRflags));
              #endif
            }
            //
            // Feed the same sampler: with the timer armed this is the
            // only way to see a guest that is spinning without exits.
            //
            VmxSampleRip (52, (UINT64)SampleRip);
            VmxWrite (VMCS_GUEST_PREEMPTION_TIMER, 0x7FFFFFFF);
            Action = ExitActionResume;
          }
          break;
      case VmxExitReasonXsetbv:
        Action = HandleXsetbv ();
        break;

      case VmxExitReasonControlRegister:
        Action = HandleCrAccess ();
        break;

      //
      // N2 (v0.25.10): WBINVD / INVD.  On this class of CPU these do NOT
      // cause VM exits at all (there is no WBINVD/INVD-exiting control on
      // Penryn, and exit reasons 54/63 are unused), so this case is
      // defensive-only.  If it is ever reached, WBINVD is the safe superset
      // for both (write back then invalidate cannot corrupt anything), and we
      // advance RIP and resume rather than hitting the default-case
      // ExitActionResume-without-RIP-advance (V20) path.
      //
      case VmxExitReasonWbinvd:
      case VmxExitReasonInvd:
        {
          UINTN  InsnLen = 0;
          AsmWbinvd ();
          if (AsmVmread (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == 0 && InsnLen != 0) {
            gGuestCurrent->OrigRip += InsnLen;
          }
          Action = ExitActionResume;
        }
        break;

      //
      // VMCALL: a guest hypercall.  We don't virtualise any hypervisor
      // interface, so inject #UD so the guest's #UD handler (or its
      // "no hypervisor present" fallback) runs.  This matches the
      // architectural behaviour of VMCALL on a CPU where VMX is
      // disabled - the guest sees #UD.
      //
      case VmxExitReasonVmcall:
        //
        // #D: go through the same helper as every other injection site, so the
        // entry instruction-length field is cleared consistently (it must be 0
        // for a type-3 hardware exception; leaving the previous exit's length in
        // it relies on the processor ignoring the field, which is exactly the
        // kind of drift that produced VM-entry failure 28 before V3).
        //
        VmxWriteEntryInterrupt (VM_EXIT_INTR_VALID |
                                VM_ENTRY_INTR_TYPE_HARDWARE_EXCEPTION |
                                (VECTOR_UD & 0xFF));
        Action = ExitActionResume;
        break;

      //
      // V38A (audit P3): task switch (9) and GETSEC (11) had no case and fell
      // through to the default "advance RIP and resume".  For a task switch
      // that silently skips an entire control transfer - the guest continues
      // after the JMP/CALL/IRET with the OLD task's state while the CPU had
      // already committed to the new one - and for GETSEC it pretends a
      // privileged instruction retired.  Both are unrecoverable state
      // divergences, so name them and halt instead of limping.
      //
      // (Neither is reachable on the supported guests: Windows/Linux never do
      // a hardware task switch, and GETSEC is #UD on this CPU class.  The halt
      // is for a future guest that surprises us - a loud stop, not corruption.)
      //
      case VmxExitReasonTaskSwitch:
      case VmxExitReasonGetSec:
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] UNHANDLED EXIT reason %u (%a) at rip=0x%lx - "
                "halting cpu%lu instead of skipping the instruction\n",
                (UINT32)Basic,
                (Basic == VmxExitReasonTaskSwitch) ? "task-switch" : "GETSEC",
                (UINT64)Guest->OrigRip, (UINT64)VmxExitCpuIndex ()));
        Action = ExitActionHalt;
        break;

      //
      // VM-entry failures (reasons 33 / 34).  These fire when VMLAUNCH or
      // VMRESUME fails the guest-state or MSR-load consistency checks - they
      // are NOT exits from a running guest.  If we fall through to the
      // default case and ExitActionResume, the host issues VMRESUME on the
      // same invalid VMCS, which re-fails identically, producing an
      // infinite tight loop on the affected CPU with no diagnostic.
      //
      // V23-2: read the failure field, log a machine-readable record, and -
      // when a stale armed entry-interruption-information is present (a
      // recurring VM-entry-failure cause) - clear it and retry the entry once
      // per CPU.  A second failure, or one with no armed entry info, halts:
      // the VMCS is then genuinely inconsistent and cannot make forward
      // progress without operator/maintainer diagnosis.
      //
      case VmxExitReasonInvalidGuestState:
      case VmxExitReasonMsrLoading: {
        UINTN   InstrError = 0;
        UINTN   ArmedInfo  = 0;
        UINTN   Qual       = 0;
        UINTN   FailCpu    = VmxGetCurrentCpuIndex ();
        UINT32  Field;
        UINT8   FailPost;

        (VOID)VmxRead (VMCS_RO_INSTR_ERROR, &InstrError);
        (VOID)VmxRead (VMCS_CTRL_ENTRY_INTERRUPT_INFO, &ArmedInfo);
        (VOID)VmxRead (VMCS_EXIT_QUALIFICATION, &Qual);
        Field = VmxEntryFailureField (ArmedInfo);
        if (Basic == VmxExitReasonMsrLoading) {
          Field    = 15;                    // the qualification names the MSR
          FailPost = 0xDF;
        } else {
          FailPost = 0xDE;
        }
        if (FailCpu < SSE42HV_MAX_VCPU) {
          mEntryFailField[FailCpu] = Field;
          mEntryFailPost[FailCpu]  = FailPost;
        }
        //
        // V23-2: machine-readable record BEFORE anything else.  key=value so a
        // harness can grep it headlessly, and it keeps the "VM-entry failure:"
        // prefix the existing rig summaries already count.
        //
        DEBUG ((
          DEBUG_ERROR,
          "[Sse42Hv] VM-entry failure: reason=%u (%a) field=%u instr_error=0x%x "
          "entry_info=0x%lx qual=0x%lx msr=0x%lx rip=0x%Lx\n",
          (UINT32)Basic,
          (Basic == VmxExitReasonInvalidGuestState) ? "InvalidGuestState" : "MsrLoading",
          Field,
          (UINT32)InstrError,
          (UINT64)ArmedInfo,
          (UINT64)Qual,
          (UINT64)((Basic == VmxExitReasonMsrLoading) ? Qual : 0),
          (UINT64)Guest->OrigRip
          ));
        //
        // V23-2(b): a stale armed VM-entry interruption-information field is
        // itself a recurring VM-entry-failure cause (an exit that injected
        // nothing must leave it at 0, and a failure path is exactly where one
        // survives).  Clear it and retry the entry once per CPU before
        // deciding the VMCS is unrecoverable.  The retry resumes from the
        // normal trampoline path, so the guest GPRs are restored and the entry
        // is genuinely re-attempted; a second failure falls through to the
        // halt below.
        //
        // V24-5: the field being cleared is a *pending delivery*.  If it was
        // the injection of an external interrupt or an NMI, simply zeroing it
        // loses that event for the rest of the boot - the LAPIC already ACKed
        // an external interrupt (so nothing will re-raise it) and an NMI has no
        // other queue.  Decode vector/type from the armed info and put it back
        // on the per-CPU pending-interrupt ring before clearing the field; the
        // ordinary window/HLT delivery paths then inject it exactly once.  A
        // hardware/software-exception injection (type 3/6) is not an
        // asynchronous event and is not re-queued: those re-execute from the
        // guest RIP.
        //
        if ((FailCpu < SSE42HV_MAX_VCPU) && !mEntryRetryUsed[FailCpu] &&
            (ArmedInfo != 0)) {
          UINT32  ArmedVector = (UINT32)(ArmedInfo & 0xFF);
          UINT32  ArmedType   = (UINT32)((ArmedInfo >> 8) & 0x7);
          BOOLEAN Requed      = FALSE;

          if (((ArmedInfo & VM_EXIT_INTR_VALID) != 0) &&
              ((ArmedType == 0) ||        // external interrupt
               (ArmedType == 2))) {       // NMI
            Requed = VmxQueueInterrupt (FailCpu, (UINT32)(ArmedInfo & 0x80000FFF));
          }
          if (Requed) {
            //
            // Ask to be let back in as soon as the guest could take it (and
            // while it is halted), exactly like the "not deliverable yet" path
            // of HandleExternalInterrupt: a queued vector with no wake-up
            // mechanism would sit in the ring until some unrelated exit.
            //
            VmxSetInterruptWindowExiting (TRUE);
            VmxSetHaltMwaitExiting (TRUE);
          }
          mEntryRetryUsed[FailCpu] = TRUE;
          (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
          (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
          mEntryInfoArmed[FailCpu] = FALSE;
          mEntryFailPost[FailCpu]  = FailPost;
          DEBUG ((
            DEBUG_ERROR,
            "[Sse42Hv] VM-entry failure retry: cleared stale entry_info=0x%lx "
            "on cpu%lu (%a vector 0x%x re-queued=%u), retrying the entry once\n",
            (UINT64)ArmedInfo, (UINT64)FailCpu,
            (ArmedType == 0) ? "external" : (ArmedType == 2) ? "NMI" : "exception",
            ArmedVector, (UINT32)(Requed ? 1 : 0)
            ));
          Action = ExitActionResume;
          break;
        }
        //
        // P1.3 (v33): no stale-entry-info retry applied.  Before halting this
        // vCPU, try to repair the class of guest-state inconsistency the
        // failure classifier named, then - if nothing is repairable - force a
        // guest-visible #GP so the machine bugchecks instead of going quiet.
        // Both are bounded per CPU and reset on the next successful resume.
        //
        if ((FailCpu < SSE42HV_MAX_VCPU) &&
            (Basic == VmxExitReasonInvalidGuestState) &&
            (mEntryRepairUsed[FailCpu] < 4)) {
          if (VmxRepairEntryState (Field)) {
            mEntryRepairUsed[FailCpu]++;
            (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
            (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
            mEntryInfoArmed[FailCpu] = FALSE;
            mEntryFailPost[FailCpu]  = FailPost;
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] VM-entry repair: retrying the entry on cpu%lu "
                    "(field=%u attempt=%lu)\n",
                    (UINT64)FailCpu, Field,
                    (UINT64)mEntryRepairUsed[FailCpu]));
            Action = ExitActionResume;
            break;
          }
        }
        if ((FailCpu < SSE42HV_MAX_VCPU) &&
            (Basic == VmxExitReasonInvalidGuestState) &&
            !mGuestFaultForced[FailCpu] &&
            VmxForceGuestFaultOnEntryFailure ()) {
          mGuestFaultForced[FailCpu] = TRUE;
          mEntryFailPost[FailCpu]    = FailPost;
          Action = ExitActionResume;
          break;
        }
        DumpGuestStateOnEntryFailure ((UINT32)Basic);   // best-effort; ignore failure
        Action = ExitActionHalt;
        break;
      }

      default:
        #if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_ERROR, "[Sse42Hv] unhandled exit reason %u\n", Basic));
        #endif
        //
        // V20 (v0.25.10): the prior default returned ExitActionResume
        // without advancing RIP, which turned any reachable-but-
        // unhandled exit (VMCALL, a CR0 write that clears PG, an
        // unemulated CPUID failure) into an infinite tight loop on the
        // affected CPU.  Now halt by default; the PCD
        // PcdSse42HvHaltOnUnhandledExit still gates the halt-vs-resume
        // choice for explicitly-tolerated exits, but the *default* for
        // truly unknown exits is to halt rather than silently loop.
        //
        if (FeaturePcdGet (PcdSse42HvHaltOnUnhandledExit)) {
          Action = ExitActionHalt;
        } else {
          //
          // Even with the PCD cleared, resuming without advancing RIP
          // is a guaranteed infinite loop.  Advance RIP by the exit
          // instruction length (if non-zero) so the guest at least
          // makes progress past the faulting instruction, then resume.
          // If instruction length is 0 (no instruction context), halt.
          //
          UINTN  InsnLen = 0;
          if (AsmVmread (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) == 0 && InsnLen != 0) {
            gGuestCurrent->OrigRip += InsnLen;
            Action = ExitActionResume;
          } else {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] unhandled exit %u with no instr length - halting\n",
                    Basic));
            Action = ExitActionHalt;
          }
        }
        break;
    }
    VMX_BENCH_STOP (VmxBenchSlotHandler);
    }

    //
    // Single write-back point for guest RIP/RFLAGS/RSP (V30-F invariant).
    //
    // INVARIANT: gGuestCurrent->OrigRip / OrigRflags / OrigRsp are the single
    // source of truth for the guest state this exit resumes with.  A handler
    // that wants to advance RIP (or push/pop an interrupt frame, or rewrite
    // RFLAGS) updates those shadow fields and nothing else; this block is the
    // only writer of the three VMCS fields on the resume path.  A VMWRITE of
    // one of them from a handler is therefore redundant at best: if it is not
    // mirrored into the shadow *and* this block runs, this block overwrites it
    // with the stale shadow value, and the handler's intent is silently lost.
    // That is exactly why the original code re-executed instructions forever
    // on every path that forgot the VMWRITE (the default case, the WBINVD/INVD
    // case, the CPUID and XSETBV failure returns): before this block existed,
    // the shadow was not written back at all.
    //
    // Two families of exits are deliberately exempt and keep the VMCS
    // authoritative (they VMWRITE RIP/RSP/RFLAGS themselves and are listed in
    // the condition below): the VM86 thunk / SIPI-VM86 guest and the S3 wake
    // guest's VM86 phase.  Their shadow still holds the pre-thunk long-mode
    // state, so writing it back would undo the transition.  Any new handler
    // that writes the VMCS directly must either target one of those modes or
    // mirror the value into Orig* - otherwise the write is discarded here.
    //
      //
      // Invariant: an exit that did NOT inject anything must leave the
      // VM-entry interrupt-information field at 0.  A value left over from
      // an earlier exit is delivered as a bogus exception on this entry.
      //
      //
      // Diagnostic: whatever ends up in the entry-interrupt-information field is
      // what the CPU will deliver on resumption.  Log it when it is non-zero so a
      // stray vector can be traced to the exit that produced it.
      //
      VMX_BENCH_START (VmxBenchSlotEntryInfo);
      if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_ENTRYINFO)) {
      {
        UINTN  ArmedInfo = 0;
        if (VmxRead (VMCS_CTRL_ENTRY_INTERRUPT_INFO, &ArmedInfo) == EFI_SUCCESS && ArmedInfo != 0) {
#if SSE42HV_TRACE_EXITS
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] resume with entry-info=0x%lx (vector 0x%lx) prev-reason=%lu rip=0x%lx\n",
                  (UINT64)ArmedInfo, (UINT64)(ArmedInfo & 0xFF), (UINT64)mPrevExitReason[VmxExitCpuIndex ()],
                  (UINT64)gGuestCurrent->OrigRip));
#endif
        }
      }
      EntryInfoArmedThisExit = mEntryInfoArmed[VmxExitCpuIndex ()];
      //
      // V34 (audit 2.2): never arm an EXTERNAL INTERRUPT for a VM entry whose
      // guest state still says "interrupts blocked" (interruptibility bits 0:1
      // = blocking by STI / blocking by MOV SS).  Archival behaviour for such
      // an entry is a reason-33 VM-entry failure, and the current answer to
      // that is a "repair" (clear the blocking bits, or force a #GP) - i.e. we
      // would lose the architectural shadow window and possibly deliver the
      // vector at an instruction boundary where the guest still considered
      // interrupts disabled.  The handlers already check the state before they
      // arm; this is the single choke point that makes it impossible for any
      // handler to arm it afterwards (a park, a CR write or the write-back can
      // change the state between the check and the resume).  Keep the vector
      // queued instead, with interrupt-window exiting armed so it is delivered
      // the moment the guest really can take it.
      //
      {
        UINTN   ArmCpu  = VmxExitCpuIndex ();
        UINTN   ArmInfo = 0;
        UINTN   ArmIntr = 0;

        if (EntryInfoArmedThisExit &&
            (ArmCpu < SSE42HV_MAX_VCPU) &&
            !gVmxContext[ArmCpu].GuestVm86Mode &&
            !gVmxContext[ArmCpu].SipiVm86Guest &&
            !gVmxContext[ArmCpu].WakeVm86Phase &&
            (VmxRead (VMCS_CTRL_ENTRY_INTERRUPT_INFO, &ArmInfo) == EFI_SUCCESS) &&
            ((ArmInfo & VM_EXIT_INTR_VALID) != 0) &&
            ((ArmInfo & VM_ENTRY_INTR_TYPE_MASK) == 0) &&          // external
            (VmxRead (VMCS_GUEST_INTERRUPTIBILITY, &ArmIntr) == EFI_SUCCESS) &&
            ((ArmIntr & 0x3) != 0)) {
          //
          // v52 (audit L-5): the deferral counter is per CPU now.  A single
          // unsynchronised `++` updated by every CPU was a cross-CPU race on
          // a statistic, and a per-CPU counter also resets correctly with
          // VmxExitResetDiagnostics().
          //
          if (VmxQueueInterrupt ((UINT32)ArmCpu,
                                 (UINT32)(ArmInfo & 0x80000FFF))) {
            (VOID)VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
            (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0);
            mEntryInfoArmed[ArmCpu] = FALSE;
            EntryInfoArmedThisExit  = FALSE;
            VmxSetInterruptWindowExiting (TRUE);
            VmxSetHaltMwaitExiting (TRUE);
            mBlockedArmDeferrals[ArmCpu]++;
            if (mBlockedArmDeferrals[ArmCpu] <= 4 ||
                (mBlockedArmDeferrals[ArmCpu] % 256) == 0) {
              DEBUG ((DEBUG_ERROR,
                      "[Sse42Hv] cpu%lu: deferred external vector 0x%lx - the "
                      "resume state is interrupt-blocked (interruptib=0x%lx); "
                      "kept queued with window exiting armed (%lu deferred)\n",
                      (UINT64)ArmCpu, (UINT64)(ArmInfo & 0xFF),
                      (UINT64)ArmIntr, (UINT64)mBlockedArmDeferrals[ArmCpu]));
            }
          }
        }
      }
      if (!EntryInfoArmedThisExit) {
        VmxWrite (VMCS_CTRL_ENTRY_INTERRUPT_INFO, 0);
      }
      mEntryInfoArmed[VmxExitCpuIndex ()] = FALSE;
      }
      VMX_BENCH_STOP (VmxBenchSlotEntryInfo);
      //
      // Keep the IA-32e mode guest entry control in step with the guest EFER.
      // This function existed but had no callers, so a guest that left long
      // mode kept a stale control and failed the next entry.
      //
      // V30-D: this is the ONLY call.  The trampoline used to call it a second
      // time after VmxExitDispatch returned, i.e. a second full
      // VMREAD/VMWRITE/VmxSyncGuestLma/VmxRefreshEferMsrList pass on every
      // single exit.  Nothing between the two calls changes any input to it:
      // the only code in between is the write-back below, the entry-info clear
      // above and the FPU restore at the end, none of which touches CR0, CR4,
      // EFER, the VM-entry controls or the VM-entry MSR-load list.  The
      // trampoline's `test %eax,%eax; jnz .Lhalt` also selected the halt path
      // on a failed write; that behaviour is preserved here by turning the
      // failure into ExitActionHalt instead of resuming with a stale control.
      //
      VMX_BENCH_START (VmxBenchSlotPrepareEntry);
      if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_PREPARE)) {
        if (EFI_ERROR (VmxPrepareGuestEntryMode ())) {
          Action = ExitActionHalt;
        }
      }
      VMX_BENCH_STOP (VmxBenchSlotPrepareEntry);
    if (Action == ExitActionResume &&
        !gVmxContext[VmxExitCpuIndex ()].GuestVm86Mode &&
        !gVmxContext[VmxExitCpuIndex ()].SipiVm86Guest &&
        !gVmxContext[VmxExitCpuIndex ()].WakeVm86Phase) {
      //
      // Not while a thunk is in VM86: gGuestCurrent->Orig* still holds the
      // *long-mode* state from the exit that triggered the thunk (the MOV CR0
      // that cleared PE), and writing it back would overwrite the VM86 guest
      // state that VmxEnterVm86RealMode just programmed - RIP would jump back
      // to long-mode code and RFLAGS would lose VM=1.  The VM86 handlers write
      // the fields they change (RIP advance, CR0, ...) themselves.
      //
      // The S3 wake guest's VM86 phase (WakeVm86Phase) is the same situation
      // with a different owner: its RIP/RSP are 16-bit, so the same tail must
      // stay out of the way until the forward-continuation leave ends the phase.
      //
      // The same applies to a SIPI trampoline running as VM86 (SipiVm86Guest):
      // its handlers also write the VMCS directly, and a `mov cr0` that leaves
      // VM86 clears RFLAGS.VM in the VMCS - the stale shadow (RIP=0/EIP,
      // RFLAGS.VM=1) would undo that and re-enter VM86 at the `mov cr0`.
      //
      // v21 audit (EmulateVm86StringIo): this guard is precisely what lets the
      // VM86 string-I/O handler's `VmxWrite (VMCS_GUEST_RIP, Rip + 1)` survive
      // to VMRESUME.  The write-back below is NOT skipped because OrigRip was
      // refreshed by that handler (it was not - OrigRip still holds the
      // long-mode state), but because GuestVm86Mode is still TRUE: it is set by
      // VmxEnterVm86RealMode and cleared only in VmxLeaveVm86RealMode, which is
      // reached from the MOV CR0 PE=1 branch above; that branch publishes
      // OrigRip = Rip + 3 (and the saved RSP/RFLAGS) *before* the flag drops,
      // so the one write-back that does run after a thunk stores the post-thunk
      // continuation, not the VM86 IP.  A SIPI VM86 stub (SipiVm86Guest) is
      // covered by the same rule from the other direction.  Any change that
      // clears these flags before this point must move the handler's values
      // into the Orig* shadow first, exactly as that MOV CR0 branch does.
      //
      //
      // V30-F diagnostic: "did a handler write one of these VMCS fields
      // directly to a value that this write-back is about to discard?"  A
      // plain "VMCS == Orig*" assertion would be WRONG: updating only the
      // shadow is the documented contract (the default case and the XSETBV
      // failure path rely on it), so VMCS != Orig* is the normal state for
      // exactly those handlers.  What is a defect is the opposite: the VMCS
      // field changed since exit entry AND still differs from the shadow, so
      // a direct write is lost.  Sampled (first 512 exits per CPU, then one
      // in 4096) so the VMREADs stay off the hot path; bounded output.
      //
      VMX_BENCH_START (VmxBenchSlotWriteBack);
      if (FeaturePcdGet (PcdSse42HvExitDiag) &&
          !VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_WBCHECK)) {
      {
        UINTN   ChkCpu = VmxExitCpuIndex ();
        UINT32  Seen   = ++mWriteBackChecked[ChkCpu];

        if (Seen <= 512 || (Seen & 0xFFF) == 0) {
          UINTN  VmcsRip = 0;
          UINTN  VmcsRflags = 0;
          UINTN  VmcsRsp = 0;

          if (VmxRead (VMCS_GUEST_RIP, &VmcsRip) == EFI_SUCCESS &&
              VmxRead (VMCS_GUEST_RFLAGS, &VmcsRflags) == EFI_SUCCESS &&
              VmxRead (VMCS_GUEST_RSP, &VmcsRsp) == EFI_SUCCESS) {
            BOOLEAN  RipLost = (VmcsRip != mWriteBackEntryRip[ChkCpu]) &&
                               (VmcsRip != gGuestCurrent->OrigRip);
            BOOLEAN  RflLost = (VmcsRflags != mWriteBackEntryRflags[ChkCpu]) &&
                               (VmcsRflags != gGuestCurrent->OrigRflags);
            BOOLEAN  RspLost = (VmcsRsp != mWriteBackEntryRsp[ChkCpu]) &&
                               (VmcsRsp != gGuestCurrent->OrigRsp);

            if (RipLost || RflLost || RspLost) {
              if (mWriteBackDirectWrites < 8) {
                DEBUG ((DEBUG_ERROR,
                        "[Sse42Hv] V30-F: exit reason %u on cpu%lu wrote the VMCS "
                        "guest RIP/RFLAGS/RSP directly without the Orig* shadow; "
                        "this write-back discards it (ripLost=%u rflagsLost=%u "
                        "rspLost=%u vmcsRip=0x%lx origRip=0x%lx)\n",
                        (UINT32)Basic, (UINT64)ChkCpu,
                        RipLost ? 1 : 0, RflLost ? 1 : 0, RspLost ? 1 : 0,
                        (UINT64)VmcsRip, (UINT64)gGuestCurrent->OrigRip));
              }
              mWriteBackDirectWrites++;
            }
          }
        }
      }
      }
      VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
      VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
      VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
      VMX_BENCH_STOP (VmxBenchSlotWriteBack);
    }

    //
    // V32: external-interrupt exiting is a VM86-only feature.
    //
    // The three flags below are the complete set of "this CPU is running a
    // VM86 guest" states.  The control pair (PIN_EXTERNAL_INTERRUPT_EXITING +
    // EXIT_CTRL_ACK_INTR_ON_EXIT) is armed when any of them becomes true and
    // disarmed when the last one goes false.  IntrExitArmed is the cached
    // state, so the steady-state cost is one load-compare branch per resume;
    // the VMREAD/VMWRITE pair only runs on a mode transition (a VM86 thunk
    // entry/leave or a SIPI/S3 wake phase).
    //
    // A queued vector is NOT abandoned on the way out of VM86: every entry in
    // the ring was already ACKed at the LAPIC, so its ISR bit is ours until it
    // is delivered.  Leaving interrupt-window exiting armed lets
    // HandleInterruptWindow() inject it through the normal VM-entry path as
    // soon as the protected/long-mode guest can take it.  If the ring is empty
    // the window and HLT/MWAIT exit bits are cleared too, so the guest goes
    // back to native interrupt delivery.
    //
    if (Action == ExitActionResume) {
      UINTN             ArmCpu  = VmxExitCpuIndex ();
      VMX_CPU_CONTEXT  *ArmCtx  = &gVmxContext[ArmCpu];
      BOOLEAN           WantArm = (BOOLEAN)(ArmCtx->GuestVm86Mode ||
                                            ArmCtx->SipiVm86Guest ||
                                            ArmCtx->WakeVm86Phase);

      if (ArmCtx->IntrExitArmed != WantArm) {
        (VOID)VmxSetVm86InterruptArming (ArmCpu, WantArm);
        if (!WantArm) {
          UINT32  QueuedInfo;

          if (!VmxPeekInterrupt ((UINT32)ArmCpu, &QueuedInfo)) {
            VmxSetInterruptWindowExiting (FALSE);
            VmxSetHaltMwaitExiting (FALSE);
          }
        }
      }
    }

    // ---------------------------------------------------------------------
    // MERGE NOTE (v32 A1 + v33 P1.1).  Two changes both belonged at this
    // dispatcher tail; both are kept, and the order between them is fixed:
    // arm/disarm the VM86 external-interrupt pair FIRST, deliver a pending
    // root NMI LAST.
    //
    // Why that order:
    //   * The two are independent by construction.  VmxSetVm86InterruptArming()
    //     writes only VMCS_CTRL_PIN and VMCS_CTRL_EX; VmxDeliverPendingRootNmi()
    //     writes only VMCS_CTRL_ENTRY_INTERRUPT_INFO and ENTRY_INSTR_LENGTH.  No
    //     VMCS field is written by both, so neither can undo the other.
    //   * v33's contract is that the NMI delivery is the last writer of the
    //     entry-interruption-information field ("after every other handler has
    //     decided this exit's own injection"), so it goes second.
    //   * The guards are disjoint by construction too: the arming block arms
    //     exactly when GuestVm86Mode/SipiVm86Guest/WakeVm86Phase is set, and
    //     VmxDeliverPendingRootNmi() refuses - defers, never drops - for those
    //     same three flags.  While the intercept is armed an NMI is therefore
    //     never injected, and while an NMI is delivered the intercept is off.
    //   * Cost: each block short-circuits on one compare (IntrExitArmed already
    //     correct / no root NMI pending), so the merged tail adds two
    //     load-compare branches per resume and no VMREAD/VMWRITE pair.
    // ---------------------------------------------------------------------
    //
    // V34 (audit 2.1): retry point for a queued vector that the CR8/TPR test
    // blocked.  HandleInterruptWindow clears the window exiting bit on a TPR
    // block (leaving it armed would livelock the vCPU: a window exit with
    // nothing injected re-fires immediately on the next entry).  Any later exit
    // - and CR3 writes, which this CPU class intercepts, happen on every
    // context switch - re-arms it as soon as the head vector is deliverable, so
    // the blocked vector is not stranded behind the halted CPU.
    //
    if (Action == ExitActionResume) {
      UINTN   QArmCpu = VmxExitCpuIndex ();
      UINT32  QArmInfo = 0;

      if ((QArmCpu < SSE42HV_MAX_VCPU) &&
          !gVmxContext[QArmCpu].GuestVm86Mode &&
          !gVmxContext[QArmCpu].SipiVm86Guest &&
          !gVmxContext[QArmCpu].WakeVm86Phase &&
          VmxPeekInterrupt ((UINT32)QArmCpu, &QArmInfo) &&
          VmxVectorAllowedByTpr (QArmInfo)) {
        VmxSetInterruptWindowExiting (TRUE);
        VmxSetHaltMwaitExiting (TRUE);
      }
    }

    //
    // P1.1 (v33): an NMI that arrived while this CPU was in VMX root is
    // delivered here - after every other handler has decided this exit's own
    // injection, and after the guest RIP/RFLAGS/RSP write-back, so nothing
    // below overwrites the VM-entry interruption-information field.  It is
    // skipped when this exit already armed a different event (the field holds
    // one event), and kept pending otherwise.
    //
    if (Action == ExitActionResume) {
      VmxDeliverPendingRootNmi (VmxExitCpuIndex (),
                                (BOOLEAN)(EntryInfoArmedThisExit ? FALSE : TRUE));
    }

    //
    // v46 (audit): RIP-progress check, debug builds only.  Runs after every
    // handler and after the Orig* write-back, immediately before the halt sink
    // so a detected stall is reported through the normal single sink.
    //
#if SSE42HV_DEBUG_CHECKS
    if (Action == ExitActionResume) {
      UINTN  RpCpu = VmxExitCpuIndex ();

      if ((RpCpu < SSE42HV_MAX_VCPU) &&
          VmxRipProgressCheck (RpCpu, Basic,
                               (UINT64)mWriteBackEntryRip[RpCpu])) {
        Action = ExitActionHalt;
      }
    }
#endif

    //
    // V23-2: single halt sink.  Every C-level ExitActionHalt - whichever
    // handler produced it - latches a POST code on port 0x80 and prints one
    // machine-readable line here, so the halt can never again be mistaken for
    // "no error at all" when no serial console is attached.  The per-CPU
    // failure class set by the VM-entry branch selects the code.
    //
    if (Action == ExitActionHalt) {
      UINTN   SinkCpu   = VmxGetCurrentCpuIndex ();
      UINT32  SinkField = 0;
      UINT8   SinkPost  = 0xEE;

      if (SinkCpu < SSE42HV_MAX_VCPU) {
        SinkPost  = (mEntryFailPost[SinkCpu] != 0) ? mEntryFailPost[SinkCpu] : 0xEE;
        SinkField = mEntryFailField[SinkCpu];
      }
      VmxFatalSink (SinkPost, (UINT32)Basic, SinkField);
    } else {
      UINTN  OkCpu = VmxGetCurrentCpuIndex ();
      if (OkCpu < SSE42HV_MAX_VCPU) {
        mEntryFailPost[OkCpu]     = 0;
        //
        // P1.3: the entry succeeded; a later legacy transition gets a fresh
        // repair/fault budget instead of inheriting one exhausted by boot.
        //
        mEntryRepairUsed[OkCpu]   = 0;
        mGuestFaultForced[OkCpu]  = FALSE;
      }
    }

    //
    // GPR bracket (campaign "impossible 0xFF"): compare the state every handler
    // has produced with the handler-entry snapshot.  This runs BEFORE the FPU
    // snapshot is reinstated and before the CR8 write, because both are guest
    // state that must be the last thing written before VMRESUME - and DEBUG()
    // may use SSE/x87, which would otherwise corrupt the guest FPU state this
    // late in the exit.  Neither the FPU restore nor VmxWriteCr8 touches the
    // bracketed GPRs or the VMCS RIP/RSP/RFLAGS, so this is still the complete
    // guest state at the VMRESUME boundary.
    //
    VMX_BENCH_START (VmxBenchSlotBracketEnd);
    if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_BRACKET)) {
      VmxGprBracketEnd (VmxExitCpuIndex (), Guest, Action);
    }
    VMX_BENCH_STOP (VmxBenchSlotBracketEnd);
    VMX_BENCH_START (VmxBenchSlotTailFinal);
    //
    // Reinstate the guest FPU snapshot taken at exit entry.  On the Resume
    // path this is what the guest resumes with (the trampoline reloads XMM
    // from gGuest on top of it); on the Halt path the machine stops, so the
    // write is harmless.  Per the state model in Xsave.c this is guest state,
    // not a host save: VMX never switched x87/SSE state in the first place.
    //
    mPrevExitReason[VmxExitCpuIndex ()] = (UINT32)Basic;
    if (!VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FPU)) {
      VMX_BENCH_START (VmxBenchSlotFpuRestore);
      XsaveGuestFpuRestore ();
      VMX_BENCH_STOP (VmxBenchSlotFpuRestore);
    }
    //
    // V30-C: put the guest's TPR back.  This must be the last architectural
    // state written before the trampoline reloads the GPRs/XMM and executes
    // VMRESUME: nothing after this point (including the trampoline's remaining
    // work) changes CR8.  Without it any root-mode code in this exit that
    // touched the shared TPR (CR8 itself or the xAPIC TPR MMIO alias) would
    // leave the guest resuming at that root value - potentially TPL_HIGH_LEVEL
    // with every maskable interrupt blocked at the local APIC.
    //
    VmxWriteCr8 (mGuestCr8[VmxExitCpuIndex ()]);
    //
    // cr-state: the trampoline's in-flight slot pointer is stale once this CPU
    // returns to it; clear it so the slot-mismatch detector cannot mistake a
    // stale pointer for a live one.
    //
    {
      UINTN  ClearIdx = ((UINTN)Guest - (UINTN)&gGuest[0]) / sizeof (GUEST_CPU_STATE);
      if (ClearIdx < SSE42HV_MAX_VCPU && mInFlightGuest[ClearIdx] == Guest) {
        mInFlightGuest[ClearIdx] = NULL;
      }
    }
    VMX_BENCH_STOP (VmxBenchSlotTailFinal);
    VMX_BENCH_STOP (VmxBenchSlotDispatch);
    return Action;
  }
}
