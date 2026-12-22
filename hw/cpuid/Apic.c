/** @file
  x2APIC virtualization for first-generation VT-x (Penryn/Wolfdale).

  The hardware has no x2APIC and no APIC-access virtualization, so the MSR
  range 0x800-0x8FF cannot be executed natively.  The MSR bitmap already traps
  every MSR by default, so each access arrives at HandleMsrRead/HandleMsrWrite;
  this module gives those accesses x2APIC semantics by forwarding them to the
  *real* local APIC, which the platform keeps in xAPIC mode at 0xFEE00000.

  Forwarding (not a software LAPIC) keeps every hardware behaviour that matters
  - interrupt delivery, ISR/IRR/TMR state, EOI ordering, IPI delivery including
  shorthand forms, LVT entries and the LAPIC timer - while presenting the
  register interface Windows expects from an x2APIC.

  IA32_APIC_BASE (0x1B) bit 10 (x2APIC enable) is *shadowed*: the host APIC is
  never switched to x2APIC mode (Penryn would #GP), so the bit exists only as
  software state that gates this forwarding path.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include "Apic.h"
#include "Emulator.h"
#include "Internal.h"
#include "VmxExit.h"

#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/SynchronizationLib.h>

#define APIC_MMIO_BASE_DEFAULT   0xFEE00000u

//
// IA32_APIC_BASE software bits (SDM Vol. 3A 10.4.4).
//
#define APIC_BASE_BSP              0x0000000000000100ULL
#define APIC_BASE_X2APIC_ENABLE    0x0000000000000400ULL
#define APIC_BASE_GLOBAL_ENABLE    0x0000000000000800ULL

//
// xAPIC register offsets (Intel SDM Vol 3A, 10.4.1) used for forwarding.
//
#define XAPIC_TPR      0x080
#define XAPIC_PPR      0x0A0
#define XAPIC_EOI      0x0B0
#define XAPIC_LDR      0x0D0
#define XAPIC_SVR      0x0F0
#define XAPIC_ISR      0x100
#define XAPIC_TMR      0x180
#define XAPIC_IRR      0x200
#define XAPIC_ESR      0x280
#define XAPIC_LVT_CMCI 0x2F0
#define XAPIC_ICR_LOW  0x300
#define XAPIC_ICR_HIGH 0x310
#define XAPIC_LVT_TIMER 0x320
#define XAPIC_LVT_THERMAL 0x330
#define XAPIC_LVT_PERFMON 0x340
#define XAPIC_LVT_LINT0 0x350
#define XAPIC_LVT_LINT1 0x360
#define XAPIC_LVT_ERROR 0x370
#define XAPIC_TIMER_INIT 0x380
#define XAPIC_TIMER_CUR  0x390
#define XAPIC_TIMER_DIV  0x3E0

//
// ICR low bits.
//
#define XAPIC_ICR_SELF_SHORTHAND  0x00040000u   // delivery shorthand: self
#define XAPIC_ICR_ALLBUTSELF      0x000C0000u   // shorthand: all excluding self
#define XAPIC_ICR_LOGICAL_DEST    0x00000800u   // destination mode: logical
#define XAPIC_ICR_SHORTHAND_MASK  0x000C0000u   // bits 19:18, all shorthand forms

//
// ICR low bits used to send an INIT.  Bit 12 is the read-only delivery-status
// bit; the low half must not be written while it reads 1 (the write is lost).
// Delivery mode 5 (INIT) is bits 10:8, level assert is bit 14, edge is bit 15.
//
#define XAPIC_ICR_DELIVERY_BUSY   BIT12
#define XAPIC_ICR_INIT_ASSERT     0x00004500u
#define XAPIC_ICR_SIPI_ASSERT     0x00004600u

STATIC BOOLEAN  mX2ApicMode[SSE42HV_MAX_VCPU];   // per CPU: each APIC has its own mode

//
// Software shadow of IA32_APIC_BASE.  Defaults to enabled (bit 11) on the BSP
// (bit 8) at 0xFEE00000.  The host MSR is NEVER written with the guest's value:
// bit 10 (x2APIC enable) does not exist on Penryn and would #GP, and the base
// address must stay where the firmware mapped the real APIC.
//
// Per-CPU shadow of IA32_APIC_BASE.
//
// This used to be one hardcoded value, 0xFEE00800, which has bit 11 (global
// enable) set but bit 8 (BSP) CLEAR - and it was returned for every CPU.  Any
// guest that asks "is this processor the bootstrap processor?" by testing bit 8
// therefore decides that *no* CPU is the BSP.  OVMF's own firmware code does
// exactly that, and the symptom is an endless RDMSR 0x1B loop inside firmware
// services (measured: 469 reads in the last 5000 trace lines, every one
// returning 0xFEE00800).
//
// The real MSR has the right answer per CPU - bit 8 is set only on the BSP - so
// seed each shadow from the live value and keep it per CPU.
//
STATIC UINT64   mApicBaseMsr[SSE42HV_MAX_VCPU];
STATIC BOOLEAN  mApicBaseValid[SSE42HV_MAX_VCPU];

//
// v49 (audit 3.5): software copy of the guest-written IA32_X2APIC_ICR, per
// CPU.  The real LAPIC is an xAPIC whose ICR destination field is one byte, so
// reading 0x830 back from the MMIO register truncated a 32-bit x2APIC
// destination to 8 bits - a guest that wrote destination 0x123 read back 0x23,
// silently aliasing a different APIC ID.  Delivery never aliased: the target
// decode compares the full 32-bit value against the (8-bit) virtual APIC IDs,
// so a destination above 0xFF simply matches no vCPU and is dropped
// (ApicDeliverIcr's "matches no vCPU" line), and ApicSendIcrPhysical refuses
// > 0xFF as a last line of defence.  The readback is the only half that lied.
//
// Architecturally ICR read returns the value the guest wrote (delivery status
// is read-only and clears when the command is accepted); delivery here is
// synchronous (ApicSendIcrPhysical polls the status before returning), so the
// shadow reports bit 12 clear, which is what the guest's idle-wait expects.
//
STATIC UINT64   mGuestIcr[SSE42HV_MAX_VCPU];

//
// Platform x2APIC lock.  Set at the OS handoff (ReadyToBoot, and again at
// ExitBootServices for firmware that dispatch it).  While set, every CPU's
// IA32_APIC_BASE reports x2APIC enabled, and writes that would clear the
// x2APIC or APIC-enable bits are ignored - the same contract Intel's
// ARCH_CAP_XAPIC_DISABLE / IA32_XAPIC_DISABLE_STATUS "legacy xAPIC disabled"
// mode provides on hardware whose firmware left x2APIC enabled and locked.
//
// Why this exists: Linux's check_x2apic() takes the BIOS-enabled path when
// IA32_APIC_BASE[10] already reads 1 at boot.  That path needs no hypervisor
// hook and no interrupt remapping - it is the one honest way to get a guest
// onto the x2APIC MSR interface without claiming a paravirtual interface
// this driver does not implement.  The later enable_IR_x2apic() ->
// try_to_enable_x2apic() runs x2apic_disable(), which gives up with
// "Cannot disable locked x2apic" only when x2apic_hw_locked() is true; the
// ARCH_CAPABILITIES MSR (see Msr.c/Cpuid.c) reports exactly that state.
//
STATIC BOOLEAN  mX2ApicPlatformLocked = FALSE;

//
// x2APIC MSR trace (PcdSse42HvApicTrace, default FALSE).
//
// Every x2APIC register is an MSR here, so the MSR trap is the only place that
// sees the guest's APIC programming.  When the trace PCD is on, count reads and
// writes per register and remember the last value/RIP of each, so the VM-exit
// heartbeat can say exactly which register a livelock is hammering and from
// where.  The first few accesses are also logged one by one: that is the boot
// sequence (SVR, LVT, timer, EOI, ICR) in order.
//
#define APIC_TRACE_DETAILS  24
#define APIC_TRACE_RIPS     16

STATIC UINT32  mApicMsrReads[256];
STATIC UINT32  mApicMsrWrites[256];
STATIC UINT64  mApicMsrLastValue[256];
STATIC UINT64  mApicMsrLastRip[256];
STATIC UINT32  mApicTraceLogged;
STATIC UINT64  mApicRip[APIC_TRACE_RIPS];
STATIC UINT32  mApicRipCount[APIC_TRACE_RIPS];
STATIC UINT32  mApicRipNext;
STATIC UINT32  mApicAccessesByCpu[SSE42HV_MAX_VCPU];

//
// Destination-decoding and read-only-register counters, reported by
// ApicTraceLine.
//
STATIC UINT32  mIpiDropped;         // logical destination matched no vCPU
STATIC UINT32  mIpiPhysicalSends;   // ICR writes re-issued as physical IPIs
STATIC UINT32  mIpiUndeliverable;   // target APIC ID > 8 bits (cannot be sent)
STATIC UINT32  mApicRoWrites;       // writes to the read-only LDR/DFR

VOID
ApicTraceAccess (
  IN UINT32   Msr,
  IN BOOLEAN  Write,
  IN UINT64   Value,
  IN UINT64   Rip
  )
{
  UINT32  Index;
  UINT32  Slot;
  UINTN   Cpu;

  if (!FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }
  Index = Msr & 0xFF;
  if (Write) {
    mApicMsrWrites[Index]++;
    mApicMsrLastValue[Index] = Value;
  } else {
    mApicMsrReads[Index]++;
  }
  mApicMsrLastRip[Index] = Rip;

  //
  // Top-RIP list: a livelock is a handful of MSR accesses from one or two
  // instructions, so a 16-slot histogram with round-robin replacement is
  // enough to name the loop.
  //
  for (Slot = 0; Slot < APIC_TRACE_RIPS; Slot++) {
    if (mApicRip[Slot] == Rip) {
      mApicRipCount[Slot]++;
      break;
    }
  }
  if (Slot == APIC_TRACE_RIPS) {
    Slot = mApicRipNext;
    mApicRipNext = (mApicRipNext + 1) % APIC_TRACE_RIPS;
    mApicRip[Slot] = Rip;
    mApicRipCount[Slot] = 1;
  }

  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu < SSE42HV_MAX_VCPU) {
    mApicAccessesByCpu[Cpu]++;
  }

  if (mApicTraceLogged < APIC_TRACE_DETAILS) {
    mApicTraceLogged++;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] x2APIC %a 0x%03lx value=0x%lx rip=0x%lx cpu=%lu\n",
            Write ? "WRMSR" : "RDMSR ", (UINT64)(0x800 + Index), Value, Rip,
            (UINT64)Cpu));
  }
}

VOID
ApicTraceDump (
  VOID
  )
{
  UINTN   i;
  UINT32  Slot;

  if (!FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }
  for (i = 0; i < 256; i++) {
    if ((mApicMsrReads[i] == 0) && (mApicMsrWrites[i] == 0)) {
      continue;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] apic msr 0x%03lx: rd=%lu wr=%lu last_rip=0x%lx "
            "last_val=0x%lx\n",
            (UINT64)(0x800 + i), (UINT64)mApicMsrReads[i],
            (UINT64)mApicMsrWrites[i], mApicMsrLastRip[i],
            mApicMsrLastValue[i]));
  }
  for (Slot = 0; Slot < APIC_TRACE_RIPS; Slot++) {
    if (mApicRipCount[Slot] != 0) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] apic msr rip 0x%lx: %lu access(es)\n",
              mApicRip[Slot], (UINT64)mApicRipCount[Slot]));
    }
  }
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    if (mApicAccessesByCpu[i] != 0) {
      DEBUG ((DEBUG_INFO, "[Sse42Hv] apic msr cpu%lu: %lu access(es)\n",
              (UINT64)i, (UINT64)mApicAccessesByCpu[i]));
    }
  }
}

/**
  One-line x2APIC summary for the VM-exit heartbeat.

  Deliberately a SINGLE DEBUG call with a bounded number of conversions: the
  multi-line dump above is a milestone tool, while this has to survive being
  emitted from the exit path on every heartbeat of a livelocking guest.
**/
VOID
ApicTraceLine (
  VOID
  )
{
  UINT32  Slot;
  UINT32  BestA;
  UINT32  BestB;

  if (!FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }

  //
  // Two hottest guest RIPs in the x2APIC MSR path: that is the storming loop.
  //
  BestA = 0;
  BestB = 0xFFFFFFFFu;
  for (Slot = 0; Slot < APIC_TRACE_RIPS; Slot++) {
    if (mApicRipCount[Slot] > mApicRipCount[BestA]) {
      BestA = Slot;
    }
  }
  for (Slot = 0; Slot < APIC_TRACE_RIPS; Slot++) {
    if ((Slot != BestA) &&
        ((BestB == 0xFFFFFFFFu) || (mApicRipCount[Slot] > mApicRipCount[BestB]))) {
      BestB = Slot;
    }
  }
  if (BestB == 0xFFFFFFFFu) {
    BestB = BestA;
  }

  DEBUG ((DEBUG_INFO,
          " |apic wr eoi=%lu tpr=%lu svr=%lu lvtt=%lu tmic=%lu tdcr=%lu "
          "icr=%lu | rd tmc=%lu id=%lu irr=%lu isr=%lu | ipi phys=%lu drop=%lu "
          "undeliv=%lu ro=%lu | hot %lx:%lu %lx:%lu\n",
          (UINT64)mApicMsrWrites[0x0B], (UINT64)mApicMsrWrites[0x08],
          (UINT64)mApicMsrWrites[0x0F], (UINT64)mApicMsrWrites[0x32],
          (UINT64)mApicMsrWrites[0x38], (UINT64)mApicMsrWrites[0x3E],
          (UINT64)mApicMsrWrites[0x30],
          (UINT64)mApicMsrReads[0x39], (UINT64)mApicMsrReads[0x02],
          (UINT64)mApicMsrReads[0x20], (UINT64)mApicMsrReads[0x10],
          (UINT64)mIpiPhysicalSends, (UINT64)mIpiDropped,
          (UINT64)mIpiUndeliverable, (UINT64)mApicRoWrites,
          mApicRip[BestA], (UINT64)mApicRipCount[BestA],
          mApicRip[BestB], (UINT64)mApicRipCount[BestB]));

  //
  // The REAL local APIC's timer registers, sampled from root mode, plus the
  // emulated TSC: the timer's actual frequency (counts per TSC tick) and the
  // programmed period then fall out of two consecutive heartbeats.
  //
  if (ApicX2ApicMode ()) {
    UINTN  Base = ApicMmioBase ();

    DEBUG ((DEBUG_INFO,
            " |lapic lvtt=%lx tdcr=%lx tmic=%lx cur=%lx tsc=%lx "
            "real-ldr=%lx real-dfr=%lx real-svr=%lx real-tpr=%lx\n",
            (UINT64)MmioRead32 (Base + 0x320),
            (UINT64)MmioRead32 (Base + 0x3E0),
            (UINT64)MmioRead32 (Base + 0x380),
            (UINT64)MmioRead32 (Base + 0x390),
            AsmReadTsc (),
            (UINT64)MmioRead32 (Base + XAPIC_LDR),
            (UINT64)MmioRead32 (Base + 0x0E0),
            (UINT64)MmioRead32 (Base + XAPIC_SVR),
            (UINT64)MmioRead32 (Base + XAPIC_TPR)));
  }
}

