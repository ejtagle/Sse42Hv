/** @file
  SSE4.1 / SSE4.2 instruction emulator.

  This is the heart of the hypervisor.  When the guest executes any of
  the SSE4.1/4.2 instructions Windows 11 25H2 hits during early boot,
  the CPU raises #UD because the Core 2 does not implement them; our
  VM-exit handler reads the faulting instruction, dispatches here, and
  we synthesise the architectural result with the GPR / XMM state we
  saved at VM-exit.

  Implemented:

    POPCNT  r64, r/m64
    POPCNT  r32, r/m32
    CRC32   r32, r/m8
    CRC32   r32, r/m32
    PCMPESTRI xmm, xmm/m128, imm8
    PCMPESTRM xmm, xmm/m128, imm8
    PCMPISTRI xmm, xmm/m128, imm8
    PCMPISTRM xmm, xmm/m128, imm8
    PCMPEQQ  xmm, xmm/m128
    PCMPGTQ  xmm, xmm/m128
    PTEST    xmm, xmm/m128
    PBLENDW  xmm, xmm/m128, imm8
    PMULLD   xmm, xmm/m128
    PINSRD/Q xmm, r/m32|64, imm8      (REX.W selects pinsrq)
    PEXTRD/Q r/m32|64, xmm, imm8      (REX.W selects pextrq)

  and the complete remainder of the SSE4.1 instruction set (see the table in
  the "SSE4.1 instruction set" section below):

    BLENDPS/BLENDPD/BLENDVPS/BLENDVPD/PBLENDVB, DPPS/DPPD, EXTRACTPS,
    INSERTPS, MPSADBW, MOVNTDQA, PACKUSDW, PEXTRB/PEXTRW, PHMINPOSUW,
    PINSRB/PINSRW, PMAXSB/SD/UD/UW, PMINSB/SD/UD/UW, PMOVSX{BD,BQ,BW,DQ,WD,WQ},
    PMOVZX{BD,BQ,BW,DQ,WD,WQ}, PMULDQ, ROUNDPS/ROUNDPD/ROUNDSS/ROUNDSD.

  With those, CPUID.01H:ECX.SSE4_1 (advertised in Cpuid.c) is honest: the
  SDM's SSE4.1 set is 49 mnemonics, this driver implements all 49 (6 of them
  elsewhere in this file, the other 43 in the SSE4.1 table - 41 distinct
  0F 38 / 0F 3A opcodes plus the REX.W pinsrq/pextrq forms of PINSRD/PEXTRD),
  and the in-guest KAT walks the table at boot and refuses to launch the guest
  if any entry stops being recognised.

  CRC32 uses the Castagnoli polynomial (0x1EDC6F41), i.e. the
  reflected 0x82F63B78 - same constant as the hardware instruction.
  The PCMPESTRI family implements the SDM Vol. 2B -4.1 "String
  compare with explicit length" semantics.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Register/Intel/Msr.h>
#include <stddef.h>          // offsetof
#include "Emulator.h"
#include "EmulatorPcmpxstr.h"
#include "EmulatorSse41.h"
#include "EmulatorCrypto.h"
#include "Vmx.h"
#include "Internal.h"
#include "GuestMemory.h"

//
// Saved guest GPR / XMM state, written by the VM-exit trampoline.
// Per-CPU array: gGuest[i] is the state last spilled by logical CPU i.
// In VMX root, HOST_GS_BASE identifies the active relocated slot; code
// outside VMX root (for example self-tests) resolves the CPU via APIC ID.
//
GUEST_CPU_STATE  gGuest[SSE42HV_MAX_VCPU];

GUEST_CPU_STATE *
VmxGetCurrentGuestState (
  VOID
  )
{
  UINTN  GsBase;
  UINTN  Base;
  UINTN  End;
  UINTN  CpuIndex;

  VMX_BENCH_OP (VmxBenchOpGuestState);

  //
  // FAST PATH (exit handler): in VMX root the host stack pointer proves this
  // CPU's index, and the slot is simply &gGuest[index] - no MSR read, no
  // bounds/modulo arithmetic.  This is called dozens of times per emulated
  // instruction (every gGuestCurrent dereference), and the RDMSR below cost
  // 0.86 us of host time per call on the rigs.
  //
  // Outside an exit (driver entry, pre-launch self-tests, guest mode) the
  // pointer is not in the host-stack pool and the original path below runs
  // unchanged.
  //
  if (VmxCpuIndexFromHostStack (&CpuIndex)) {
    return &gGuest[CpuIndex];
  }

  // HOST_GS_BASE is loaded by VMX on every exit and identifies this CPU's
  // relocated per-CPU guest state.  This replaces the racy process-global
  // gGuestCurrent pointer used by earlier builds.
  VMX_BENCH_OP (VmxBenchOpRdmsr);
  GsBase = (UINTN)AsmReadMsr64 (MSR_IA32_GS_BASE);
  Base   = (UINTN)&gGuest[0];
  End    = Base + sizeof (gGuest);
  if ((GsBase >= Base) && (GsBase < End) &&
      (((GsBase - Base) % sizeof (GUEST_CPU_STATE)) == 0))
  {
    return (GUEST_CPU_STATE *)GsBase;
  }

  // Before VMLAUNCH, e.g. during BSP-only self-tests, use the APIC map.
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    // No trustworthy per-CPU state is available. Fail-stop rather than
    // returning the BSP slot to an unidentified AP.
    CpuDeadLoop ();
    return NULL;
  }
  return &gGuest[CpuIndex];
}

//
// Build-time check that the array size we declared in Emulator.h
// matches the one in Internal.h.  STATIC_ASSERT is in <Base.h> (via
// Uefi.h); a mismatch is a compile error.
//
STATIC_ASSERT (SSE42HV_MAX_VCPU == SSE42HV_MAX_VCPU_EMITOR,
  "Emulator.h's SSE42HV_MAX_VCPU_EMITOR must match Internal.h's SSE42HV_MAX_VCPU");

//
// Architectural maximum instruction length (SDM Vol. 2A, 2.3.11: "the
// processor limits the instruction length to 15 bytes").  A 16th byte is
// fetched as zero padding so the decoder can always read one byte past the
// longest legal instruction; Decode() rejects anything longer.
//
#define X86_MAX_INSN_LEN     15
#define X86_INSN_FETCH_LEN   (X86_MAX_INSN_LEN + 1)

//
// Private per-vCPU instruction decode buffer.  EmulatorEmulate() fills it
// through the guest page-table walker; it is never populated by a raw
// VMX-root dereference of guest RIP.
//
// The buffer is larger than the architectural maximum so that the decoder can
// consume a legal-but-pathological encoding (up to 14 redundant legacy
// prefixes followed by a three-byte opcode map, ModR/M, SIB, displacement and
// immediate) without reading past the base of the scratch area.  Decode()
// enforces the 15-byte architectural limit on the result.  Only the first
// X86_INSN_FETCH_LEN bytes are ever imported from the guest/page walker.
//
STATIC UINT8  mInsnPerCpu[SSE42HV_MAX_VCPU + 1][32];

STATIC
UINTN
EmulatorCurrentCpuIndex (
  VOID
  )
{
  UINTN  CpuIndex;
  CpuIndex = VmxGetCurrentCpuIndex ();
  // Reserve a non-vCPU sentinel slot for diagnostic/self-test callers.
  // An unknown APIC ID must never alias the BSP's live decode buffer.
  return (CpuIndex < SSE42HV_MAX_VCPU) ? CpuIndex : SSE42HV_MAX_VCPU;
}

#define mInsn  (mInsnPerCpu[EmulatorCurrentCpuIndex ()])

// ---------------------------------------------------------------------------
// Guest memory access bridge.  This code runs in VMX root, with HOST_CR3
// installed by VmxHost.c.  It never treats a guest linear address as a host
// pointer.  Wolfdale exposes a 36-bit physical-address width.
// ---------------------------------------------------------------------------
typedef struct {
  BOOLEAN Valid;
  UINT8   Vector;
  UINT32  ErrorCode;
  UINT64  Cr2;
} EMULATOR_PENDING_FAULT;

STATIC EMULATOR_PENDING_FAULT mPendingFault[SSE42HV_MAX_VCPU];

//
// Decoder execution mode, per CPU (V32/B1).  One of X86_DECODE_MODE_64/16/32.
//
// The mode is derived from THIS CPU's CS.L/CS.D at every exit that needs a
// decode.  The original code had a single boolean (16-bit vs long-mode), so
// `CS.L=0, D=1` - 32-bit *compatibility* mode, WOW64 and the firmware's
// 32-bit SIPI/S3 phases - fell into the long-mode decoder: its
// `mod=00 rm=101` absolute [disp32] was decoded as RIP-relative and 32-bit
// CRT code using absolute globals computed the wrong address (audit 1.6).
// The +1 sentinel slot matches EmulatorCurrentCpuIndex().
//
STATIC UINT8  mDecodeModePerCpu[SSE42HV_MAX_VCPU + 1];

//
// Backend-supplied guest paging state, per CPU (the +1 sentinel slot matches
// EmulatorCurrentCpuIndex()).  NULL means "no backend registered one": the
// emulator then runs its historical VMCS/live-register path, which is what the
// Intel backend and the KAT harness rely on.  A backend registers a provider;
// the emulator never learns which backend it is.
//
STATIC EMULATOR_PAGING_STATE_PROVIDER  mPagingStateProvider[SSE42HV_MAX_VCPU + 1];
STATIC VOID                           *mPagingStateContext[SSE42HV_MAX_VCPU + 1];

VOID
EmulatorSetPagingStateProvider (
  IN EMULATOR_PAGING_STATE_PROVIDER  Provider,
  IN VOID                           *Context
  )
{
  UINTN  CpuIndex;

  CpuIndex = EmulatorCurrentCpuIndex ();
  //
  // Publish the context before the function pointer: an exit can never observe
  // a non-NULL provider with a stale context on the same CPU (the backend calls
  // this with interrupts/exit delivery quiesced, before VMRUN).
  //
  mPagingStateContext[CpuIndex]  = Context;
  mPagingStateProvider[CpuIndex] = Provider;
}

VOID
EmulatorClearPagingStateProvider (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = EmulatorCurrentCpuIndex ();
  mPagingStateProvider[CpuIndex] = NULL;
  mPagingStateContext[CpuIndex]  = NULL;
}

//
// Backend-supplied segment bases (see EmulatorSetSegmentBaseProvider in
// Emulator.h), per CPU, mirroring the paging-state provider.
//
STATIC EMULATOR_SEGMENT_BASE_PROVIDER  mSegBaseProvider[SSE42HV_MAX_VCPU + 1];
STATIC VOID                           *mSegBaseContext[SSE42HV_MAX_VCPU + 1];

VOID
EmulatorSetSegmentBaseProvider (
  IN EMULATOR_SEGMENT_BASE_PROVIDER  Provider,
  IN VOID                           *Context
  )
{
  UINTN  CpuIndex;

  CpuIndex = EmulatorCurrentCpuIndex ();
  mSegBaseContext[CpuIndex]  = Context;
  mSegBaseProvider[CpuIndex] = Provider;
}

VOID
EmulatorClearSegmentBaseProvider (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = EmulatorCurrentCpuIndex ();
  mSegBaseProvider[CpuIndex] = NULL;
  mSegBaseContext[CpuIndex]  = NULL;
}


//
// Segment bases for the synthetic (KAT) path; only used while VMX is off,
// because then no VMCS is available to read the real ones from.  `Valid`
// records which entries were set explicitly: the 16/32-bit path always
// reads these values (they default to 0), while the long-mode FS/GS path
// keeps interpreting the live MSRs unless a KAT has installed a synthetic
// base, so root-mode behaviour is unchanged when no test is running.
//
STATIC UINT64   mTestSegBase[8];
STATIC UINT32   mTestSegValid;

//
// Synthetic-path (KAT) override for CR0/CR4, used to exercise the XMM
// architectural guards without a live VMCS.  Invalid by default.
//
STATIC BOOLEAN  mTestCtrlValid = FALSE;
STATIC UINT64   mTestCr0 = 0;
STATIC UINT64   mTestCr4 = 0;

VOID
EmulatorSetDecodeMode (
  IN UINT8  Mode
  )
{
  if ((Mode != X86_DECODE_MODE_16) && (Mode != X86_DECODE_MODE_32)) {
    Mode = X86_DECODE_MODE_64;
  }
  mDecodeModePerCpu[EmulatorCurrentCpuIndex ()] = Mode;
}

VOID
EmulatorSetDecodeMode16 (
  IN BOOLEAN  Mode16
  )
{
  EmulatorSetDecodeMode (Mode16 ? X86_DECODE_MODE_16 : X86_DECODE_MODE_64);
}

/**
  The execution mode the current instruction is being decoded/emulated in.

  Set by EmulatorEmulate from the guest's CS (L/D bits) before Decode, so it is
  the architecture's own statement of "is this instruction running in 64-bit
  mode" - which is what decides whether XMM8..XMM15 exist for XSAVE/XRSTOR
  (SDM Vol. 1 13.4.1: those bytes are used only in 64-bit mode; executions
  outside 64-bit mode neither write nor read them).  The x87 pointer format is a
  different question and follows the instruction's REX.W, not this.  V41/C.
**/
UINT8
EmulatorGetDecodeMode (
  VOID
  )
{
  return mDecodeModePerCpu[EmulatorCurrentCpuIndex ()];
}

//
// V41/C diagnostics: the last instruction EmulatorEmulateStream decoded.  The
// XSAVE KATs assert that an XSAVE64/XRSTOR64 encoding really decoded with
// REX.W=1 in 64-bit mode; without that, a "layout" failure would be
// indistinguishable from a decode-form failure in the failure text.
//
STATIC UINT8  mLastDecodeRex;
STATIC UINT8  mLastDecodeMode;

VOID
EmulatorGetLastDecodeInfo (
  OUT UINT8  *Rex,
  OUT UINT8  *Mode
  )
{
  if (Rex != NULL) {
    *Rex = mLastDecodeRex;
  }
  if (Mode != NULL) {
    *Mode = mLastDecodeMode;
  }
}

VOID
EmulatorSetTestSegmentBase (
  IN UINT32  Seg,
  IN UINT64  Base
  )
{
  if ((Seg & 7) < 8) {
    mTestSegBase[Seg & 7] = Base;
    mTestSegValid |= (UINT32)(1u << (Seg & 7));
  }
}

//
// Drop an explicit synthetic base again.  Needed by long-mode FS/GS tests:
// once cleared, the synthetic path goes back to reading the live MSR, which
// is what root-mode emulation must interpret when no test is overriding it.
//
VOID
EmulatorClearTestSegmentBase (
  IN UINT32  Seg
  )
{
  if ((Seg & 7) < 8) {
    mTestSegBase[Seg & 7] = 0;
    mTestSegValid &= ~(UINT32)(1u << (Seg & 7));
  }
}

VOID
EmulatorSetTestControlState (
  IN UINT64  Cr0,
  IN UINT64  Cr4
  )
{
  mTestCr0 = Cr0;
  mTestCr4 = Cr4;
  mTestCtrlValid = TRUE;
}

VOID
EmulatorClearTestControlState (
  VOID
  )
{
  mTestCtrlValid = FALSE;
  mTestCr0 = 0;
  mTestCr4 = 0;
}

//
// Synthetic-path (KAT) override for the privilege level, used to exercise the
// ring-0 check of instructions such as XSETBV without a live VMCS (the KAT
// harness runs with VMX off, where there is no guest CS selector to read).
//
STATIC BOOLEAN  mTestCplValid = FALSE;
STATIC UINT8    mTestCpl = 0;

VOID
EmulatorSetTestCpl (
  IN UINT8  Cpl
  )
{
  mTestCpl = (UINT8)(Cpl & 3);
  mTestCplValid = TRUE;
}

VOID
EmulatorClearTestCpl (
  VOID
  )
{
  mTestCplValid = FALSE;
  mTestCpl = 0;
}

/**
  Current privilege level of the guest, for the instruction-privilege checks the
  emulator must apply itself (the #UD intercept that dispatches here fires at
  every CPL).

  In a live guest this is CS.RPL, the value the processor uses as CPL; a VM86
  task is CPL 3 even though its segment value is not a descriptor, exactly as
  EmulatorGetPagingState treats it for paging checks.  With no VMX operation
  (DXE self-tests, the KAT harness) the calling context *is* ring 0.

  @return 0, 1, 2 or 3.
**/
UINT8
EmulatorGuestCpl (
  VOID
  )
{
  UINTN  Cpu;
  UINTN  Value;

  if (mTestCplValid) {
    return mTestCpl;
  }
  //
  // A registered backend also owns the guest's privilege level: it is part of
  // the same value structure the paging state comes from.  With no provider
  // (the Intel backend, the KAT harness) the historical path below is used
  // unchanged.
  //
  if (mPagingStateProvider[EmulatorCurrentCpuIndex ()] != NULL) {
    GUEST_PAGING_STATE  State;
    if (!EFI_ERROR (mPagingStateProvider[EmulatorCurrentCpuIndex ()] (
                      mPagingStateContext[EmulatorCurrentCpuIndex ()], &State))) {
      return (UINT8)(State.Cpl & 3);
    }
  }
  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU || !gVmxContext[Cpu].VmxOn) {
    return 0;
  }
  if (!EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Value)) && (Value & BIT17) != 0) {
    return 3;                   // VM86: CPL is 3 (RFLAGS.VM)
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CS_SELECTOR, &Value))) {
    //
    // This VMCS implementation always supports the CS selector (the paging
    // walker reads it); if a future one does not, treat the instruction as
    // ring-0 rather than injecting a spurious #GP into a privileged guest.
    //
    return 0;
  }
  return (UINT8)(Value & 3);
}


