/** @file
  VM-exit path microbenchmark and component instrumentation.

  This is a MEASUREMENT instrument, not a feature: the shipped tree builds it
  out (SSE42HV_EXIT_BENCH == 0, the default), so every hook below expands to
  nothing and the production image contains no probe code at all.
  `tools\build_v35.ps1 -Profile bench` rewrites the DSC's -DSSE42HV_EXIT_BENCH=0
  to 1, which compiles the hooks in.

  What it measures (all on the real exit path, no synthetic stand-in):

    * an exit STORM - a guest-mode loop of real PCMPISTRI instructions, each of
      which takes the architectural #UD -> VM exit -> EmulatorEmulate -> VMRESUME
      route that ntoskrnl's string code takes on the Windows boot.  The host wall
      time of the storm (taken outside the guest, from the serial markers) is the
      per-exit cost;
    * the per-exit COUNT of every primitive on that path (CPUID, RDMSR, VMREAD,
      VMWRITE, page walk, page-walk data access, decode, FXSAVE/FXRSTOR);
    * the HOST cost of ONE of each primitive, measured by calibration loops in
      VMX root before the launch (where the same instructions execute without a
      VM exit in between);
    * tsc-timed sections of the dispatcher, so the *shape* of the handler is
      visible even though a Bochs tsc tick is one emulated instruction and
      therefore not a host-time unit (see docs/V35_EXIT_PROFILE.md).

  The per-component microsecond table in the report is
  count-per-exit x host-cost-per-primitive, and it is cross-checked two ways:
  the sum is compared against the measured whole-exit cost, and each top
  component is ablated at run time (mVmxBenchSkip) so the predicted and the
  measured delta are both numbers.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef SSE42HV_VMX_BENCH_H
#define SSE42HV_VMX_BENCH_H

#ifndef SSE42HV_EXIT_BENCH
#define SSE42HV_EXIT_BENCH  0
#endif

//
// Run-time ablation bits: a storm phase sets one (or two) of these so the
// named component is skipped for that phase only.  The measured difference
// between the base phase and the ablated phase is that component's host cost.
// Only the bench build can do this; a shipped build has no code for it.
//
#define VMX_BENCH_SKIP_BRACKET    0x0001u
#define VMX_BENCH_SKIP_FLIGHT     0x0002u
#define VMX_BENCH_SKIP_FPU        0x0004u
#define VMX_BENCH_SKIP_ENTRYINFO  0x0008u
#define VMX_BENCH_SKIP_PREPARE    0x0010u
#define VMX_BENCH_SKIP_WBCHECK    0x0020u
#define VMX_BENCH_SKIP_SAMPLE     0x0040u
//
// Not a "skip": for one storm phase, zero the host-stack pool base, which
// forces BOTH the trampoline and the C resolvers back onto their CPUID/RDMSR
// slow paths.  That phase is the "before" arm of the CPU-index optimisation,
// measured in the same run, on the same image, at the same guest state - the
// only difference is the resolver.
//
#define VMX_BENCH_FORCE_SLOW_INDEX 0x0080u
//
// Bypass the instruction-fetch translation cache for one storm phase.  The
// phase is adjacent to the base phase, so (nocache - base) is exactly the
// cache's saving in the same run, on the same image, at the same guest state.
// It is a *bypass*, not a flush: the entries stay valid, the fetch just walks.
//
#define VMX_BENCH_SKIP_FETCH       0x0100u

//
// Primitive counters.  One increment per occurrence on the hot path.
//
typedef enum {
  VmxBenchOpCpuIndex = 0,     // VmxGetCurrentCpuIndex() calls
  VmxBenchOpGuestState,       // gGuestCurrent / VmxGetCurrentGuestState() calls
  VmxBenchOpCpuid,            // raw CPUID instructions issued by the above
  VmxBenchOpRdmsr,            // raw RDMSR instructions (IA32_GS_BASE probes)
  VmxBenchOpVmRead,           // VmxRead() wrapper calls
  VmxBenchOpVmWrite,          // VmxWrite() wrapper calls
  VmxBenchOpVmExit,           // VmxExitDispatch() entries
  VmxBenchOpFetch,            // instruction-fetch page walks
  VmxBenchOpData,             // data-operand page walks
  VmxBenchOpPagingState,      // EmulatorGetPagingState() calls
  VmxBenchOpDecode,           // Decode() calls
  VmxBenchOpEmulateOne,       // EmulateOne() calls
  VmxBenchOpPcmpxstr,         // PCMPxSTRx executions
  VmxBenchOpFxSave,           // FXSAVE64
  VmxBenchOpFxRestore,        // FXRSTOR64
  VmxBenchOps
} VMX_BENCH_OP;

//
// tsc-timed sections.  In a Bochs rig the tsc advances once per emulated
// instruction, so these numbers are *instruction work*, not host time; they
// say where the handler's instructions go, and the host-time table comes from
// the counters x the calibrated primitive costs.
//
typedef enum {
  VmxBenchSlotDispatch = 0,   // whole VmxExitDispatch()
  VmxBenchSlotDispEntry,      // prologue: index, CR2, CR8, shadow snapshot
  VmxBenchSlotFpuSave,
  VmxBenchSlotFpuRestore,
  VmxBenchSlotExitReason,     // EXIT_REASON read + account + flight record
  VmxBenchSlotMiscPre,        // fresh-launch window, VM86 unpark, trace
  VmxBenchSlotHandler,        // HandleException() and the other handlers
  VmxBenchSlotBracketBegin,
  VmxBenchSlotBracketEnd,
  VmxBenchSlotEntryInfo,      // entry-interrupt-information read/clear
  VmxBenchSlotPrepareEntry,   // VmxPrepareGuestEntryMode()
  VmxBenchSlotWriteBack,      // guest RIP/RFLAGS/RSP write-back (+ sampler)
  VmxBenchSlotTailFinal,      // VM86 arm, root NMI, CR8, slot clear
  VmxBenchSlotUdPre,          // HandleException: up to the emulator call
  VmxBenchSlotEmulator,       // EmulatorEmulate()
  VmxBenchSlotUdPost,         // post-emulation VMCS writes
  VmxBenchSlotEmuFetch,       // instruction fetch + decode-mode VMREAD
  VmxBenchSlotEmuDecode,      // Decode()
  VmxBenchSlotEmuExec,        // EmulateOne()
  VmxBenchSlotEmuPaging,      // EmulatorGetPagingState()
  VmxBenchSlotEmuXferFetch,   // instruction-fetch transfers
  VmxBenchSlotEmuXferData,    // data-operand transfers
  VmxBenchSlots
} VMX_BENCH_SLOT;

#if SSE42HV_EXIT_BENCH

extern BOOLEAN  mVmxBenchOn;
extern UINT32   mVmxBenchSkip;
extern UINT64   mVmxBenchTsc[VmxBenchSlots];
extern UINT64   mVmxBenchSlotCount[VmxBenchSlots];
extern UINT64   mVmxBenchOps[VmxBenchOps];

#endif   // SSE42HV_EXIT_BENCH

//
// Operand block for the memory-form storm (16 bytes really used).  It lives in
// this driver's data, which is guest memory too: the emulator's page walker
// translates the address through the guest page tables exactly like a Windows
// operand, so the memory form exercises the real data path.
//
// Defined in EVERY build: VmxExitAsm.S's storm helper references the symbol
// unconditionally, so leaving it inside the bench-only block would break the
// link of a shipped image for a helper nobody calls.
//
extern UINT8  mVmxBenchStormBuf[64];

#if SSE42HV_EXIT_BENCH

VOID
VmxBenchStart (
  IN UINTN  Slot
  );

VOID
VmxBenchStop (
  IN UINTN  Slot
  );

VOID
VmxBenchOp (
  IN UINTN  Op
  );

#define VMX_BENCH_START(Slot)   do { if (mVmxBenchOn) { VmxBenchStart (Slot); } } while (0)
#define VMX_BENCH_STOP(Slot)    do { if (mVmxBenchOn) { VmxBenchStop  (Slot); } } while (0)
#define VMX_BENCH_OP(Op)        do { if (mVmxBenchOn) { VmxBenchOp    (Op);   } } while (0)
#define VMX_BENCH_SKIPPED(What) ((mVmxBenchOn) && ((mVmxBenchSkip & (What)) != 0))
#define VMX_BENCH_ACTIVE()      (mVmxBenchOn)

#else

#define VMX_BENCH_START(Slot)   do { } while (0)
#define VMX_BENCH_STOP(Slot)    do { } while (0)
#define VMX_BENCH_OP(Op)        do { } while (0)
#define VMX_BENCH_SKIPPED(What) (FALSE)
#define VMX_BENCH_ACTIVE()      (FALSE)

#endif   // SSE42HV_EXIT_BENCH

//
// The two bench entry points.  Both exist in every build and are no-ops
// unless SSE42HV_EXIT_BENCH is 1.
//
//   VmxBenchCalibrate () - VMX ROOT, after the BSP VMCS is current and before
//                          VMLAUNCH: per-primitive host cost by calibration.
//   VmxBenchStorm ()     - GUEST (non-root), e.g. the ReadyToBoot callback:
//                          the PCMPISTRI exit storm and the per-exit counters.
//
VOID
VmxBenchCalibrate (
  VOID
  );

VOID
VmxBenchStorm (
  VOID
  );

//
// Assembly helper (VmxExitAsm.S): run `count` PCMPISTRI instructions in the
// guest.  mode 0 = register form (the exact bytes Windows runs,
// 66 0F 3A 63 C8 41), mode 1 = memory form with [rdx] as the second operand.
//
UINT64
EFIAPI
VmxAsmPcmpistriStorm (
  IN UINTN  Count,
  IN UINTN  Mode
  );

#endif   // SSE42HV_VMX_BENCH_H