//
// Hot-MSR histogram over EVERY trapped MSR (not just the x2APIC range).  The
// storm may be an MSR the x2APIC summary does not name, so this keeps the
// three busiest read and write indices with their counts and last guest RIP.
//
#define MSR_TRACE_SLOTS  12

STATIC UINT32  mHotMsrIndex[2][MSR_TRACE_SLOTS];
STATIC UINT32  mHotMsrCount[2][MSR_TRACE_SLOTS];
STATIC UINT64  mHotMsrRip[2][MSR_TRACE_SLOTS];
STATIC UINT32  mHotMsrNext[2];

VOID
MsrTraceHot (
  IN UINT32   Msr,
  IN BOOLEAN  Write,
  IN UINT64   Rip
  )
{
  UINT32  Dir;
  UINT32  Slot;

  if (!FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }
  Dir = Write ? 1 : 0;
  for (Slot = 0; Slot < MSR_TRACE_SLOTS; Slot++) {
    if (mHotMsrCount[Dir][Slot] != 0 && mHotMsrIndex[Dir][Slot] == Msr) {
      mHotMsrCount[Dir][Slot]++;
      mHotMsrRip[Dir][Slot] = Rip;
      return;
    }
  }
  for (Slot = 0; Slot < MSR_TRACE_SLOTS; Slot++) {
    if (mHotMsrCount[Dir][Slot] == 0) {
      mHotMsrIndex[Dir][Slot] = Msr;
      mHotMsrCount[Dir][Slot] = 1;
      mHotMsrRip[Dir][Slot]   = Rip;
      return;
    }
  }
  Slot = mHotMsrNext[Dir];
  mHotMsrNext[Dir] = (Slot + 1) % MSR_TRACE_SLOTS;
  mHotMsrIndex[Dir][Slot] = Msr;
  mHotMsrCount[Dir][Slot] = 1;
  mHotMsrRip[Dir][Slot]   = Rip;
}