VOID
EmulatorClearPendingFault (VOID)
{
  UINTN Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu < SSE42HV_MAX_VCPU) ZeroMem (&mPendingFault[Cpu], sizeof (mPendingFault[Cpu]));
}

BOOLEAN
EmulatorGetPendingFault (OUT UINT8 *Vector, OUT UINT32 *ErrorCode, OUT UINT64 *Cr2)
{
  UINTN Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU || !mPendingFault[Cpu].Valid) return FALSE;
  if (Vector != NULL) *Vector = mPendingFault[Cpu].Vector;
  if (ErrorCode != NULL) *ErrorCode = mPendingFault[Cpu].ErrorCode;
  if (Cr2 != NULL) *Cr2 = mPendingFault[Cpu].Cr2;
  return TRUE;
}

//
// Record a #GP for the current CPU.  Used when the emulator cannot resolve an
// operand for a reason that is not a guest page fault - notably a VMREAD of a
// segment base that this VMX implementation does not support.  Substituting a
// base of 0 would silently emulate the instruction against the wrong memory, so
// the decode is abandoned and the guest gets the architectural fault instead.
//
STATIC
VOID
EmulatorSetPendingGp (
  VOID
  )
{
  UINTN Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) return;
  mPendingFault[Cpu].Valid = TRUE;
  mPendingFault[Cpu].Vector = 13;      // #GP
  mPendingFault[Cpu].ErrorCode = 0;
  mPendingFault[Cpu].Cr2 = 0;
}

STATIC
EFI_STATUS
EmulatorGetPagingState (OUT GUEST_PAGING_STATE *State)
{
  UINTN Value;
  UINTN Cpu;
  if (State == NULL) return EFI_INVALID_PARAMETER;
  VMX_BENCH_OP (VmxBenchOpPagingState);
  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) return EFI_DEVICE_ERROR;
  ZeroMem (State, sizeof (*State));
  //
  // The backend that owns the guest state supplies it.  This is the whole
  // interface: the emulator does not know (and must not ask) whether the value
  // came from a VMCS, a VMCB or a synthetic harness.  SVM needs it because in
  // SVM root the live CRs belong to the host, not to the guest.
  //
  if (mPagingStateProvider[EmulatorCurrentCpuIndex ()] != NULL) {
    return mPagingStateProvider[EmulatorCurrentCpuIndex ()] (
             mPagingStateContext[EmulatorCurrentCpuIndex ()], State);
  }
  //
  // v0.25.11: when this CPU is not in VMX operation there is no loaded VMCS
  // to read, and VMREAD would raise #UD (it is only defined while CR4.VMXE=1
  // and VMXON has succeeded).  That happens whenever the emulator interprets
  // an instruction outside a VM exit - the driver's boot self-tests do exactly
  // that.  In root mode the live registers/MSRs *are* the state to interpret.
  //
  if (!gVmxContext[Cpu].VmxOn) {
    State->Cr0  = AsmReadCr0 ();
    State->Cr3  = AsmReadCr3 ();
    State->Cr4  = AsmReadCr4 ();
    State->Efer = AsmReadMsr64 (MSR_IA32_EFER);
    State->Cpl  = 0;                  // DXE runs at ring 0
    State->PhysicalAddressBits = 36;
    return EFI_SUCCESS;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR0, &Value))) return EFI_DEVICE_ERROR;
  State->Cr0 = Value;
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR3, &Value))) return EFI_DEVICE_ERROR;
  State->Cr3 = Value;
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Value))) return EFI_DEVICE_ERROR;
  State->Cr4 = Value;
  // Read guest EFER from the VMCS guest-state field rather than the host
  // MSR.  The MSR is shared with host root mode, so reading the MSR meant
  // a guest that cleared EFER.NXE (via the pass-through WRMSR path) also
  // disabled NX enforcement in VMX root and in this walker - letting the
  // guest turn off host NX.  The VMCS field is per-guest; even though the
  // host still shares the underlying MSR (this design has no EFER-switching
  // control), VMREAD gives the value the CPU will use for guest execution,
  // which is the value the walker must consult.
  if (EFI_ERROR (VmxRead (VMCS_GUEST_IA32_EFER, &Value))) {
    //
    // Field not supported on this VMX implementation (first-gen VT-x has no
    // GUEST_IA32_EFER): use the software shadow, never the host MSR.  In VMX
    // root the MSR holds the *host* EFER, which has LMA=1, while a VM86 thunk
    // runs with GuestEfer=0 and 32-bit PAE - so the walker took the PAE PDPT
    // for a PML4 and every read failed.  That is what made the POPF and
    // segment-pop stack reads fail and their #GPs get silently skipped.
    // VmxSetGuestEfer keeps this shadow in step with the guest, and
    // GetGuestBytes (VmxExit.c) has carried this same fix all along.
    //
    State->Efer = gVmxContext[Cpu].GuestEfer;
  } else {
    State->Efer = (UINT64)Value;
  }
  if (EFI_ERROR (VmxRead (VMCS_GUEST_CS_SELECTOR, &Value))) return EFI_DEVICE_ERROR;
  State->Cpl = (UINT8)(Value & 3);
  //
  // VM86 is CPL 3 even though the CS selector's RPL does not say so: a VM86
  // selector is a segment value, not a descriptor, and the pagination checks
  // the CPU actually applies are the CPL-3 (user) ones.  Mirror GetGuestBytes
  // so the two walkers agree on the privilege level of a VM86 access.
  //
  if (!EFI_ERROR (VmxRead (VMCS_GUEST_RFLAGS, &Value)) && (Value & BIT17) != 0) {
    State->Cpl = 3;
  }
  State->PhysicalAddressBits = 36;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EmulatorTransferGuestMemory (UINT64 Address, VOID *Buffer, UINTN Length, BOOLEAN Write, BOOLEAN Execute)
{
  GUEST_PAGING_STATE State;
  UINT32 PfError = 0;
  UINT64 FaultAddress = Address;
  UINTN Cpu = VmxGetCurrentCpuIndex ();
  EFI_STATUS Status;
  if (Buffer == NULL || Length == 0 || Cpu >= SSE42HV_MAX_VCPU) return EFI_INVALID_PARAMETER;
  VMX_BENCH_OP (Execute ? VmxBenchOpFetch : VmxBenchOpData);
  VMX_BENCH_START (Execute ? VmxBenchSlotEmuXferFetch : VmxBenchSlotEmuXferData);
  Status = EmulatorGetPagingState (&State);
  if (EFI_ERROR (Status)) {
    VMX_BENCH_STOP (Execute ? VmxBenchSlotEmuXferFetch : VmxBenchSlotEmuXferData);
    return Status;
  }
  if (Write) {
    Status = GuestMemoryWriteLinearEx (&State, Address, Buffer, Length,
              VmxHostReadGuestPhysical, VmxHostWriteGuestPhysical,
              VmxHostAtomicOrGuestPhysical64, NULL, &PfError, &FaultAddress);
  } else if (Execute) {
    Status = GuestMemoryFetchLinearEx (&State, Address, Buffer, Length,
              VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64,
              NULL, &PfError, &FaultAddress);
  } else {
    Status = GuestMemoryReadLinearEx (&State, Address, Buffer, Length,
              VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64,
              NULL, &PfError, &FaultAddress);
  }
  if (Status == EFI_NO_MAPPING) {
    mPendingFault[Cpu].Valid = TRUE;
    mPendingFault[Cpu].Vector = 14;
    mPendingFault[Cpu].ErrorCode = PfError;
    mPendingFault[Cpu].Cr2 = FaultAddress;
  } else if (Status == EFI_INVALID_PARAMETER) {
    mPendingFault[Cpu].Valid = TRUE;
    mPendingFault[Cpu].Vector = 13;
    mPendingFault[Cpu].ErrorCode = 0;
    mPendingFault[Cpu].Cr2 = 0;
  }
  VMX_BENCH_STOP (Execute ? VmxBenchSlotEmuXferFetch : VmxBenchSlotEmuXferData);
  return Status;
}

EFI_STATUS
EmulatorReadGuestMemory (UINT64 Address, VOID *Buffer, UINTN Length)
{ return EmulatorTransferGuestMemory (Address, Buffer, Length, FALSE, FALSE); }

EFI_STATUS
EmulatorWriteGuestMemory (UINT64 Address, CONST VOID *Buffer, UINTN Length)
{ return EmulatorTransferGuestMemory (Address, (VOID *)Buffer, Length, TRUE, FALSE); }

//
// Read the translation context of a fetch from the VMCS: the guest CR3 and CR4
// the walker will use, and the privilege the fetch runs at (CS.RPL, or CPL 3
// while RFLAGS.VM is set - the same rule EmulatorGetPagingState applies).
//
// This is the fetch cache's key, so it is read on every fetch: one VMREAD per
// component is still an order of magnitude cheaper than the page walk it
// replaces (measured: 4 VMREADs + a physical copy vs 30.5 us for the walk).
//
STATIC
BOOLEAN
EmulatorFetchCacheKey (
  OUT UINT64 *Cr3,
  OUT UINT64 *Cr4,
  OUT UINT8  *Cpl
  )
{
  UINT64  Value;

  if (VmxRead (VMCS_GUEST_CR3, &Value) != EFI_SUCCESS) {
    return FALSE;
  }
  *Cr3 = Value;
  if (VmxRead (VMCS_GUEST_CR4, &Value) != EFI_SUCCESS) {
    return FALSE;
  }
  *Cr4 = Value;
  if (VmxRead (VMCS_GUEST_CS_SELECTOR, &Value) != EFI_SUCCESS) {
    return FALSE;
  }
  *Cpl = (UINT8)(Value & 3);
  if (*Cpl != 3) {
    // VM86 is CPL 3 whatever the selector value says.
    if (VmxRead (VMCS_GUEST_RFLAGS, &Value) == EFI_SUCCESS &&
        (Value & BIT17) != 0) {
      *Cpl = 3;
    }
  }
  return TRUE;
}

/**
  Fetch guest instruction bytes through the software page walker, with the
  instruction-fetch translation cache in front of the walk (see FetchCache.h).

  Semantics are identical to the previous implementation (which called
  GuestMemoryFetchLinearEx): the same walker does the same permission, NX,
  reserved-bit and A/D work, and a fault produces the same pending-fault record
  with the same CR2.  The only difference is that a translation this CPU has
  already validated for this context is reused instead of re-walked.

  The cache verdict is one of the architectural TLB invalidation events this
  driver intercepts (CR0/CR3/CR4 writes, INVLPG, EFER WRMSR); when the part
  refuses INVLPG exiting the cache is disabled at VMCS setup and every fetch
  takes the walk.
**/
EFI_STATUS
EmulatorFetchGuestInstruction (
  UINT64 Address,
  VOID   *Buffer,
  UINTN  Length
  )
{
  GUEST_PAGING_STATE  State;
  UINT64              Cr3;
  UINT64              Cr4;
  UINT64              Phys;
  UINT64              Current;
  UINTN               Cpu;
  UINTN               Chunk;
  UINTN               Remaining;
  UINT8               Cpl;
  UINT8               *Out;
  UINT32              PfError;
  EFI_STATUS          Status;
  BOOLEAN             CacheAttempt;

  if ((Buffer == NULL) || (Length == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((UINT64)(Length - 1) > ~(UINT64)0 - Address) {
    return EFI_INVALID_PARAMETER;
  }
  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }

  VMX_BENCH_OP (VmxBenchOpFetch);
  VMX_BENCH_START (VmxBenchSlotEmuXferFetch);

  CacheAttempt = (BOOLEAN)(VmxFetchCacheUsable () &&
                           gVmxContext[Cpu].VmxOn &&
                           !VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FETCH));

  Out         = (UINT8 *)Buffer;
  Remaining   = Length;
  Current     = Address;
  Status      = EFI_SUCCESS;
  PfError     = 0;

  if (CacheAttempt && EmulatorFetchCacheKey (&Cr3, &Cr4, &Cpl)) {
    UINT64  CachedPhys;

    while (Remaining != 0) {
      if (!VmxFetchCacheLookup (Cpu, Cr3, Cr4, Cpl, Current, &CachedPhys)) {
        break;                       // miss: finish on the walk below
      }
      Chunk = (UINTN)(0x1000 - (Current & 0xFFF));
      if (Chunk > Remaining) {
        Chunk = Remaining;
      }
      Status = VmxHostReadGuestPhysical (NULL, CachedPhys, Out, Chunk);
      if (EFI_ERROR (Status)) {
        //
        // The translation was validated but the physical read failed (a page
        // outside guest RAM, or a memory-map change).  Drop the entry rather
        // than trusting it next time; the walk would fail the same way.
        //
        VmxFetchCacheFlushCpu (Cpu);
        VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
        return Status;
      }
      Out       += Chunk;
      Remaining -= Chunk;
      Current   += Chunk;
    }
    if (Remaining == 0) {
      VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
      return EFI_SUCCESS;
    }
  }

  //
  // Walk path.  Everything up to the first page is re-read from the original
  // address: a partial cache hit in the middle of a multi-page fetch is rare
  // and re-copying is cheaper than tracking a resume point.
  //
  Status = EmulatorGetPagingState (&State);
  if (EFI_ERROR (Status)) {
    VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
    return Status;
  }

  Out       = (UINT8 *)Buffer;
  Remaining = Length;
  Current   = Address;
  while (Remaining != 0) {
    Status = GuestMemoryWalk4Level (&State, Current, GuestMemExecute,
               VmxHostReadGuestPhysical, VmxHostAtomicOrGuestPhysical64,
               NULL, &Phys, &PfError);
    if (EFI_ERROR (Status)) {
      if (Status == EFI_NO_MAPPING) {
        mPendingFault[Cpu].Valid     = TRUE;
        mPendingFault[Cpu].Vector    = 14;
        mPendingFault[Cpu].ErrorCode = PfError;
        mPendingFault[Cpu].Cr2       = Current;
      } else if (Status == EFI_INVALID_PARAMETER) {
        mPendingFault[Cpu].Valid     = TRUE;
        mPendingFault[Cpu].Vector    = 13;
        mPendingFault[Cpu].ErrorCode = 0;
        mPendingFault[Cpu].Cr2       = 0;
      }
      VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
      return Status;
    }

    Chunk = (UINTN)(0x1000 - (Current & 0xFFF));
    if (Chunk > Remaining) {
      Chunk = Remaining;
    }
    Status = VmxHostReadGuestPhysical (NULL, Phys, Out, Chunk);
    if (EFI_ERROR (Status)) {
      VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
      return Status;
    }
    //
    // The walk succeeded for this page, so the translation is valid for this
    // context until an invalidation event: fill the cache.  State.Cpl is what
    // the walker actually validated the permission against.
    //
    if (VmxFetchCacheUsable () && gVmxContext[Cpu].VmxOn &&
        !VMX_BENCH_SKIPPED (VMX_BENCH_SKIP_FETCH)) {
      VmxFetchCacheFill (Cpu, State.Cr3, State.Cr4, State.Cpl, Current, Phys);
    }
    Out       += Chunk;
    Remaining -= Chunk;
    Current   += Chunk;
  }

  VMX_BENCH_STOP (VmxBenchSlotEmuXferFetch);
  return EFI_SUCCESS;
}


// ===========================================================================
// Register accessors.
//
// The X86_GPR enum order is RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
// R8..R15 (the standard ModR/M encoding order).  The GUEST_CPU_STATE
// struct, however, stores them in the order R15..R8, RDI..RAX that
// matches the spill order in VmxExitAsm.S.  We bridge the two with an
// explicit byte-offset table so neither side has to be re-ordered.
//
// Note: REG_RSP maps to the OrigRsp slot - that is *correct*, because
// at VM-exit the CPU replaces the host RSP, so the only copy of the
// guest's RSP we have is the one we VMREAD into OrigRsp.
// ===========================================================================
STATIC CONST UINTN  mGprOffset[16] = {
  /* REG_RAX */  offsetof (GUEST_CPU_STATE, Rax),
  /* REG_RCX */  offsetof (GUEST_CPU_STATE, Rcx),
  /* REG_RDX */  offsetof (GUEST_CPU_STATE, Rdx),
  /* REG_RBX */  offsetof (GUEST_CPU_STATE, Rbx),
  /* REG_RSP */  offsetof (GUEST_CPU_STATE, OrigRsp),
  /* REG_RBP */  offsetof (GUEST_CPU_STATE, Rbp),
  /* REG_RSI */  offsetof (GUEST_CPU_STATE, Rsi),
  /* REG_RDI */  offsetof (GUEST_CPU_STATE, Rdi),
  /* REG_R8  */  offsetof (GUEST_CPU_STATE, R8),
  /* REG_R9  */  offsetof (GUEST_CPU_STATE, R9),
  /* REG_R10 */  offsetof (GUEST_CPU_STATE, R10),
  /* REG_R11 */  offsetof (GUEST_CPU_STATE, R11),
  /* REG_R12 */  offsetof (GUEST_CPU_STATE, R12),
  /* REG_R13 */  offsetof (GUEST_CPU_STATE, R13),
  /* REG_R14 */  offsetof (GUEST_CPU_STATE, R14),
  /* REG_R15 */  offsetof (GUEST_CPU_STATE, R15),
};

