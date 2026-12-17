/** @file
  SSE4.1 / SSE4.2 instruction emulator for the SSE4.2 hypervisor.

  The emulator is invoked from the VM-exit handler when the guest
  triggers #UD.  It fetches 16 bytes from guest RIP, decodes the
  instruction, performs the operation on the saved guest GPR/XMM
  state, and returns the new guest RIP (i.e. RIP + insn length).

  The return value is:

    EFI_SUCCESS            -> instruction emulated; advance RIP and
                               VMRESUME the guest.
    EFI_UNSUPPORTED        -> instruction is not one we emulate; the
                               caller should re-inject #UD so the guest
                               sees what it would have seen without us.
    EFI_DEVICE_ERROR       -> the instruction was one we should have
                               emulated but its operands were illegal
                               (e.g. a memory operand we could not
                               translate); crash or inject #GP.

  Two further statuses carry the architectural XMM-instruction guards
  (CR0.EM / CR4.OSFXSR -> #UD, CR0.TS -> #NM).  The dispatcher turns
  them into an entry interruption with no error code and does NOT
  advance guest RIP:

    EMULATOR_STATUS_UD     -> inject #UD (vector 6)
    EMULATOR_STATUS_NM     -> inject #NM (vector 7, device not available)

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __EMULATOR_H__
#define __EMULATOR_H__

#include <Uefi.h>
#include "X86.h"
#include "GuestMemory.h"

//
// Saved guest GPR state.  Filled in by the VM-exit trampoline in
// VmxExit.c before it calls the C dispatcher.  The layout matches the
// push order in VmxAsmHostEntry.
//
typedef struct {
  UINT64  R15, R14, R13, R12, R11, R10, R9, R8;
  UINT64  Rdi, Rsi, Rbp, Rbx, Rdx, Rcx, Rax;
  UINT64  OrigRsp;     // guest RSP at the moment of VM-exit
  UINT64  OrigRip;     // guest RIP at the moment of VM-exit
  UINT64  OrigRflags;
  UINT8   Xmm[XMM_COUNT][16];
} GUEST_CPU_STATE;

//
// Per-CPU guest state.  Indexed by logical-CPU number (0 = BSP).
// VMCS HOST_GS_BASE points at the active CPU's relocated slot while
// executing in VMX root.  VmxGetCurrentGuestState() uses that CPU-local
// value, avoiding a process-global pointer race between concurrent exits.
//
// SSE42HV_MAX_VCPU is defined in Internal.h; we hardcode 64 here to
// avoid pulling Internal.h (and its Vmx.h dependency) into every
// consumer of the emulator API.  The two must match - a static
// assert in Emulator.c verifies it at build time.
//
#define SSE42HV_MAX_VCPU_EMITOR 64
extern GUEST_CPU_STATE  gGuest[SSE42HV_MAX_VCPU_EMITOR];

GUEST_CPU_STATE *
VmxGetCurrentGuestState (
  VOID
  );

#define gGuestCurrent  (VmxGetCurrentGuestState ())

//
// Emulator-internal statuses for the architectural XMM guards.  They are
// EFI errors (high bit set) so EFI_ERROR() treats them as failures, and
// distinct from EFI_DEVICE_ERROR (which the dispatcher maps to #GP).
//
#define EMULATOR_STATUS_UD   EFIERR (0x2E01)
#define EMULATOR_STATUS_NM   EFIERR (0x2E02)
#define EMULATOR_STATUS_XM   EFIERR (0x2E03)

//
// Backend-supplied guest paging state.
//
// The emulator translates guest-linear addresses, so it must know the guest's
// CR0/CR3/CR4/EFER and CPL.  It consumes a *value*: the backend that owns the
// guest state registers a provider, and the emulator calls it.  This is the
// boundary that keeps the emulator backend-agnostic - it never asks whether the
// caller is VMX or SVM, and no vendor flag exists in Emulator.c.
//
//   * The Intel backend keeps its historical behaviour: it registers nothing,
//     and EmulatorGetPagingState() below runs exactly the code it always ran
//     (VMCS guest fields while in VMX operation, live registers otherwise).
//   * The AMD backend registers SvmGetGuestPagingState(), which reads the
//     VMCB save area.  Without it, the emulator would translate a guest linear
//     address through the *host's* CR3 in SVM root - the silent-corruption bug
//     the SVM design names before phase 3 (docs/SVM_DESIGN.md 11.6 item 1).
//   * The KAT harness registers nothing and therefore keeps the synthetic
//     live-register path it has always used.
//
// Registration is per logical CPU and applies to the CPU that calls it.
//
typedef
EFI_STATUS
(EFIAPI *EMULATOR_PAGING_STATE_PROVIDER)(
  IN  VOID                 *Context,
  OUT GUEST_PAGING_STATE   *State
  );

VOID
EmulatorSetPagingStateProvider (
  IN EMULATOR_PAGING_STATE_PROVIDER  Provider,
  IN VOID                           *Context
  );

VOID
EmulatorClearPagingStateProvider (
  VOID
  );

//
// Backend-supplied guest segment bases, per CPU.  On VT-x the emulator reads
// the guest's FS/GS/CS/DS/ES/SS bases from the VMCS; when VMX is not on (the
// KAT harness, and the SVM backend) it falls back to the live MSRs, which in
// SVM root hold the HOST's bases (VMRUN saves/restores them from the VMCB).
// A backend that registers this provider makes a guest gs:/fs: operand (the
// Windows kernel's KPCR) translate with the guest's base instead; NULL keeps
// the historic live-register/KAT-override path.
//
typedef
EFI_STATUS
(EFIAPI *EMULATOR_SEGMENT_BASE_PROVIDER)(
IN  VOID    *Context,
IN  UINT32   Seg,
OUT UINT64  *Base
);

VOID
EmulatorSetSegmentBaseProvider (
  IN EMULATOR_SEGMENT_BASE_PROVIDER  Provider,
  IN VOID                           *Context
  );

VOID
EmulatorClearSegmentBaseProvider (
  VOID
  );

// Guest-linear memory accessors used by all instruction emulators.  These
// translate with the paging state the backend supplies (or, with no provider
// registered, the historical VMCS/live-register state) and access guest
// physical memory through the private VMX-root identity map.
EFI_STATUS
EmulatorReadGuestMemory (
  IN UINT64 Address, OUT VOID *Buffer, IN UINTN Length
  );
EFI_STATUS
EmulatorFetchGuestInstruction (IN UINT64 Address, OUT VOID *Buffer, IN UINTN Length);
EFI_STATUS
EmulatorWriteGuestMemory (
  IN UINT64 Address, IN CONST VOID *Buffer, IN UINTN Length
  );

// The most recent emulation-side architectural fault, consumed by the
// VM-exit dispatcher.  Vector 14 carries a valid CR2 and page-fault code;
// vector 13 represents a non-canonical/invalid effective address.
BOOLEAN
EmulatorGetPendingFault (OUT UINT8 *Vector, OUT UINT32 *ErrorCode, OUT UINT64 *Cr2);
VOID
EmulatorClearPendingFault (VOID);

#define GUEST_MEM_READ(Address, Buffer, Length) do { \
  EFI_STATUS _GuestMemStatus = EmulatorReadGuestMemory ((Address), (Buffer), (Length)); \
  if (EFI_ERROR (_GuestMemStatus)) return _GuestMemStatus; \
} while (0)
#define GUEST_MEM_WRITE(Address, Buffer, Length) do { \
  EFI_STATUS _GuestMemStatus = EmulatorWriteGuestMemory ((Address), (Buffer), (Length)); \
  if (EFI_ERROR (_GuestMemStatus)) return _GuestMemStatus; \
} while (0)

//
// Public entry point.
//
EFI_STATUS
EmulatorEmulate (
  VOID
  );

//
// Test hook: emulate an explicit instruction stream.  The caller passes the
// real length of its array; the helper zero-pads the decoder's fixed 16-byte
// fetch buffer, so a 4-6 byte KAT array never causes an out-of-bounds read.
// Used by the self-test code in DxeMain.c and the in-guest KAT harness.
//
EFI_STATUS
EmulatorEmulateStream (
  IN CONST UINT8  *InsnBytes,
  IN UINTN        InsnBytesLength
  );

//
// Select the execution mode used by subsequent Decode() calls (V32/B1):
//
//   X86_DECODE_MODE_64 : long mode (CS.L=1).  Default operand 32, address 64,
//                        66 -> 16-bit operand, 67 -> 32-bit address,
//                        mod=00 rm=101 is RIP-relative, REX exists.
//   X86_DECODE_MODE_16 : 16-bit default operand/address (VM86, 16-bit
//                        protected mode).  66/67 toggle to 32 bits, ModR/M
//                        uses the 16-bit addressing forms and segment bases
//                        apply.
//   X86_DECODE_MODE_32 : 32-bit default operand/address (IA-32e
//                        *compatibility* mode and 32-bit protected mode).
//                        66 -> 16-bit operand, 67 -> 16-bit address,
//                        mod=00 rm=101 is an ABSOLUTE [disp32] (NOT
//                        RIP-relative), no REX, everything truncates to 32
//                        bits, and the DS/SS bases are real.
//
// Any other value is treated as long mode.  `EmulatorSetDecodeMode16` is
// kept as a thin wrapper (TRUE = 16, FALSE = 64) for older callers.
//
VOID
EmulatorSetDecodeMode (
  IN UINT8  Mode
  );

VOID
EmulatorSetDecodeMode16 (
  IN BOOLEAN  Mode16
  );

/**
  Current decode/execution mode (X86_DECODE_MODE_16 / _32 / _64).  This is the
  architecture's "is the instruction running in 64-bit mode" answer, derived
  from CS.L by EmulatorEmulate; XSAVE/XRSTOR use it for the XMM8..XMM15
  availability decision.  V41/C.
**/
UINT8
EmulatorGetDecodeMode (
  VOID
  );