STATIC
UINT32
MsrTraceTop (
  IN UINT32  Dir,
  IN UINT32  Rank
  )
{
  UINT32  Slot;
  UINT32  Best;
  UINT32  Seen;
  UINT32  PrevBest;

  PrevBest = 0xFFFFFFFFu;
  Best     = 0xFFFFFFFFu;
  for (Seen = 0; Seen <= Rank; Seen++) {
    Best = 0xFFFFFFFFu;
    for (Slot = 0; Slot < MSR_TRACE_SLOTS; Slot++) {
      if ((mHotMsrCount[Dir][Slot] == 0) || (Slot == PrevBest)) {
        continue;
      }
      if ((Best == 0xFFFFFFFFu) ||
          (mHotMsrCount[Dir][Slot] > mHotMsrCount[Dir][Best])) {
        Best = Slot;
      }
    }
    if (Best == 0xFFFFFFFFu) {
      return Slot;
    }
    PrevBest = Best;
  }
  return Best;
}

VOID
MsrTraceLine (
  VOID
  )
{
  UINT32  A;
  UINT32  B;
  UINT32  C;

  if (!FeaturePcdGet (PcdSse42HvApicTrace)) {
    return;
  }
  A = MsrTraceTop (1, 0);
  B = MsrTraceTop (1, 1);
  C = MsrTraceTop (1, 2);
  DEBUG ((DEBUG_INFO,
          " |msrwr %lx:%lu@%lx %lx:%lu@%lx %lx:%lu@%lx",
          (UINT64)mHotMsrIndex[1][A], (UINT64)mHotMsrCount[1][A],
          mHotMsrRip[1][A], (UINT64)mHotMsrIndex[1][B],
          (UINT64)mHotMsrCount[1][B], mHotMsrRip[1][B],
          (UINT64)mHotMsrIndex[1][C], (UINT64)mHotMsrCount[1][C],
          mHotMsrRip[1][C]));
  A = MsrTraceTop (0, 0);
  B = MsrTraceTop (0, 1);
  C = MsrTraceTop (0, 2);
  DEBUG ((DEBUG_INFO,
          " |msrrd %lx:%lu@%lx %lx:%lu@%lx %lx:%lu@%lx",
          (UINT64)mHotMsrIndex[0][A], (UINT64)mHotMsrCount[0][A],
          mHotMsrRip[0][A], (UINT64)mHotMsrIndex[0][B],
          (UINT64)mHotMsrCount[0][B], mHotMsrRip[0][B],
          (UINT64)mHotMsrIndex[0][C], (UINT64)mHotMsrCount[0][C],
          mHotMsrRip[0][C]));
}


//
// The firmware (firmware MP services, OVMF, Clover) runs with the real
// APIC_BASE - xAPIC - exactly as before.  Only the OS handoff opts into the
// x2APIC-only virtual platform.
//
//
// v33 (P3): one ERROR-level line at the OS handoff recording the guest-visible
// x2APIC capability.  CPUID.1:ECX[21] is gated on ApicX2ApicPlatformLocked(),
// so this line and the CPUID answer are the same decision - a serial capture
// can prove which profile the guest got without an INFO-level build.
//
STATIC BOOLEAN  mX2ApicCapabilityLogged;

VOID
ApicLockX2ApicPlatform (
  VOID
  )
{
  //
  // The x2APIC-only virtual platform is an OPT-IN profile
  // (PcdSse42HvForceX2ApicPlatform).  It must stay opt-in: this platform has
  // no IOMMU (Wolfdale has no VT-d and the firmware publishes no DMAR/IVRS),
  // and a Windows HAL that sees "firmware already enabled x2APIC"
  // (IA32_APIC_BASE[10]=1) on such a platform makes interrupt remapping
  // mandatory.  Measured from the running ntoskrnl (25H2, prod PDB):
  //   * HalpApicRegisterIoUnit() sets bit 8 ("remapping required") of the
  //     IO-APIC controller flags when HalpApicX2Mode && !HalpApicGuestX2Mode;
  //   * HalpInterruptIsRemappingRequired() returns that bit;
  //   * HalpIommuInitSystem(phase 0xA) -> HalpIommuInitializeAll() finds no
  //     DMAR/IVRS unit in HalpIommuList and returns STATUS_NOT_SUPPORTED;
  //   * HalpInitSystemHelper() bugchecks 0x5C (HAL_INITIALIZATION_FAILED)
  //     with (0x8200, 0xC00000BB, 0xA, "Iommu").
  // Windows never needs an IOMMU for xAPIC, and Linux's BIOS-enabled x2APIC
  // path does not need one either, so the profile is safe where it is used.
  // The default platform is the real hardware's xAPIC (firmware MADT type-0
  // entries kept, real 0xFEE00000 page driven by the guest), which is the
  // platform every Clover rig already boots.
  //
  if (!FeaturePcdGet (PcdSse42HvForceX2ApicPlatform)) {
    if (!mX2ApicCapabilityLogged) {
      mX2ApicCapabilityLogged = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] x2APIC capability: CPUID.1:ECX[21]=0, APIC_BASE[10]=0, "
              "MADT type-0 (xAPIC platform profile)\n"));
      //
      // The other half of the same decision, in the guest's own terms: the
      // CPUID.1:ECX a guest reads.  Without this line the only CPUID word any
      // capture contains is the host's own (DxeMain's "raw CPUID.1", and the
      // [D] page, which runs before any guest exists), which is exactly the
      // ambiguity that made a board report of "x2APIC advertised" impossible
      // to check.  ERROR level, like the line above: it is compiled into every
      // image, and only the serial *transport* is what an image can switch off
      // (PcdSse42HvSerialLog), which is a property of that image's console,
      // not of this evidence.
      //
      CpuidLogGuestLeaf1 ();
    }
    return;
  }
  if (mX2ApicPlatformLocked) {
    return;
  }
  mX2ApicPlatformLocked = TRUE;
  MemoryFence ();
  //
  // The VM-exit path runs from the relocated image copy, whose .data is a
  // snapshot taken at VmxHostPrepare().  This lock is taken later (OS
  // handoff), so the relocated copy must be told explicitly - otherwise the
  // guest's RDMSR/WRMSR emulation would still see x2APIC off.
  //
  // M-2: the lock is not the only state mutated here.  The loop above also
  // sets APIC_BASE[10] in mApicBaseMsr[] and flips mX2ApicMode[] for every
  // CPU, and the exit path reads BOTH of those arrays from the relocated
  // copy.  Syncing only the flag left the guest's APIC_BASE and mode looking
  // pre-lock in the copy that actually runs the exits - invisible in the
  // production profile (this function returns early unless the opt-in
  // PcdSse42HvForceX2ApicPlatform is set), live in the x2APIC profile.
  //
  // ApicPublishVirtualPlatform publishes every array including the validity
  // flags; see its comment for the VT-x AP-wake failure it also closes.
  //
  ApicPublishVirtualPlatform ();
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] x2APIC platform locked for the OS: APIC_BASE[10]=1, "
          "ARCH_CAP_XAPIC_DISABLE reported (our own vendor, no KVM interface)\n"));
  if (!mX2ApicCapabilityLogged) {
    mX2ApicCapabilityLogged = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] x2APIC capability: CPUID.1:ECX[21]=1, APIC_BASE[10]=1, "
            "MADT type-9 (x2APIC platform profile)\n"));
    CpuidLogGuestLeaf1 ();
  }
}

BOOLEAN
ApicX2ApicPlatformLocked (
  VOID
  )
{
  return mX2ApicPlatformLocked;
}