#define GPR_PTR(Reg)  ((UINT64 *)((UINT8 *)gGuestCurrent + mGprOffset[(Reg)]))

UINT64
X86GetGpr64 (
  X86_GPR  Reg
  )
{
  if ((UINTN)Reg >= 16) {
    return 0;
  }
  return *GPR_PTR (Reg);
}

UINT32
X86GetGpr32 (
  X86_GPR  Reg
  )
{
  return (UINT32)X86GetGpr64 (Reg);
}

UINT16
X86GetGpr16 (
  X86_GPR  Reg
  )
{
  return (UINT16)X86GetGpr64 (Reg);
}

UINT8
X86GetGpr8 (
  X86_GPR  Reg,
  BOOLEAN  IsHighByte
  )
{
  if (IsHighByte) {
    //
    // AH/CH/DH/BH are the high bytes of RAX/RCX/RDX/RBX.  Their encoding
    // is the same low 3 bits but with the 4-bit register code set to
    // {4,5,6,7}, which we already see because the caller has translated
    // the REX-less encoding.  We map {4,5,6,7} -> {0,1,2,3} high-byte.
    //
    switch (Reg) {
      case REG_RSP: return (UINT8)(X86GetGpr64 (REG_RAX) >> 8);
      case REG_RBP: return (UINT8)(X86GetGpr64 (REG_RCX) >> 8);
      case REG_RSI: return (UINT8)(X86GetGpr64 (REG_RDX) >> 8);
      case REG_RDI: return (UINT8)(X86GetGpr64 (REG_RBX) >> 8);
      default:      return (UINT8) X86GetGpr64 (Reg);    // not high-byte
    }
  }
  return (UINT8)X86GetGpr64 (Reg);
}

VOID
X86SetGpr64 (
  X86_GPR  Reg,
  UINT64   Value
  )
{
  if ((UINTN)Reg < 16) {
    *GPR_PTR (Reg) = Value;
  }
}

VOID
X86SetGpr32 (
  X86_GPR  Reg,
  UINT32   Value
  )
{
  //
  // 32-bit writes zero the upper 32 bits of the 64-bit register (SDM
  // Vol. 1 -3.4.1.1).
  //
  if ((UINTN)Reg < 16) {
    *GPR_PTR (Reg) = (UINT64)Value;     // zero-extends by C semantics
  }
}

VOID
X86SetGpr16 (
  X86_GPR  Reg,
  UINT16   Value
  )
{
  UINT64  *Slot;

  //
  // 16-bit writes preserve the upper 48 bits of the 64-bit register
  // (SDM Vol. 1 -3.4.1.1: "operand-size 16 does not zero-extend the
  // result").  We read-modify-write only the low 16 bits.
  //
  if ((UINTN)Reg < 16) {
    Slot = GPR_PTR (Reg);
    *Slot = (*Slot & 0xFFFFFFFFFFFF0000ull) | (UINT64)Value;
  }
}

VOID
X86SetGpr8 (
  X86_GPR  Reg,
  BOOLEAN  IsHighByte,
  UINT8    Value
  )
{
  UINT64  *Slot;
  UINT64  Mask = 0xFFFFFFFFFFFFFF00ull;
  //
  // v53 (audit F-23): a high-byte write replaces AH/CH/DH/BH - bits 15:8 - and
  // must leave the LOW byte alone.  The old code reused the low-byte mask
  // (which clears bits 7:0) and OR-ed the value into bits 15:8 without clearing
  // the previous high byte, so any call with IsHighByte=TRUE combined old and
  // new bits.  Dormant in the shipped build (no call sites), but wrong.
  //
  UINT64  HighMask = 0xFFFFFFFFFFFF00FFull;

  if (IsHighByte) {
    switch (Reg) {
      case REG_RSP:
        Slot = GPR_PTR (REG_RAX);
        *Slot = (*Slot & HighMask) | ((UINT64)Value << 8);
        return;
      case REG_RBP:
        Slot = GPR_PTR (REG_RCX);
        *Slot = (*Slot & HighMask) | ((UINT64)Value << 8);
        return;
      case REG_RSI:
        Slot = GPR_PTR (REG_RDX);
        *Slot = (*Slot & HighMask) | ((UINT64)Value << 8);
        return;
      case REG_RDI:
        Slot = GPR_PTR (REG_RBX);
        *Slot = (*Slot & HighMask) | ((UINT64)Value << 8);
        return;
      default:
        break;
    }
  }
  if ((UINTN)Reg < 16) {
    Slot = GPR_PTR (Reg);
    *Slot = (*Slot & Mask) | (UINT64)Value;
  }
}

VOID
X86GetXmm (
  UINT8  Index,
  UINT8  *Out16
  )
{
  if (Index >= XMM_COUNT) {
    ZeroMem (Out16, 16);
    return;
  }
  CopyMem (Out16, gGuestCurrent->Xmm[Index], 16);
}

VOID
X86SetXmm (
  UINT8        Index,
  CONST UINT8  *In16
  )
{
  if (Index >= XMM_COUNT) {
    return;
  }
  CopyMem (gGuestCurrent->Xmm[Index], In16, 16);
}

// ===========================================================================
// x86-64 instruction decoder for the SSE4.2 subset.
// ===========================================================================

//
// Compute the effective guest linear address of a memory operand.
// The returned value is a guest linear address; handlers must access guest
// memory through the walker-based helpers (GUEST_MEM_READ / EmulatorReadGuestMemory),
// never as a host pointer, so arbitrary guest page tables are safe.
//
// Segment overrides: in 64-bit long mode only FS (0x64) and GS (0x65)
// have non-zero segment bases - CS/DS/ES/SS bases are forced to 0 by
// the architecture.  FS_BASE / GS_BASE are MSRs the OS (Windows
// kernel) programs to point at its per-CPU control block (KPCR /
// KPRCB).  If a segment override is present we add the corresponding
// base here; without this, a `popcnt gs:0x...` or `crc32 gs:...`
// issued by the Windows kernel would dereference the raw offset
// against DS-equivalent identity memory - a silent corruption that
// returns the wrong value and (worse) may hit an unmapped page.
//
// Address-size override (0x67): in long mode it truncates the
// effective offset to 32 bits.  FS/GS base addition occurs afterward.
//
//
// Segment base for a memory operand in a 16-bit context.  The default segment
// is SS when the effective address is BP-based (SDM Vol. 1, 3.7.4.1) and DS
// otherwise; an explicit override wins.  In long mode every base except
// FS/GS is zero, which is why the long-mode path below only special-cases
// those two - here the bases are real (VM86: selector << 4).
//
STATIC
BOOLEAN
SegBaseForMemOperand16 (
  IN  X86_DECODED_INSN  *In,
  IN  BOOLEAN            BaseIsBp,
  OUT UINT64            *SegBase
  )
{
  X86_SEGMENT_OVERRIDE  Seg = In->Legacy.Segment;
  UINTN                 Cpu = VmxGetCurrentCpuIndex ();
  UINTN                 Base = 0;
  EFI_STATUS            Status = EFI_SUCCESS;

  if (Seg == X86_SEG_DEFAULT) {
    Seg = BaseIsBp ? X86_SEG_SS : X86_SEG_DS;
  }
  if ((Cpu < SSE42HV_MAX_VCPU) && gVmxContext[Cpu].VmxOn) {
    switch (Seg) {
      case X86_SEG_ES: Status = VmxRead (VMCS_GUEST_ES_BASE, &Base); break;
      case X86_SEG_CS: Status = VmxRead (VMCS_GUEST_CS_BASE, &Base); break;
      case X86_SEG_SS: Status = VmxRead (VMCS_GUEST_SS_BASE, &Base); break;
      case X86_SEG_DS: Status = VmxRead (VMCS_GUEST_DS_BASE, &Base); break;
      case X86_SEG_FS: Status = VmxRead (VMCS_GUEST_FS_BASE, &Base); break;
      case X86_SEG_GS: Status = VmxRead (VMCS_GUEST_GS_BASE, &Base); break;
      default: break;
    }
    if (EFI_ERROR (Status)) {
      //
      // A base that cannot be read is NOT base 0: silently substituting zero
      // would emulate the instruction against guest memory it never addressed
      // (a wrong read is silent corruption, a wrong write is worse).  The
      // long-mode path below treats the same VMREAD failure as fatal, so do
      // the same here - abandon the decode and let the dispatcher deliver the
      // pending #GP.
      //
      EmulatorSetPendingGp ();
      return FALSE;
    }
  } else {
    Base = (UINTN)mTestSegBase[(UINT32)Seg & 7];
  }
  *SegBase = (UINT64)Base;
  return TRUE;
}

//
// 16-bit effective address: [bx+si] [bx+di] [bp+si] [bp+di] [si] [di]
// [bp] [bx], with a 16-bit absolute address for mod=0/rm=6.  The offset
// wraps at 64 KiB before the segment base is added.
//
STATIC
BOOLEAN
DecodeMemOperand16 (
  IN  X86_DECODED_INSN  *In,
  OUT UINT64            *Addr
  )
{
  UINT32   Off;
  UINT64   SegBase;
  BOOLEAN  BaseIsBp = FALSE;
  UINT32   Bx = (UINT32)(X86GetGpr64 (REG_RBX) & 0xFFFF);
  UINT32   Bp = (UINT32)(X86GetGpr64 (REG_RBP) & 0xFFFF);
  UINT32   Si = (UINT32)(X86GetGpr64 (REG_RSI) & 0xFFFF);
  UINT32   Di = (UINT32)(X86GetGpr64 (REG_RDI) & 0xFFFF);

  switch (In->Rm & 7) {
    case 0:  Off = Bx + Si; break;
    case 1:  Off = Bx + Di; break;
    case 2:  Off = Bp + Si; BaseIsBp = TRUE; break;
    case 3:  Off = Bp + Di; BaseIsBp = TRUE; break;
    case 4:  Off = Si; break;
    case 5:  Off = Di; break;
    case 6:
      if (In->Mod == 0) {
        Off = 0;                        // disp16 absolute
      } else {
        Off = Bp;
        BaseIsBp = TRUE;
      }
      break;
    default: Off = Bx; break;
  }
  Off = (UINT32)((Off + (UINT32)In->Disp) & 0xFFFF);
  if (!SegBaseForMemOperand16 (In, BaseIsBp, &SegBase)) {
    return FALSE;
  }
  *Addr = (UINT64)Off + SegBase;
  return TRUE;
}

/**
  Effective guest linear address of a memory operand decoded in 32-bit mode
  (IA-32e compatibility mode or 32-bit protected mode) - V32/B1.

  This is the mode the old two-way decoder got wrong: it routed CS.L=0, D=1
  into the long-mode path, where mod=00 rm=101 is RIP-relative, so a 32-bit
  `popcnt eax, [0x12345678]` (or any emulated SSE4.x form with an absolute
  global) read from the wrong address.  In 32-bit mode that form is a plain
  [disp32], every base/index register contributes only its low 32 bits, the
  sum wraps at 2^32, and the DS/SS base is real (non-zero in legacy flat or
  segmented 32-bit code), so it is read from the VMCS like the 16-bit path.

  @param[in]  In       decoded instruction (Mod != 3, Addr16 == FALSE)
  @param[out] AddrOut  guest linear address, segment base included

  @retval TRUE   address resolved; FALSE means a segment base could not be
                 read and a pending #GP has been recorded.
**/
STATIC
BOOLEAN
DecodeMemOperand32 (
  IN  X86_DECODED_INSN  *In,
  OUT UINT64            *AddrOut
  )
{
  UINT64   Addr;
  UINT64   SegBase = 0;
  UINT8    RawRm = (UINT8)(In->ModRm & 7);
  BOOLEAN  BaseIsBp = FALSE;

  if (In->HasSib) {
    UINT64  Base;
    UINT64  IndexVal;

    //
    // SIB.base == 101b with mod == 00 is "no base, disp32" (there is no
    // 32-bit-mode special case that turns it into EBP: EBP requires a
    // displacement).
    //
    if (((In->Base & 7) == 5) && (In->Mod == 0)) {
      Base     = 0;
      BaseIsBp = FALSE;
    } else {
      Base     = X86GetGpr64 ((X86_GPR)(In->Base & 0xF)) & 0xFFFFFFFFULL;
      BaseIsBp = (BOOLEAN)(((In->Base & 7) == 5) || ((In->Base & 7) == 4));
    }
    //
    // Index 100b is "no index" in 32-bit mode; there is no REX.X.
    //
    IndexVal = ((In->Index & 7) == 4)
                 ? 0
                 : (X86GetGpr64 ((X86_GPR)(In->Index & 0xF)) & 0xFFFFFFFFULL);
    Addr = (Base + (IndexVal << In->Scale) + (UINT64)In->Disp) & 0xFFFFFFFFULL;
  } else if ((In->Mod == 0) && (RawRm == 5)) {
    //
    // [disp32] - absolute in 32-bit mode.  NOT RIP-relative.
    //
    Addr     = (UINT64)In->Disp & 0xFFFFFFFFULL;
    BaseIsBp = FALSE;
  } else {
    Addr = ((X86GetGpr64 ((X86_GPR)(In->Rm & 0xF)) & 0xFFFFFFFFULL) +
            (UINT64)In->Disp) & 0xFFFFFFFFULL;
    BaseIsBp = (BOOLEAN)(((In->Rm & 7) == 5) || ((In->Rm & 7) == 4));
  }

  //
  // Default segment: SS for an ESP/EBP-based operand, DS otherwise; an
  // explicit override wins.  Unlike long mode these bases are real, so the
  // same VMCS-reading helper the 16-bit path uses is correct here.
  //
  if (!SegBaseForMemOperand16 (In, BaseIsBp, &SegBase)) {
    return FALSE;
  }
  *AddrOut = Addr + SegBase;
  return TRUE;
}