/**
  The REX byte and execution mode of the last instruction decoded by
  EmulatorEmulateStream.  Used by the XSAVE KATs to prove that the 64-bit
  forms really decoded with REX.W=1 in 64-bit mode.
**/
VOID
EmulatorGetLastDecodeInfo (
  OUT UINT8  *Rex,
  OUT UINT8  *Mode
  );

//
// Segment bases for the synthetic (KAT) path, where no VMCS can be read.
// Index with X86_SEG_* (1..6).  Only consulted while VMX is not on.
// EmulatorSetTestSegmentBase records the value as an explicit override;
// EmulatorClearTestSegmentBase drops it again.  Long-mode FS/GS fall back
// to the live FS_BASE/GS_BASE MSRs when no override is installed, so the
// default root-mode interpretation is unchanged.
//
VOID
EmulatorSetTestSegmentBase (
  IN UINT32  Seg,
  IN UINT64  Base
  );

VOID
EmulatorClearTestSegmentBase (
  IN UINT32  Seg
  );

//
// Synthetic-path (KAT) override for the architectural control state the
// XMM guards read: CR0 and CR4.  While unset (the default) the guards read
// VMCS_GUEST_CR0/CR4, and when no VMCS is available (VMX off - the KAT
// harness) they allow the instruction, which is the only state the
// synthetic harness can have.  Set/clear around a negative KAT so the
// guard itself is testable without a live guest.
//
VOID
EmulatorSetTestControlState (
  IN UINT64  Cr0,
  IN UINT64  Cr4
  );