/**
  Publish the virtual platform's IA32_APIC_BASE state for every vCPU into the
  relocated image copy, and make sure every slot holds a sane value.

  Why this exists (measured on the VT-x 2-CPU arm, OVMF): the firmware's
  ExitBootServices notification runs INSIDE the launch guest.  It wakes the AP,
  and the AP's first job in ApWakeupFunction is GetProcessorNumber() ->
  GetApicId() -> GetApicMode() -> RDMSR IA32_APIC_BASE.  That RDMSR is
  intercepted and answered by ApicGetBaseMsr() running from the RELOCATED copy,
  whose mApicBaseValid[] was still the snapshot from VmxHostPrepare(): false.
  The lazy seed then read the host's live MSR - host state, not the guest's
  virtual platform - and got 0.  GetApicId consequently read the xAPIC ID
  register at physical address 0x20, returned 0, GetProcessorNumber matched the
  BSP's slot, GetApState() there was not CpuStateReady, RelocateApLoop() was
  skipped, mNumberToFinish was never decremented, and the BSP spun forever in
  MpInitChangeApLoopCallback's while loop - the "VT-x VM86 SIPI stall".

  The guest-visible APIC base is a virtualized resource (ApicSetBaseMsr pins it
  and only lets the guest toggle the two software enables), so it must not be
  seeded from whatever the host MSR happens to hold.  Every slot is therefore
  seeded from the platform's architectural base - the BSP's already-seeded base
  when it is valid, otherwise 0xFEE00000 - and published with its validity flag.
  The x2APIC lock, when set, adds APIC_BASE[10] exactly as before.
**/
VOID
ApicPublishVirtualPlatform (
  VOID
  )
{
  UINTN   Cpu;
  UINT64  PlatformBase;

  //
  // The architectural local-APIC base every xAPIC platform in this project
  // uses (the firmware MADT publishes lapic_base=0xFEE00000).  A BSP shadow
  // that is already valid may carry a different base; keep it, but never the
  // BSP/x2APIC software bits.
  //
  PlatformBase = (UINT64)APIC_MMIO_BASE_DEFAULT | APIC_BASE_GLOBAL_ENABLE;
  if (mApicBaseValid[0]) {
    UINT64  BspBase = mApicBaseMsr[0] & 0x00000000FFFFF000ULL;

    if (BspBase != 0) {
      PlatformBase = BspBase | APIC_BASE_GLOBAL_ENABLE;
    }
  }

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    UINT64  BaseNow = mApicBaseMsr[Cpu] & 0x00000000FFFFF000ULL;

    if (!mApicBaseValid[Cpu] || (BaseNow == 0)) {
      mApicBaseMsr[Cpu]  = PlatformBase | ((Cpu == 0) ? APIC_BASE_BSP : 0);
      mApicBaseValid[Cpu] = TRUE;
      mX2ApicMode[Cpu]   = FALSE;
    }
    if (mX2ApicPlatformLocked &&
        ((mApicBaseMsr[Cpu] & APIC_BASE_GLOBAL_ENABLE) != 0)) {
      mApicBaseMsr[Cpu] |= APIC_BASE_X2APIC_ENABLE;
      mX2ApicMode[Cpu]   = TRUE;
    }
  }
  MemoryFence ();
  VmxHostSyncScalar (mApicBaseMsr,   sizeof (mApicBaseMsr));
  VmxHostSyncScalar (mApicBaseValid, sizeof (mApicBaseValid));
  VmxHostSyncScalar (mX2ApicMode,    sizeof (mX2ApicMode));
  VmxHostSyncScalar (&mX2ApicPlatformLocked, sizeof (mX2ApicPlatformLocked));
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] APIC virtual platform: base[0]=0x%lx valid[0]=%u "
          "base[1]=0x%lx valid[1]=%u locked=%u\n",
          mApicBaseMsr[0], (UINT32)(mApicBaseValid[0] ? 1 : 0),
          mApicBaseMsr[1], (UINT32)(mApicBaseValid[1] ? 1 : 0),
          (UINT32)(mX2ApicPlatformLocked ? 1 : 0)));
}

STATIC
UINTN
ApicCurrentCpu (
  VOID
  )
{
  //
  // v46 (audit): FAIL CLOSED, like every other resolver in the tree.  The old
  // code clamped an unresolvable index to 0, so an AP whose APIC ID was not in
  // the map silently adopted the BSP's x2APIC state (APIC_BASE, x2APIC mode,
  // LDR/ICR destination).  Return the sentinel instead: callers either pass it
  // to ApicCpuApicId (which falls back to the executing CPU's real CPUID ID)
  // or fail closed explicitly.  Never index a per-CPU array with it.
  //
  return VmxGetCurrentCpuIndex ();
}

STATIC
BOOLEAN
ApicTryCurrentCpu (
  OUT UINTN  *Cpu
  )
{
  UINTN  Index;

  Index = ApicCurrentCpu ();
  if (Index >= SSE42HV_MAX_VCPU) {
    STATIC UINTN  Logs;

    if (Logs++ < 4) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] APIC: current CPU index %lu is not in the vCPU map - "
              "failing closed rather than aliasing the BSP's state (%lu)\n",
              (UINT64)Index, (UINT64)Logs));
    }
    return FALSE;
  }
  *Cpu = Index;
  return TRUE;
}

//
// ---------------------------------------------------------------------------
// Per-CPU x2APIC identity, LDR/DFR and logical-destination decoding.
//
// The guest's x2APIC ID (MSR 0x802) is the APIC ID the platform published for
// that CPU (the MADT / MP-services value the driver already tracks in
// gVmxContext[]).  In x2APIC mode both LDR and DFR are READ-ONLY and defined by
// the architecture rather than by firmware:
//
//   LDR = ((APIC ID >> 4) << 16) | (1 << (APIC ID & 0xF))     cluster | mask
//   DFR = 0xFFFFFFFF                                         always cluster
//
// They must be modelled (not forwarded) because the *real* LAPIC is an xAPIC
// whose LDR/DFR belong to the firmware.  In particular Bochs (and real
// hardware) reset LDR to 0 in bx_local_apic_c::reset(), so the LDR of a CPU
// that took an INIT - exactly what the OS's own INIT-SIPI-SIPI does to every
// AP - reads 0 until software writes it.  An x2APIC guest never writes LDR
// (the MSR is read-only), so forwarding a logical ICR destination to the real
// LAPIC silently delivers to nobody: the guest waits forever for an IPI
// acknowledgement that can never arrive (measured: smp_call_function_many_cond
// -> csd_lock_wait).
//
// The ICR destination is therefore decoded here, against this model, and the
// IPI is re-issued with a PHYSICAL xAPIC destination to each matching vCPU.
// That is also what makes cluster mode correct: with APIC IDs < 16 the cluster
// field is 0 and masks 1/2 address CPU0/CPU1, and with larger IDs
// (APIC ID >> 4) still selects the right cluster.
//
//
// The x2APIC ID of a given vCPU.  Public because CPUID.0BH must report the
// same identity as MSR 0x802: Windows' hal.dll matches the CPUs it discovers
// through the x2APIC topology leaf against the type-9 (Local x2APIC) MADT
// entries this driver publishes, and a mismatch between the two sends it down
// the "no matching processor" path before any console or debugger exists.
//
UINT32
ApicCpuApicId (
  IN UINTN  Cpu
  )
{
  UINT32  Ebx;

  if ((Cpu < SSE42HV_MAX_VCPU) && gVmxContext[Cpu].Present) {
    return gVmxContext[Cpu].ApicId;
  }
  //
  // Before the context is populated (the entry-time self-test), ask the CPU.
  //
  AsmCpuid (1, NULL, &Ebx, NULL, NULL);
  return (Ebx >> 24) & 0xFF;
}

UINT32
ApicX2ApicLdr (
  IN UINT32  ApicId
  )
{
  return ((ApicId >> 4) << 16) | (1u << (ApicId & 0xFu));
}

/**
  Decode one x2APIC ICR value into the set of local vCPUs the SDM says it
  targets.  The returned mask is indexed by CPU (gVmxContext[] slot).

  Physical destinations match the 32-bit APIC ID exactly (0xFFFFFFFF is the
  architectural broadcast); logical destinations use the x2APIC cluster format
  above; the three shorthand forms select self / all / all-but-self.

  @param  IcrValue    The value written to IA32_X2APIC_ICR.
  @param  Sender      CPU index of the writer (for the shorthand forms).
  @param  TargetMask  Receives the mask of matching CPUs (bit per CPU slot).
  @retval             Number of matching CPUs; 0 means the IPI is not
                      deliverable and must be dropped (not mis-delivered).
**/
UINTN
ApicIcrTargetMask (
  IN  UINT64  IcrValue,
  IN  UINTN   Sender,
  OUT UINT64  *TargetMask
  )
{
  UINT32   Shorthand;
  BOOLEAN  Logical;
  UINT32   Dest;
  UINT64   Mask;
  UINTN    Count;
  UINTN    Cpu;

  if (TargetMask == NULL) {
    return 0;
  }
  Shorthand = (UINT32)((IcrValue >> 18) & 0x3);
  Logical   = ((IcrValue >> 11) & 0x1) != 0;
  Dest      = (UINT32)(IcrValue >> 32);
  Mask      = 0;
  Count     = 0;

  //
  // v46: the self / all-but-self shorthands need a resolvable sender.  With the
  // old clamp-to-0 an unknown CPU sent "self" IPIs to the BSP; all-but-self is
  // worse (it would hit every CPU including the real self).  Fail closed: an
  // unknown sender cannot address either shorthand, so the IPI is not
  // deliverable.
  //
  if ((Sender >= SSE42HV_MAX_VCPU) && ((Shorthand == 0x1) || (Shorthand == 0x3))) {
    STATIC UINTN  Logs;

    if (Logs++ < 4) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] IPI: unresolvable sender (index %lu) for shorthand %u "
              "- dropping instead of aliasing the BSP (%lu)\n",
              (UINT64)Sender, (UINT32)Shorthand, (UINT64)Logs));
    }
    *TargetMask = 0;
    return 0;
  }

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    UINT32   ApicId;
    UINT32   Ldr;
    BOOLEAN  Hit;

    if (!gVmxContext[Cpu].Present) {
      continue;
    }
    ApicId = gVmxContext[Cpu].ApicId;
    switch (Shorthand) {
      case 0x1:                              // self
        Hit = (Cpu == Sender);
        break;
      case 0x2:                              // all including self
        Hit = TRUE;
        break;
      case 0x3:                              // all excluding self
        Hit = (Cpu != Sender);
        break;
      default:                               // 0: no shorthand, use Dest
        if (Dest == 0xFFFFFFFFu) {
          //
          // Architectural broadcast destination: all APICs, in both physical
          // and logical modes (SDM 10.6.2.1 / x2APIC ICR destination field).
          //
          Hit = TRUE;
        } else if (!Logical) {
          Hit = (Dest == ApicId);
        } else {
          Ldr = ApicX2ApicLdr (ApicId);
          Hit = ((Dest & 0xFFFF0000u) == (Ldr & 0xFFFF0000u)) &&
                ((Dest & Ldr & 0x0000FFFFu) != 0);
        }
        break;
    }
    if (Hit) {
      Mask |= (UINT64)1 << Cpu;
      Count++;
    }
  }
  *TargetMask = Mask;
  return Count;
}