STATIC
BOOLEAN
DecodeMemOperand (
  IN  X86_DECODED_INSN  *In,
  OUT UINT64            *AddrOut
  )
{
  UINT64  Base;

  if (In->Addr16) {
    return DecodeMemOperand16 (In, AddrOut);
  }
  if (In->Addr32) {
    return DecodeMemOperand32 (In, AddrOut);
  }

  UINT64  IndexVal;
  UINT64  Addr;
  UINT8   RawRm;

  //
  // Addressing decisions must use the RAW 3-bit ModR/M.rm field.  REX.B
  // extends the register number, not the encoding: rm == 100b means "SIB
  // follows" and rm == 101b with mod == 00 means RIP-relative regardless
  // of REX.B (r12/r13 are selected by the SIB base/ModR/M byte, but the
  // 101b escape still applies).
  //
  RawRm = (UINT8)(In->ModRm & 7);

  if (In->HasSib) {
    //
    // SIB.base == 101b with mod == 00 encodes "no base, disp32" - REX.B
    // does not make it r13, because a base register always requires a
    // displacement.  The disp32 is already in In->Disp, so the base
    // contributes zero here; previously it contributed Disp as well,
    // which added the displacement twice.
    //
    Base = (((In->Base & 7) == 5) && (In->Mod == 0))
             ? 0
             : X86GetGpr64 ((X86_GPR)(In->Base & 0xF));
    IndexVal = (In->Index == 4)
                 ? 0                // RSP-as-index means no index
                 : X86GetGpr64 ((X86_GPR)(In->Index & 0xF));
    Addr = Base + (IndexVal << In->Scale) + (UINT64)In->Disp;
  } else if ((In->Mod == 0) && (RawRm == 5)) {
    //
    // RIP-relative: the base is the address of the NEXT instruction, so
    // this needs In->Length.  Decode() therefore resolves the effective
    // address only after it has consumed the whole instruction (including
    // any immediate that follows the ModR/M operand).
    //
    Addr = (UINT64)gGuestCurrent->OrigRip + (UINT64)In->Length + (UINT64)In->Disp;
  } else {
    //
    // In->Rm already carries REX.B, so this covers [rsp]/[rbp] as well as
    // [r12]/[r13]; the raw rm == 4 (SIB) and mod == 00/rm == 5
    // (RIP-relative) cases were handled above.
    //
    Addr = X86GetGpr64 ((X86_GPR)(In->Rm & 0xF)) + (UINT64)In->Disp;
  }

  //
  // Address-size override zero-extends the effective OFFSET in long mode.
  // Apply it before the FS/GS segment base is added.
  if (In->Legacy.HasAddrSize67) {
    Addr &= 0xFFFFFFFFULL;
  }

  // Apply the segment override (long-mode: only FS/GS have a base).
  // Default (no override) is DS for most operands, SS for [rbp]/[rsp]
  // - but both of those bases are 0 in long mode, so the no-override
  // case needs no adjustment.  We add the MSR-backed base only for
  // FS (0x64) and GS (0x65).
  //
  switch (In->Legacy.Segment) {
    case X86_SEG_FS: {
      UINTN  GuestBase;
      UINTN  CpuFs = VmxGetCurrentCpuIndex ();
      if ((CpuFs < SSE42HV_MAX_VCPU) && !gVmxContext[CpuFs].VmxOn) {
        if (mSegBaseProvider[EmulatorCurrentCpuIndex ()] != NULL) {
          UINT64  SegBase;
          if (EFI_ERROR (mSegBaseProvider[EmulatorCurrentCpuIndex ()] (
                           mSegBaseContext[EmulatorCurrentCpuIndex ()],
                           X86_SEG_FS, &SegBase))) {
            EmulatorSetPendingGp ();
            return FALSE;
          }
          GuestBase = (UINTN)SegBase;
        } else if ((mTestSegValid & (1u << X86_SEG_FS)) != 0) {
          GuestBase = (UINTN)mTestSegBase[X86_SEG_FS];
        } else {
          GuestBase = (UINTN)AsmReadMsr64 (MSR_IA32_FS_BASE);
        }
      } else if (EFI_ERROR (VmxRead (VMCS_GUEST_FS_BASE, &GuestBase))) {
        EmulatorSetPendingGp ();
        return FALSE;
      }
      Addr += GuestBase;
      break;
    }
    case X86_SEG_GS: {
      UINTN  GuestBase;
      UINTN  CpuGs = VmxGetCurrentCpuIndex ();
      if ((CpuGs < SSE42HV_MAX_VCPU) && !gVmxContext[CpuGs].VmxOn) {
        if (mSegBaseProvider[EmulatorCurrentCpuIndex ()] != NULL) {
          UINT64  SegBase;
          if (EFI_ERROR (mSegBaseProvider[EmulatorCurrentCpuIndex ()] (
                           mSegBaseContext[EmulatorCurrentCpuIndex ()],
                           X86_SEG_GS, &SegBase))) {
            EmulatorSetPendingGp ();
            return FALSE;
          }
          GuestBase = (UINTN)SegBase;
        } else if ((mTestSegValid & (1u << X86_SEG_GS)) != 0) {
          GuestBase = (UINTN)mTestSegBase[X86_SEG_GS];
        } else {
          GuestBase = (UINTN)AsmReadMsr64 (MSR_IA32_GS_BASE);
        }
      } else if (EFI_ERROR (VmxRead (VMCS_GUEST_GS_BASE, &GuestBase))) {
        EmulatorSetPendingGp ();
        return FALSE;
      }
      Addr += GuestBase;
      break;
    }
    default:
      //
      // ES/CS/SS/DS: bases are 0 in long mode - no adjustment.
      //
      break;
  }

  //
  *AddrOut = Addr;
  return TRUE;
}

//
// Decode one instruction from mInsn.  Returns EFI_SUCCESS on a parseable
// instruction (does not check that it is one we emulate), EFI_UNSUPPORTED on
// an unrecognised prefix sequence, or EFI_DEVICE_ERROR when the effective
// address cannot be resolved (a segment base VMREAD failed; the pending #GP
// is already recorded and the caller must not emulate the instruction).
//
STATIC
EFI_STATUS
Decode (
  X86_DECODED_INSN  *Out
  )
{
  UINT8   *p;
  UINT8   Rex;
  UINT8   Map;
  UINT8   Opcode;
  UINT8   ModRm;
  UINT8   Sib;
  UINT8   Mode;

  VMX_BENCH_OP (VmxBenchOpDecode);
  ZeroMem (Out, sizeof (*Out));
  p = mInsn;
  Rex = 0;
  Mode = mDecodeModePerCpu[EmulatorCurrentCpuIndex ()];

  //
  // Legacy prefixes and REX, scanned together in architectural order.
  // x86-64 permits any number of legacy prefixes and any number of REX
  // prefixes as long as the whole instruction fits in 15 bytes.  The rules
  // (SDM Vol. 2A 2.3.1 / 2.3.2, "REX prefix"):
  //
  //   * the REX prefix must immediately precede the opcode (or the 0F escape
  //     byte); a legacy prefix after a REX makes that REX ineffective;
  //   * with repeated REX prefixes, only the LAST one is effective.
  //
  // The old code consumed exactly one REX after the legacy loop, so
  // `F3 40 40 0F B8 C0` (a legal repeated-REX POPCNT) treated the second 0x40
  // as the opcode and misdecoded (V41/I).  The loop bound is the architectural
  // 15-byte limit: at most 14 prefix bytes, leaving one byte for the opcode.
  //
  // The SDM says only one segment override takes effect; if multiple are
  // present, the last one wins - so we simply overwrite Legacy.Segment each
  // time one is seen.
  //
  for (UINTN i = 0; i < X86_MAX_INSN_LEN - 1; i++) {
    switch (*p) {
      case 0x66: Out->Legacy.Has66 = TRUE; Rex = 0; p++; continue;
      case 0xF2: Out->Legacy.HasF2 = TRUE; Rex = 0; p++; continue;
      case 0xF3: Out->Legacy.HasF3 = TRUE; Rex = 0; p++; continue;
      case 0x67: Out->Legacy.HasAddrSize67 = TRUE; Rex = 0; p++; continue;
      case 0x26: Out->Legacy.Segment = X86_SEG_ES; Rex = 0; p++; continue;
      case 0x2E: Out->Legacy.Segment = X86_SEG_CS; Rex = 0; p++; continue;
      case 0x36: Out->Legacy.Segment = X86_SEG_SS; Rex = 0; p++; continue;
      case 0x3E: Out->Legacy.Segment = X86_SEG_DS; Rex = 0; p++; continue;
      case 0x64: Out->Legacy.Segment = X86_SEG_FS; Rex = 0; p++; continue;
      case 0x65: Out->Legacy.Segment = X86_SEG_GS; Rex = 0; p++; continue;
      default:
        //
        // REX prefixes (0x40..0x4F) exist only in 64-bit mode; in 32-bit and
        // 16-bit mode those bytes are INC/DEC r16/r32 opcodes and must reach
        // the opcode path (V32/B1).
        //
        if ((Mode == X86_DECODE_MODE_64) &&
            ((*p & REX_PREFIX_MASK) == REX_PREFIX_BASE)) {
          Rex = *p;       // last REX wins; a later legacy prefix clears it
          p++;
          continue;
        }
        break;
    }
    break;
  }
  Out->Rex = Rex;

  //
  // Opcode map.
  //
  Map = 1;
  if (*p == 0x0F) {
    p++;
    if (*p == 0x38) { Map = 3; p++; }
    else if (*p == 0x3A) { Map = 4; p++; }
    else { Map = 2; }
  }
  Opcode = *p++;
  Out->Map = Map;
  Out->Opcode = Opcode;

  //
  // Resolve operand/address size for this execution mode (V32/B1).  Long mode:
  // defaults are 32-bit operands and 64-bit addresses, 66/67 drop to 16/32.
  // 16-bit: defaults are 16 and 66/67 *raise* them to 32.  32-bit
  // (compatibility) mode: defaults are 32/32, 66 -> 16-bit operand, 67 ->
  // 16-bit addressing; mod=00 rm=101 is absolute, not RIP-relative (handled in
  // DecodeMemOperand).  REX.W is long-mode only and always means 64-bit.
  //
  {
    Out->Mode16 = (BOOLEAN)(Mode == X86_DECODE_MODE_16);
    Out->Mode32 = (BOOLEAN)(Mode == X86_DECODE_MODE_32);
    //
    // V41/G: address size is an architectural decision independent of the
    // execution mode.  In 16-bit mode 67 raises the address size to 32; in
    // 32-bit mode 67 lowers it to 16; in 64-bit mode 67 gives 32-bit
    // addressing.  The old test only knew "16-bit addressing" and routed a
    // 16-bit CS with a 67 override into the LONG-MODE path, where
    // mod=00 rm=101 is RIP-relative and DS/SS bases are assumed zero - a
    // 16-bit thunk then read [0x80] instead of DS.base+0x80 (the audit's two
    // witnesses).  Addr32 is the missing middle case.
    //
    Out->Addr16 = (BOOLEAN)((Out->Mode16 && (Out->Legacy.HasAddrSize67 == 0)) ||
                            (Out->Mode32 && (Out->Legacy.HasAddrSize67 != 0)));
    Out->Addr32 = (BOOLEAN)(!Out->Addr16 &&
                            ((Out->Mode16 && (Out->Legacy.HasAddrSize67 != 0)) ||
                             (Out->Mode32) ||
                             (Mode == X86_DECODE_MODE_64 &&
                              (Out->Legacy.HasAddrSize67 != 0))));
    Out->OpSize16 = (BOOLEAN)(Out->Mode16 ? (Out->Legacy.Has66 == 0)
                                          : (Out->Legacy.Has66 != 0));
    if ((Rex & REX_W) != 0) {
      Out->OpSize16 = FALSE;
    }
  }

  //
  // SSE4.2 instructions all have a ModR/M byte.  Parse it.
  //
  Out->HasModRm = TRUE;
  ModRm = *p++;
  Out->ModRm = ModRm;
  Out->Mod  = (UINT8)((ModRm >> 6) & 3);
  Out->Reg  = (UINT8)((ModRm >> 3) & 7);
  Out->Rm   = (UINT8)((ModRm >> 0) & 7);
  if (Rex & REX_R) Out->Reg |= 8;
  if (Rex & REX_B) {
    Out->Rm   |= 8;
    Out->Base |= 8;
    Out->Index |= 8;
  }

  //
  // SIB byte if (Mod != 3) && (raw rm == 4).  Test the RAW field: REX.B is
  // applied to Rm above for the register-direct case and to Base below,
  // but it must not suppress SIB detection (that turned every
  // [r8..r15 + -] operand into a wrong-length, wrong-address access).
  //
  if (!Out->Addr16 && Out->Mod != 3 && (ModRm & 7) == 4) {
    Out->HasSib = TRUE;
    Sib = *p++;
    Out->Sib = Sib;
    Out->Scale = (UINT8)((Sib >> 6) & 3);
    Out->Index = (UINT8)((Sib >> 3) & 7);
    Out->Base  = (UINT8)((Sib >> 0) & 7);
    if (Rex & REX_X) Out->Index |= 8;
    if (Rex & REX_B) Out->Base  |= 8;
  }

  //
  // Displacement.
  //
  if (Out->Mod != 3 && Out->Addr16) {
    //
    // 16-bit addressing: mod=0 is either no displacement or (rm == 6) a
    // 16-bit absolute address; mod=1 is disp8, mod=2 is disp16.
    //
    if (Out->Mod == 0) {
      Out->DispSize = (UINT8)(((ModRm & 7) == 6) ? 2 : 0);
    } else if (Out->Mod == 1) {
      Out->DispSize = 1;
    } else {
      Out->DispSize = 2;
    }
    if (Out->DispSize == 1) {
      Out->Disp = (INT64)(INT8)*p++;
    } else if (Out->DispSize == 2) {
      Out->Disp = (INT64)(INT16)(UINT16)(p[0] | ((UINT16)p[1] << 8));
      p += 2;
    }
    Out->IsMem = TRUE;
  } else if (Out->Mod != 3) {
    if (Out->HasSib && (Out->Base & 7) == 5 && Out->Mod == 0) {
      Out->DispSize = 4;
    } else if (Out->Mod == 0) {
      if (!Out->HasSib && (ModRm & 7) == 5) {
        Out->DispSize = 4;   // RIP-relative (REX.B does not change this)
      } else if (!Out->HasSib && (ModRm & 7) == 4) {
        Out->DispSize = 4;   // unreachable now; kept defensively
      } else {
        Out->DispSize = 0;
      }
    } else if (Out->Mod == 1) {
      Out->DispSize = 1;
    } else if (Out->Mod == 2) {
      Out->DispSize = 4;
    }
    if (Out->DispSize == 1) {
      Out->Disp = (INT64)(INT8)*p++;
    } else if (Out->DispSize == 4) {
      Out->Disp = (INT64)(INT32)*(INT32 *)p;
      p += 4;
    }

    Out->IsMem = TRUE;
  }

  //
  // Immediate: imm8 for the 0F 3A compare/blend/extract/insert ops and for
  // the two SSE2 insert/extract forms 66 0F C4 / C5 that the SSE4.1 table
  // also implements (PINSRW / PEXTRW).
  //
  if ((Map == 4) ||
      ((Map == 2) && ((Opcode == 0xC4) || (Opcode == 0xC5)))) {
    Out->ImmSize = 1;
    Out->Imm = *p++;
  }

  Out->Length = (UINT8)(p - mInsn);

  //
  // Architectural instruction-length limit (V30-E).  The prefix loop and the
  // fixed-size scratch buffer make an overlong decode memory-safe, but an
  // encoding longer than 15 bytes is not an instruction: SDM Vol. 2A 2.3.11
  // says the processor raises #GP(0) once the length passes 15.  Return a
  // pending #GP, which the #UD dispatcher consumes and injects with guest RIP
  // still at the instruction (it did not retire), instead of EFI_UNSUPPORTED
  // (that would re-inject the original #UD - the wrong vector).
  //
  if (Out->Length > X86_MAX_INSN_LEN) {
    EmulatorSetPendingGp ();
    return EFI_DEVICE_ERROR;
  }

  //
  // Resolve the effective address LAST: the RIP-relative form is relative
  // to the address of the following instruction, which is only known after
  // the immediate (if any) has been consumed.
  //
  // A failure here is a segment base this VMX implementation cannot read; the
  // helper has already recorded the pending #GP, and the instruction must not
  // be emulated against a substituted base.
  //
  if (Out->IsMem) {
    if (!DecodeMemOperand (Out, &Out->MemAddr)) {
      return EFI_DEVICE_ERROR;
    }
  }

  return EFI_SUCCESS;
}

// ===========================================================================
// Bit-manipulation helpers.
// ===========================================================================

STATIC
UINT32
Popcnt32 (
  UINT32  V
  )
{
  V = V - ((V >> 1) & 0x55555555u);
  V = (V & 0x33333333u) + ((V >> 2) & 0x33333333u);
  V = (V + (V >> 4)) & 0x0F0F0F0Fu;
  return (V * 0x01010101u) >> 24;
}

STATIC
UINT64
Popcnt64 (
  UINT64  V
  )
{
  return (UINT64)Popcnt32 ((UINT32)(V >> 32)) + Popcnt32 ((UINT32)V);
}

//
// CRC32 (Castagnoli).  Polynomial 0x1EDC6F41, reflected 0x82F63B78.
// Processes one byte at a time; matches what the SSE4.2 CRC32
// instruction produces.  Inverted initial value 0xFFFFFFFF, inverted
// final XOR 0xFFFFFFFF, per SDM Vol. 2A CRC32 entry.
//
STATIC
UINT32
Crc32Byte (
  UINT32  Crc,
  UINT8   Byte
  )
{
  Crc ^= Byte;
  for (UINTN i = 0; i < 8; i++) {
    if (Crc & 1) {
      Crc = (Crc >> 1) ^ 0x82F63B78u;
    } else {
      Crc >>= 1;
    }
  }
  return Crc;
}

STATIC
UINT32
Crc32Dword (
  UINT32  Crc,
  UINT32  Word
  )
{
  for (UINTN i = 0; i < 4; i++) {
    Crc = Crc32Byte (Crc, (UINT8)(Word >> (i * 8)));
  }
  return Crc;
}