VOID
EmulatorClearTestControlState (
  VOID
  );

//
// Synthetic-path (KAT) override for the guest's current privilege level.  The
// KAT harness runs with VMX off, so there is no guest CS selector to read;
// some instructions carry a ring-0 requirement the emulator must enforce
// itself (XSETBV: #GP(0) at CPL != 0) and that rule has to be testable.
// Always paired with EmulatorClearTestCpl().
//
VOID
EmulatorSetTestCpl (
  IN UINT8  Cpl
  );

VOID
EmulatorClearTestCpl (
  VOID
  );

//
// Synthetic-path (KAT) override for MXCSR.  The SSE4.1 floating-point
// instructions (ROUNDPS/PD/SS/SD, DPPS, DPPD) read the rounding mode and the
// DAZ/FZ bits and update the six exception-flag bits.  In a live guest that is
// the MXCSR from the FXSAVE snapshot taken at VM-exit entry; the KAT harness
// runs with VMX off, so it supplies the value here and reads back the flags
// the emulator produced.
//
UINTN
EmulatorSse41OpcodeCount (
  VOID
  );

VOID
EmulatorSetTestMxcsr (
  IN UINT32  Mxcsr
  );

VOID
EmulatorClearTestMxcsr (
  VOID
  );

UINT32
EmulatorGetTestMxcsr (
  VOID
  );

//
// Guest CPL (0..3) for instruction-privilege checks: CS.RPL in a live guest,
// CPL 3 for VM86, 0 when no VMX operation is in effect.  Honours the KAT
// override above.
//
UINT8
EmulatorGuestCpl (
  VOID
  );

//
// Synthetic-path (KAT) override for the guest-visible CR4, i.e. the value
// CPUID.01H:ECX[27] (OSXSAVE) is derived from.  In a live guest that is
// VMCS_CR4_READ_SHADOW (the real CR4 can never carry OSXSAVE on this host);
// in the root-mode KAT harness there is no VMCS, so the transition - which is
// exactly what Windows verifies - can only be tested through this override.
// Always paired with CpuidClearTestCr4View().
//
VOID
CpuidSetTestCr4View (
  IN UINT64  Cr4
  );