/**
  Number of IPIs the destination decoder has dropped because the decoded
  target set was empty.  Exposed for the KAT that proves IA32_X2APIC_SELF_IPI
  goes through the shared decode/delivery path instead of the physical ICR.
**/
UINT64
ApicGetIpiDropped (
  VOID
  )
{
  return (UINT64)mIpiDropped;
}

//
// Counters for the destination decoding, reported by ApicTraceLine.
//
//
// v33 (P2.2): the ICR delivery-status wait used to poll the MMIO register up to
// 1,000,000 times, twice per IPI, in VMX root with interrupts off. Measured on
// this rig family a stuck ICR then costs tens of milliseconds of root time per
// IPI - enough to trip a guest watchdog. 10,000 polls with PAUSE between them
// bounds the whole wait to roughly a millisecond, and a timeout is reported so
// a lost IPI is never silent.
//
#define APIC_ICR_SPIN_LIMIT  10000

STATIC UINT32  mApicIcrTimeouts;

STATIC
BOOLEAN
ApicIcrWaitIdle (
  IN volatile UINT32  *IcrLowReg,
  IN CONST CHAR8      *What
  )
{
  UINTN   Spin;
  UINT64  Start;

  //
  // v48 (audit F-11): bound by TSC time (Sse42HvTscMsToTicks (1), the
  // calibrated ticks-per-ms), not by an iteration count.  The old
  // 10,000-iteration loop was only approximately a millisecond and scaled with
  // the host's clock; a wedged LAPIC must not hold VMX root (IF=0) longer than
  // the policy limit.
  //
  Start = AsmReadTsc ();
  for (Spin = 0; Spin < APIC_ICR_SPIN_LIMIT; Spin++) {
    if ((*IcrLowReg & XAPIC_ICR_DELIVERY_BUSY) == 0) {
      return TRUE;
    }
    if ((AsmReadTsc () - Start) >= Sse42HvTscMsToTicks (1)) {
      break;
    }
    CpuPause ();
  }
  InterlockedIncrement (&mApicIcrTimeouts);
  if ((mApicIcrTimeouts <= 8) || ((mApicIcrTimeouts % 256) == 0)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] APIC: ICR delivery-status stayed busy for %u polls / "
            "~1 ms (%a) - giving up; that IPI may be lost (%lu timeout(s))\n",
            (UINT32)Spin, What, (UINT64)mApicIcrTimeouts));
  }
  return FALSE;
}

/**
  Issue one ICR write through the real local APIC with a PHYSICAL destination.

  Bits 19:18 (shorthand) and bit 11 (destination mode) are cleared because the
  destination has already been decoded: this is always a single, physical
  target.  Delivery mode, level/trigger and vector are preserved so INIT, SIPI,
  NMI and fixed IPIs keep their semantics.
**/
STATIC
EFI_STATUS
ApicSendIcrPhysical (
  IN UINT32  DestApicId,
  IN UINT32  IcrLow
  )
{
  UINTN             Base;
  volatile UINT32  *IcrLowReg;
  volatile UINT32  *IcrHighReg;

  if (DestApicId > 0xFF) {
    //
    // The real APIC is an xAPIC with an 8-bit destination field.  Refuse rather
    // than truncate to a different CPU.
    //
    InterlockedIncrement (&mIpiUndeliverable);
    return EFI_UNSUPPORTED;
  }

  Base       = ApicMmioBase ();
  IcrLowReg  = (volatile UINT32 *)(Base + XAPIC_ICR_LOW);
  IcrHighReg = (volatile UINT32 *)(Base + XAPIC_ICR_HIGH);

  if (!ApicIcrWaitIdle (IcrLowReg, "physical IPI pre-write")) {
    return EFI_TIMEOUT;
  }

  *IcrHighReg = ((DestApicId & 0xFF) << 24);
  *IcrLowReg  = IcrLow &
                ~(XAPIC_ICR_SHORTHAND_MASK | XAPIC_ICR_LOGICAL_DEST);

  return ApicIcrWaitIdle (IcrLowReg, "physical IPI post-write") ?
         EFI_SUCCESS : EFI_TIMEOUT;
}

UINT64
ApicGetBaseMsr (
  VOID
  )
{
  UINTN  Cpu;

  if (!ApicTryCurrentCpu (&Cpu)) {
    //
    // No per-CPU slot: report the live MSR (masked to the architectural
    // software bits) without seeding or mutating ANY slot - the BSP's state
    // must not be adopted by an unknown CPU.
    //
    return AsmReadMsr64 (0x1B) & 0x00000000FFFFF900ULL;
  }

  if (!mApicBaseValid[Cpu]) {
    //
    // Seed from the live MSR: it carries the correct BSP flag for this CPU and
    // the real base the firmware chose.  Mask to base + the three software bits
    // (BSP 8, x2APIC 10, global enable 11).
    //
    mApicBaseMsr[Cpu] = AsmReadMsr64 (0x1B) & 0x00000000FFFFF900ULL;
    mApicBaseValid[Cpu] = TRUE;
  }
  if (mX2ApicPlatformLocked) {
    //
    // OS handoff: the virtual platform is x2APIC-only, exactly as the
    // ARCH_CAPABILITIES MSR tells the OS.  Enabling is only meaningful when
    // the APIC itself is globally enabled (bit 11).
    //
    if ((mApicBaseMsr[Cpu] & APIC_BASE_GLOBAL_ENABLE) != 0) {
      mApicBaseMsr[Cpu] |= APIC_BASE_X2APIC_ENABLE;
    }
    mX2ApicMode[Cpu] = TRUE;
  }
  //
  // v13: report the real APIC_BASE (no forced x2APIC) until the OS handoff
  // above.  Forcing it during the firmware run made EDK2's GetApicMode()
  // believe x2APIC was active while the guest was still in xAPIC, and the
  // MP-service AP wakeup loop then never finished its APIC-ID/mode handshake,
  // so StartupAllAPs blocked and the BSP never launched.
  //
  return mApicBaseMsr[Cpu];
}

VOID
ApicSetBaseMsr (
  IN UINT64  Value
  )
{
  UINT64  Merged;
  UINTN   Cpu;

  if (!ApicTryCurrentCpu (&Cpu)) {
    //
    // Unknown CPU: drop the write instead of redirecting the BSP's APIC base
    // (which every x2APIC MSR emulation uses as its physical pointer).
    //
    return;
  }

  //
  // Pin the base address (bits 35:12) and the BSP flag (bit 8) from the seeded
  // host value.  The guest may only toggle the software bits: x2APIC enable
  // (10) and global enable (11).  Accepting guest base bits would let the guest
  // redirect ApicMmioBase() - the physical pointer every x2APIC MSR emulation
  // (EOI, ICR/IPI, timer, LVT) writes through - at arbitrary device memory.
  //
  Merged =
    (Value & (APIC_BASE_X2APIC_ENABLE | APIC_BASE_GLOBAL_ENABLE)) |
    (ApicGetBaseMsr () & 0x00000000FFFFF000ULL) |
    (ApicGetBaseMsr () & APIC_BASE_BSP);
  if (mX2ApicPlatformLocked) {
    //
    // The lock is real, not just a CPUID claim: once the OS handoff has
    // declared the platform x2APIC-only, a write that tries to clear the
    // x2APIC-enable or APIC-enable bit is ignored, exactly like hardware
    // whose IA32_XAPIC_DISABLE_STATUS[LEGACY_XAPIC_DISABLED] is set.
    //
    UINT64  Old = ApicGetBaseMsr ();

    if (((Value & APIC_BASE_X2APIC_ENABLE) == 0) &&
        ((Old & APIC_BASE_X2APIC_ENABLE) != 0)) {
      STATIC UINTN  LockedLogs = 0;
      if (LockedLogs++ < 4) {
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] APIC_BASE write 0x%lx ignored: x2APIC is locked "
                "for this platform\n", Value));
      }
      Merged |= APIC_BASE_X2APIC_ENABLE;
    }
    if ((Merged & APIC_BASE_X2APIC_ENABLE) != 0) {
      Merged |= APIC_BASE_GLOBAL_ENABLE;
    }
  }
  mApicBaseMsr[Cpu] = Merged;
  mApicBaseValid[Cpu] = TRUE;
  mX2ApicMode[Cpu]  = ((Merged & APIC_BASE_X2APIC_ENABLE) != 0);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] APIC_BASE <- 0x%lx (x2APIC %a)\n",
          Value, mX2ApicMode[Cpu] ? "enabled" : "disabled"));
}