// ===========================================================================
// POPCNT r, r/m
//   F3 0F B8 /r           POPCNT r32, r/m32
//   F3 REX.W 0F B8 /r     POPCNT r64, r/m64
//
// Sets ZF according to the result; clears CF, OF, SF, AF, PF.
// ===========================================================================
STATIC
EFI_STATUS
EmuPopcnt (
  X86_DECODED_INSN  *In
  )
{
  UINT64  Src;
  UINT64  Cnt;

  if (!(In->Legacy.HasF3) || In->Map != 2 || In->Opcode != 0xB8) {
    return EFI_UNSUPPORTED;
  }

  Src = 0;
  if (In->Mod == 3) {
    Src = X86GetGpr64 ((X86_GPR)In->Rm);
  } else if (In->Rex & REX_W) {
    GUEST_MEM_READ (In->MemAddr, &Src, sizeof (UINT64));
  } else if (In->OpSize16) {
    UINT16  Src16 = 0;
    GUEST_MEM_READ (In->MemAddr, &Src16, sizeof (Src16));
    Src = Src16;
  } else {
    GUEST_MEM_READ (In->MemAddr, &Src, sizeof (UINT32));
  }

  if (In->Rex & REX_W) {
    Cnt = Popcnt64 (Src);
    X86SetGpr64 ((X86_GPR)In->Reg, Cnt);
  } else if (In->OpSize16) {
    //
    // POPCNT r16, r/m16 (66 F3 0F B8): count only the 16 source bits and write
    // the low 16 bits, preserving the destination's upper bits (as other r16
    // forms do).  Previously this ran as the 32-bit form.
    //
    Cnt = Popcnt32 ((UINT32)(Src & 0xFFFF));
    X86SetGpr16 ((X86_GPR)In->Reg, (UINT16)Cnt);
  } else {
    Cnt = Popcnt32 ((UINT32)Src);
    X86SetGpr32 ((X86_GPR)In->Reg, (UINT32)Cnt);
  }

  //
  // Set ZF = (Cnt == 0); clear CF, OF, SF, AF, PF.
  //
  if (Cnt == 0) {
    gGuestCurrent->OrigRflags |= BIT6;   // ZF
  } else {
    gGuestCurrent->OrigRflags &= ~BIT6;
  }
  gGuestCurrent->OrigRflags &= ~(BIT0 | BIT2 | BIT4 | BIT7 | BIT11);

  return EFI_SUCCESS;
}

// ===========================================================================
// CRC32
//   F2 0F 38 F0 /r       CRC32 r32, r/m8
//   F2 0F 38 F1 /r       CRC32 r32, r/m32
//
// Result is placed in the destination *without* inverting the final
// value (the CRC32 instruction does the cumulative XOR over the source
// operand size only; the loader is expected to do the final inversion).
// ===========================================================================
STATIC
EFI_STATUS
EmuCrc32 (
  X86_DECODED_INSN  *In
  )
{
  UINT32  Dst;
  UINT32  Src32;
  UINT16  Src16;
  UINT8   Src8;

  if (!In->Legacy.HasF2 || In->Map != 3) {
    return EFI_UNSUPPORTED;
  }
  if (In->Opcode != 0xF0 && In->Opcode != 0xF1) {
    return EFI_UNSUPPORTED;
  }

  Dst = X86GetGpr32 ((X86_GPR)In->Reg);

  if (In->Opcode == 0xF0) {
    //
    // r/m8.  The byte may be in a register (low byte) or memory.
    //
    if (In->Mod == 3) {
      //
      // ANY REX prefix (0x40 included, even with no R/X/B bits set) makes the
      // rm 4-7 encodings SPL/BPL/SIL/DIL.  Only a completely REX-less
      // instruction encodes AH/CH/DH/BH there.  Testing REX_B instead made
      // `CRC32 r32, SIL`/DIL/BPL/SPL (e.g. the `F2 44 0F 38 F0 /r` form that
      // ntfs.sys and ci.dll use for checksum buffers) read DH/BH/CH/AH
      // instead, silently corrupting every such integrity check.
      //
      if (In->Rex != 0) {
        //
        // REX present: rm 4-7 encode SPL/BPL/SIL/DIL (low bytes of RSP/RBP/
        // RSI/RDI), and with REX.B rm 8-15 encode R8B..R15B.  In->Rm already
        // carries the REX.B extension (bit 3) from Decode(), so the register
        // index is used as-is: masking it with 7 read AL/CL/DL/BL for every
        // R8B..R15B source, silently corrupting any checksum that used the
        // high byte registers (V29: CRC32 r32, R8B..R15B).
        //
        Src8 = (UINT8)X86GetGpr64 ((X86_GPR)In->Rm);
      } else {
        //
        // No REX: rm 4-7 encode AH/CH/DH/BH (high bytes of RAX/RCX/RDX/RBX).
        //
        Src8 = X86GetGpr8 ((X86_GPR)In->Rm, (BOOLEAN)((In->Rm & 7) >= 4));
      }
    } else {
      GUEST_MEM_READ (In->MemAddr, &Src8, sizeof (Src8));
    }
    Dst = Crc32Byte (Dst, Src8);
  } else {
    //
    // Opcode 0xF1: source size is selected by the 0x66 operand-size
    // prefix.  WITHOUT 0x66 the source is a 32-bit r/m32; WITH 0x66
    // the source is a 16-bit r/m16 (SDM Vol. 2B, CRC32 instruction
    // page: "F2 0F 38 F1 /r" is r32,r/m32; "66 F2 0F 38 F1 /r" is
    // r32,r/m16).  The 16-bit source is zero-extended to 32 bits in
    // the register case (only the low 16 bits of the source register
    // participate); for memory we read exactly 2 bytes.  The CRC is
    // computed over the source bytes little-endian (low byte first),
    // same as the dword form but only 2 bytes.
    //
    if ((In->Rex & REX_W) != 0) {
      //
      // CRC32 r64, r/m64 (F2 REX.W 0F 38 F1).  Without this the REX.W form ran
      // as the 32-bit one: only half the source bytes entered the CRC and the
      // destination was truncated, so every 64-bit CRC32 - exactly what the
      // Windows kernel and crypto code use - was silently wrong.
      //
      UINT64  Src64;

      if (In->Mod == 3) {
        Src64 = X86GetGpr64 ((X86_GPR)In->Rm);
      } else {
        GUEST_MEM_READ (In->MemAddr, &Src64, sizeof (Src64));
      }
      Dst = Crc32Dword (Dst, (UINT32)(Src64 & 0xFFFFFFFF));
      Dst = Crc32Dword (Dst, (UINT32)(Src64 >> 32));
    } else if (In->OpSize16) {
      //
      // CRC32 r32, r/m16 - process 2 source bytes (low, then high).
      //
      if (In->Mod == 3) {
        Src16 = (UINT16)X86GetGpr32 ((X86_GPR)In->Rm);
      } else {
        GUEST_MEM_READ (In->MemAddr, &Src16, sizeof (Src16));
      }
      Dst = Crc32Byte (Dst, (UINT8)(Src16 & 0xFF));
      Dst = Crc32Byte (Dst, (UINT8)((Src16 >> 8) & 0xFF));
    } else {
      //
      // CRC32 r32, r/m32 - process 4 source bytes little-endian.
      //
      if (In->Mod == 3) {
        Src32 = X86GetGpr32 ((X86_GPR)In->Rm);
      } else {
        GUEST_MEM_READ (In->MemAddr, &Src32, sizeof (Src32));
      }
      Dst = Crc32Dword (Dst, Src32);
    }
  }

  if ((In->Rex & REX_W) != 0) {
    //
    // The REX.W form writes the full 64-bit destination (result zero-extended).
    //
    X86SetGpr64 ((X86_GPR)In->Reg, (UINT64)Dst);
  } else {
    X86SetGpr32 ((X86_GPR)In->Reg, Dst);
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// XMM helpers - read/write the 16-byte little-endian register file
// in the form most SSE4.2 instructions see it (byte-lane 0 is least
// significant).
// ===========================================================================
STATIC
UINT64
XmmLane64 (
  CONST UINT8  *Xmm,
  UINTN         Lane    // 0 or 1
  )
{
  UINT64  V;
  CopyMem (&V, Xmm + Lane * 8, 8);
  return V;
}

STATIC
VOID
XmmSetLane64 (
  UINT8   *Xmm,
  UINTN   Lane,
  UINT64  Value
  )
{
  CopyMem (Xmm + Lane * 8, &Value, 8);
}

STATIC
INT32
XmmLane32s (
  CONST UINT8  *Xmm,
  UINTN         Lane
  )
{
  INT32  V;
  CopyMem (&V, Xmm + Lane * 4, 4);
  return V;
}


STATIC
VOID
XmmSetLane32 (
  UINT8   *Xmm,
  UINTN   Lane,
  UINT32  Value
  )
{
  CopyMem (Xmm + Lane * 4, &Value, 4);
}

//
// Alignment requirement of a legacy (non-VEX) SSE m128 memory operand.
//
// Type-4 SSE instructions raise #GP(0) when an m128 operand is not 16-byte
// aligned (SDM Vol. 2A, Table 2-21, "Type 4 Class Exception Conditions").
// The guest never sees that fault from the real CPU - the instruction is #UD
// on this host (SSE4.1/4.2 are hidden in CPUID) and we emulate it - so the
// emulator has to raise it.
//
// V38A: MXCSR bits 16-31 are reserved and there is NO "mask misaligned" bit.
// An earlier version honoured MXCSR bit 17 ("MM") here, copying a Bochs
// extension that real hardware does not implement (Bochs cpu/load.cc picks the
// aligned/unaligned read from that bit).  On real silicon a legacy-SSE
// instruction with a misaligned m128 operand ALWAYS raises #GP(0), whatever
// the MXCSR value is (LDMXCSR/FXRSTOR/XRSTOR reject reserved MXCSR bits
// themselves), so honouring bit 17 silently dropped an architectural fault.
// The check is now unconditional for Type-4 forms.
//
// The PCMPxSTRx family is deliberately NOT checked: its SDM entry says the
// instruction "does not cause #GP if the memory operand is not aligned to 16
// Byte boundary", so an unaligned m128 there is architecturally legal.
//
STATIC
UINT32
EmuGetMxcsr (
  VOID
  );

STATIC
BOOLEAN
EmuMem128Aligned (
  CONST X86_DECODED_INSN  *In
  )
{
  if (In->Mod == 3) {
    return TRUE;
  }
  return (BOOLEAN)((In->MemAddr & 0x0F) == 0);
}

// ===========================================================================
// PCMPEQQ  xmm1, xmm2/m128     66 0F 38 29 /r
//   Compare packed qword integers for equality; lane is all-1s if equal.
// ===========================================================================
STATIC
EFI_STATUS
EmuPcmpeqq (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Dst[16];
  UINT8  Src[16];
  UINT64  A, B;

  if (!In->Legacy.Has66 || In->Map != 3 || In->Opcode != 0x29) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  X86GetXmm (In->Reg, Dst);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, Src);
  } else {
    GUEST_MEM_READ (In->MemAddr, Src, sizeof (Src));
  }

  for (UINTN i = 0; i < 2; i++) {
    A = XmmLane64 (Dst, i);
    B = XmmLane64 (Src, i);
    XmmSetLane64 (Dst, i, A == B ? 0xFFFFFFFFFFFFFFFFull : 0);
  }

  X86SetXmm (In->Reg, Dst);
  return EFI_SUCCESS;
}

// ===========================================================================
// PCMPGTQ  xmm1, xmm2/m128     66 0F 38 37 /r
//   Compare packed signed 64-bit integers for greater-than.
// ===========================================================================
STATIC
EFI_STATUS
EmuPcmpgtq (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Dst[16];
  UINT8  Src[16];
  INT64  A, B;

  if (!In->Legacy.Has66 || In->Map != 3 || In->Opcode != 0x37) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  X86GetXmm (In->Reg, Dst);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, Src);
  } else {
    GUEST_MEM_READ (In->MemAddr, Src, sizeof (Src));
  }

  for (UINTN i = 0; i < 2; i++) {
    A = (INT64)XmmLane64 (Dst, i);
    B = (INT64)XmmLane64 (Src, i);
    XmmSetLane64 (Dst, i, A > B ? 0xFFFFFFFFFFFFFFFFull : 0);
  }

  X86SetXmm (In->Reg, Dst);
  return EFI_SUCCESS;
}

// ===========================================================================
// PTEST  xmm, xmm/m128    66 0F 38 17 /r
//   Sets ZF = (~A & B) == 0; CF = (A & B) == 0; clears OF, SF, AF, PF.
// ===========================================================================
STATIC
EFI_STATUS
EmuPtest (
  X86_DECODED_INSN  *In
  )
{
  UINT8  A[16];
  UINT8  B[16];
  UINT64 A0, A1, B0, B1;
  BOOLEAN Zf, Cf;

  if (!In->Legacy.Has66 || In->Map != 3 || In->Opcode != 0x17) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  X86GetXmm (In->Reg, A);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, B);
  } else {
    GUEST_MEM_READ (In->MemAddr, B, sizeof (B));
  }

  A0 = XmmLane64 (A, 0); A1 = XmmLane64 (A, 1);
  B0 = XmmLane64 (B, 0); B1 = XmmLane64 (B, 1);

  //
  // Per Intel SDM Vol 2B, PTEST:
  //   ZF = 1  iff  (A AND B)  == 0   (no common set bits)
  //   CF = 1  iff  ((NOT A) AND B) == 0  (every set bit of B is set in A)
  // The earlier code swapped ZF/CF; corrected here.  Caught by KAT
  // PTEST_partial_overlap (EmulatorKAT.c).
  //
  Zf = (( A0 & B0) == 0) && (( A1 & B1) == 0);
  Cf = ((~A0 & B0) == 0) && ((~A1 & B1) == 0);

  gGuestCurrent->OrigRflags &= ~(BIT0 | BIT2 | BIT6 | BIT7 | BIT11);
  if (Zf) gGuestCurrent->OrigRflags |= BIT6;
  if (Cf) gGuestCurrent->OrigRflags |= BIT0;
  return EFI_SUCCESS;
}

// ===========================================================================
// PMULLD  xmm, xmm/m128    66 0F 38 40 /r
//   Multiply packed 32-bit lanes, keep low 32 bits.
// ===========================================================================
STATIC
EFI_STATUS
EmuPmulld (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Dst[16];
  UINT8  Src[16];
  INT32  A, B;

  if (!In->Legacy.Has66 || In->Map != 3 || In->Opcode != 0x40) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  X86GetXmm (In->Reg, Dst);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, Src);
  } else {
    GUEST_MEM_READ (In->MemAddr, Src, sizeof (Src));
  }

  for (UINTN i = 0; i < 4; i++) {
    A = XmmLane32s (Dst, i);
    B = XmmLane32s (Src, i);
    XmmSetLane32 (Dst, i, (UINT32)(A * B));
  }

  X86SetXmm (In->Reg, Dst);
  return EFI_SUCCESS;
}

// ===========================================================================
// PBLENDW  xmm, xmm/m128, imm8    66 0F 3A 0E /r ib
//   For each word lane i, if imm8[i] == 1 take src word, else keep dst.
// ===========================================================================
STATIC
EFI_STATUS
EmuPblendw (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Dst[16];
  UINT8  Src[16];
  UINT16 D, S;
  UINT8  Imm;

  if (!In->Legacy.Has66 || In->Map != 4 || In->Opcode != 0x0E) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }
  Imm = (UINT8)In->Imm;

  X86GetXmm (In->Reg, Dst);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, Src);
  } else {
    GUEST_MEM_READ (In->MemAddr, Src, sizeof (Src));
  }

  for (UINTN i = 0; i < 8; i++) {
    if ((Imm >> i) & 1) {
      CopyMem (&D, Dst + i * 2, 2);
      CopyMem (&S, Src + i * 2, 2);
      D = S;
      CopyMem (Dst + i * 2, &D, 2);
    }
  }

  X86SetXmm (In->Reg, Dst);
  return EFI_SUCCESS;
}

// ===========================================================================
// PINSRD  xmm, r/m32, imm8    66 0F 3A 22 /r ib
// PINSRQ  xmm, r/m64, imm8    66 REX.W 0F 3A 22 /r ib
//   Insert a 32/64-bit GPR / memory value into XMM lane imm8[1:0]
//   (imm8[0] only for the 64-bit form, which has two quadword lanes).
//
// V31 (C-4): REX.W was ignored, so `pinsrq` decoded as the 32-bit form: the
// value was truncated to 32 bits and written to the *dword* lane numbered by
// imm8[1:0] instead of the selected quadword.  Nothing faulted - the guest got
// a silently wrong XMM register, exactly the class of bug that corrupts a
// hash/compare path without a visible error.
// ===========================================================================
STATIC
EFI_STATUS
EmuPinsrd (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Dst[16];

  if (!In->Legacy.Has66 || In->Map != 4 || In->Opcode != 0x22) {
    return EFI_UNSUPPORTED;
  }
  X86GetXmm (In->Reg, Dst);

  if ((In->Rex & REX_W) != 0) {
    //
    // PINSRQ xmm, r/m64, imm8 (66 REX.W 0F 3A 22 /r ib).  The lane is
    // imm8[0] and the source is the full 64-bit GPR or m64.  Decoding this
    // as the 32-bit form silently truncated every 64-bit insert and put it
    // in lane imm8[1:0] instead of lane imm8[0].
    //
    UINT64  Src64;

    if (In->Mod == 3) {
      Src64 = X86GetGpr64 ((X86_GPR)In->Rm);
    } else {
      GUEST_MEM_READ (In->MemAddr, &Src64, sizeof (Src64));
    }
    Sse41Pinsrq (Dst, Src64, (UINT8)In->Imm);
  } else {
    UINT32  Src32;

    if (In->Mod == 3) {
      Src32 = X86GetGpr32 ((X86_GPR)In->Rm);
    } else {
      GUEST_MEM_READ (In->MemAddr, &Src32, sizeof (Src32));
    }
    Sse41Pinsrd (Dst, Src32, (UINT8)In->Imm);
  }

  X86SetXmm (In->Reg, Dst);
  return EFI_SUCCESS;
}