VOID
CpuidClearTestCr4View (
  VOID
  );

//
// v49 (audit 3.1): KAT-only force-failure injection for CpuidHandle.  The
// handler has no natural error return (the host CPUID it starts from cannot
// fail), so the VM-exit failure path can only be exercised through this hook.
// Always paired with CpuidSetTestForceFailure(FALSE).
//
VOID
CpuidSetTestForceFailure (
  IN BOOLEAN  Force
  );

//
// Clamp CPUID.80000008H EAX[7:0] (MAXPHYADDR) to the 36-bit physical-address
// width this hypervisor's identity map and guest page-table walker enforce.
// Exposed so the KAT can pin the clamp directly (a host narrower than 36 bits
// must pass through unchanged, e.g. Bochs's 32-bit configuration).
//
UINT32
CpuidClampMaxPhyaddr (
  IN UINT32  Eax
  );

//
// Comprehensive per-opcode known-answer test (KAT) harness.
// Drives every supported instruction form through the emulator with
// Python-reference-computed expected values, and prints a PASS/FAIL
// line per KAT to the serial console.
//
// C3 (v0.25.8): the harness ALWAYS runs at boot (no longer gated on
// PcdSse42HvVerbose).  It is cheap - a few thousand emulator invocations -
// and any failure indicates an emulator defect that would silently corrupt
// the Win11 bootloader's data path.  The caller MUST refuse to VMLAUNCH
// the guest if this returns an error.  See EmulatorKAT.c for the full list;
// the hand-written KATs cover the guards, the memory walker and every
// instruction form, and the generated tables (PCMPxSTRx and SSE4.1) replay
// oracle-computed vectors for every opcode.
//
EFI_STATUS
EmulatorKAT (
  VOID
  );

//
// The first failing check, for the refusal record the boot menu shows (v60,
// first real-hardware boot).  Name is NULL when every check passed; Step is
// the 1-based ordinal of that check, Total the number of checks the harness
// ran, Failed the number that failed.
//
CONST CHAR8 *
EmulatorKatFirstFailureName (
  VOID
  );

UINT32
EmulatorKatFirstFailureStep (
  VOID
  );

UINT32
EmulatorKatTotalChecks (
  VOID
  );

UINT32
EmulatorKatFailures (
  VOID
  );

//
// CPUID exit handler.  Patches the feature bits in CPUID.01H:ECX so the
// guest believes SSE4.2 / SSE4.1 / POPCNT are present, and answers the
// hypervisor leaf 0x40000000 with this driver's own vendor signature (not
// a vendor whose paravirtual interface we do not implement - see Cpuid.c).
//
EFI_STATUS
CpuidHandle (
  VOID
  );

/**
  The guest-visible CPUID.01H:ECX for a host answer and a guest CR4.  The ONE
  implementation of the CPUID.01H:ECX overlay: the exit handler, the boot
  evidence line and the self-tests all call it, so none of them can describe a
  policy the handler does not apply.  See Cpuid.c for the per-bit policy and
  why x2APIC is a platform claim rather than a host capability.
**/
UINT32
CpuidGuestEcx (
  IN UINT32  HostEcx,
  IN UINT64  Cr4View
  );

/**
  Boot evidence (one line per boot, ERROR level): log the CPUID.01H:ECX a guest
  will read, next to the host's own answer.  Emitted from the point where the
  x2APIC platform profile is decided, so a capture says "what the guest sees"
  instead of leaving it to be reconstructed from the masking code.
**/
VOID
CpuidLogGuestLeaf1 (
  VOID
  );

/**
  V41/F: the CPUID topology model's core-level shift for a package holding
  Cpus threads (one thread per core): ceil(log2(Cpus)), 0 for one CPU.
  Exposed so the boot KAT can pin the table (1->0, 2->1, 3->2, 4->2, ...)
  independently of how many vCPUs happen to be present at KAT time.
**/
UINT32
CpuidTopologyCoreShift (
  IN UINT32  Cpus
  );

/**
  v46: the matching Core-level processor count for CPUID leaf 0BH sub-leaf 1
  (1 << shift).  Kept next to the shift so the two cannot drift; the KAT pins
  both for 1..4 and 8.
**/
UINT32
CpuidTopologyCoreCount (
  IN UINT32  Cpus
  );