UINTN
ApicMmioBase (
  VOID
  )
{
  UINT64  Base = ApicGetBaseMsr () & ~((UINT64)0xFFF);
  if (Base == 0) {
    return (UINTN)APIC_MMIO_BASE_DEFAULT;
  }
  // Reject a nonsensical base (the guest may have written garbage).
  if ((Base < 0xF0000000ULL) || (Base > 0xFFFFFFFFULL)) {
    return (UINTN)APIC_MMIO_BASE_DEFAULT;
  }
  return (UINTN)Base;
}

BOOLEAN
ApicX2ApicMode (
  VOID
  )
{
  UINTN  Cpu;

  if (!ApicTryCurrentCpu (&Cpu)) {
    return FALSE;
  }
  return mX2ApicMode[Cpu];
}

VOID
ApicSetX2ApicMode (
  IN BOOLEAN  On
  )
{
  UINTN  Cpu;

  if (!ApicTryCurrentCpu (&Cpu)) {
    return;
  }
  mX2ApicMode[Cpu] = On;
}

/**
  Map an x2APIC MSR to the xAPIC MMIO offset of the same register.
  Returns TRUE and the offset when the MSR is one of the forwarded registers.
**/
STATIC
BOOLEAN
ApicMsrToOffset (
  IN  UINT32  Msr,
  OUT UINT32  *Offset
  )
{
  switch (Msr) {
    // 0x800/0x801 are reserved in the x2APIC map; the ID and version live at
    // 0x802/0x803 (MSR = 0x800 + (xAPIC offset >> 4): 0x20 -> 0x802,
    // 0x30 -> 0x803) and are synthesised in ApicMsrRead below.
    //
    // 0x80D (LDR) and 0x80E (DFR) are deliberately NOT mapped to the real
    // LAPIC: in x2APIC mode both are read-only architectural values derived
    // from the APIC ID (see ApicX2ApicLdr), while the real xAPIC's copies
    // belong to the firmware and are reset by an INIT.  They are synthesised
    // in ApicMsrRead and their writes are ignored in ApicMsrWrite.
    case 0x808: *Offset = XAPIC_TPR;         return TRUE;
    case 0x80A: *Offset = XAPIC_PPR;         return TRUE;   // processor priority
    case 0x80B: *Offset = XAPIC_EOI;         return TRUE;
    case 0x80F: *Offset = XAPIC_SVR;         return TRUE;
    case 0x828: *Offset = XAPIC_ESR;         return TRUE;
    case 0x82F: *Offset = XAPIC_LVT_CMCI;    return TRUE;
    case 0x832: *Offset = XAPIC_LVT_TIMER;   return TRUE;
    case 0x833: *Offset = XAPIC_LVT_THERMAL; return TRUE;
    case 0x834: *Offset = XAPIC_LVT_PERFMON; return TRUE;
    case 0x835: *Offset = XAPIC_LVT_LINT0;   return TRUE;
    case 0x836: *Offset = XAPIC_LVT_LINT1;   return TRUE;
    case 0x837: *Offset = XAPIC_LVT_ERROR;   return TRUE;
    case 0x838: *Offset = XAPIC_TIMER_INIT;  return TRUE;
    case 0x839: *Offset = XAPIC_TIMER_CUR;   return TRUE;
    case 0x83E: *Offset = XAPIC_TIMER_DIV;   return TRUE;
    default:
      break;
  }
  // ISR / TMR / IRR: eight 32-bit registers each.
  if (Msr >= 0x810 && Msr <= 0x817) {
    *Offset = XAPIC_ISR + (Msr - 0x810) * 0x10;
    return TRUE;
  }
  if (Msr >= 0x818 && Msr <= 0x81F) {
    *Offset = XAPIC_TMR + (Msr - 0x818) * 0x10;
    return TRUE;
  }
  if (Msr >= 0x820 && Msr <= 0x827) {
    *Offset = XAPIC_IRR + (Msr - 0x820) * 0x10;
    return TRUE;
  }
  return FALSE;
}

BOOLEAN
ApicIsX2ApicMsr (
  IN UINT32  Msr
  )
{
  UINT32  Offset;

  //
  // 0x802 (ID) and 0x803 (version) have no MMIO twin - ApicMsrRead
  // synthesises them - so they are not in ApicMsrToOffset.  They must still
  // be recognised here or they fall through to the generic MSR path and read
  // as 0.  Measured: the Linux AP's secondary_startup_64 looks its CPU number
  // up with RDMSR 0x802, so a 0 answer makes CPU1 take the "APIC ID not found"
  // bail-out (or, worse, adopt CPU0's per-CPU data and stack) instead of
  // becoming CPU1.
  //
  if (Msr == 0x802 || Msr == 0x803) {
    return TRUE;
  }
  //
  // LDR (0x80D) and DFR (0x80E): modelled, read-only (see ApicMsrToOffset).
  //
  if (Msr == 0x80D || Msr == 0x80E) {
    return TRUE;
  }
  if (Msr == 0x830 || Msr == 0x83F) {       // ICR (64-bit) and Self IPI
    return TRUE;
  }
  return ApicMsrToOffset (Msr, &Offset);
}

/**
  Read one x2APIC MSR.  Returns EFI_UNSUPPORTED for MSRs this module does not
  model, so the caller can fall back to its generic behaviour.
**/
EFI_STATUS
ApicMsrRead (
  IN  UINT32  Msr,
  OUT UINT64  *Value
  )
{
  UINTN   Base;
  UINT32  Offset;

  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Base = ApicMmioBase ();

  //
  // Registers that have no MMIO twin are synthesised from the real APIC.
  //
  if (Msr == 0x802) {                          // x2APIC ID
    //
    // v56 (audit F-3): fail CLOSED when the caller's CPU cannot be resolved.
    // ApicCpuApicId() falls back to the executing CPU's CPUID(1) initial APIC
    // ID - the HOST's identity - which is exactly the disagreement with
    // MADT/leaf-0xB/MSR-0x802 this module exists to avoid.  A vCPU with no
    // slot has no architectural x2APIC ID to report; EFI_UNSUPPORTED makes
    // Msr.c deliver #GP(0) rather than invent one.
    //
    UINTN  IdCpu;

    if (!ApicTryCurrentCpu (&IdCpu)) {
      return EFI_UNSUPPORTED;
    }
    *Value = (UINT64)ApicCpuApicId (IdCpu);
    return EFI_SUCCESS;
  }
  if (Msr == 0x803) {                          // x2APIC version
    *Value = 0x00050014ULL;                    // version 5, max LVT 6
    return EFI_SUCCESS;
  }
  //
  // x2APIC LDR (0x80D): read-only, derived from the APIC ID the guest reads
  // from 0x802, so the two can never disagree.  Cluster format:
  //   bits 31:16 = APIC ID >> 4 (cluster), bits 15:0 = 1 << (APIC ID & 0xF).
  //
  if (Msr == 0x80D) {
    UINTN  LdrCpu;

    if (!ApicTryCurrentCpu (&LdrCpu)) {
      return EFI_UNSUPPORTED;                  // same fail-closed rule as 0x802
    }
    *Value = (UINT64)ApicX2ApicLdr (ApicCpuApicId (LdrCpu));
    return EFI_SUCCESS;
  }
  //
  // x2APIC DFR (0x80E): read-only and unused in x2APIC mode, where logical
  // destinations are always cluster-formatted.  Reads return all ones.
  //
  if (Msr == 0x80E) {
    *Value = 0xFFFFFFFFULL;
    return EFI_SUCCESS;
  }
  if (Msr == 0x830) {                          // ICR is 64-bit
    UINTN  IcrCpu;

    //
    // v49 (audit 3.5): return the full 64-bit value the guest wrote.  The
    // real xAPIC's ICR high register holds only the low 8 bits of the
    // destination, so reading it back truncated any destination above 0xFF.
    // If the CPU index is unresolvable (should not happen in an exit), fall
    // back to the old hardware read rather than aliasing the BSP's shadow.
    //
    if (ApicTryCurrentCpu (&IcrCpu)) {
      *Value = mGuestIcr[IcrCpu];
      return EFI_SUCCESS;
    }
    {
      UINT64  Lo = MmioRead32 (Base + XAPIC_ICR_LOW);
      UINT64  Hi = MmioRead32 (Base + XAPIC_ICR_HIGH);
      *Value = ((UINT64)((Hi >> 24) & 0xFF) << 32) | Lo;
    }
    return EFI_SUCCESS;
  }
  if (Msr == 0x83F) {                          // Self IPI is write-only
    *Value = 0;
    return EFI_SUCCESS;
  }
  if (!ApicMsrToOffset (Msr, &Offset)) {
    return EFI_UNSUPPORTED;
  }
  *Value = MmioRead32 (Base + Offset);
  return EFI_SUCCESS;
}