// ===========================================================================
// PEXTRD  r/m32, xmm, imm8    66 0F 3A 16 /r ib
// PEXTRQ  r/m64, xmm, imm8    66 REX.W 0F 3A 16 /r ib
//   Extract 32/64-bit lane imm8[1:0] of XMM to a GPR or memory.  Note the
//   operand order is reversed: ModR/M.reg is the source XMM, ModR/M.rm
//   is the destination.  Only imm8[0] selects a lane for the 64-bit form.
//
// V31 (C-4): same REX.W defect as PINSRD (see above) - `pextrq` returned the
// low dword of the *dword* lane and wrote a 32-bit destination, so the upper
// half of the value was lost and a zero-extended 32-bit destination clobbered
// the upper half of the guest's 64-bit register.  No fault, no #GP.
// ===========================================================================
STATIC
EFI_STATUS
EmuPextrd (
  X86_DECODED_INSN  *In
  )
{
  UINT8  Src[16];

  if (!In->Legacy.Has66 || In->Map != 4 || In->Opcode != 0x16) {
    return EFI_UNSUPPORTED;
  }
  X86GetXmm (In->Reg, Src);

  if ((In->Rex & REX_W) != 0) {
    //
    // PEXTRQ r/m64, xmm, imm8 (66 REX.W 0F 3A 16 /r ib): lane imm8[0], a
    // 64-bit GPR destination or an 8-byte memory store.  The old code
    // decoded it as PEXTRD (lane imm8[1:0], 4-byte store), which zeroed the
    // upper half of the guest's register and wrote only half the memory.
    //
    UINT64  V64;

    V64 = Sse41Pextrq (Src, (UINT8)In->Imm);
    if (In->Mod == 3) {
      X86SetGpr64 ((X86_GPR)In->Rm, V64);
    } else {
      GUEST_MEM_WRITE (In->MemAddr, &V64, sizeof (V64));
    }
  } else {
    UINT32  V32;

    V32 = Sse41Pextrd (Src, (UINT8)In->Imm);
    if (In->Mod == 3) {
      X86SetGpr32 ((X86_GPR)In->Rm, V32);
    } else {
      GUEST_MEM_WRITE (In->MemAddr, &V32, sizeof (V32));
    }
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// PCMPISTRI / PCMPESTRI family.
//
//   PCMPESTRI  xmm, xmm/m128, imm8    66 0F 3A 61 /r ib
//   PCMPESTRM  xmm, xmm/m128, imm8    66 0F 3A 60 /r ib
//   PCMPISTRI  xmm, xmm/m128, imm8    66 0F 3A 63 /r ib
//   PCMPISTRM  xmm, xmm/m128, imm8    66 0F 3A 62 /r ib
//
// imm8[1:0] = data format (bit 0 = word, bit 1 = signed)
// imm8[3:2] = aggregation operation (equal any / ranges / equal each / equal ordered)
// imm8[5:4] = polarity (positive / negative / masked positive / masked negative)
// imm8[6]   = output select (LSB/MSB index for *I; raw/expanded mask for *M)
//
// All four data formats are implemented (imm8[1:0]): byte/word by imm8[0] and
// signed/unsigned by imm8[1] (1 = signed, per the SDM).  The result bit j
// indexes the SOURCE operand B.
// ===========================================================================
/**
  Resolve the two string lengths and aggregate the comparison into IntRes2.

  The aggregation itself lives in EmulatorPcmpxstr.h so that the differential
  test in scripts/pcmpxstr_diff.cc compiles the same code; this wrapper only
  decides how long each operand is - the implicit NUL scan, or the explicit
  EAX/EDX count of the *E* forms - and hands both to the model.
**/
STATIC
VOID
PcmpxstrCompute (
  IN  CONST UINT8  *A,
  IN  CONST UINT8  *B,
  IN  UINT8         Imm,
  IN  BOOLEAN       ExplicitLength,
  OUT UINT16       *IntRes2Out,
  OUT UINTN        *LanesAOut,
  OUT UINTN        *LanesBOut
  )
{
  UINTN  LanesA;
  UINTN  LanesB;

  if (ExplicitLength) {
    //
    // EAX/EDX hold a *signed* element count, and only the 32-bit register is
    // read - in every mode.  A negative count is legal and common (-1 means one
    // element), so it must not be reinterpreted as 0xFFFFFFFF and clamped to 16.
    //
    // NV1 (v20, third audit): the 16-bit special case that read AX/DX was
    // wrong.  These are SSE instructions: Intel's pseudocode (and Bochs's
    // cpu/sse_string.cc) reads RAX/RDX only under os64L() and otherwise
    // *EAX/*EDX, independent of the code segment's default operand size.  With
    // AX read here, EAX=0x00010005 became length 5 instead of the 16 that
    // 0x00010005 clamps to, and the ZF/SF results diverged with it.  The
    // mandatory 66 prefix is part of the opcode, not an operand-size override.
    //
    LanesA = PcmpxstrExplicitLength ((INT32)X86GetGpr32 (REG_RAX), Imm);
    LanesB = PcmpxstrExplicitLength ((INT32)X86GetGpr32 (REG_RDX), Imm);
  } else {
    LanesA = PcmpxstrImplicitLength (A, Imm);
    LanesB = PcmpxstrImplicitLength (B, Imm);
  }

  *IntRes2Out = PcmpxstrAggregate (A, B, Imm, LanesA, LanesB);
  *LanesAOut  = LanesA;
  *LanesBOut  = LanesB;
}

STATIC
EFI_STATUS
EmuPcmpxstr (
  X86_DECODED_INSN  *In
  )
{
  UINT8   A[16];
  UINT8   B[16];
  UINT8   Imm;
  UINT16  IntRes2;
  UINTN   LenA;
  UINTN   LenB;
  UINT8   Opcode = In->Opcode;
  BOOLEAN ExplicitLength;
  UINTN   Width;
  UINTN   MaxLanes;

  if (!In->Legacy.Has66 || In->Map != 4) {
    return EFI_UNSUPPORTED;
  }
  switch (Opcode) {
    case 0x60: case 0x61: case 0x62: case 0x63: break;
    default: return EFI_UNSUPPORTED;
  }
  VMX_BENCH_OP (VmxBenchOpPcmpxstr);
  ExplicitLength = (Opcode == 0x60) || (Opcode == 0x61);

  Imm = (UINT8)In->Imm;
  Width    = (Imm & 0x1) ? 2 : 1;            // imm8[0] = 1 -> 16-bit lanes
  MaxLanes = 16 / Width;
  //
  // Both the byte and the word forms are implemented (imm8[0]), as are the
  // signed and unsigned comparisons (imm8[1]); PcmpxstrCompute switches on them.
  //
  X86GetXmm (In->Reg, A);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, B);
  } else {
    GUEST_MEM_READ (In->MemAddr, B, sizeof (B));
  }

  PcmpxstrCompute (A, B, Imm, ExplicitLength, &IntRes2, &LenA, &LenB);

  //
  // Output by opcode.  *I (0x61/0x63) always writes ECX (LSB/MSB by imm8[6]);
  // *M (0x60/0x62) always writes XMM0 (raw IntRes2 zero-extended for imm8[6]=0,
  // per-lane 0x00/0xFF expansion for imm8[6]=1).  imm8[6] is NOT the word-form
  // selector - word forms are imm8[0].
  //
  if (Opcode == 0x60 || Opcode == 0x62) {
    UINT8  Out[16];
    if ((Imm >> 6) & 1) {
      for (UINTN j = 0; j < 16; j++) {
        Out[j] = 0x00;
      }
      //
      // Expanded mask: one lane-width field per element, 0xFF/0xFFFF for a set
      // bit and 0 otherwise (imm8[0] selects the element size).
      //
      for (UINTN j = 0; j < MaxLanes; j++) {
        UINT8  Fill = (IntRes2 & (1u << j)) ? 0xFF : 0x00;
        for (UINTN b = 0; b < Width; b++) {
          Out[j * Width + b] = Fill;
        }
      }
    } else {
      for (UINTN j = 0; j < 16; j++) {
        Out[j] = 0;
      }
      Out[0] = (UINT8)(IntRes2 & 0xFF);
      Out[1] = (UINT8)((IntRes2 >> 8) & 0xFF);
    }
    X86SetXmm (0, Out);
  } else {
    UINT32  Index;
    if (IntRes2 == 0) {
      //
      // SDM: "If no bits are set in IntRes2, ECX is set to 16 (8)" - i.e. the
      // lane count of the selected element size, not always 16.
      //
      Index = (UINT32)MaxLanes;
    } else if ((Imm >> 6) & 1) {
      // most significant set bit, within this element size
      Index = (UINT32)MaxLanes - 1;
      while (((IntRes2 >> Index) & 1) == 0) Index--;
    } else {
      // least significant set bit
      Index = 0;
      while (((IntRes2 >> Index) & 1) == 0) Index++;
    }
    //
    // NV1 (v20): the index destination is ECX in every mode - a 32-bit write,
    // which zero-extends into RCX.  Intel's pseudocode and Bochs
    // (sse_string.cc: "RCX = index") both write the full register; the old
    // 16-bit branch wrote CX and left the upper half of the guest's RCX
    // untouched.  The in-guest KAT's mode16 vectors check the whole RCX.
    //
    X86SetGpr32 (REG_RCX, Index);
  }

  //
  // RFLAGS per SDM: CF = (IntRes2 != 0); ZF = B shorter than the full operand
  // (16 bytes / 8 words, null for the *I forms or the absolute explicit count
  // for the *E* forms); SF = A shorter than the full operand; OF = IntRes2[0];
  // AF/PF = 0.  Both lengths come from PcmpxstrCompute, so SF/ZF agree with the
  // lengths the aggregation actually used - the old code compared the raw EAX
  // here and the clamped count there, and a negative length made them disagree.
  //
  gGuestCurrent->OrigRflags &= ~(BIT0 | BIT2 | BIT4 | BIT6 | BIT7 | BIT11);
  if (IntRes2 != 0) {
    gGuestCurrent->OrigRflags |= BIT0;   // CF = match found
  }
  if (LenB < MaxLanes) {
    gGuestCurrent->OrigRflags |= BIT6;   // ZF = B has a null / short
  }
  if ((IntRes2 & 1) != 0) {
    gGuestCurrent->OrigRflags |= BIT11;  // OF = IntRes2[0]
  }
  if (LenA < MaxLanes) {
    gGuestCurrent->OrigRflags |= BIT7;   // SF = A has a null / short
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// SSE4.1 instruction set.
//
// CPUID.01H:ECX.SSE4_1 is advertised unconditionally (Cpuid.c), so every
// instruction in the Intel SSE4.1 set has to be emulated: on a 65 nm Core 2
// (Conroe/Kentsfield) the real CPU raises #UD for all of them and this code is
// what the guest sees instead.  The arithmetic and lane-selection rules live in
// EmulatorSse41.h / EmulatorSse41Fp.h, which the host differential harness
// (scripts/sse41_diff.cc) compiles against a transcription of Bochs's handlers
// and Bochs's SoftFloat; this file is only the decoder/operand plumbing.
//
// The table below is also the definition of "what we implement": the in-guest
// KAT walks it and asserts that every entry is recognised, and
// EmulatorInsnUsesXmm() uses it to apply the CR0.EM / CR4.OSFXSR / CR0.TS
// guards to exactly the instructions this emulator handles.
//
// Opcode bytes are from the SDM's opcode maps (and match Bochs's decoder
// tables in cpu/decoder/fetchdecode_opmap_0f38.cc / _0f3a.cc):
//
//   66 0F 38 10/14/15      PBLENDVB / BLENDVPS / BLENDVPD
//   66 0F 38 20-25         PMOVSXBW/BD/BQ/WD/WQ/DQ
//   66 0F 38 28/29/2A/2B   PMULDQ / PCMPEQQ / MOVNTDQA / PACKUSDW
//   66 0F 38 30-35         PMOVZXBW/BD/BQ/WD/WQ/DQ
//   66 0F 38 38-3F         PMINSB/SD/UW/UD, PMAXSB/SD/UW/UD
//   66 0F 38 41            PHMINPOSUW
//   66 0F 3A 08-0B         ROUNDPS/PD/SS/SD
//   66 0F 3A 0C/0D         BLENDPS / BLENDPD
//   66 0F 3A 14-17         PEXTRB / PEXTRW / PEXTRD(Q) / EXTRACTPS
//   66 0F 3A 20-22         PINSRB / INSERTPS / PINSRD(Q)
//   66 0F 3A 40-42         DPPS / DPPD / MPSADBW
//   66 0F C4 / C5          PINSRW / PEXTRW            (SSE2)
//
// PCMPEQQ is implemented above (EmuPcmpeqq) and PINSRD/PEXTRD below
// (EmuPinsrd/EmuPextrd, which also carry the REX.W pinsrq/pextrq forms), so
// they are deliberately not duplicated in this table.
// ===========================================================================

typedef enum {
  Sse41IdBlendPs = 0,
  Sse41IdBlendPd,
  Sse41IdDpps,
  Sse41IdDppd,
  Sse41IdPextrb,
  Sse41IdPextrw3A,
  Sse41IdExtractps,
  Sse41IdPinsrb,
  Sse41IdInsertps,
  Sse41IdMpsadbw,
  Sse41IdRoundPs,
  Sse41IdRoundPd,
  Sse41IdRoundSs,
  Sse41IdRoundSd,
  Sse41IdBlendVpd,
  Sse41IdBlendVps,
  Sse41IdPblendVb,
  Sse41IdPhminposuw,
  Sse41IdPackusdw,
  Sse41IdMovntdqa,
  Sse41IdPmaxsb,
  Sse41IdPmaxsd,
  Sse41IdPmaxud,
  Sse41IdPmaxuw,
  Sse41IdPminsb,
  Sse41IdPminsd,
  Sse41IdPminud,
  Sse41IdPminuw,
  Sse41IdPmovsxbw,
  Sse41IdPmovsxbd,
  Sse41IdPmovsxbq,
  Sse41IdPmovsxwd,
  Sse41IdPmovsxwq,
  Sse41IdPmovsxdq,
  Sse41IdPmovzxbw,
  Sse41IdPmovzxbd,
  Sse41IdPmovzxbq,
  Sse41IdPmovzxwd,
  Sse41IdPmovzxwq,
  Sse41IdPmovzxdq,
  Sse41IdPmuldq,
  Sse41IdPinsrw,
  Sse41IdPextrwC5
} SSE41_ID;

//
// Operand shapes:
//
//   TwoXmm      xmm1, xmm2/m128
//   TwoXmmImm   xmm1, xmm2/m128, imm8
//   ScalarImm   xmm1, xmm2/m32|m64, imm8   (ROUNDSS/ROUNDSD: only lane 0)
//   BlendV      xmm1, xmm2/m128, <XMM0>
//   Extract     r/m, xmm1, imm8            (ModR/M.reg is the XMM source)
//   Pinsr       xmm1, r/m, imm8
//   InsertPs    xmm1, xmm2/m32, imm8
//
typedef enum {
  Sse41ShapeTwoXmm = 0,
  Sse41ShapeTwoXmmImm,
  Sse41ShapeScalarImm,
  Sse41ShapeBlendV,
  Sse41ShapeExtract,
  Sse41ShapePinsr,
  Sse41ShapeInsertPs
} SSE41_SHAPE;

//
// Alignment classes for a memory operand:
//   0 - no alignment requirement (operand narrower than 128 bits, or exempt)
//   1 - m128: #GP(0) unless 16-byte aligned, but MXCSR.MM masks the check
//       (SDM Vol. 2A Table 2-21, Type 4)
//   2 - m128 with an unconditional check (MOVNTDQA: the SDM requires 16-byte
//       alignment with no MXCSR.MM qualification)
//
#define SSE41_ALIGN_NONE    0
#define SSE41_ALIGN_TYPE4   1
#define SSE41_ALIGN_STRICT  2

typedef struct {
  UINT8    Map;
  UINT8    Opcode;
  UINT8    Id;
  UINT8    Shape;
  UINT8    SrcBytes;   // bytes read from a memory source (0 = 16)
  UINT8    DstBytes;   // bytes written by an Extract to memory
  UINT8    Align;
  BOOLEAN  Fp;         // updates MXCSR exception flags / may raise #XM
} SSE41_ENTRY;

STATIC CONST SSE41_ENTRY  mSse41Table[] = {
  { 4, 0x0C, Sse41IdBlendPs,    Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 4, 0x0D, Sse41IdBlendPd,    Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 4, 0x40, Sse41IdDpps,       Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  TRUE  },
  { 4, 0x41, Sse41IdDppd,       Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  TRUE  },
  { 4, 0x14, Sse41IdPextrb,     Sse41ShapeExtract,   16, 1, SSE41_ALIGN_NONE,   FALSE },
  { 4, 0x15, Sse41IdPextrw3A,   Sse41ShapeExtract,   16, 2, SSE41_ALIGN_NONE,   FALSE },
  { 4, 0x17, Sse41IdExtractps,  Sse41ShapeExtract,   16, 4, SSE41_ALIGN_NONE,   FALSE },
  { 4, 0x20, Sse41IdPinsrb,     Sse41ShapePinsr,      1, 0, SSE41_ALIGN_NONE,   FALSE },
  { 4, 0x21, Sse41IdInsertps,   Sse41ShapeInsertPs,   4, 0, SSE41_ALIGN_NONE,   FALSE },
  { 4, 0x42, Sse41IdMpsadbw,    Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 4, 0x08, Sse41IdRoundPs,    Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  TRUE  },
  { 4, 0x09, Sse41IdRoundPd,    Sse41ShapeTwoXmmImm, 16, 0, SSE41_ALIGN_TYPE4,  TRUE  },
  { 4, 0x0A, Sse41IdRoundSs,    Sse41ShapeScalarImm,  4, 0, SSE41_ALIGN_NONE,   TRUE  },
  { 4, 0x0B, Sse41IdRoundSd,    Sse41ShapeScalarImm,  8, 0, SSE41_ALIGN_NONE,   TRUE  },
  { 3, 0x15, Sse41IdBlendVpd,   Sse41ShapeBlendV,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x14, Sse41IdBlendVps,   Sse41ShapeBlendV,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x10, Sse41IdPblendVb,   Sse41ShapeBlendV,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x41, Sse41IdPhminposuw, Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x2B, Sse41IdPackusdw,   Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x2A, Sse41IdMovntdqa,   Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_STRICT, FALSE },
  { 3, 0x3C, Sse41IdPmaxsb,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x3D, Sse41IdPmaxsd,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x3F, Sse41IdPmaxud,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x3E, Sse41IdPmaxuw,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x38, Sse41IdPminsb,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x39, Sse41IdPminsd,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x3B, Sse41IdPminud,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x3A, Sse41IdPminuw,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 3, 0x20, Sse41IdPmovsxbw,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x21, Sse41IdPmovsxbd,   Sse41ShapeTwoXmm,     4, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x22, Sse41IdPmovsxbq,   Sse41ShapeTwoXmm,     2, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x23, Sse41IdPmovsxwd,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x24, Sse41IdPmovsxwq,   Sse41ShapeTwoXmm,     4, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x25, Sse41IdPmovsxdq,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x30, Sse41IdPmovzxbw,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x31, Sse41IdPmovzxbd,   Sse41ShapeTwoXmm,     4, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x32, Sse41IdPmovzxbq,   Sse41ShapeTwoXmm,     2, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x33, Sse41IdPmovzxwd,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x34, Sse41IdPmovzxwq,   Sse41ShapeTwoXmm,     4, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x35, Sse41IdPmovzxdq,   Sse41ShapeTwoXmm,     8, 0, SSE41_ALIGN_NONE,   FALSE },
  { 3, 0x28, Sse41IdPmuldq,     Sse41ShapeTwoXmm,    16, 0, SSE41_ALIGN_TYPE4,  FALSE },
  { 2, 0xC4, Sse41IdPinsrw,     Sse41ShapePinsr,      2, 0, SSE41_ALIGN_NONE,   FALSE },
  { 2, 0xC5, Sse41IdPextrwC5,   Sse41ShapeExtract,    0, 2, SSE41_ALIGN_NONE,   FALSE },
};

#define SSE41_TABLE_COUNT  (sizeof (mSse41Table) / sizeof (mSse41Table[0]))

//
// Number of SSE4.1 opcodes the table implements (43: the 41 SSE4.1 opcodes
// that are not implemented elsewhere, plus the SSE2 PINSRW/PEXTRW pair).
// Exposed for the boot-time coverage KAT so the "CPUID advertises SSE4.1" /
// "the emulator implements SSE4.1" pair cannot drift apart silently.
//
UINTN
EmulatorSse41OpcodeCount (
  VOID
  )
{
  return SSE41_TABLE_COUNT;
}

//
// Synthetic-path (KAT) overrides for MXCSR.  The KAT harness runs with VMX off,
// where there is no guest FPU snapshot to read, so the MXCSR the FP handlers
// see and update is supplied by the test.  In a live guest both accessors go to
// the FXSAVE image XsaveGuestFpuSave() took at VM-exit entry, which is what
// XsaveGuestFpuRestore() puts back before VMRESUME - so the guest observes the
// flag updates and the handler observes the rounding mode the guest set.
//
STATIC BOOLEAN  mTestMxcsrValid = FALSE;
STATIC UINT32   mTestMxcsr = 0x1F80;

VOID
EmulatorSetTestMxcsr (
  IN UINT32  Mxcsr
  )
{
  mTestMxcsr = Mxcsr;
  mTestMxcsrValid = TRUE;
}

VOID
EmulatorClearTestMxcsr (
  VOID
  )
{
  mTestMxcsrValid = FALSE;
  mTestMxcsr = 0x1F80;
}

UINT32
EmulatorGetTestMxcsr (
  VOID
  )
{
  return mTestMxcsr;
}

STATIC
UINT32
EmuGetMxcsr (
  VOID
  )
{
  if (mTestMxcsrValid) {
    return mTestMxcsr;
  }
  return XsaveGetGuestMxcsr ();
}

STATIC
EFI_STATUS
EmuSetMxcsr (
  IN UINT32  Mxcsr
  )
{
  if (mTestMxcsrValid) {
    mTestMxcsr = Mxcsr;
    return EFI_SUCCESS;
  }
  return XsaveSetGuestMxcsr (Mxcsr);
}

//
// The control-word subset the FP primitives need: MXCSR.RC, DAZ and FZ.
//
STATIC
UINT32
EmuSse41Ctl (
  IN UINT32  Mxcsr
  )
{
  UINT32  Ctl;

  Ctl = (Mxcsr >> 13) & 0x3;
  if ((Mxcsr & BIT6) != 0) {
    Ctl |= SSE41_FP_DAZ;
  }
  if ((Mxcsr & BIT15) != 0) {
    Ctl |= SSE41_FP_FZ;
  }
  return Ctl;
}

STATIC
UINT64
EmuGetGuestCr4ForFaults (
  VOID
  )
{
  if (mTestCtrlValid) {
    return mTestCr4;
  }
  return VmxGetGuestCr4View ();
}

/**
  Fold an SSE floating-point instruction's exception flags into MXCSR and
  decide whether the instruction faults instead of completing.

  The SIMD floating-point exceptions are reported through CR4.OSXMMEXCPT:
  #XM (vector 19) when it is set, #UD when it is clear.  When an unmasked
  exception is raised the architectural destination is left unmodified, so
  the caller must not commit its result - all callers test the status before
  writing back.
**/
STATIC
EFI_STATUS
EmuSse41ApplyFpFlags (
  IN UINT32  Flags
  )
{
  UINT32  Mxcsr;
  UINT32  Masks;
  UINT32  Unmasked;

  if (Flags == 0) {
    return EFI_SUCCESS;
  }
  Mxcsr = EmuGetMxcsr ();
  //
  // The MXCSR exception masks are bits 7..12; the flags are bits 0..5, the
  // same positions SoftFloat and Bochs use.
  //
  Masks = (Mxcsr >> 7) & 0x3F;
  Unmasked = Flags & ~Masks;
  (VOID)EmuSetMxcsr (Mxcsr | Flags);

  if (Unmasked != 0) {
    if ((EmuGetGuestCr4ForFaults () & BIT10) != 0) {   // CR4.OSXMMEXCPT
      return EMULATOR_STATUS_XM;
    }
    return EMULATOR_STATUS_UD;
  }
  return EFI_SUCCESS;
}

STATIC
CONST SSE41_ENTRY *
EmuSse41Find (
  IN CONST X86_DECODED_INSN  *In
  )
{
  UINTN  i;

  for (i = 0; i < SSE41_TABLE_COUNT; i++) {
    if ((mSse41Table[i].Map == In->Map) &&
        (mSse41Table[i].Opcode == In->Opcode)) {
      return &mSse41Table[i];
    }
  }
  return NULL;
}

/**
  Is this decoded instruction one the SSE4.1 table implements?  Used by the
  architectural-guard classifier so exactly the instructions that touch XMM
  state are gated on CR0.EM / CR4.OSFXSR / CR0.TS.
**/
STATIC
BOOLEAN
EmuSse41Matches (
  IN CONST X86_DECODED_INSN  *In
  )
{
  if (!In->Legacy.Has66 || In->Legacy.HasF2 || In->Legacy.HasF3) {
    return FALSE;
  }
  return (BOOLEAN)(EmuSse41Find (In) != NULL);
}

/**
  Emulate one SSE4.1 (or PINSRW/PEXTRW) instruction.

  @param[in] In  Decoded instruction.

  @retval EFI_UNSUPPORTED  Not an instruction in the table.
  @retval EFI_DEVICE_ERROR #GP(0): an unaligned m128 operand (Type 4), or a
                           VMREAD the walker could not resolve.
  @retval other            The status from EmuSse41ApplyFpFlags() or a guest
                           memory fault.
**/
STATIC
EFI_STATUS
EmuSse41 (
  X86_DECODED_INSN  *In
  )
{
  CONST SSE41_ENTRY  *E;
  UINT8               A[16];
  UINT8               B[16];
  UINT8               Mask[16];
  UINT8               Bytes[16];
  UINT32              Flags;
  UINT32              Ctl;
  UINT64              GprValue;
  UINT64              GprIn;
  EFI_STATUS          Status;
  UINTN               i;
  UINTN               ReadBytes;

  if (In->Legacy.HasF2 || In->Legacy.HasF3 || !In->Legacy.Has66) {
    //
    // SSE4.1 is a 66-prefixed (mandatory prefix) encoding: an extra F2/F3
    // selects a different or undefined instruction, and the bare 0F 38 / 0F 3A
    // form is UNASSIGNED and must #UD (SDM Vol. 2A: every SSE4.1 table entry
    // carries the 66 mandatory prefix; the AES forms do the same check in
    // EmuAes).  Matching only map+opcode made a bare encoding execute as if
    // prefixed, masking guest bugs.  v42 (audit E): the Has66 test was present
    // in EmuSse41Matches (the CR0/CR4 gating classifier) but not here, so the
    // execution path still accepted the unassigned form.
    //
    return EFI_UNSUPPORTED;
  }
  E = EmuSse41Find (In);
  if (E == NULL) {
    return EFI_UNSUPPORTED;
  }
  //
  // PEXTRW 66 0F C5 is the register-only SSE2 form; ModRM.mod != 11 is #UD
  // (the m16 destination exists only in the 66 0F 3A 15 form).
  //
  if ((E->Map == 2) && (E->Opcode == 0xC5) && (In->Mod != 3)) {
    return EFI_UNSUPPORTED;
  }
  //
  // MOVNTDQA has no register form: ModRM.mod == 11 is #UD (Bochs's decoder
  // encodes it with ATTR_MOD_MEM for the same reason).
  //
  if ((E->Id == Sse41IdMovntdqa) && (In->Mod == 3)) {
    return EFI_UNSUPPORTED;
  }
  //
  // Type-4 m128 alignment.  MOVNTDQA is unconditional; the others are also
  // unconditional (V38A: MXCSR bits 16-31 are reserved, there is no
  // "mask misaligned" bit - see EmuMem128Aligned).  The Type-5 forms
  // (PMOVSX*/PMOVZX*, scalar and narrow memory operands) are never checked.
  //
  if ((In->Mod != 3) && (E->Align != SSE41_ALIGN_NONE)) {
    if ((In->MemAddr & 0x0F) != 0) {
      return EFI_DEVICE_ERROR;             // #GP(0)
    }
  }

  Flags    = 0;
  GprValue = 0;
  GprIn    = 0;
  Ctl      = EmuSse41Ctl (EmuGetMxcsr ());
  ZeroMem (A, sizeof (A));
  ZeroMem (B, sizeof (B));
  ZeroMem (Mask, sizeof (Mask));

  ReadBytes = (E->SrcBytes == 0) ? 16 : E->SrcBytes;

  //
  // Fetch the operands.  For the Extract shape ModR/M.reg is the XMM source
  // and ModR/M.rm the destination, so the destination's current value is
  // irrelevant; every other shape reads the destination XMM.
  //
  if (E->Shape == Sse41ShapeExtract) {
    X86GetXmm (In->Reg, B);
  } else {
    X86GetXmm (In->Reg, A);
    if (In->Mod == 3) {
      X86GetXmm (In->Rm, B);
    } else {
      Status = EmulatorReadGuestMemory (In->MemAddr, B, ReadBytes);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }
    if (E->Shape == Sse41ShapeBlendV) {
      X86GetXmm (0, Mask);
    }
  }
  if (E->Shape == Sse41ShapePinsr) {
    if (In->Mod == 3) {
      //
      // PINSRB/PINSRW take their source from a 32-bit GPR (the low byte /
      // word is used) and PINSRD/PINSRQ from a 32/64-bit GPR.  There is no
      // 8-bit register encoding here, so the SPL/BPL/SIL/DIL-versus-
      // AH/CH/DH/BH rule does not apply - Decode()'s REX.B extension of Rm
      // is exactly the GPR index the instruction names.
      //
      GprIn = X86GetGpr64 ((X86_GPR)In->Rm);
    } else {
      ZeroMem (Bytes, sizeof (Bytes));
      Status = EmulatorReadGuestMemory (In->MemAddr, Bytes, E->SrcBytes);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      for (i = 0; i < E->SrcBytes; i++) {
        GprIn |= (UINT64)Bytes[i] << (8 * i);
      }
    }
  }

  switch (E->Id) {
    case Sse41IdBlendPs:    Sse41BlendPs (A, B, (UINT8)In->Imm); break;
    case Sse41IdBlendPd:    Sse41BlendPd (A, B, (UINT8)In->Imm); break;
    case Sse41IdDpps:       Sse41Dpps (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdDppd:       Sse41Dppd (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdPextrb:     GprValue = Sse41Pextrb (B, (UINT8)In->Imm); break;
    case Sse41IdPextrw3A:   GprValue = Sse41Pextrw (B, (UINT8)In->Imm); break;
    case Sse41IdExtractps:  GprValue = Sse41Extractps (B, (UINT8)In->Imm); break;
    case Sse41IdPinsrb:     Sse41Pinsrb (A, (UINT32)GprIn, (UINT8)In->Imm); break;
    case Sse41IdInsertps:
      Sse41Insertps (A, B, (UINT8)In->Imm, (BOOLEAN)(In->Mod != 3));
      break;
    case Sse41IdMpsadbw:    Sse41Mpsadbw (A, B, (UINT8)In->Imm); break;
    case Sse41IdRoundPs:    Sse41RoundPs (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdRoundPd:    Sse41RoundPd (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdRoundSs:    Sse41RoundSs (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdRoundSd:    Sse41RoundSd (A, B, (UINT8)In->Imm, Ctl, &Flags); break;
    case Sse41IdBlendVpd:   Sse41BlendVpd (A, B, Mask); break;
    case Sse41IdBlendVps:   Sse41BlendVps (A, B, Mask); break;
    case Sse41IdPblendVb:   Sse41PblendVb (A, B, Mask); break;
    case Sse41IdPhminposuw: Sse41Phminposuw (A, B); break;
    case Sse41IdPackusdw:   Sse41Packusdw (A, B); break;
    case Sse41IdMovntdqa:   CopyMem (A, B, sizeof (A)); break;
    case Sse41IdPmaxsb:     Sse41Pmaxsb (A, B); break;
    case Sse41IdPmaxsd:     Sse41Pmaxsd (A, B); break;
    case Sse41IdPmaxud:     Sse41Pmaxud (A, B); break;
    case Sse41IdPmaxuw:     Sse41Pmaxuw (A, B); break;
    case Sse41IdPminsb:     Sse41Pminsb (A, B); break;
    case Sse41IdPminsd:     Sse41Pminsd (A, B); break;
    case Sse41IdPminud:     Sse41Pminud (A, B); break;
    case Sse41IdPminuw:     Sse41Pminuw (A, B); break;
    case Sse41IdPmovsxbw:   Sse41Pmovsxbw (A, B); break;
    case Sse41IdPmovsxbd:   Sse41Pmovsxbd (A, B); break;
    case Sse41IdPmovsxbq:   Sse41Pmovsxbq (A, B); break;
    case Sse41IdPmovsxwd:   Sse41Pmovsxwd (A, B); break;
    case Sse41IdPmovsxwq:   Sse41Pmovsxwq (A, B); break;
    case Sse41IdPmovsxdq:   Sse41Pmovsxdq (A, B); break;
    case Sse41IdPmovzxbw:   Sse41Pmovzxbw (A, B); break;
    case Sse41IdPmovzxbd:   Sse41Pmovzxbd (A, B); break;
    case Sse41IdPmovzxbq:   Sse41Pmovzxbq (A, B); break;
    case Sse41IdPmovzxwd:   Sse41Pmovzxwd (A, B); break;
    case Sse41IdPmovzxwq:   Sse41Pmovzxwq (A, B); break;
    case Sse41IdPmovzxdq:   Sse41Pmovzxdq (A, B); break;
    case Sse41IdPmuldq:     Sse41Pmuldq (A, B); break;
    case Sse41IdPinsrw:     Sse41Pinsrw (A, (UINT32)GprIn, (UINT8)In->Imm); break;
    case Sse41IdPextrwC5:   GprValue = Sse41Pextrw (B, (UINT8)In->Imm); break;
    default:
      return EFI_UNSUPPORTED;
  }

  if (E->Fp) {
    Status = EmuSse41ApplyFpFlags (Flags);
    if (EFI_ERROR (Status)) {
      //
      // Unmasked SIMD FP exception: the instruction faults and leaves its
      // destination unmodified.
      //
      return Status;
    }
  }

  //
  // Commit.
  //
  if (E->Shape == Sse41ShapeExtract) {
    if (In->Mod == 3) {
      X86SetGpr32 ((X86_GPR)In->Rm, (UINT32)GprValue);
    } else {
      ZeroMem (Bytes, sizeof (Bytes));
      for (i = 0; i < E->DstBytes; i++) {
        Bytes[i] = (UINT8)(GprValue >> (8 * i));
      }
      Status = EmulatorWriteGuestMemory (In->MemAddr, Bytes, E->DstBytes);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }
  } else {
    X86SetXmm (In->Reg, A);
  }

  return EFI_SUCCESS;
}

// ===========================================================================
// XMM architectural guards (SDM Vol. 2: each SSE/SSE4/AES/PCLMUL instruction
// raises #UD when CR0.EM=1 or CR4.OSFXSR=0, and #NM when CR0.TS=1).
//
// This matters for Windows: it uses CR0.TS for lazy kernel FPU state, so an
// emulated XMM instruction that ignores TS corrupts XMM state across context
// switches.  The guard must NOT apply to the GPR-only instructions the same
// #UD path emulates (POPCNT, CRC32, MOVBE, RDRAND, RDSEED): those are not
// affected by TS/EM/OSFXSR and must keep working with any control state.
//
// The classification is a positive list of exactly the XMM forms EmulateOne
// can handle; an unknown #UD keeps its #UD (it is not ours to guard).
// ===========================================================================
STATIC
BOOLEAN
EmulatorInsnUsesXmm (
  CONST X86_DECODED_INSN  *In
  )
{
  //
  //
  // The SSE4.1 table is the authoritative list for those 41 opcodes: whatever
  // EmuSse41() will execute must also be gated on CR0.EM / CR4.OSFXSR /
  // CR0.TS, and nothing else may be.  (This keeps the two lists from drifting:
  // the in-guest KAT checks that every table entry is recognised, and this
  // check makes sure every recognised entry is guarded.)
  //
  if (EmuSse41Matches (In)) {
    return TRUE;
  }

  //
  // The remaining XMM forms this emulator implements carry the 0x66 prefix;
  // the GPR-only ones (POPCNT F3, CRC32 F2, MOVBE, RDRAND/RDSEED) do not.
  //
  if (!In->Legacy.Has66) {
    return FALSE;
  }

  switch (In->Map) {
    case 3:   // 0F 38 - all the 0F 38 forms (PCMPEQQ/PCMPGTQ/PTEST/PMULLD/AES*)
      return (BOOLEAN)((In->Opcode == 0x17) ||   // PTEST
                       (In->Opcode == 0x29) ||   // PCMPEQQ
                       (In->Opcode == 0x37) ||   // PCMPGTQ
                       (In->Opcode == 0x40) ||   // PMULLD
                       ((In->Opcode >= 0xDB) && (In->Opcode <= 0xDF))); // AES*
    case 4:   // 0F 3A
      return (BOOLEAN)((In->Opcode == 0x0E) ||   // PBLENDW
                       (In->Opcode == 0x16) ||   // PEXTRD
                       (In->Opcode == 0x22) ||   // PINSRD
                       (In->Opcode == 0x44) ||   // PCLMULQDQ
                       (In->Opcode == 0xDF) ||   // AESKEYGENASSIST
                       ((In->Opcode >= 0x60) && (In->Opcode <= 0x63))); // PCMPxSTRx
    default:
      return FALSE;
  }
}

STATIC
BOOLEAN
EmulatorInsnUsesXsave (
  CONST X86_DECODED_INSN  *In,
  OUT BOOLEAN             *MemoryForm
  )
{
  *MemoryForm = FALSE;
  if (In->Map != 2) {
    return FALSE;
  }
  //
  // XGETBV (0F 01 D0) / XSETBV (0F 01 D1).  These have no ModR/M; the decoder
  // reads the trailing byte as one, giving Mod=3, Reg=2, Rm=0/1 - the same
  // unique signature Xsave.c dispatches on.
  //
  if ((In->Opcode == 0x01) && (In->Mod == 3) && (In->Reg == 2) &&
      ((In->Rm == 0) || (In->Rm == 1))) {
    return TRUE;
  }
  //
  // XSAVE (0F AE /4), XRSTOR (0F AE /5) and XSAVEOPT (0F AE /6): memory forms.
  //
  if ((In->Opcode == 0xAE) && (In->Mod != 3) &&
      ((In->Reg == 4) || (In->Reg == 5) || (In->Reg == 6))) {
    *MemoryForm = TRUE;
    return TRUE;
  }
  return FALSE;
}

STATIC
EFI_STATUS
EmulatorCheckXmmGuards (
  CONST X86_DECODED_INSN  *In
  )
{
  UINT64   Cr0;
  UINT64   Cr4;
  BOOLEAN  UsesXmm;
  BOOLEAN  XsaveMemoryForm;

  //
  // Two positive lists: the SSE/XMM instructions and the XSAVE family.  The
  // XSAVE family is guarded by CR4.OSXSAVE (and CR0.TS for the memory forms),
  // NOT by the CR0.EM/OSFXSR/TS rules of the SSE forms: the audit found it
  // completely unguarded, so an emulated XSAVE ignored CR0.TS and
  // XGETBV/XSETBV ran with the guest's CR4.OSXSAVE=0.
  //
  UsesXmm = EmulatorInsnUsesXmm (In);
  XsaveMemoryForm = FALSE;
  if (!UsesXmm && !EmulatorInsnUsesXsave (In, &XsaveMemoryForm)) {
    return EFI_SUCCESS;
  }

  if (mTestCtrlValid) {
    Cr0 = mTestCr0;
    Cr4 = mTestCr4;
  } else {
    //
    // Read the architectural state the processor is actually running with,
    // per exit.  With no VMCS (the synthetic KAT harness runs with VMX off)
    // there is no guest state to enforce.
    //
    // CR4 must come from the guest-VISIBLE view (the read shadow), not from
    // VMCS_GUEST_CR4: OSXSAVE is host-owned in VMCS_CR4_GUEST_HOST_MASK
    // because this host has no XSAVE, so the real field always reads 0 while
    // the guest's own `mov cr4` lives in the shadow.  Reading the real field
    // here made every XGETBV/XSAVE/XRSTOR/XSETBV #UD even after the guest had
    // correctly enabled OSXSAVE - the exact failure mode that advertising
    // XSAVE was meant to fix.
    //
    Cr4 = 0;
    if (EFI_ERROR (VmxRead (VMCS_GUEST_CR0, &Cr0))) {
      //
      // v48 (audit L-01): fail CLOSED when VMX is actually running: a failed
      // VMREAD used to skip the CR0.EM / CR4.OSFXSR #UD checks and the
      // CR0.TS #NM check, letting the emulator clobber XMM state the guest's
      // #NM handler was supposed to save.  The dispatcher turns
      // EFI_DEVICE_ERROR into a guest #GP.
      //
      // EXCEPTION: the synthetic boot KAT harness runs with VMX OFF (there is
      // no VMCS to read) and drives the emulator directly.  That is not a
      // fail-open case; there is no guest state to enforce.  Distinguish it by
      // this CPU's VmxOn flag instead of by "the VMREAD failed".
      //
      UINTN  GuardCpu = VmxGetCurrentCpuIndex ();

      if ((GuardCpu >= SSE42HV_MAX_VCPU) || !gVmxContext[GuardCpu].VmxOn) {
        return EFI_SUCCESS;
      }
      return EFI_DEVICE_ERROR;
    }
    Cr4 = VmxGetGuestCr4View ();
  }

  if (!UsesXmm) {
    //
    // XSAVE / XSAVEOPT / XRSTOR / XGETBV / XSETBV: #UD when CR4.OSXSAVE=0
    // (SDM).  #NM when CR0.TS=1 applies to the memory forms (XSAVE/XRSTOR
    // manage x87/SSE state); XGETBV/XSETBV do not touch it.
    //
    if ((Cr4 & CR4_OSXSAVE) == 0) {
      return EMULATOR_STATUS_UD;
    }
    if (XsaveMemoryForm && ((Cr0 & CR0_TS) != 0)) {
      return EMULATOR_STATUS_NM;
    }
    return EFI_SUCCESS;
  }

  //
  // #UD has priority over #NM (SDM exception priority), and for SSE
  // instructions CR0.EM - unlike for x87 - is a #UD condition, as is
  // CR4.OSFXSR=0.
  //
  if (((Cr0 & CR0_EM) != 0) || ((Cr4 & CR4_OSFXSR) == 0)) {
    return EMULATOR_STATUS_UD;
  }
  if ((Cr0 & CR0_TS) != 0) {
    return EMULATOR_STATUS_NM;
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// Top-level dispatch.
// ===========================================================================
STATIC
EFI_STATUS
EmulateOne (
  X86_DECODED_INSN  *In
  )
{
  EFI_STATUS  Status;

  VMX_BENCH_OP (VmxBenchOpEmulateOne);
  Status = EmulatorCheckXmmGuards (In);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EmuPopcnt (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuCrc32 (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPcmpeqq (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPcmpgtq (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPtest (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPmulld (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPblendw (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  //
  // SSE4.1 (41 opcodes) plus the SSE2 PINSRW/PEXTRW forms.  Placed before
  // PINSRD/PEXTRD so the shared 0F 3A 16/22 bytes keep going to those two
  // handlers (they also implement the REX.W pinsrq/pextrq forms).
  //
  Status = EmuSse41 (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPinsrd (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPextrd (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPcmpxstr (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  //
  // AES-NI / PCLMULQDQ / RDRAND / RDSEED / MOVBE - the crypto + RNG
  // tier hidden from CPUID (CpuidGuestEcx()) and absent on the host.
  // Algorithms are verified against FIPS-197 KATs in
  // scripts/verify_crypto.py.
  //
  Status = EmuCryptoEmulate (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  //
  // XSAVE family - XSAVE/XRSTOR/XGETBV/XSETBV.  These are checked
  // last because the host lacks the hardware; the SSE4.2 emulators
  // above never match these opcodes anyway, but it is clearer to
  // keep the XSAVE dispatch grouped.
  //
  Status = XsaveEmulate (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  return EFI_UNSUPPORTED;
}

EFI_STATUS
EmulatorEmulateStream (
  IN CONST UINT8  *InsnBytes,
  IN UINTN        InsnBytesLength
  )
{
  X86_DECODED_INSN  Insn;
  EFI_STATUS        Status;

  if ((InsnBytes == NULL) || (InsnBytesLength == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  //
  // The caller owns the decode mode here: the KAT sets 16-bit mode for the
  // VM86 vectors and long mode for everything else, and forcing it back to
  // long mode inside this helper silently defeated those vectors.
  //
  // The decoder's fetch buffer is larger than the architectural maximum while
  // KAT callers pass arrays as short as 3-6 bytes.  Zero-pad and copy only what
  // the caller owns, limited to the bytes the decoder may legally consume: a
  // blind CopyMem of the whole scratch area read past the end of those arrays.
  //
  ZeroMem (mInsn, sizeof (mInsn));
  CopyMem (mInsn, InsnBytes, MIN (InsnBytesLength, (UINTN)X86_INSN_FETCH_LEN));

  Status = Decode (&Insn);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mLastDecodeRex  = Insn.Rex;
  mLastDecodeMode = EmulatorGetDecodeMode ();

  Status = EmulateOne (&Insn);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Advance guest RIP past the emulated instruction.
  //
  gGuestCurrent->OrigRip += Insn.Length;
  return EFI_SUCCESS;
}

EFI_STATUS
EmulatorEmulate (
  VOID
  )
{
  UINT8 Bytes[X86_INSN_FETCH_LEN];
  UINTN Available;
  UINTN First;
  EFI_STATUS Status;
  X86_DECODED_INSN Decoded;

  if (VmxGetCurrentCpuIndex () >= SSE42HV_MAX_VCPU) {
    return EFI_DEVICE_ERROR;
  }
  VMX_BENCH_START (VmxBenchSlotEmuFetch);
  //
  // Pick the decoder mode from the guest's CS (V32/B1).  Access-rights bit 13
  // is L and bit 14 is D/B (SDM Vol. 3C 24.4.1):
  //   L=1            -> long mode (the Windows/Wolfdale 64-bit guest);
  //   L=0, D=1       -> 32-bit protected / IA-32e *compatibility* mode (WOW64,
  //                     the firmware's 32-bit SIPI and S3 phases);
  //   L=0, D=0       -> 16-bit protected mode or VM86 (BIOS thunks).
  // The middle case used to be decoded as long mode, which turned its
  // absolute [disp32] operands into RIP-relative ones.
  //
  // V41/G: the instruction FETCH is a linear address, not an offset.  Guest
  // RIP is CS-relative; only in long mode is CS.base architecturally zero
  // (and ignored), so a non-flat 16/32-bit CS must have its base added before
  // the page walk.  The old code fetched from OrigRip directly, so an emulated
  // instruction behind a segmented CS executed the bytes at the wrong linear
  // address.  OrigRip itself stays the offset: RIP-relative addressing and the
  // RIP advance are defined on it.
  //
  UINT64  FetchLinear;
  UINT64  CsBase = 0;
  {
    UINTN  CsAr = 0;
    UINT8  Mode = X86_DECODE_MODE_64;

    if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr))) {
      if ((CsAr & BIT13) != 0) {
        Mode = X86_DECODE_MODE_64;
      } else if ((CsAr & BIT14) != 0) {
        Mode = X86_DECODE_MODE_32;
      } else {
        Mode = X86_DECODE_MODE_16;
      }
    }
    EmulatorSetDecodeMode (Mode);
    if ((Mode != X86_DECODE_MODE_64) &&
        (VmxRead (VMCS_GUEST_CS_BASE, &CsBase) != EFI_SUCCESS)) {
      //
      // Without the base the fetch address is not knowable.  Do not guess:
      // the caller reports the failure instead of executing bytes from the
      // wrong linear address.
      //
      VMX_BENCH_STOP (VmxBenchSlotEmuFetch);
      return EFI_DEVICE_ERROR;
    }
  }
  FetchLinear = CsBase + gGuestCurrent->OrigRip;

  // Fetch through the guest page tables.  First read to the end of the
  // current page; if the instruction may cross a page, fetch the second
  // page separately.  Zero padding is safe for the decoder, then the
  // decoded length is checked against the bytes actually fetched.
  ZeroMem (Bytes, sizeof (Bytes));
  First = 0x1000 - (UINTN)(FetchLinear & 0xFFF);
  if (First > 15) First = 15;
  Status = EmulatorFetchGuestInstruction (FetchLinear, Bytes, First);
  if (EFI_ERROR (Status)) {
    VMX_BENCH_STOP (VmxBenchSlotEmuFetch);
    return Status;
  }
  Available = First;
  if (Available < 15) {
    Status = EmulatorFetchGuestInstruction (FetchLinear + Available,
                                            Bytes + Available, 15 - Available);
    if (EFI_ERROR (Status)) {
      // Let the decoder determine the instruction length from bytes on
      // the first page; if it extends across the faulting boundary the
      // caller injects the pending guest #PF.
    } else {
      Available = 15;
    }
  }
  CopyMem (mInsn, Bytes, sizeof (Bytes));
  VMX_BENCH_STOP (VmxBenchSlotEmuFetch);

  VMX_BENCH_START (VmxBenchSlotEmuDecode);
  Status = Decode (&Decoded);
  VMX_BENCH_STOP (VmxBenchSlotEmuDecode);
  if (EFI_ERROR (Status)) {
    //
    // v48 (audit L-02): the second-page fetch above is speculative.  If it
    // faulted, the walker recorded a pending #PF; but the decoder rejected the
    // instruction entirely, so the instruction never touched that page.  Drop
    // the speculative fault - otherwise the dispatcher delivers a spurious
    // guest #PF for a page the instruction never accessed.  The real
    // page-crossing case is the length check below: Decode succeeds and
    // Length > Available keeps the pending fault.
    //
    EmulatorClearPendingFault ();
    return Status;
  }
  if (Decoded.Length > Available) return EFI_NO_MAPPING;
  EmulatorClearPendingFault ();
  VMX_BENCH_START (VmxBenchSlotEmuExec);
  Status = EmulateOne (&Decoded);
  VMX_BENCH_STOP (VmxBenchSlotEmuExec);
  if (EFI_ERROR (Status)) return Status;
  gGuestCurrent->OrigRip += Decoded.Length;
  return EFI_SUCCESS;
}