/**
  v60: the same two derived values for the vCPU set the platform actually
  publishes (gVmxContext[].Present), i.e. exactly what CPUID.0BH.1 reports.

  The guest-mode self-test used to compare sub-leaf 1 EAX against the constant
  4; on the CI rig's one vCPU the driver correctly returns the core shift 0, so
  the test failed and the boot died before the launcher.  The expected value is
  a property of the platform (1 -> 0, 2 -> 1, 4 -> 2), never a constant, and
  these accessors are that single source for the self-test.
**/
UINT32
CpuidPlatformCoreShift (
  VOID
  );

UINT32
CpuidPlatformCoreCount (
  VOID
  );

//
// XSAVE / XRSTOR / XGETBV / XSETBV emulator.  Called from the #UD
// dispatch path for any instruction whose opcode matches the XSAVE
// family.  Returns EFI_UNSUPPORTED if the instruction is not one we
// recognise, EFI_DEVICE_ERROR for illegal operands.
//
EFI_STATUS
XsaveEmulate (
  X86_DECODED_INSN  *In
  );

//
// V41/D test hooks: record which XSAVE-area offsets the emulation actually
// reads/writes.  Used by the boot KAT to pin "RFBM = 0 touches only the
// XSTATE_BV field of the header" - the architectural access set that native
// XSAVE64/XRSTOR64 exercise when the legacy 512 bytes are unmapped.
//
VOID
XsaveTestAccessLogReset (
  VOID
  );

//
// Access-log flag bits returned by XsaveTestAccessLogGet().
//
#define XSAVE_ACCESS_READ   0x01u
#define XSAVE_ACCESS_WRITE  0x02u

VOID
XsaveTestAccessLogStop (
  VOID
  );

UINT8
XsaveTestAccessLogGet (
  IN UINTN  Offset
  );

//
// Read the guest's current XCR0 (extended control register 0) - the
// software-maintained value the emulator tracks.  Used by Cpuid.c
// when reporting CPUID.0DH.
//
UINT64
XsaveGetGuestXcr0 (
  VOID
  );

//
// The guest's MXCSR, as snapshotted by XsaveGuestFpuSave() at VM-exit entry
// and reinstated by XsaveGuestFpuRestore() before VMRESUME.  The SSE4.1
// floating-point emulators read the rounding mode / DAZ / FZ from it and OR
// their exception flags into it, so the guest observes architecturally correct
// MXCSR state across an emulated instruction.  Outside VMX operation (the KAT
// harness) there is no snapshot: the getter reports the architectural reset
// value and the setter is a no-op - the KAT overrides MXCSR itself.
//
UINT32
XsaveGetGuestMxcsr (
  VOID
  );

//
// V38A: MXCSR bits 31:16 are reserved; this is the single write point for the
// shadow and rejects them (EFI_INVALID_PARAMETER) instead of storing a value
// that would make the resume path load an illegal MXCSR.
//
EFI_STATUS
XsaveSetGuestMxcsr (
  IN UINT32  Mxcsr
  );

//
// Reset one CPU's emulated XCR0 to the architectural reset value (x87 only).
// Called when the architecture resets the CPU: an INIT delivery (VmxExit.c
// HandleInit) and both S3 re-arm entries (S3Resume.c), because the platform
// reset also resets XCR0 on every core.
//
VOID
XsaveResetCpu (
  IN UINTN  CpuIndex
  );

//
// Guest FPU/SSE state across a VM-exit/entry cycle.
//
// VMX does not switch x87/SSE state on entry/exit, so the live FPU is the
// guest's state.  A root-mode exit handler may run library code that uses
// SSE (or MMX, which aliases the x87 stack); XMM is spilled to/restored from
// gGuest by the trampoline, but x87/MXCSR is not.  The dispatcher therefore
// snapshots the live (guest) FPU at exit entry and reinstates it before
// VMRESUME.  Both calls are per CPU.
//
// This is NOT a host-state save: there is no host FPU state distinct from the
// guest in this design (the guest is the continuation of the thread that
// executed VMLAUNCH).  See the state-model comment in Xsave.c.
//
VOID
XsaveGuestFpuSave (
  VOID
  );

VOID
XsaveGuestFpuRestore (
  VOID
  );

//
// VM-exit reason 55 (XSETBV) handler.  Called when the host has XSAVE
// hardware and the guest's XSETBV traps directly (rather than #UD-ing
// on a host that lacks it).  Reads EDX:EAX and ECX from the saved
// guest GPR state, applies the same logic the #UD path uses, and
// advances guest RIP past the XSETBV (3 bytes).
//
EFI_STATUS
XsaveHandleXsetbvExit (
  VOID
  );

#endif // __EMULATOR_H__
