/** @file
  VM-exit path microbenchmark and per-primitive instrumentation.

  See VmxBench.h for what this is and why it exists.  Everything here is
  compiled out unless SSE42HV_EXIT_BENCH is 1 (tools\build_v35.ps1 -Profile
  bench); a shipped image contains none of it.

  Two entry points, both called from DxeMain.c:

    VmxBenchCalibrate ()  - VMX root, BSP VMCS current, before VMLAUNCH.
                            Runs N iterations of each primitive that the exit
                            path uses, printing one marker per primitive.  The
                            driver cannot read a host clock, so the *host* cost
                            of each primitive is taken outside the guest: the
                            par-rig watcher timestamps the serial markers and
                            the intervals are the loop wall times.
    VmxBenchStorm ()      - guest mode (ReadyToBoot callback).  Runs K
                            PCMPISTRI exit storms, each with a different
                            component ablated (mVmxBenchSkip), printing one
                            marker before each.  The host interval between two
                            markers is that phase's wall time, so the base
                            phase gives the per-exit cost and each ablation
                            phase gives that component's share of it.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Register/Intel/Msr.h>
#include "VmxExit.h"
#include "Emulator.h"
#include "GuestMemory.h"
#include "Internal.h"
#include "VmxBench.h"

//
// Always defined: VmxExitAsm.S's storm helper references it in every build (a
// shipped image links the helper even though nothing calls it).
//
UINT8  mVmxBenchStormBuf[64] = {
  0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
  0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0x0F,
  0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
  0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
};

#if SSE42HV_EXIT_BENCH

BOOLEAN  mVmxBenchOn   = FALSE;
UINT32   mVmxBenchSkip = 0;
UINT64   mVmxBenchTsc[VmxBenchSlots];
UINT64   mVmxBenchSlotCount[VmxBenchSlots];
UINT64   mVmxBenchOps[VmxBenchOps];

STATIC UINT64  mVmxBenchStartTsc[VmxBenchSlots];


STATIC volatile UINT64  mCalSink;
STATIC UINT8            mCalFxArea[512] __attribute__ ((aligned (16)));
STATIC UINT8            mCalInsn[16] = { 0x66, 0x0F, 0x3A, 0x63, 0xC8, 0x41 };

VOID
VmxBenchStart (
  IN UINTN  Slot
  )
{
  if (Slot < VmxBenchSlots) {
    mVmxBenchStartTsc[Slot] = AsmReadTsc ();
  }
}

VOID
VmxBenchStop (
  IN UINTN  Slot
  )
{
  if (Slot < VmxBenchSlots) {
    mVmxBenchTsc[Slot] += AsmReadTsc () - mVmxBenchStartTsc[Slot];
    mVmxBenchSlotCount[Slot]++;
  }
}

VOID
VmxBenchOp (
  IN UINTN  Op
  )
{
  if (Op < VmxBenchOps) {
    mVmxBenchOps[Op]++;
  }
}

// ===========================================================================
// Primitive calibration (VMX root, no VM exits in the loop).
// ===========================================================================

typedef enum {
  CalNull0 = 0,
  CalNull1,
  CalTsc,
  CalCpuid1,
  CalCpuid0B,
  CalRdmsrGs,
  CalVmread,
  CalVmwrite,
  CalVmxRead,
  CalVmxWrite,
  CalCpuIndex,
  CalGuestState,
  CalFxSave,
  CalFxRestore,
  CalEmuStream,
  CalFetch,
  CalDataRead,
  CalKinds
} CAL_KIND;

typedef struct {
  CAL_KIND      Kind;
  CONST CHAR8   *Name;
  UINTN         Iters;
} CAL_ITEM;

//
// Iteration counts are chosen so every loop lasts long enough that the serial
// marker (about 2-4 ms at 115200 baud on this rig) is a small fraction of the
// interval, while the whole block stays inside a few seconds.
//
STATIC CONST CAL_ITEM  mCalItems[] = {
  { CalNull0,     "null0",     0 },        // marker cost
  { CalNull1,     "null1",     0 },        // marker cost again (check)
  { CalTsc,       "tsc",       1000000 },
  { CalCpuid1,    "cpuid1",    200000 },
  { CalCpuid0B,   "cpuid0b",   200000 },
  { CalRdmsrGs,   "rdmsr_gs",  200000 },
  { CalVmread,    "vmread",    200000 },
  { CalVmwrite,   "vmwrite",   200000 },
  { CalVmxRead,   "vmxread",   200000 },
  { CalVmxWrite,  "vmxwrite",  200000 },
  { CalCpuIndex,  "cpuindex",  200000 },
  { CalGuestState,"gueststate",200000 },
  { CalFxSave,    "fxsave",    200000 },
  { CalFxRestore, "fxrestore", 200000 },
  { CalEmuStream, "emustream", 50000  },
  { CalFetch,     "fetch",     50000  },
  { CalDataRead,  "dataread",  50000  },
};

STATIC
VOID
VmxBenchCalLoop (
  IN CAL_KIND  Kind,
  IN UINTN     Iters
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT64  V;
  UINTN   i;
  UINTN   SavedRip;

  Eax = 0;
  Ebx = 0;
  Ecx = 0;
  Edx = 0;
  V   = 0;

  switch (Kind) {
    case CalCpuid1:
      for (i = 0; i < Iters; i++) {
        AsmCpuid (0x1, &Eax, &Ebx, &Ecx, &Edx);
        mCalSink += Eax + Ebx + Ecx + Edx;
      }
      break;

    case CalCpuid0B:
      for (i = 0; i < Iters; i++) {
        AsmCpuidEx (0xB, 1, &Eax, &Ebx, &Ecx, &Edx);
        mCalSink += Edx;
      }
      break;

    case CalRdmsrGs:
      for (i = 0; i < Iters; i++) {
        mCalSink += AsmReadMsr64 (MSR_IA32_GS_BASE);
      }
      break;

    case CalVmread:
      for (i = 0; i < Iters; i++) {
        (VOID)AsmVmread (VMCS_RO_EXIT_REASON, &V);
        mCalSink += V;
      }
      break;

    case CalVmwrite:
      (VOID)AsmVmread (VMCS_CTRL_ENTRY_INSTR_LENGTH, &V);
      for (i = 0; i < Iters; i++) {
        (VOID)AsmVmwrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, V);
      }
      break;

    case CalVmxRead:
      for (i = 0; i < Iters; i++) {
        UINTN  Out = 0;
        (VOID)VmxRead (VMCS_RO_EXIT_REASON, &Out);
        mCalSink += Out;
      }
      break;

    case CalVmxWrite:
      (VOID)AsmVmread (VMCS_CTRL_ENTRY_INSTR_LENGTH, &V);
      for (i = 0; i < Iters; i++) {
        (VOID)VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, (UINTN)V);
      }
      break;

    case CalCpuIndex:
      for (i = 0; i < Iters; i++) {
        mCalSink += VmxGetCurrentCpuIndex ();
      }
      break;

    case CalGuestState:
      for (i = 0; i < Iters; i++) {
        mCalSink += (UINTN)VmxGetCurrentGuestState ();
      }
      break;

    case CalFxSave:
      for (i = 0; i < Iters; i++) {
        VmxFxSave64 (mCalFxArea);
      }
      break;

    case CalFxRestore:
      for (i = 0; i < Iters; i++) {
        VmxFxRestore64 (mCalFxArea);
      }
      break;

    case CalEmuStream:
      SavedRip = (UINTN)gGuestCurrent->OrigRip;
      for (i = 0; i < Iters; i++) {
        (VOID)EmulatorEmulateStream (mCalInsn, sizeof (mCalInsn));
      }
      gGuestCurrent->OrigRip = SavedRip;
      break;

    case CalFetch:
      for (i = 0; i < Iters; i++) {
        (VOID)EmulatorFetchGuestInstruction (
                (UINT64)(UINTN)mVmxBenchStormBuf, mCalFxArea, 15);
      }
      break;

    case CalDataRead:
      for (i = 0; i < Iters; i++) {
        (VOID)EmulatorReadGuestMemory (
                (UINT64)(UINTN)mVmxBenchStormBuf, mCalFxArea, 16);
      }
      break;

    case CalTsc:
    case CalNull0:
    case CalNull1:
    default:
      for (i = 0; i < Iters; i++) {
        mCalSink += AsmReadTsc ();
      }
      break;
  }
}

VOID
VmxBenchCalibrate (
  VOID
  )
{
  UINTN      Index;
  UINTN      SavedGsBase;
  EFI_STATUS FetchStatus;
  EFI_STATUS DataStatus;
  EFI_STATUS EmuStatus;

  if (FixedPcdGet32 (PcdSse42HvExitBenchCount) == 0) {
    return;
  }

  //
  // FXSAVE/FXRSTOR calibration replaces the live FPU image with mCalFxArea, so
  // snapshot the real one first and put it back at the end.  (The driver uses
  // no x87 and is compiled -mno-sse; the firmware around us might.)
  //
  VmxFxSave64 (mCalFxArea);

  FetchStatus = EmulatorFetchGuestInstruction (
                  (UINT64)(UINTN)mVmxBenchStormBuf, mCalFxArea, 15);
  DataStatus  = EmulatorReadGuestMemory (
                  (UINT64)(UINTN)mVmxBenchStormBuf, mCalFxArea, 16);
  EmuStatus   = EmulatorEmulateStream (mCalInsn, sizeof (mCalInsn));

  DEBUG ((
    DEBUG_ERROR,
    "[THRU] CALSTART bench=1 count=%lu fetch=%r data=%r emu=%r\n",
    (UINT64)FixedPcdGet32 (PcdSse42HvExitBenchCount),
    FetchStatus, DataStatus, EmuStatus
    ));

  //
  // The exit path resolves gGuestCurrent through HOST_GS_BASE.  Before the
  // first VMLAUNCH that base is the firmware's, so point it at this CPU's slot
  // for the calibration - otherwise the loop measures the CPUID fallback
  // instead of the RDMSR fast path the exit handler actually takes.
  //
  SavedGsBase = (UINTN)AsmReadMsr64 (MSR_IA32_GS_BASE);
  AsmWriteMsr64 (MSR_IA32_GS_BASE, (UINT64)(UINTN)&gGuest[0]);

  for (Index = 0; Index < ARRAY_SIZE (mCalItems); Index++) {
    //
    // One marker per loop.  The host interval between marker N and marker N+1
    // is loop N+1's wall time plus one marker's serial time; the two null
    // items at the front measure that marker cost so it can be subtracted.
    //
    DEBUG ((DEBUG_ERROR, "[THRU] C%lu %a\n",
            (UINT64)Index, mCalItems[Index].Name));
    VmxBenchCalLoop (mCalItems[Index].Kind, mCalItems[Index].Iters);
    DEBUG ((DEBUG_ERROR, "[THRU] c%lu\n", (UINT64)Index));
  }

  AsmWriteMsr64 (MSR_IA32_GS_BASE, (UINT64)SavedGsBase);

  //
  // Restore the FPU image the FXSAVE/FXRSTOR loops clobbered.
  //
  VmxFxRestore64 (mCalFxArea);

  DEBUG ((DEBUG_ERROR, "[THRU] CALEND sink=0x%lx\n", (UINT64)mCalSink));
}

// ===========================================================================
// The exit storm (guest mode, real #UD -> exit -> emulate -> resume).
// ===========================================================================

typedef struct {
  UINT32       Skip;
  CONST CHAR8  *Name;
  INT32        Mode;      // -1 = the PCD's storm form, 0 = reg, 1 = memory
} STORM_PHASE;

//
// The base phase is the reference.  Every other phase ablates exactly one
// component, so (base - phase) is that component's cost per exit.  "null" runs
// no storm at all and measures the marker itself; it must be first.
//
STATIC CONST STORM_PHASE  mStormPhases[] = {
  { 0xFFFFFFFFu,                                    "null",  -1 },
  { 0,                                              "base",  -1 },
  { VMX_BENCH_SKIP_BRACKET,                         "nobrk", -1 },
  { VMX_BENCH_SKIP_FLIGHT,                          "noflt", -1 },
  { VMX_BENCH_SKIP_FPU,                             "nofpu", -1 },
  { VMX_BENCH_SKIP_ENTRYINFO,                       "noeif", -1 },
  { VMX_BENCH_SKIP_PREPARE,                         "nopre", -1 },
  { VMX_BENCH_SKIP_WBCHECK,                         "nowbc", -1 },
  { VMX_BENCH_SKIP_SAMPLE,                          "nosmp", -1 },
  { VMX_BENCH_SKIP_BRACKET | VMX_BENCH_SKIP_FLIGHT, "nbflt", -1 },
  //
  // MEMORY-FORM storm: the same instruction with [rdx] as the second operand
  // instead of xmm0, so this phase adds exactly one data-operand page walk per
  // exit.  (reg - mem) is that walk's host cost, measured next to its own
  // reg-form neighbour.
  //
  { 0,                                              "mem",    1 },
  { VMX_BENCH_FORCE_SLOW_INDEX,                     "slowix", -1 },
  //
  // v37: bypass the instruction-fetch translation cache.  Adjacent to base2 so
  // the pair prices the cache exactly (both hot, same image, same guest state).
  //
  { VMX_BENCH_SKIP_FETCH,                           "nocache", -1 },
  //
  // Last, and identical to "base": the first phase pays the cold cost (Bochs
  // trace cache, first-touch A/D bits in the page tables) - measured 367 us
  // against 264 us for every later phase.  The before/after comparison is
  // therefore slowix (hot, old resolver) against base2 (hot, new resolver),
  // two ADJACENT phases, not against the cold first one.
  //
  { 0,                                              "base2", -1 },
};

STATIC CONST CHAR8  *mOpNames[VmxBenchOps] = {
  "cpuindex", "gueststate", "cpuid", "rdmsr", "vmread", "vmwrite",
  "exits", "fetch", "data", "paging", "decode", "exec", "pcmp", "fxsave",
  "fxrestore"
};

STATIC CONST CHAR8  *mSlotNames[VmxBenchSlots] = {
  "dispatch", "dentry", "fsave", "frest", "reason", "miscpre", "handler",
  "brkbeg", "brkend", "entryinfo", "prepare", "writeback", "tail",
  "udpre", "emulator", "udpost", "emufetch", "emudecode", "emu exec",
  "emupaging", "xfetch", "xdata"
};

//
// The exit handler runs from the driver's RELOCATED image copy in reserved
// memory (VMCS HOST_RIP points into it), so the globals it reads - mVmxBenchOn,
// mVmxBenchSkip, the counters, the host-stack pool base - are the COPY's.  This
// bench runs in guest mode, i.e. from the ORIGINAL image, so every control or
// counter it touches must be addressed through the relocation map.  Getting
// this wrong is silent: the first storm run set mVmxBenchOn in the original and
// measured every phase identically, because the handler never saw it.
//
STATIC
VOID *
VmxBenchCopyOf (
  IN CONST VOID  *Original
  )
{
  return (VOID *)VmxHostGetRelocatedSymbol ((UINTN)Original);
}

VOID
VmxBenchStorm (
  VOID
  )
{
  UINTN              Count;
  UINTN              Mode;
  UINTN              Phase;
  UINTN              Op;
  UINTN              Slot;
  UINT64             T0;
  UINT64             T1;
  UINT64             TotalTsc;
  UINT64             Exits;
  BOOLEAN            BaseReported;
  volatile BOOLEAN   *On;
  volatile UINT32    *Skip;
  volatile UINTN     *PoolBase;
  UINT64             *Tsc;
  UINT64             *SlotCnt;
  UINT64             *Ops;

  Count = FixedPcdGet32 (PcdSse42HvExitBenchCount);
  Mode  = FixedPcdGet32 (PcdSse42HvExitBenchMode);
  if (Count == 0) {
    return;
  }
  if (Mode > 1) {
    Mode = 0;
  }

  On       = VmxBenchCopyOf (&mVmxBenchOn);
  Skip     = VmxBenchCopyOf (&mVmxBenchSkip);
  PoolBase = VmxBenchCopyOf (&mVmxHostStackPoolBase);
  Tsc      = VmxBenchCopyOf (mVmxBenchTsc);
  SlotCnt  = VmxBenchCopyOf (mVmxBenchSlotCount);
  Ops      = VmxBenchCopyOf (mVmxBenchOps);

  DEBUG ((
    DEBUG_ERROR,
    "[THRU] STORMSTART count=%lu mode=%a phases=%lu pool=0x%lx copy=0x%lx\n",
    (UINT64)Count, (Mode == 0) ? "reg" : "mem", (UINT64)ARRAY_SIZE (mStormPhases),
    (UINT64)*PoolBase, (UINT64)(UINTN)On
    ));

  TotalTsc     = 0;
  BaseReported = FALSE;

  for (Phase = 0; Phase < ARRAY_SIZE (mStormPhases); Phase++) {
    if (TotalTsc > 20000000000ull) {          // ~50 s of guest time: stop
      DEBUG ((DEBUG_ERROR, "[THRU] STORMBUDGET phase=%lu tsc=%lu\n",
              (UINT64)Phase, TotalTsc));
      break;
    }

    ZeroMem (Tsc, sizeof (mVmxBenchTsc));
    ZeroMem (SlotCnt, sizeof (mVmxBenchSlotCount));
    ZeroMem (Ops, sizeof (mVmxBenchOps));

    *Skip = mStormPhases[Phase].Skip;

    //
    // Marker BEFORE the storm: the host interval marker(N) -> marker(N+1) is
    // storm(N) + one marker, and the "null" phase measures the marker.
    //
    DEBUG ((DEBUG_ERROR, "[THRU] P%lu %a\n",
            (UINT64)Phase, mStormPhases[Phase].Name));

    *On = TRUE;
    T0 = AsmReadTsc ();
    {
      //
      // A phase may also force the pre-optimisation resolver: zeroing the
      // host-stack pool base sends both the trampoline and the C resolvers
      // back to their CPUID/RDMSR paths.  The pool itself is untouched (the
      // host stacks stay where they are), so this only changes the resolution.
      //
      UINTN  SavedPoolBase = *PoolBase;

      if ((mStormPhases[Phase].Skip & VMX_BENCH_FORCE_SLOW_INDEX) != 0) {
        *PoolBase = 0;
      }
      if (mStormPhases[Phase].Skip != 0xFFFFFFFFu) {
        (VOID)VmxAsmPcmpistriStorm (
                Count,
                (mStormPhases[Phase].Mode < 0) ? Mode
                                               : (UINTN)mStormPhases[Phase].Mode);
      }
      *PoolBase = SavedPoolBase;
    }
    T1 = AsmReadTsc ();
    *On = FALSE;

    TotalTsc += T1 - T0;

    //
    // Marker AFTER the storm.  The host interval P -> D is the storm plus one
    // serial line; D -> P(next) is the phase turnaround.  Printing the guest
    // tsc delta here also gives the per-exit EMULATED-INSTRUCTION cost, which
    // is the unit the Windows boot report is stated in (guest clock).
    //
    DEBUG ((DEBUG_ERROR, "[THRU] D%lu t=%lu\n",
            (UINT64)Phase, T1 - T0));

    if (!BaseReported && (mStormPhases[Phase].Skip == 0)) {
      BaseReported = TRUE;
      Exits = Ops[VmxBenchOpVmExit];
      DEBUG ((
        DEBUG_ERROR,
        "[THRU] BASE exits=%lu tsc=%lu ticksperexit=%lu\n",
        Exits, T1 - T0,
        (UINT64)((Exits != 0) ? ((T1 - T0) / Exits) : 0)
        ));
      DEBUG ((DEBUG_ERROR, "[THRU] OPS"));
      for (Op = 0; Op < VmxBenchOps; Op++) {
        DEBUG ((DEBUG_ERROR, " %a=%lu", mOpNames[Op], Ops[Op]));
      }
      DEBUG ((DEBUG_ERROR, "\n"));
      DEBUG ((DEBUG_ERROR, "[THRU] SECT"));
      for (Slot = 0; Slot < VmxBenchSlots; Slot++) {
        DEBUG ((DEBUG_ERROR, " %a=%lu", mSlotNames[Slot], Tsc[Slot]));
      }
      DEBUG ((DEBUG_ERROR, "\n"));
    }
  }

  *Skip = 0;
  *On   = FALSE;
  DEBUG ((DEBUG_ERROR, "[THRU] STORMDONE tsc=%lu\n", TotalTsc));
}

#else   // !SSE42HV_EXIT_BENCH

VOID
VmxBenchCalibrate (
  VOID
  )
{
}

VOID
VmxBenchStorm (
  VOID
  )
{
}

#endif  // SSE42HV_EXIT_BENCH