/**
  Deliver one ICR value to every vCPU the architecture says it targets.

  This is the SINGLE implementation of an IPI send.  Both IA32_X2APIC_ICR
  (MSR 0x830) and IA32_X2APIC_SELF_IPI (MSR 0x83F) funnel through here, so
  there is exactly one destination decode and exactly one delivery path.  The
  delivery itself goes through ApicSendIcrPhysical(), which polls the ICR
  read-only delivery-status bit before and after the write: a low half written
  while the previous delivery is still busy is silently dropped by hardware.

  Decoding matters because the real LAPIC is an xAPIC whose firmware LDR/DFR
  an INIT resets to 0, while an x2APIC guest never writes those (they are
  read-only in x2APIC mode).  Forwarding the guest's logical destination byte
  to that LAPIC would deliver to nobody; decoding against the virtual x2APIC
  identity and re-issuing one physical IPI per matching vCPU is what makes it
  work (see ApicIcrTargetMask).

  @param  Value  The full 64-bit ICR value (destination in 63:32, vector in
                 7:0, delivery mode in 10:8, shorthand in 19:18).
  @retval EFI_SUCCESS  every matching target accepted the IPI (or none
                       matched and the IPI was architecturally dropped).
  @retval EFI_TIMEOUT  a target's ICR stayed busy for the bounded poll.
**/
STATIC
EFI_STATUS
ApicDeliverIcr (
  IN UINT64  Value
  )
{
  UINT64      Targets;
  UINTN       Count;
  UINTN       Cpu;
  EFI_STATUS  Status;
  EFI_STATUS  Worst;

  Count = ApicIcrTargetMask (Value, ApicCurrentCpu (), &Targets);
  if (Count == 0) {
    //
    // SDM: a logical destination that matches no local APIC is simply not
    // delivered (the sender may record a send-accept error).  Drop it
    // loudly instead of mis-delivering it to whatever the real LDR happens
    // to match.
    //
    UINT32  Dropped = InterlockedIncrement (&mIpiDropped);
    if (Dropped <= 4 || (Dropped % 256) == 0) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] IPI: %a dest=0x%lx (vector 0x%lx, mode %lu) "
              "matches no vCPU - not delivered (%lu dropped)\n",
              ((Value >> 11) & 1) ? "logical" : "physical",
              (UINT64)(UINT32)(Value >> 32), (UINT64)(Value & 0xFF),
              (UINT64)((Value >> 8) & 0x7), (UINT64)Dropped));
    }
    return EFI_SUCCESS;
  }

  Worst = EFI_SUCCESS;
  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    if ((Targets & ((UINT64)1 << Cpu)) == 0) {
      continue;
    }
    Status = ApicSendIcrPhysical (gVmxContext[Cpu].ApicId, (UINT32)Value);
    if (EFI_ERROR (Status)) {
      Worst = Status;
    } else {
      InterlockedIncrement (&mIpiPhysicalSends);
    }
  }
  return Worst;
}

/**
  Write one x2APIC MSR, forwarding it to the real local APIC.

  LDR/DFR are read-only in x2APIC mode and the ICR destination is decoded in
  software (see ApicIcrTargetMask); everything else is a plain forward.
**/
EFI_STATUS
ApicMsrWrite (
  IN UINT32  Msr,
  IN UINT64  Value
  )
{
  UINTN   Base;
  UINT32  Offset;

  Base = ApicMmioBase ();

  if (Msr == 0x830) {                          // ICR
    //
    // Decode the destination against the *virtual* x2APIC (APIC ID, derived
    // LDR, cluster format) and re-issue the command as one physical IPI per
    // matching vCPU.  Forwarding the guest's destination byte to the real
    // xAPIC would depend on that APIC's firmware LDR/DFR, which an INIT
    // resets to 0 while an x2APIC guest can never restore it (LDR is
    // read-only) - the measured "IPI accepted by nobody, guest spins in
    // csd_lock_wait" failure.
    //
    // v49 (audit 3.5): record the guest's 64-bit value for the readback
    // (mGuestIcr).  Bit 12 is the read-only delivery-status field: the guest
    // must not be able to store it, and it reads back 0 once delivery is
    // accepted (delivery below is synchronous).
    //
    {
      UINTN  IcrCpu;

      if (ApicTryCurrentCpu (&IcrCpu)) {
        mGuestIcr[IcrCpu] = Value & ~(UINT64)XAPIC_ICR_DELIVERY_BUSY;
      }
    }
    return ApicDeliverIcr (Value);
  }
  if (Msr == 0x80D || Msr == 0x80E) {          // LDR / DFR: read-only
    UINT32  Ro = InterlockedIncrement (&mApicRoWrites);
    if (Ro <= 4) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] x2APIC %a write 0x%lx ignored: read-only in x2APIC "
              "mode\n", (Msr == 0x80D) ? "LDR" : "DFR", Value));
    }
    return EFI_SUCCESS;
  }
  if (Msr == 0x83F) {                          // Self IPI
    //
    // IA32_X2APIC_SELF_IPI is a fixed-delivery, self-shorthand ICR write with
    // only the vector in bits 7:0.  Route it through the SAME decode/delivery
    // path as the ICR MSR instead of writing the physical ICR low word
    // directly: the direct write skipped ApicSendIcrPhysical's
    // delivery-status poll, so a self-IPI issued while the previous delivery
    // was still busy was silently dropped by hardware.  Windows uses
    // DISPATCH_LEVEL (0x2F) and APC_LEVEL (0x1F) self-IPIs constantly; one
    // dropped self-IPI deadlocks KiIdleLoop / KeFlushQueueApc.
    //
    return ApicDeliverIcr ((Value & 0xFF) | XAPIC_ICR_SELF_SHORTHAND);
  }
  if (Msr == 0x802 || Msr == 0x803 || Msr == 0x800 || Msr == 0x801) {
    return EFI_SUCCESS;
  }
  if (!ApicMsrToOffset (Msr, &Offset)) {
    return EFI_UNSUPPORTED;
  }
  if (Msr == 0x80B) {                          // EOI
    MmioWrite32 (Base + XAPIC_EOI, 0);
    return EFI_SUCCESS;
  }
  if (Msr == 0x839) {                          // timer current count is RO
    return EFI_SUCCESS;
  }
  MmioWrite32 (Base + Offset, (UINT32)(Value & 0xFFFFFFFFu));
  //
  // v56 (audit F-2): the TPR forward is the one register whose value also
  // lives in CR8 (CR8 = TPR[7:4]).  Keep the shadow here, at the single choke
  // point, instead of only in Msr.c's caller: ApicSelfTest and any future
  // caller of ApicMsrWrite(0x808) then cannot leave the guest's CR8 view
  // behind the APIC's TPR.  Double-updating from Msr.c is idempotent.
  //
  if (Msr == 0x808) {
    VmxUpdateGuestCr8Shadow ((Value >> 4) & 0xF);
  }
  return EFI_SUCCESS;
}

