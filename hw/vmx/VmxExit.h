/** @file
  VM-exit handler prototypes for the SSE4.2 hypervisor.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __VMX_EXIT_H__
#define __VMX_EXIT_H__

#include <Uefi.h>
#include "Internal.h"
#include "Emulator.h"

//
// The C-level entry the assembly trampoline calls.  Receives a pointer
// to the saved guest GPR / XMM state on the host stack (which is the
// same as &gGuest) and returns the next action for the trampoline:
//
//   EXIT_ACTION_RESUME  -> VMRESUME the guest.
//   EXIT_ACTION_HALT     -> CpuDeadLoop (unrecoverable).
//
typedef enum {
  ExitActionResume = 0,
  ExitActionHalt    = 1,
} EXIT_ACTION;

EXIT_ACTION
EFIAPI
VmxExitDispatch (
  GUEST_CPU_STATE  *Guest
  );

//
// Deliver #GP(0) to the guest for an instruction the hypervisor refused to
// execute: reserved bits in a CR8 write (SDM Vol. 2B: MOV to CR8) or a
// non-canonical value written to a canonical MSR (SDM Vol. 2B: WRMSR).  The
// guest's RIP is deliberately NOT advanced - the instruction must not retire -
// and the entry-interruption-info field is armed for the next VM entry, exactly
// like the emulator's EFI_DEVICE_ERROR path.
//
EXIT_ACTION
VmxInjectGuestGp0 (
  VOID
  );

//
// V28: arm HLT exiting on a firmware-started AP's VMCS so its firmware park
// HLT is seen and can be turned into the WAIT_FOR_SIPI park (see the long
// comment on ApHltWatch in Internal.h and VmxApHltParkToWaitForSipi in
// VmxExit.c).  Called on the AP itself, with its VMCS loaded, right after the
// controls are set up.  A no-op for the BSP, for self-started APs and on CPUs
// where WAIT_FOR_SIPI is not a legal activity state.
//
VOID
VmxArmApHltExiting (
  IN UINTN  CpuIndex
  );

//
// V34 (audit 2.1): retract the firmware HLT-park watch.  Called on the CPU
// itself (its VMCS is loaded) when it is launched into guest code, i.e. when
// the OS takes ownership: clears ApHltWatch, clears the HLT/MWAIT exiting
// bits (unless an ACKed interrupt is still queued - that path owns them) and,
// when Retire is TRUE, sets ApHltWatchRetired so neither VmxArmApHltExiting
// nor VmxApHltParkToWaitForSipi can ever put this CPU back into the firmware
// park.  Retire is FALSE for the readiness-probe re-park, which leaves the
// park exactly as it found it.
//
VOID
VmxDisarmApHltWatch (
  IN UINTN    CpuIndex,
  IN BOOLEAN  Retire
  );

//
// S3 PI (docs/S3_PI_16BIT_TRANSFER.md section 7.5): keep (and widen) the
// HLT-park trap for an AP the FIRMWARE started for its own S3 resume.
//
// Called on the AP itself, with its VMCS loaded, from SipiEmulateAndLaunch
// when the launch is the firmware's own S3-resume MP wake - i.e. while the
// BSP's S3WakeTransferArmed window is open (S3VmxReArm armed it, the wake
// vector transfer consumes it).  Unlike an OS launch, this AP must NOT have
// its trap retired: its relocated loop ends in `cli; hlt` or `cli; mwait`
// under a transient firmware page table, and that instruction has to become
// the WAIT_FOR_SIPI park (VmxParkS3FirmwareAp) instead of a native halt.
//
// MWAIT exiting is armed too because EDK II's relocated loop selects the
// MWAIT path from CPUID.01H:ECX.MONITOR (MpLib.c RelocateApLoop ->
// IsMwaitSupport), not from the HLT/MWAIT loop mode, so on this CPU class the
// loop never reaches its HLT.  Both bits are in IA32_VMX_PROCBASED_CTLS
// allowed-1 on the Penryn class; a part that refuses them is reported loudly
// because the AP would then halt natively under the firmware's page table.
//
VOID
VmxArmS3FirmwareApHalt (
  IN UINTN  CpuIndex
  );

//
// V34: pure predicate behind the HLT-park guard - TRUE when the CPU is owned by
// the OS (launched: ApState == 3, or the watch was retired) and therefore must
// never be turned into the firmware WAIT_FOR_SIPI park.  Exported so the boot
// KAT can pin the decision table (VmxApLifecycleSelfTest).
//
BOOLEAN
VmxApHltParkIsOsOwned (
  IN BOOLEAN  Retired,
  IN UINT32   ApState
  );

//
// V34: boot KAT for the AP HLT-park ownership table.  Returns TRUE when all
// six cases match; prints one PASS/FAIL line.  Called from DxeMain with the
// other self-tests (VMX is not required).
//
BOOLEAN
EFIAPI
VmxApLifecycleSelfTest (
  VOID
  );

//
// V36: boot KAT for the VM86 descriptor-table operand decoder (LGDT/LIDT/
// SGDT/SIDT addressing in 16- and 32-bit forms).  Returns TRUE when all twelve
// cases match; prints one PASS/FAIL line.  Called from DxeMain with the other
// self-tests (VMX is not required).
//
BOOLEAN
EFIAPI
VmxVm86DtOperandSelfTest (
  VOID
  );

//
// VM86 HLT policy boot KAT (2026-12-06).  Pins the pure policy that decides
// whether a VM86 thunk HLT parks (IF/VIF set: a real wait, zero CPU) or retires
// as a no-op (IF=0 and VIF=0: nothing could ever wake it - the first
// post-VMLAUNCH DUET+CSM INT 13h hung exactly there), plus the bounded no-op
// report schedule.  Called from DxeMain with the other self-tests; VMX is not
// required.
//
BOOLEAN
EFIAPI
VmxVm86HltPolicySelfTest (
  VOID
  );

//
// Nested protected mode inside a firmware thunk (PcdSse42HvThunkNestedPm).
//
// A BIOS handler may leave real mode, run 32-bit protected mode with paging
// off, and come back - SeaBIOS's INT 13h does exactly that through
// transition32/transition16.  These three things are pure policy, so they are
// exported and pinned by a boot KAT:
//
//   VmxThunkCr0Action()      - classify a guest `mov cr0` taken while a thunk
//                              guest is running into the transition to model,
//                              the thunk completion, or a refusal.
//   VmxThunkVm86ReentryOk()  - whether a protected-mode CS:IP can be expressed
//                              as a VM86 guest state at all (CS base must be a
//                              real-mode paragraph, RIP must fit in 16 bits).
//
typedef enum {
  VmxThunkCr0NotThunk = 0,   ///< not a thunk guest: the caller's normal path
  VmxThunkCr0Vm86Stay,       ///< PE=0 while already in VM86: the write is true
  VmxThunkCr0ToPm,           ///< PE=1, PG=0: enter/continue the nested PM phase
  VmxThunkCr0ToVm86,         ///< PE=0 from the nested PM phase: re-enter VM86
  VmxThunkCr0Return,         ///< PG=1 and the caller's own CR0: the thunk returns
  VmxThunkCr0EndPaging,      ///< PG=1 after an unpaged caller: its paging commit
  VmxThunkCr0ToPaged,        ///< PE=1, PG=1 from the PM phase: leave the PG=0 view
  VmxThunkCr0RejectPaging    ///< PG=1 from VM86, or another unmodelled transition
} VMX_THUNK_CR0_ACTION;

VMX_THUNK_CR0_ACTION
VmxThunkCr0Action (
  IN UINT64   RequestedCr0,
  IN UINT64   PreThunkGuestCr0,
  IN BOOLEAN  FromVm86,
  IN BOOLEAN  InThunk
  );

BOOLEAN
VmxThunkVm86ReentryOk (
  IN UINT64  CsBase,
  IN UINT64  Rip
  );

//
// Boot KAT for the nested-PM transition table (VMX is not required).  Called
// from DxeMain with the other self-tests; a failure refuses the launch.
//
BOOLEAN
EFIAPI
VmxThunkNestedPmSelfTest (
  VOID
  );

//
// V38A: the legacy-PAE PDPT gating predicate.  A 32-bit PAE CR3 may name any
// RAM page, so the exit path may only clear PDPTE reserved bits after the page
// has been decoded as a PDPT (see VmxSanitizeLegacyPdptBuffer in VmxExit.c).
// Exported so the boot KAT can pin the accept/reject table; returns FALSE and
// leaves the buffer untouched when the four qwords are not a plausible PDPT.
//
BOOLEAN
VmxSanitizeLegacyPdptBuffer (
  IN OUT UINT64   *Entries,
  IN     BOOLEAN   Nxe,
  OUT    UINT32   *Cleared
  );

//
// v61: set the exclusive upper bound of guest RAM below 4 GiB that the
// legacy-PAE PDPT sanitiser trusts.  Derived from the firmware memory map at
// driver entry (Sse42HvCapturePdptRamMax in DxeMain.c); the old fixed
// 0xE0000000 assumed this board's PCI/MMIO hole placement.
//
VOID
VmxSetPdptRamMax (
  IN UINT64  RamMax
  );

EFI_STATUS
EFIAPI
VmxPrepareGuestEntryMode (
  VOID
  );

//
// The host-side entry symbol referenced by the VMCS HOST_RIP field.
// Implemented in VmxExitAsm.S; does the GPR/XMM spill, fetches the
// 16-byte instruction stream at guest RIP, calls VmxExitDispatch, then
// VMRESUMEs.
//
VOID
VmxAsmHostEntry (
  VOID
  );

//
// 16-byte instruction stream filled in by the trampoline before
// calling the C dispatcher.  Per-CPU: one 16-byte buffer per logical
// CPU, indexed by VmxGetCurrentCpuIndex().  Referenced as extern in
// Emulator.c.
//
extern UINT8  gInsnBytes[SSE42HV_MAX_VCPU][16];

//
// NOTE: the gLaunchRip / gLaunchRsp / gLaunchRflags globals that used
// to be declared here have been removed.  The captured launch state
// now flows from AsmVmxLaunchTrampoline (VmxAsm.S) to VmxLaunchGuestForCpu
// (Vmx.c) as SysV ABI register arguments (rsi/rdx/rcx), eliminating the
// IMAGE_REL_BASED_DIR64 relocation that the PE loader was not applying
// reliably under Bochs's OVMF.  See VmxAsm.S and VmxLaunchGuestForCpu
// in Vmx.c.
//

//
// VM-exit reason 30 (I/O instruction).  Decodes the exit qualification
// (SDM Vol. 3C -27.2.1, Table 27-5):
//
//   bits 31:16  I/O port number
//   bits  2:0   operand size (1 = byte, 2 = word, 4 = dword)
//   bit   3     direction (0 = OUT, 1 = IN)
//   bit   4     string form (INS/OUTS)
//   bit   5     REP prefix present
//   bit   6     opcode encoding (IN/OUT imm8 vs IN/OUT DX; not consumed here)
//
// Forwards the access to the real hardware EXCEPT when the port is the
// FADT PM1a_CNT (power-management control) port and the write carries
// an SLP_TYP value the ACPI scan learned.  In that case the handler
// enforces the S3 policy:
//
//   * S3 DISARMED (default): refuse the S3-typed write (drop it, do
//     NOT propagate to hardware, advance RIP, VMRESUME).  This keeps
//     the OS from suspending into a path that would wake on bare
//     metal where every emulated instruction would #UD.
//
//   * S3 ARMED (v0.19.0 dispatch hook installed): perform the clean
//     VMX teardown (park APs, VMXOFF the BSP, clear CR4.VMXE) BEFORE
//     the real OUT - so the machine genuinely suspends - then the
//     firmware's boot script re-arms the hypervisor before the wake
//     vector on resume.
//
EXIT_ACTION
HandleIoInstruction (
  VOID
  );

// Called by the VM-exit assembly trampoline immediately before VMRESUME.
EFI_STATUS
EFIAPI
VmxPrepareGuestEntryMode (
  VOID
  );

//
// Bounded, always-printed trace of a guest execution-mode transition: the
// deferred-CR3 / "PG=0 illusion" state machine, CR0/CR3/EFER writes.  A stale
// or wrongly engaged mode is a three-way RIP/CS/CR3 inconsistency, so every
// event records the whole triplet.  See the ring dump in HandleTripleFault.
//
//   Tag     what happened ("CR0w", "CR3s", "SPon", "SPof", "LMA", "LMAc",
//           "EFER"; numeric in the ring dump)
//   A/B/C   event-specific values (documented at each call site)
//
VOID
VmxTraceModeEvent (
  IN CONST CHAR8  *Tag,
  IN UINT64        A,
  IN UINT64        B,
  IN UINT64        C
  );

//
// Bounded stack trace for a 16/32-bit context inside the PG=0 illusion: RSP
// plus the four dwords at RSP, taken at the CR0 write (after a thunk's pushes)
// and at the EFER write (before its `pop rax / call rax`).  Answers "did the
// guest push this value, or did our exit handling move the frame?" without a
// 237 MB trace.  DEBUG_ERROR (this firmware's mask filters DEBUG_WARN) and
// capped at SSE42HV_SPSTK_PRINTS lines.  Tag is a short literal ("PUSH"/"POP").
//
VOID
VmxTraceIllusionStack (
  IN CONST CHAR8  *Tag
  );

//
// One-shot arm of the instruction single-step tracer for an S3 wake AP
// (SSE42HV_STEP_TRACE builds only): traces the instructions that follow the
// guest's WRMSR IA32_EFER on the non-BSP CPU of an S3-armed tree.  A no-op in
// every shipped build.
//
VOID
VmxStepTraceArmWakeAp (
  IN UINT32  Count
  );

//
// Does this CR0 guest/host mask make the guest's own `mov cr0` paging write
// trap?  The PG=0 illusion can only exit on that write (it installs the
// deferred CR3 and re-derives EFER.LMA), so every launch/re-launch path must
// install a mask for which this returns TRUE.  Pinned by the
// VM86_LAUNCH_MASKS KAT; used by the SIPI launch's readback.
//
BOOLEAN
VmxCr0MaskOwnsPaging (
  IN UINT64  Mask
  );

//
// Bounded post-ExitBootServices handoff trace (SSE42HV_POST_EBS_TRACE): arm it
// when the OS loader leaves boot services, and the first few VM exits after
// that print the guest's RIP/CS/CR0/CR3/EFER (plus a page walk).  A no-op when
// the diagnostic is compiled out.  See the block comment in VmxExit.c.
//
VOID
VmxExitArmPostBootTrace (
  VOID
  );

//
// v52 (audit C-1): the VM86 linear-address window predicate.  A VM86 access is
// legal only inside the 16-bit segment (EA + len - 1 <= 0xFFFF), below the
// HMA, and outside the VGA/option-ROM apertures unless the segment the access
// is relative to already lives there.  Pure; pinned by the boot KAT.
//
BOOLEAN
Vm86GuestWindowOk (
  IN UINT64  SegBase,
  IN UINT64  Ea,
  IN UINTN   Length
  );

//
// v56 (audit C-1/C-2): offset of the imm8 operand that follows an opcode.
// `IN/OUT imm8` (E4..E7) and `INT n` (CD) encode their port / vector in the
// byte AFTER the opcode; the v52 checked fetch anchored Ea at 0, so it read the
// opcode itself (port 0xE4..0xE7, IVT 0xCD).  Pure; pinned by the boot KAT
// with the exact encodings.
//
UINTN
EFIAPI
Vm86Imm8OperandOffset (
  IN UINT8  Opcode
  );

//
// v52 (audit H-1): legacy-prefix decoder.  Operand size must come from a 0x66
// anywhere in the prefix run - including after a segment override - not from
// the instruction's first byte.  Pure; pinned by the boot KAT.
//
UINTN
Vm86DecodePrefixes (
  IN  CONST UINT8  *Bytes,
  IN  UINTN        Count,
  OUT UINT8        *SegPrefix,
  OUT BOOLEAN      *Addr32,
  OUT BOOLEAN      *OpSize32,
  OUT BOOLEAN      *Rep
  );

//
// v53 (audit F-12): next guest RIP for a VM86 string-I/O instruction - the
// original instruction RIP while a REP continues (so its prefixes survive the
// chunk-limit re-fault), or the post-instruction RIP when it is done.  Pure;
// pinned by the boot KAT.
//
UINTN
Vm86StringIoResumeRip (
  IN UINTN  InsnRip,
  IN UINTN  PrefixLen,
  IN UINTN  Remaining
  );

//
// v52 (audit H-3): decode an I/O instruction's length from its bytes instead of
// guessing one when the VMCS field is unreadable.  Pure; pinned by the boot KAT.
//
BOOLEAN
VmxIoInsnLengthFromBytes (
  IN  CONST UINT8  *Bytes,
  IN  UINTN        Available,
  OUT UINTN        *Length
  );

//
// v53 (audit F-15): keep the exit path's CR8/TPR snapshot in step after an
// x2APIC WRMSR to IA32_X2APIC_TPR (0x808) was forwarded to the real LAPIC.
// CR8 = TPR[7:4].  Without this the pre-resume CR8 restore undid the write.
//
VOID
VmxUpdateGuestCr8Shadow (
  IN UINT64  Cr8
  );

//
// v52 (audit M-3): string-index update wrapped at the in-force address size
// (16/32/64).  Pure; pinned by the boot KAT.
//
UINT64
StringIoStepIndex (
  IN UINT64  Index,
  IN UINT64  Step,
  IN UINT64  Mask
  );

//
// v53 (audit F-11): write a stepped string index back at the in-force address
// size - 16-bit preserves the upper 48 bits, 32-bit zero-extends to 64.  Pure;
// pinned by the boot KAT.
//
UINT64
StringIoStoreIndex (
  IN UINT64  Old,
  IN UINT64  New,
  IN UINT64  Mask
  );

//
// v52 (audit M-6): a SIPI vector must land in conventional low RAM
// (0x00000-0x9FFFF); anything else is a guest-chosen entry point into an
// aperture and is refused.  Pure; pinned by the boot KAT.
//
BOOLEAN
SipiVectorPageIsLowRam (
  IN UINT8  Vector
  );

//
// v52 (audit H-3b): reset the exit-path diagnostics/ratchets for one CPU, or
// for every CPU plus the file-scope log budgets.  The exit path runs from the
// relocated image, so callers must invoke these through
// VmxHostGetRelocatedSymbol() - a direct call clears the original image's
// copies, which the exit path never reads.
//
VOID
VmxExitResetDiagnostics (
  IN UINTN  CpuIndex
  );

VOID
VmxExitResetAllDiagnostics (
  VOID
  );

//
// v52 (audit H-3b): boot self-test for the reset above (dirties representative
// per-CPU ratchets and log budgets, resets, checks they are zero).
//
BOOLEAN
EFIAPI
VmxExitDiagnosticsResetSelfTest (
  VOID
  );

//
// Real-mode (VM86) interrupt frame.  The push and the IRET pop are exported so
// the in-guest KAT can round-trip a frame through the exact code the VM86
// emulation uses (SDM: [SP]=IP, [SP+2]=CS, [SP+4]=FLAGS).  See VmxExit.c.
//
BOOLEAN
Vm86PushInterruptFrame (
  IN  UINT64  SsBase,
  IN  UINT16  Sp,
  IN  UINT16  ReturnIp,
  IN  UINT16  ReturnCs,
  IN  UINT16  Flags,
  OUT UINT16  *NewSp
  );

BOOLEAN
Vm86PopIretFrame (
  IN  UINT64  SsBase,
  IN  UINT16  Sp,
  OUT UINT16  *ReturnIp,
  OUT UINT16  *ReturnCs,
  OUT UINT16  *Flags,
  OUT UINT16  *NewSp
  );

//
// DEBUG-build force test for the 0xD1/0x1E self-trigger.  Checks the candidate
// predicate against both corruption shapes and a benign register set, then runs
// one real bounded flight dump.  Called from the KAT harness only.
//
BOOLEAN
EFIAPI
VmxFlightSelfTest (
  VOID
  );

//
// V38: #UD exit batching measurement storm.  A no-op unless the image is a
// bench build (SSE42HV_EXIT_BENCH=1) with a non-zero PcdSse42HvExitBenchCount
// and batching compiled in (SSE42HV_EXIT_BATCH=1).  Executes Count iterations
// of four back-to-back PCMPISTRI instructions in GUEST mode and prints the
// exit/instruction deltas, so the batching loop can be proven (and its
// per-instruction cost measured) on a run length the real Windows code does
// not contain.  Called from DxeMain right after VmxBenchStorm().
//
VOID
VmxBatchStorm (
  VOID
  );

//
// v49 (audit 3.1/3.2): boot-KAT entry points for the CPUID and XSETBV handler
// failure paths.  With VMX off, VmxWrite() cannot store the VMCS entry-event
// field, so VmxWriteEntryInterrupt also records the armed value; the KAT
// asserts guest RIP is unchanged and the correct fault (#UD / #GP(0)) was
// armed.  Called only from EmulatorKAT.c.
//
EXIT_ACTION
EFIAPI
VmxTestHandleCpuid (
  VOID
  );

EXIT_ACTION
EFIAPI
VmxTestHandleXsetbv (
  VOID
  );

UINT32
EFIAPI
VmxTestLastEntryInterruptInfo (
  VOID
  );

//
// TRUE when the last event armed by the exit handlers was a valid hardware
// exception with this vector, with/without an error code.  Used by the boot
// KAT to assert "#UD, no error code" / "#GP(0), error code".
//
BOOLEAN
EFIAPI
VmxTestEntryInfoMatches (
  IN  UINT8    Vector,
  IN  BOOLEAN  HasErrorCode
  );

//
// Assembly helper (VmxExitAsm.S): Count iterations of four consecutive
// PCMPISTRI instructions (66 0F 3A 63 C8 41), the batching storm body.
//
UINT64
EFIAPI
VmxAsmPcmpistriStorm4 (
  IN UINTN  Count
  );

#endif // __VMX_EXIT_H__