/**
  Send an INIT IPI to one APIC ID through the real local APIC.

  This is the hypervisor's own wake-up (not a forwarding of a guest IPI): on
  this CPU class the INIT signal is the only inter-processor event that reliably
  produces a VM exit in a guest that is halted in VMX non-root.  The sender-side
  SIPI launch in Msr.c uses it to make the target AP take an exit and run
  SipiEmulateAndLaunch, because a SIPI delivered to a non-root guest does not
  exit on this model.

  The physical local APIC is kept in xAPIC mode (see the file header), so the
  ICR is written through the MMIO window the platform mapped.  The guest's ICR
  write that triggered this call may still be in flight, so wait for the
  delivery-status bit to clear before writing, and again after.

  @param  DestApicId  Destination initial APIC ID (ICR high byte).
  @retval EFI_SUCCESS The INIT was accepted by the local APIC.
  @retval EFI_TIMEOUT The ICR stayed busy for a bounded number of polls.
**/
EFI_STATUS
ApicSendInitIpi (
  IN UINT32  DestApicId
  )
{
  UINTN             Base;
  volatile UINT32  *IcrLowReg;
  volatile UINT32  *IcrHighReg;

  Base       = ApicMmioBase ();
  IcrLowReg  = (volatile UINT32 *)(Base + XAPIC_ICR_LOW);
  IcrHighReg = (volatile UINT32 *)(Base + XAPIC_ICR_HIGH);

  //
  // Bounded, but generous: the ICR clears as soon as the IPI is accepted, which
  // is microseconds in this emulator.  v33: the spin is bounded to ~1 ms and a
  // timeout is logged (see ApicIcrWaitIdle).
  //
  if (!ApicIcrWaitIdle (IcrLowReg, "INIT IPI pre-write")) {
    return EFI_TIMEOUT;
  }

  //
  // v48 (audit L-06): an xAPIC destination field is 8 bits.  The callers only
  // pass IDs from the 256-entry map today, but a future caller with a
  // truncated ID would silently target a DIFFERENT CPU; ApicSendIcrPhysical
  // already refuses this, so the two helpers must agree.
  //
  if (DestApicId > 0xFF) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] APIC: INIT destination APIC ID 0x%x does not fit the "
            "xAPIC 8-bit field - refusing (would target 0x%x)\n",
            DestApicId, DestApicId & 0xFF));
    return EFI_INVALID_PARAMETER;
  }

  *IcrHighReg = ((DestApicId & 0xFF) << 24);
  *IcrLowReg  = XAPIC_ICR_INIT_ASSERT;

  return ApicIcrWaitIdle (IcrLowReg, "INIT IPI post-write") ?
         EFI_SUCCESS : EFI_TIMEOUT;
}

/**
  Send a SIPI (Startup IPI) to one APIC ID through the real local APIC.

  This is the launch signal for a CPU this driver parks in the WAIT_FOR_SIPI
  guest activity state: the SIPI is not "forwarded" to the guest, it makes the
  target take the architectural reason-4 VM exit, and HandleSipi then runs the
  OS trampoline through Sipi.c.  The vector is the OS's trampoline vector
  (vector << 12 is the real-mode start address), NOT the driver's stub page.

  The physical local APIC is kept in xAPIC mode (see the file header), so the
  ICR is written through the MMIO window.  Wait for the delivery-status bit to
  clear before writing (the guest's own ICR write may still be in flight) and
  again after.

  @param  DestApicId  Destination initial APIC ID (ICR high byte).
  @param  Vector      SIPI vector (bits 7:0, i.e. start address >> 12).
  @retval EFI_SUCCESS The SIPI was accepted by the local APIC.
  @retval EFI_TIMEOUT The ICR stayed busy for a bounded number of polls.
**/
EFI_STATUS
ApicSendSipi (
  IN UINT32  DestApicId,
  IN UINT8   Vector
  )
{
  UINTN             Base;
  volatile UINT32  *IcrLowReg;
  volatile UINT32  *IcrHighReg;

  Base       = ApicMmioBase ();
  IcrLowReg  = (volatile UINT32 *)(Base + XAPIC_ICR_LOW);
  IcrHighReg = (volatile UINT32 *)(Base + XAPIC_ICR_HIGH);

  if (!ApicIcrWaitIdle (IcrLowReg, "SIPI pre-write")) {
    return EFI_TIMEOUT;
  }

  if (DestApicId > 0xFF) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] APIC: SIPI destination APIC ID 0x%x does not fit the "
            "xAPIC 8-bit field - refusing (would target 0x%x)\n",
            DestApicId, DestApicId & 0xFF));
    return EFI_INVALID_PARAMETER;
  }

  *IcrHighReg = ((DestApicId & 0xFF) << 24);
  *IcrLowReg  = XAPIC_ICR_SIPI_ASSERT | ((UINT32)Vector & 0xFF);

  return ApicIcrWaitIdle (IcrLowReg, "SIPI post-write") ?
         EFI_SUCCESS : EFI_TIMEOUT;
}

/**
  Self-test: exercises the forwarding path without generating interrupts.
  Writes TPR and reads it back, reads LDR / SVR / ISR, and checks the x2APIC ID
  against CPUID.
**/
EFI_STATUS
ApicSelfTest (
  OUT UINT32  *Failures
  )
{
  UINT64   Tpr = 0, TprBack = 0, Ldr = 0, Svr = 0, Isr = 0, Id = 0, Dfr = 0;
  UINT64   SavedTpr = 0;
  UINT32   Fails = 0;
  UINT32   ApicId;

  if (Failures == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (EFI_ERROR (ApicMsrRead (0x808, &SavedTpr))) {
    *Failures = 1;
    return EFI_DEVICE_ERROR;
  }

  // TPR write/read-back (value 0x20 is a legal priority level).
  if (EFI_ERROR (ApicMsrWrite (0x808, 0x20)) ||
      EFI_ERROR (ApicMsrRead (0x808, &TprBack)) ||
      ((TprBack & 0xFF) != 0x20)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: TPR read-back failed (got 0x%lx)\n", TprBack));
  }
  Tpr = TprBack;

  // Restore the TPR we found.  v49 (audit 3.17d): check the write and read it
  // back; an unchecked restore failure leaves the BSP's TPR at 0x20, so every
  // later self-test line is emitted at the wrong priority and the failure is
  // invisible.
  if (EFI_ERROR (ApicMsrWrite (0x808, SavedTpr)) ||
      EFI_ERROR (ApicMsrRead (0x808, &TprBack)) ||
      ((TprBack & 0xFF) != (SavedTpr & 0xFF))) {
    Fails++;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] x2APIC: TPR restore to 0x%lx failed (read back 0x%lx)\n",
            SavedTpr, TprBack));
  }

  EFI_STATUS  St;
  St = ApicMsrRead (0x80D, &Ldr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: LDR read failed\n"));
  }
  St = ApicMsrRead (0x80F, &Svr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: SVR read failed\n"));
  }
  St = ApicMsrRead (0x810, &Isr);
  if (EFI_ERROR (St)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: ISR read failed\n"));
  }
  St = ApicMsrRead (0x802, &Id);
  if (EFI_ERROR (St)) {
    Fails++;
  } else {
    AsmCpuid (1, NULL, &ApicId, NULL, NULL);
    if (Id != (UINT64)((ApicId >> 24) & 0xFF)) {
      Fails++;
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: ID mismatch MSR=0x%lx CPUID=0x%x\n",
              Id, (ApicId >> 24) & 0xFF));
    }
  }

  //
  // LDR/DFR are architectural, read-only and derived from the APIC ID.  They
  // must stay consistent with it (and with each other) or a cluster-mode guest
  // computes destinations that decode to no vCPU.
  //
  St = ApicMsrRead (0x80E, &Dfr);
  if (EFI_ERROR (St) || (Dfr != 0xFFFFFFFFULL)) {
    Fails++;
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC: DFR read 0x%lx (expected 0xffffffff)\n",
            Dfr));
  }
  if (St == EFI_SUCCESS) {
    St = ApicMsrWrite (0x80E, 0x00000000ULL);
    if (EFI_ERROR (St)) {
      Fails++;
    }
    St = ApicMsrRead (0x80E, &Dfr);
    if (EFI_ERROR (St) || (Dfr != 0xFFFFFFFFULL)) {
      Fails++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] x2APIC: DFR is not read-only (write changed it to 0x%lx)\n",
              Dfr));
    }
  }
  if (!EFI_ERROR (ApicMsrRead (0x80D, &Ldr))) {
    UINT64  ExpectedLdr = (UINT64)ApicX2ApicLdr ((UINT32)Id);
    if (Ldr != ExpectedLdr) {
      Fails++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] x2APIC: LDR 0x%lx is not the architectural value 0x%lx "
              "for APIC ID %lu\n", Ldr, ExpectedLdr, Id));
    }
    if (!EFI_ERROR (ApicMsrWrite (0x80D, 0x00000042ULL))) {
      UINT64  LdrBack = 0;
      if (!EFI_ERROR (ApicMsrRead (0x80D, &LdrBack)) && (LdrBack != ExpectedLdr)) {
        Fails++;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] x2APIC: LDR is not read-only (write changed it to "
                "0x%lx)\n", LdrBack));
      }
    }
  }

  if (Fails == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] x2APIC self-test OK: tpr=0x%lx ldr=0x%lx svr=0x%lx isr=0x%lx id=%lu\n",
            Tpr, Ldr, Svr, Isr, Id));
  } else {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] x2APIC self-test FAIL: %u check(s)\n", Fails));
  }
  *Failures = Fails;
  return (Fails == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}