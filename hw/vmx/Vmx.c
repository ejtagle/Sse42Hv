/** @file
  VMX setup and tear-down for the SSE4.2 hypervisor.

  This file implements:

    * feature detection (CPUID + IA32_FEATURE_CONTROL),
    * VMXON region allocation and the VMXON instruction,
    * VMCS allocation, VMCLEAR, VMPTRLD, and population of the host
      and guest state areas for a long-mode CPL0 guest,
    * clean VMXOFF tear-down.

  The VMCS is populated with a single goal: enter the guest at CPL0 in
  IA-32e mode, on the same page tables and IDT the host (UEFI) was
  already using, with the only added behaviour being that #UD (vector
  6) traps into the host.  Everything else is set to "pass-through as
  far as the architecture lets us".

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Protocol/MpService.h>
#include <Register/Intel/Cpuid.h>
#include <Register/Intel/Msr.h>
#include "Internal.h"

#define VMX_GDT_CODE_SEL  0x08
#define VMX_GDT_DATA_SEL  0x10
#include "Emulator.h"   // gGuest / gGuestCurrent declarations
#include "Msr.h"         // MsrBitmapSetup()
#include "VmxExit.h"     // VmxTraceModeEvent()
#include "Sse42HvRefusal.h"
#include "Sse42HvBackend.h"

VMX_CPU_CONTEXT  gVmxContext[SSE42HV_MAX_VCPU];

//
// v60 (E7500/Wolfdale board): the five facts that decide a VMXON failure, kept
// where the refusal record can copy them.  The menu prints them on the `D`
// screen, because the board has no serial port for the DEBUG() lines that used
// to be the only place these values appeared.
//
STATIC UINT64  mVmxBasic;       // IA32_VMX_BASIC as read
STATIC UINT32  mVmxRevId;       // revision ID written into the VMXON region
STATIC UINT64  mVmxCr4Before;   // CR4 before CR4.VMXE was set
STATIC UINT64  mVmxCr4After;    // CR4 after  CR4.VMXE was set

//
// Forward declarations for the static VMCS setup helpers - they are
// defined later in this file but reference each other freely.
// VmxSetupVmcsHost and VmxSetupVmcsControls are NOT static because
// S3Resume.c's VmxSetupVmcsParkGuest path calls them to populate the
// park-VMCS host state.
//
EFI_STATUS VmxSetupVmcsHost   (VMX_CPU_CONTEXT *Ctx);
STATIC EFI_STATUS VmxSetupVmcsGuest  (VMX_CPU_CONTEXT *Ctx,
                                      UINTN GuestRip,
                                      UINTN GuestRsp,
                                      UINTN GuestRflags);
EFI_STATUS VmxSetupVmcsControls (VMX_CPU_CONTEXT *Ctx);

//
// Local prototypes (the .S backend returns a small VM instruction error
// code, 0 = success).
//
UINT32 AsmVmxon (UINT64 RegionPhys);
UINT32 AsmVmxoff (VOID);
UINT32 AsmVmptrld (UINT64 VmcsPhys);
UINT32 AsmVmclear (UINT64 VmcsPhys);
UINT32 AsmVmlaunch (VOID);
UINT32 AsmVmresume (VOID);
UINT32 AsmVmread (UINT64 Field, UINT64 *Value);
UINT32 AsmVmwrite (UINT64 Field, UINT64 Value);

//
// The AsmReadCr0 / AsmReadCr4 / AsmWriteCr0 / AsmWriteCr4 intrinsics
// are provided by MdePkg's BaseLib (pulled in via <Library/BaseLib.h>),
// so we do NOT redeclare them here.  Earlier revisions did, and that
// caused a "conflicting types" compile error because MdePkg's
// AsmWriteCr0 returns UINTN (the previous CR value), not VOID.
//
// AsmGetRflags / AsmSetRflags are NOT in MdePkg's BaseLib, so we keep
// local extern declarations for them.  They are implemented in
// VmxAsm.S alongside the other VMX intrinsics.
//
UINTN AsmGetRflags (VOID);
VOID  AsmSetRflags (UINTN);
// ---------------------------------------------------------------------------
// IA32_VMX_BASIC MSR layout (SDM Vol. 3C, App. A.1).
// We need the revision ID and the "VMCS in memory is write-back" bit.
// ---------------------------------------------------------------------------
typedef union {
  struct {
    UINT32  RevisionId          : 31;   // bits 30:0
    UINT32  VmcsInMemory        : 1;    // bit 31
    UINT32  Reserved            : 23;   // bits 54:32
    UINT32  VmcsSize            : 9;    // bits 63:55 ... actually
    UINT32  LowerZero           : 1;    // bit 32 region indicator
    // Above bit layout is approximated - full layout is documented in
    // SDM A.1; we only consume RevisionId and the bits we need below.
  } Bits;
  UINT64  Uint64;
} IA32_VMX_BASIC_MSR;

STATIC
UINT32
VmxReadRevisionId (
  VOID
  )
{
  UINT64  Basic;

  Basic = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
  return (UINT32)(Basic & 0x7FFFFFFF);
}

// ---------------------------------------------------------------------------
// AdjustControl: pick the allowed-0/1 bits of a VMX control field by
// reading the corresponding MSR (32-bit allowed-0 in low half, 32-bit
// allowed-1 in high half).  We use the "true" MSR variants when the
// CPU supports them (VMX_BASIC bit 55).
// ---------------------------------------------------------------------------
#define VMX_BASIC_TRUE_CTLS_AVAILABLE  BIT55

STATIC
UINT32
VmxAdjustControl (
  UINT32  Ctl,
  UINT32  Allowed0,
  UINT32  Allowed1
  )
{
  //
  // Set all bits that must be 1 (allowed-0 == 1) and clear any bit the
  // hardware does not allow to be 1 (allowed-1 == 0).  Bits outside the
  // union of allowed0 and allowed1 are reserved and must be 0.
  //
  //
  //
  // The VMX capability MSRs give two masks for each control field:
  //   Allowed0 (low half)  = bits that MUST be 1
  //   Allowed1 (high half) = bits that MAY be 1
  // so a legal value is (Ctl & (Allowed1 | Allowed0)) | Allowed0 - the same
  // convention KVM uses ((ctl & allowed1) | allowed0) and the same one Bochs
  // enforces when it validates a VMCS before VM entry.
  //
  // An earlier revision of this function used (Ctl | ~Allowed0) & Allowed1,
  // which assumes the low half means "may be 0".  That is the opposite of
  // what hardware and emulators implement: it clears the must-be-1 bits
  // (IA-32e mode guest among them) and VMLAUNCH then fails with instruction
  // error 7, "invalid guest state".
  //
  Ctl = (Ctl & (Allowed1 | Allowed0)) | Allowed0;
  return Ctl;
}

STATIC
UINT32
VmxReadCtlMsr (
  UINT32  Msr,
  UINT32  Field,
  BOOLEAN UseTrue
  )
{
  UINT64  MsrVal;
  UINT32  Allowed0;
  UINT32  Allowed1;

  //
  // The caller already picked the MSR for the case: the true-capability MSR
  // when supported, the legacy one otherwise.  Subtracting 12 here as well
  // read a nonexistent MSR (0x475-0x478) and raised #GP in VMX root during
  // VMCS setup on CPUs without the true-capability MSRs - the Wolfdale this
  // driver targets.  Bochs hid it by advertising them.
  //
  (VOID)UseTrue;
  MsrVal = AsmReadMsr64 (Msr);

  Allowed0 = (UINT32)(MsrVal & 0xFFFFFFFF);
  Allowed1 = (UINT32)(MsrVal >> 32);
  return VmxAdjustControl (Field, Allowed0, Allowed1);
}

// ---------------------------------------------------------------------------
// Feature detection.  Returns TRUE if this CPU can do VMX.
// ---------------------------------------------------------------------------
STATIC
BOOLEAN
VmxSupported (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  //
  // CPUID.1:ECX.VMX [bit 5]
  //
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  if ((Ecx & CPUID_FEATURE_VMX) == 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPUID.VMX not set\n"));
    return FALSE;
  }

  //
  // IA32_FEATURE_CONTROL must be unlocked with VMXON enabled outside
  // of VMX operation.  In a normal UEFI shell this is set by the BIOS,
  // but on some boards it requires an explicit write.
  //
  // We use MdePkg's MSR_IA32_FEATURE_CONTROL_REGISTER struct (declared
  // in Register/Intel/ArchitecturalMsr.h) so we don't redefine the
  // MSR's bit constants - that previously caused a -Werror redefinition
  // collision against the MdePkg macros.
  //
  {
    MSR_IA32_FEATURE_CONTROL_REGISTER  Fc;

    Fc.Uint64 = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
    DEBUG ((DEBUG_INFO, "[Sse42Hv] VMX: IA32_FEATURE_CONTROL=0x%Lx (lock=%u vmxon=%u)\n",
            (UINT64)Fc.Uint64, Fc.Bits.Lock, Fc.Bits.EnableVmxOutsideSmx));
    if (Fc.Bits.Lock == 0) {
      //
      // Unlockable: write the value we want and lock it, then require the
      // read-back to show both bits.  The CPU gate already does this before
      // any allocation (and reports the outcome); this is the per-CPU last
      // line of defence, so its failure must be named as an enable failure,
      // not left to surface later as VMXON's less specific error.
      //
      Fc.Bits.EnableVmxOutsideSmx = 1;
      Fc.Bits.Lock                = 1;
      AsmWriteMsr64 (MSR_IA32_FEATURE_CONTROL, Fc.Uint64);
      Fc.Uint64 = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
      DEBUG ((DEBUG_INFO, "[Sse42Hv] VMX: after write, IA32_FEATURE_CONTROL=0x%Lx\n",
              (UINT64)Fc.Uint64));
      if ((Fc.Bits.Lock == 0) || (Fc.Bits.EnableVmxOutsideSmx == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] IA32_FEATURE_CONTROL self-enable did not stick: "
                "0x%Lx\n", (UINT64)Fc.Uint64));
        Sse42HvRefuseEx (
          Sse42HvRefusalStageVmxEnable,
          "VMX enable",
          EFI_DEVICE_ERROR,
          Fc.Uint64,
          0,
          AsmReadCr4 (),
          0,
          0,
          0,
          0,
          "IA32_FEATURE_CONTROL was writable but the write did not stick "
          "(read back 0x%lx); VMXON was not attempted",
          (UINT64)Fc.Uint64
          );
        return FALSE;
      }
    } else if (Fc.Bits.EnableVmxOutsideSmx == 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] IA32_FEATURE_CONTROL locked without VMXON bit\n"));
      Sse42HvRefuseEx (
        Sse42HvRefusalStageVmxEnable,
        "VMX enable",
        EFI_DEVICE_ERROR,
        Fc.Uint64,
        0,
        AsmReadCr4 (),
        0,
        0,
        0,
        0,
        "IA32_FEATURE_CONTROL=0x%lx is locked with the VMXON-outside-SMX bit "
        "clear: VMX cannot be enabled in software",
        (UINT64)Fc.Uint64
        );
      return FALSE;
    }
  }

  return TRUE;
}

// ---------------------------------------------------------------------------
// Enable VMX operation: set CR4.VMXE.
// ---------------------------------------------------------------------------
STATIC
EFI_STATUS
VmxEnableCr4 (
  VOID
  )
{
  UINTN  Cr4;

  mVmxCr4Before = AsmReadCr4 ();
  Cr4 = mVmxCr4Before;
  if ((Cr4 & CR4_VMXE) != 0) {
    DEBUG ((DEBUG_WARN, "[Sse42Hv] CR4.VMXE already set by firmware\n"));
    mVmxCr4After = mVmxCr4Before;
    return EFI_SUCCESS;
  }

  Cr4 |= CR4_VMXE;
  AsmWriteCr4 (Cr4);
  mVmxCr4After = AsmReadCr4 ();
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// x2APIC-ID -> 0-based CPU index translation.
//
// We pre-build a 256-entry lookup table at driver init (see
// VmxInitApicIdMap) that maps the x2APIC ID reported by CPUID leaf
// 0xB to the dense 0-based processor number EFI_MP_SERVICES uses.
// This lets VmxGetCurrentCpuIndex() run in VMX root without calling
// back into UEFI boot services: a single CPUID + table load.
//
// An entry of 0xFF means "no CPU has this APIC ID".  Index 0 is the
// BSP.  The table is sized for 256 logical CPUs - enough for any
// realistic desktop / small-server SKUs in the Windows 11 25H2
// supported range.
// ---------------------------------------------------------------------------
// SSE42HV_APIC_ID_INVALID is defined in Internal.h (DxeMain.c also clears
// entries when a CPU fails bring-up; see the H-03 fix there).
//
// mApicIdToCpuIndex is referenced by VmxExitAsm.S (the VM-exit
// trampoline), so it MUST NOT be STATIC - it needs global linkage.
// Declared extern in Internal.h.
//
UINT8  mApicIdToCpuIndex[256];

//
// Number of logical CPUs EFI_MP_SERVICES reported.  VmxInitApicIdMap records
// it so the host-stack pool below can be sized once, before the first VMCS is
// set up, without another firmware call.
//
STATIC UINTN  mVmxDetectedCpus;

//
// Contiguous host-stack pool (see VmxCpuIndexFromHostStack in Internal.h).
//
// One runtime-arena allocation, one VMX_HOST_STACK_SIZE slot per logical CPU,
// slots in CPU-index order.  The exit handler derives this CPU's index from
// HOST_RSP: ((UINTN)&local - base) >> VMX_HOST_STACK_SHIFT.  That is the whole
// point of allocating the stacks contiguously - per-CPU page allocations would
// give no relationship between the pointer and the index.
//
// Base 0 means "no pool": every resolver then falls back to CPUID/RDMSR, which
// is correct everywhere and is what a pre-launch or allocation-failure context
// needs.  mVmxHostStackPoolBase is read directly by VmxExitAsm.S, so it needs
// global linkage.
//
UINTN  mVmxHostStackPoolBase = 0;

//
// Number of stack slots actually published in the pool.  Non-static because
// VmxExitAsm.S bounds the HOST_RSP fast index by it (a fixed limit admitted
// offsets that index past the end of gGuest[]; see the trampoline comment).
//
UINTN  mVmxHostStackPoolSlots = 0;

//
// TRUE when this platform has CPUs the firmware's MP services does not expose, so
// the driver provisions and self-starts them.  On such a platform the HOST_RSP
// fast index is DISABLED (VmxSetupVmcsHost allocates no pool): the self-started
// AP's root context does not line up with a pool slot, and enabling it there
// broke the AP's VM entry on the Clover 2-CPU rig (measured).
//
BOOLEAN  mVmxPlatformHasSelfStartAps = FALSE;
STATIC BOOLEAN mVmxHostStackPoolTried;

/**
  Derive the calling CPU's logical index from its stack pointer (VMX root only).

  VMX loads HOST_RSP on every exit, and VmxSetupVmcsHost places every CPU's
  host stack in one contiguous pool at a fixed slot stride.  Therefore, while
  this CPU is handling an exit (and only then), the index is
  ((UINTN)&LocalVariable - PoolBase) >> VMX_HOST_STACK_SHIFT - six instructions
  and no serialising instruction, instead of two CPUID instructions (measured
  1.09 us of host time on the Bochs rig) for the same answer.

  Anywhere else - driver entry, a root-mode self-test before the first launch,
  or guest-mode code - the local's address is on the firmware's stack, outside
  the pool, and the function returns FALSE so the caller takes its existing
  slow path.  That is the discriminator: no global "am I in root" flag (which
  would be wrong across CPUs), and no state to keep in step.

  @param[out] CpuIndex  Logical CPU index when the function returns TRUE.

  @retval TRUE   the stack pointer proves VMX-root context.
  @retval FALSE  fall back to CPUID / RDMSR.
**/
BOOLEAN
VmxCpuIndexFromHostStack (
  OUT UINTN  *CpuIndex
  )
{
  UINTN  Sp;
  UINTN  Base;
  UINTN  Offset;

  if (mVmxHostStackPoolBase == 0) {
    return FALSE;
  }

  //
  // The address of a local pins it to this function's stack frame.  (The
  // compiler must materialise it; taking its address is the portable way to
  // say "I want the stack pointer" without inline assembly, which this build
  // cannot use in C.)
  //
  Sp   = (UINTN)&Sp;
  Base = mVmxHostStackPoolBase;
  if ((Sp < Base) ||
      (Sp >= Base + (mVmxHostStackPoolSlots << VMX_HOST_STACK_SHIFT))) {
    return FALSE;
  }

  Offset = (Sp - Base) & (VMX_HOST_STACK_SIZE - 1);
  if (Offset < 0x200) {
    //
    // Suspiciously deep: a frame chain this long would already have run off
    // the bottom of the slot, and an index derived from a wrapped pointer is
    // worse than a CPUID.  Let the caller take the slow, always-correct path.
    //
    return FALSE;
  }
  if (Offset >= VMX_HOST_STACK_TOP_GUARD) {
    //
    // v48 (audit M-07): HOST_RSP starts at slot_base + 0x7F00 and only
    // decreases, so a frame in [0x7F00, 0x8000) of the computed slot cannot
    // belong to that slot - it is the NEXT slot's stack that overflowed into
    // this one.  The index would name the wrong vCPU and the trampoline would
    // spill the guest state into its slot.  Fail closed onto CPUID, which
    // names the real CPU even after an overflow.  (The trampoline has the
    // same check; keep the two in step.)
    //
    return FALSE;
  }

  *CpuIndex = (Sp - Base) >> VMX_HOST_STACK_SHIFT;
  return TRUE;
}

//
// Build the APIC-ID -> CPU-index table.  Called once at driver entry
// after EFI_MP_SERVICES has been located.  Returns the number of
// logical processors found.
//
UINTN
VmxInitApicIdMap (
  EFI_MP_SERVICES_PROTOCOL  *MpServices
  )
{
  UINTN   NumCpus;
  UINTN   NumEnabled;
  UINTN   Index;
  UINT32  ApicId;
  EFI_PROCESSOR_INFORMATION  Info;

  SetMem (mApicIdToCpuIndex, sizeof (mApicIdToCpuIndex), SSE42HV_APIC_ID_INVALID);

  if (MpServices == NULL ||
      EFI_ERROR (MpServices->GetNumberOfProcessors (MpServices, &NumCpus, &NumEnabled))) {
    // BSP-only fallback is valid only for the processor executing this
    // initialization routine. Never assume its APIC ID is zero.
    AsmCpuid (1, NULL, &ApicId, NULL, NULL);
    ApicId = (ApicId >> 24) & 0xFF;
    mApicIdToCpuIndex[ApicId] = 0;
    mVmxDetectedCpus = 1;
    return 1;
  }
  if (NumCpus > SSE42HV_MAX_VCPU) {
    NumCpus = SSE42HV_MAX_VCPU;
  }
  mVmxDetectedCpus = NumCpus;

  for (Index = 0; Index < NumCpus; Index++) {
    if (EFI_ERROR (MpServices->GetProcessorInfo (MpServices, Index, &Info))) {
      continue;
    }
    ApicId = (UINT32)Info.ProcessorId;
    if (ApicId >= sizeof (mApicIdToCpuIndex)) {
      continue;     // x2APIC ID > 255 - table can't hold it; skip.
    }
    mApicIdToCpuIndex[ApicId] = (UINT8)Index;
  }

  return NumCpus;
}

/**
  Is this APIC ID one of the CPUs the firmware reported through
  EFI_MP_SERVICES?

  This is the "can this driver virtualize it?" predicate: the ID map is built
  from MP services, which is also the set StartupAllAPs will bring up.  A
  processor the firmware does not expose (Clover/SeaBIOS reports one CPU on a
  two-vCPU machine) is absent from the map and must not be advertised to the
  guest through the MADT: a guest that sees it sends INIT-SIPI to a CPU that
  was never VMXON'd, so the real AP runs the guest trampoline on bare metal
  and triple-faults the machine.

  An APIC ID >= 256 cannot be represented by a type-0 MADT entry anyway, and
  the map is 256 entries wide, so those are reported as absent.
**/
BOOLEAN
VmxIsApicIdPresent (
  IN UINT32  ApicId
  )
{
  if (ApicId >= sizeof (mApicIdToCpuIndex)) {
    return FALSE;
  }
  return (BOOLEAN)(mApicIdToCpuIndex[ApicId] != SSE42HV_APIC_ID_INVALID);
}

// ---------------------------------------------------------------------------
// VmxGetCurrentCpuIndex: return the logical-CPU index of the caller.
//
// CRITICAL: tries CPUID leaf 0xB (x2APIC ID / extended topology,
// Nehalem+) first; on CPUs that do NOT enumerate leaf 0xB - which
// includes every Wolfdale / pre-Nehalem Core 2 - falls back to the
// 8-bit initial APIC ID in CPUID(1) EBX[31:24].  Both lookups hit the
// same mApicIdToCpuIndex[] table (which VmxInitApicIdMap populates
// from EFI_MP_SERVICES_INFO.ProcessorId - itself the 8-bit initial
// APIC ID on pre-x2APIC systems).
//
// Without the fallback, every AP exit on a Wolfdale resolved to index
// 0 (the BSP) and spilled into gGuest[0], corrupting the BSP's saved
// state and breaking any OS-agnostic guest that brings up APs.
// ---------------------------------------------------------------------------
UINTN
VmxGetCurrentCpuIndexByCpuid (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  ApicId;

  //
  // FIX (audit #1): choose the x2APIC path from CPUID.1:ECX[21], NOT from
  // the max leaf.  Penryn/Wolfdale report max leaf 0xD (>= 0xB) but leaf
  // 0xB returns all zeros, so a max-leaf test maps every CPU to APIC ID 0.
  //
  VMX_BENCH_OP (VmxBenchOpCpuid);
  AsmCpuid (0x1, &Eax, &Ebx, &Ecx, &Edx);
  if ((Ecx & BIT21) != 0) {
    VMX_BENCH_OP (VmxBenchOpCpuid);
    AsmCpuidEx (0xB, 1, &Eax, &Ebx, &Ecx, &Edx);
    ApicId = Edx;
    if (ApicId < sizeof (mApicIdToCpuIndex) &&
        mApicIdToCpuIndex[ApicId] != SSE42HV_APIC_ID_INVALID) {
      return mApicIdToCpuIndex[ApicId];
    }
  }

  //
  // Fallback: CPUID(1) EBX[31:24] = 8-bit initial APIC ID.  This is
  // the only mechanism Wolfdale (Penryn-45nm) and every other
  // pre-Nehalem Core 2 exposes.  VmxInitApicIdMap populates the same
  // mApicIdToCpuIndex[] table with these IDs (via. MP services), so
  // the lookup succeeds.
  //
  VMX_BENCH_OP (VmxBenchOpCpuid);
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  ApicId = (Ebx >> 24) & 0xFF;
  if (ApicId < sizeof (mApicIdToCpuIndex) &&
      mApicIdToCpuIndex[ApicId] != SSE42HV_APIC_ID_INVALID) {
    return mApicIdToCpuIndex[ApicId];
  }

  //
  // Neither lookup succeeded. Returning the explicit out-of-range
  // sentinel forces every caller to stop; aliasing an unknown AP to
  // BSP state can corrupt another processor's VMCS and guest registers.
  return SSE42HV_MAX_VCPU;
}

UINTN
VmxGetCurrentCpuIndex (
  VOID
  )
{
  UINTN   FastIndex;

  VMX_BENCH_OP (VmxBenchOpCpuIndex);

  //
  // FAST PATH (exit handler): the host stack pointer proves which CPU this is.
  // See VmxCpuIndexFromHostStack.  Everything else - driver entry, pre-launch
  // self-tests, guest-mode callers - falls through to the CPUID path.
  //
  if (VmxCpuIndexFromHostStack (&FastIndex)) {
    return FastIndex;
  }

  return VmxGetCurrentCpuIndexByCpuid ();
}

// ---------------------------------------------------------------------------
// Allocate the VMXON region (4 KiB, 4 KiB-aligned).  The first UINT32
// of the region must contain the VMCS revision ID read from
// IA32_VMX_BASIC before VMXON is issued.
// ---------------------------------------------------------------------------
STATIC
EFI_STATUS
VmxAllocateVmxonRegion (
  VMX_CPU_CONTEXT  *Ctx
  )
{
  UINT32  RevId;

  //
  // Allocate from the runtime-typed host arena (EfiRuntimeServicesData)
  // so the VMXON region survives ExitBootServices.  VmxHostAllocAligned
  // RuntimePages returns NULL if the arena is uninitialised (early
  // bring-up) - historically we fell back to AllocateAlignedPages here
  // so the self-test path worked before VmxHostPrepare had run.  That
  // fallback was REMOVED in the FIX-4 idempotency pass: the EBS
  // callback path (PcdSse42HvDeferVmxonToExitBootServices=TRUE, the
  // CloverEFI production profile) calls VmxInitialize from inside the
  // ExitBootServices notification, where calling the gBS allocator
  // after the OS loader has captured the memory-map key is undefined
  // behaviour (it changes the key - winload retries - the callback
  // re-fires - re-allocation - leak + retry storm).  In production
  // VmxHostPrepare always runs at DXE entry before the EBS callback,
  // so the arena is always initialised by the time we get here.  If
  // the arena is genuinely exhausted we ASSERT and return OOM rather
  // than silently reaching into gBS.  The early-bring-up self-test
  // path now requires VmxHostPrepare to have run (which it does in
  // every real call site).
  //
  Ctx->VmxonRegion = VmxHostAllocAlignedRuntimePages (
                       EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                       );
  if (Ctx->VmxonRegion == NULL) {
    ASSERT (Ctx->VmxonRegion != NULL);
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Ctx->VmxonRegion, VMCS_ALIGNMENT);
  RevId = VmxReadRevisionId ();
  *(volatile UINT32 *)Ctx->VmxonRegion = RevId;

  //
  // Keep the two values a VMXON failure has to explain: the capability word
  // and the revision ID actually written.  See the refusal record in
  // Sse42HvRefusal.h.
  //
  mVmxBasic = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
  mVmxRevId = RevId;

  Ctx->VmxonRegionPhys = VmxHostVaToPa (Ctx->VmxonRegion);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VMX: VMXON region phys=0x%Lx aligned=%u RevId=0x%x (IA32_VMX_BASIC=0x%Lx) readback=0x%x\n",
          Ctx->VmxonRegionPhys,
          (Ctx->VmxonRegionPhys & (VMCS_ALIGNMENT - 1)) == 0 ? 1u : 0u,
          RevId,
          AsmReadMsr64 (MSR_IA32_VMX_BASIC),
          *(volatile UINT32 *)Ctx->VmxonRegion));
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Allocate and initialise the VMCS itself (4 KiB, 4 KiB-aligned).
// ---------------------------------------------------------------------------
STATIC
EFI_STATUS
VmxAllocateVmcs (
  VMX_CPU_CONTEXT  *Ctx
  )
{
  UINT32  RevId;

  Ctx->Vmcs = VmxHostAllocAlignedRuntimePages (
                EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                );
  if (Ctx->Vmcs == NULL) {
    ASSERT (Ctx->Vmcs != NULL);
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Ctx->Vmcs, VMCS_ALIGNMENT);
  RevId = VmxReadRevisionId ();
  *(volatile UINT32 *)Ctx->Vmcs = RevId;

  Ctx->VmcsPhys = VmxHostVaToPa (Ctx->Vmcs);

  Ctx->MsrBitmap = VmxHostAllocAlignedRuntimePages (
                     EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                     );
  Ctx->IoBitmapA = VmxHostAllocAlignedRuntimePages (
                     EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                     );
  Ctx->IoBitmapB = VmxHostAllocAlignedRuntimePages (
                     EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                     );

  //
  // C5 (v0.25.8): VMCS MSR auto-load/store lists.  One page each is
  // far more than the ~10 entries we need (a 4 KiB page holds 256
  // 16-byte entries).  Page-aligned because the VMCS address fields
  // require it.
  //
  Ctx->MsrExitStore = (VMCS_MSR_ENTRY *)VmxHostAllocAlignedRuntimePages (
                        EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                        );
  Ctx->MsrExitLoad  = (VMCS_MSR_ENTRY *)VmxHostAllocAlignedRuntimePages (
                        EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                        );
  Ctx->MsrEntryLoad = (VMCS_MSR_ENTRY *)VmxHostAllocAlignedRuntimePages (
                        EFI_SIZE_TO_PAGES (VMCS_ALIGNMENT)
                        );

  if (Ctx->MsrBitmap == NULL || Ctx->IoBitmapA == NULL ||
      Ctx->IoBitmapB == NULL ||
      Ctx->MsrExitStore == NULL || Ctx->MsrExitLoad == NULL ||
      Ctx->MsrEntryLoad == NULL) {
    ASSERT (Ctx->MsrBitmap != NULL);
    ASSERT (Ctx->IoBitmapA != NULL);
    ASSERT (Ctx->IoBitmapB != NULL);
    ASSERT (Ctx->MsrExitStore != NULL);
    ASSERT (Ctx->MsrExitLoad != NULL);
    ASSERT (Ctx->MsrEntryLoad != NULL);
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Ctx->MsrExitStore, VMCS_ALIGNMENT);
  ZeroMem (Ctx->MsrExitLoad,  VMCS_ALIGNMENT);
  ZeroMem (Ctx->MsrEntryLoad, VMCS_ALIGNMENT);

  //
  // Populate the MSR lists.  The exit-store list and entry-load list
  // share the same MSR index set: the guest-state MSRs that must be
  // saved on VM-exit and restored on VM-entry.  The exit-load list
  // holds the HOST's values of those same MSRs, so VM-exit restores
  // the host state the guest may have clobbered.
  //
  // We seed the exit-load (host) list with the current host MSR values;
  // the CPU will keep them current automatically once VM-exit/load is
  // armed.  We seed the exit-store / entry-load (guest) lists with the
  // same host values as the initial guest state - the guest will
  // overwrite them on its first WRMSR, and the save/restore cycle then
  // maintains the divergence.
  //
  // EFER is intentionally absent (handled by the dedicated control
  // trio).  Adding it here would double-save/restore and could conflict.
  //
  //
  // C6: MSR load/store lists DISARMED.
  //
  // As shipped, these three lists were seeded once from the *host* MSRs
  // and never refreshed.  The MSR-load area is applied after the
  // guest-state area on every VM entry, so each entry re-installed the
  // firmware's FS_BASE / GS_BASE / KERNEL_GS_BASE / STAR / LSTAR /
  // SYSENTER_* values over whatever the guest had programmed - including
  // the VMCS guest-state fields written by HandleMsrWrite.  The guest
  // could therefore never set its own SYSCALL entry point or TLS base,
  // and every thread switch reverted FS_BASE to the firmware value.
  //
  // Two of the listed MSRs do not exist on the target part at all:
  // IA32_CSTAR (0xC0000083) is AMD-only, and IA32_TSC_AUX (0xC0000103)
  // requires RDTSCP, which Penryn does not implement.  Loading an
  // unsupported MSR fails VM entry (exit reason 34, "MSR loading"), and
  // the RDMSR used to seed the list raises #GP in root mode - before the
  // private root IDT is installed, so it lands in the firmware's handler.
  //
  // None of these MSRs need saving.  FS_BASE, GS_BASE and SYSENTER_* have
  // VMCS guest-state fields and are switched by the processor itself; the
  // rest (STAR, LSTAR, FMASK, KERNEL_GS_BASE) are written straight
  // through to the hardware MSR by MsrWriteGuestShadow(), and nothing
  // that runs in VMX root uses them.  Disarming the lists also removes
  // three pages of per-CPU arena pressure.
  //
  // The three arrays are still allocated and stay zeroed; a follow-up
  // should remove the allocations and the VMX_CPU_CONTEXT fields with
  // them.
  //
  Ctx->MsrListCount = 0;

  //
  // Set every byte of the MSR bitmap to 0xFF: every MSR access traps.
  // MsrBitmapSetup() then clears the bits for the MSRs that exist on
  // the Wolfdale host (EFER, STAR, LSTAR, FS_BASE, SYSENTER_*, etc.)
  // so they pass through to the real CPU with zero hypervisor overhead.
  // MSRs that Windows 11 probes but that DON'T exist on Wolfdale
  // (SPEC_CTRL, PRED_CMD, ARCH_CAPABILITIES, FLUSH_CMD, TSX_CTRL,
  // UMWAIT_CONTROL, XFD, ...) stay 0xFF and reach HandleMsrRead /
  // HandleMsrWrite, which synthesise the conservative "feature absent"
  // answer that lets boot continue.
  //
  SetMem (Ctx->MsrBitmap, VMCS_ALIGNMENT, 0xFF);
  MsrBitmapSetup (Ctx->MsrBitmap);
  //
  // I/O bitmaps: bit SET means the access causes a VM exit.
  //
  // Trapping every port (the old 0xFF fill) makes a guest that merely polls a
  // UART status register take one VM exit per poll.  Nothing here virtualises
  // I/O devices - accesses reach the real hardware either way - so passing them
  // through changes no semantics, it only removes an exit.
  //
  // The exception is the ACPI PM1a_CNT port, which the S3/S5 policy must
  // intercept.  That port is firmware-supplied (FADT PM1_CNT_BLK): on an ICH7
  // board PMBASE can put it at 0x504, so a compile-time range would leave the
  // sleep policy silently dead on the very boards this driver targets.
  //
  ZeroMem (Ctx->IoBitmapA, VMCS_ALIGNMENT);
  ZeroMem (Ctx->IoBitmapB, VMCS_ALIGNMENT);
  {
    UINT16  SleepPort  = Sse42HvAcpiGetSleepPort ();
    UINT16  PcdPort    = FixedPcdGet16 (PcdSse42HvPm1aCntPort);
    UINT16  SleepPortB = Sse42HvAcpiGetSleepPortB ();

    if (SleepPort != 0) {
      VmxTrapIoPort (SleepPort);
      VmxTrapIoPort ((UINT16)(SleepPort + 1));
    }
    if (PcdPort != 0 && PcdPort != SleepPort) {
      VmxTrapIoPort (PcdPort);
      VmxTrapIoPort ((UINT16)(PcdPort + 1));
    }
    //
    // v53 (audit F-03): a PM1b_CNT write with SLP_EN suspends just like PM1a.
    // Trap it (and its high byte) when the FADT describes one.
    //
    if (SleepPortB != 0) {
      VmxTrapIoPort (SleepPortB);
      VmxTrapIoPort ((UINT16)(SleepPortB + 1));
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VMX: I/O passthrough except PM1a_CNT 0x%x (PCD 0x%x), "
            "PM1b_CNT 0x%x\n",
            (UINT64)SleepPort, (UINT64)PcdPort, (UINT64)SleepPortB));
  }

  return EFI_SUCCESS;
}

//
// Trap one I/O port in every CPU's bitmaps.
//
// The sleep port is whatever the firmware's FADT reports, so it cannot be a
// compile-time constant.  Safe to call at any time: the bitmaps are plain
// memory already programmed into the VMCS, so a change takes effect on the
// next I/O instruction - which is what lets the deferred ReadyToBoot rescan
// arm it late.
//
VOID
VmxTrapIoPort (
  IN UINT16  Port
  )
{
  UINTN  Cpu;
  UINT8  *Bitmap;

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    if (Port < 0x8000) {
      Bitmap = gVmxContext[Cpu].IoBitmapA;
    } else {
      Bitmap = gVmxContext[Cpu].IoBitmapB;
    }
    if (Bitmap == NULL) {
      continue;
    }
    Bitmap[(Port & 0x7FFF) / 8] |= (UINT8)(1U << (Port & 7));
  }
}


//
// V32/A2: GUEST_IA32_EFER write-failure logging.  On Penryn-class VT-x (and on
// the Bochs core2 model before its VMCS has been configured) the VMWRITE fails
// with instruction error 12; the guest's EFER really travels through the
// MSR-load lists, so the failure is benign but used to be logged on every EFER
// transition (thousands of lines per Linux/S3 boot).  The WRITE is still
// attempted every time - support can differ per VMCS, so a global "unsupported"
// cache must never skip it - only the repeated LOG is suppressed.
//
STATIC BOOLEAN  mEferWriteLogSuppressed;

// ---------------------------------------------------------------------------
// VmxWrite / VmxRead wrappers used by everyone else in the driver.
// ---------------------------------------------------------------------------
EFI_STATUS
EFIAPI
VmxWrite (
  UINT32  Field,
  UINTN   Value
  )
{
  UINT32  Err;

  VMX_BENCH_OP (VmxBenchOpVmWrite);
  //
  // ONE resolver call, not two: this is the second-hottest VMCS accessor on the
  // exit path and the old shape called VmxGetCurrentCpuIndex() twice in the
  // same condition (measured 1.09 us per call on the rigs).
  //
  {
    UINTN  Cpu = VmxGetCurrentCpuIndex ();

    if ((Cpu >= SSE42HV_MAX_VCPU) || !gVmxContext[Cpu].VmxOn) {
      return EFI_DEVICE_ERROR;
    }
  }
  Err = AsmVmwrite ((UINT64)Field, (UINT64)Value);
  if (Err != 0) {
    UINT64  InsnErr = 0;
    AsmVmread (VMCS_RO_INSTR_ERROR, &InsnErr);
    if (!((Field == VMCS_GUEST_IA32_EFER) && mEferWriteLogSuppressed)) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMWRITE field=0x%x err=%u insnerr=%u\n",
              Field, Err, (UINT32)InsnErr));
    }
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
VmxRead (
  UINT32  Field,
  UINTN   *Value
  )
{
  UINT32  Err;
  UINT64  V;
  UINTN   Cpu;

  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  V = 0;
  VMX_BENCH_OP (VmxBenchOpVmRead);
  Cpu = VmxGetCurrentCpuIndex ();
  if ((Cpu >= SSE42HV_MAX_VCPU) || !gVmxContext[Cpu].VmxOn) return EFI_DEVICE_ERROR;
  //
  // V35/JOB2: do not issue a VMREAD the part is known to reject.
  //
  // GUEST_IA32_EFER (0x2806) does not exist on this CPU class (first-gen
  // VT-x without the IA-32e guest-EFER control, and Bochs's core2 model).
  // VmxSetupVmcsGuest already probes the field at every VMCS setup (VMWRITE
  // + readback) and records the verdict in Ctx->EferFieldState; when the
  // field was rejected there, the access below would fail anyway and every
  // caller already falls back to the software shadow (Ctx->GuestEfer).  The
  // attempt itself is not free: Bochs logs one "VMREAD: not supported field
  // 0x00002806" line per attempt, and the per-VM86-thunk callers
  // (GetGuestBytes / EmulatorGetPagingState) made that 538,492 of 546,381
  // log lines in a 900 s Windows run, truncating it at the log cap.
  //
  if ((Field == VMCS_GUEST_IA32_EFER) &&
      (gVmxContext[Cpu].EferFieldState == SSE42HV_EFER_FIELD_ABSENT)) {
    return EFI_DEVICE_ERROR;
  }
  Err = AsmVmread ((UINT64)Field, &V);
  if (Err != 0) {
    //
    // GUEST_IA32_EFER (0x2806) does not exist on this CPU class (first-gen
    // VT-x without the IA-32e guest control).  Every caller of the EFER read
    // already falls back to the shadow copy in the per-CPU context, so the
    // failure is expected and must not be logged: the call sits on the
    // per-exit and per-emulation path and produced thousands of ERROR lines
    // per boot, which drowned the COM2 log (the S3/x2APIC verification
    // evidence in it) and cost seconds of serial time per run.
    //
    if (Field != VMCS_GUEST_IA32_EFER) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMREAD field=0x%x err=%u\n", Field, Err));
    }
    return EFI_DEVICE_ERROR;
  }

  *Value = (UINTN)V;
  return EFI_SUCCESS;
}

//
// Guest-visible CR4: the CR4 read shadow minus the host-owned VMXE bit.
//
// CPUID.01H:ECX[27] (OSXSAVE) is defined as "the OS has set CR4.OSXSAVE", so
// it has to follow the guest's own CR4 writes.  Reading VMCS_GUEST_CR4 would
// not: OSXSAVE is host-owned in VMCS_CR4_GUEST_HOST_MASK (the host hardware
// has no OSXSAVE, so loading a guest CR4 with it set would #GP in root mode),
// which means the real field always has the bit clear while the read shadow
// carries what the guest wrote.  VmxExit.c's CR4-write handler keeps the two
// in sync: every guest `mov cr4` updates both, guest bits in the shadow and
// only the legal bits in the real field.
//
UINT64
VmxGetGuestCr4View (
  VOID
  )
{
  UINTN  Cr4;

  Cr4 = 0;
  if (EFI_ERROR (VmxRead (VMCS_CR4_READ_SHADOW, &Cr4))) {
    //
    // No VMCS is current (root-mode self-tests call the CPUID handler
    // directly).  Return the architectural reset value: OSXSAVE is clear
    // until the guest sets it.
    //
    return 0;
  }
  return (UINT64)Cr4 & ~(UINT64)CR4_VMXE;
}

/**
  Build the guest's CR4 read shadow for a launch path.

  v56 (audit "CR4/VMXE"): the four launches used to open-code this mask, and
  the S3 wake path forgot the VMXE term - so the woken OS read a CR4 that said
  "VMX enabled outside SMX", hypervisor state the guest must never see.  One
  function, used by VmxSetupVmcsGuest (boot), VmxSetupVmcsParkGuest (S3 park),
  SipiSetupVm86Guest (SIPI/VM86) and VmxSetupWakeVm86Guest (S3 wake), and pinned
  by the CR4_READ_SHADOW_VMXE KAT.

  @param[in] Cr4Real       The real VMCS_GUEST_CR4 value for this launch.
  @param[in] Cr4Requested  The CR4 the guest/trampoline asked to see; only its
                           OSXSAVE bit is carried (the real field cannot hold
                           OSXSAVE on this host, so the shadow is its home).

  @return The value to write to VMCS_CR4_READ_SHADOW.  Never has VMXE set.
**/
UINT64
EFIAPI
VmxGuestCr4Shadow (
  IN UINT64  Cr4Real,
  IN UINT64  Cr4Requested
  )
{
  return (Cr4Real & ~(UINT64)(CR4_VMXE | CR4_OSXSAVE)) |
         (Cr4Requested & (UINT64)CR4_OSXSAVE);
}

// ---------------------------------------------------------------------------
// Configure the host-state area of the VMCS.  When we VM-EXIT the CPU
// loads these values, so they must point at memory that is valid for
// host execution.  We point RIP at our C-level VM-exit dispatcher.
// ---------------------------------------------------------------------------
extern VOID VmxAsmHostEntry (VOID);   // implemented in VmxExit.c stub

//
// Non-static: S3Resume.c's VmxSetupVmcsParkGuest calls this to populate
// the park VMCS's host state.
//
EFI_STATUS
VmxSetupVmcsHost (
  VMX_CPU_CONTEXT  *Ctx
  )
{
  UINTN   Cr0;
  UINTN   Cr4;
  UINTN   HostRsp;
  UINTN   CpuIndex;

  CpuIndex = (UINTN)(Ctx - gVmxContext);
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Host stacks are ONE contiguous runtime-arena pool, one slot per logical
  // CPU, so the exit handler can derive this CPU's index from HOST_RSP with
  // pointer arithmetic instead of two CPUID instructions (see
  // VmxCpuIndexFromHostStack in Internal.h).  The pool is allocated once,
  // here, from the runtime arena: it must survive ExitBootServices, so it
  // cannot be a static array in the driver image.
  //
  //
  // GATE: the fast index is only sound when every CPU's host stack is its own
  // pool slot, and that is only guaranteed when every CPU is launched by the
  // firmware's MP services into its own context.  On a platform where this
  // driver PROVISIONS extra CPUs and starts them itself (Clover/SeaBIOS
  // exposes 1 CPU while the MADT enumerates 2, so the driver self-starts the
  // AP via a SIPI into its park VMCS), the AP's root context does not line up
  // with the pool slot it was given: measured on the Clover 2-CPU rig, enabling
  // the fast path there made the self-started AP's VM entry fail with
  // reason=33 field=7 (and, because the entry-repair path resumes, an endless
  // "repair, retry, fail" loop: 1,674 failures, guest never got its second CPU).
  // With the gate closed the same rig is green (2 CPUs, /init at 15.6 s,
  // 0 VM-entry failures).
  //
  //
  // S3 re-arm calls this function AGAIN from the RELOCATED image: the park
  // VMCS is rebuilt from the reset state on every resume (S3RebuildParkVmcs ->
  // VmxSetupVmcsHost).  The "tried" latch is a plain static in the ORIGINAL
  // image unless published: a copy that read 0 here would allocate a SECOND
  // pool and move mVmxHostStackPoolBase away from the stacks the BSP and the
  // other CPUs are already using.  Publish the latch into the copy and treat
  // an already-published pool base as "tried" as well, so only the first call
  // (on the original image, before any guest runs) allocates.
  //
  if (!mVmxPlatformHasSelfStartAps && !mVmxHostStackPoolTried &&
      mVmxHostStackPoolBase == 0) {
    UINTN  Slots;
    VOID   *Pool;

    mVmxHostStackPoolTried = TRUE;
    *(volatile BOOLEAN *)VmxHostGetRelocatedSymbol (
                            (UINTN)&mVmxHostStackPoolTried) = TRUE;
    Slots = mVmxDetectedCpus;
    if (Slots == 0) {
      Slots = 1;
    }
    if (Slots > SSE42HV_MAX_VCPU) {
      Slots = SSE42HV_MAX_VCPU;
    }
    Pool = VmxHostAllocAlignedRuntimePages (
             EFI_SIZE_TO_PAGES (Slots * VMX_HOST_STACK_SIZE));
    if (Pool != NULL) {
      UINTN  PoolBase = (UINTN)Pool;

      mVmxHostStackPoolBase  = PoolBase;
      mVmxHostStackPoolSlots = Slots;
      //
      // PUBLISH IN BOTH COPIES.  The exit handler runs from the *relocated*
      // image copy in reserved memory (HOST_RIP points into it), so the plain
      // globals it reads are the copy's - and the copy was taken by
      // VmxHostPrepare BEFORE this function ran.  Without this write the fast
      // index path would read 0 in root mode and silently never engage (which
      // is exactly what the first bench run measured: every storm phase cost
      // the same, i.e. the slow path).  Same pattern as ApSelfStartProbeSipiWake.
      //
      *(volatile UINTN *)VmxHostGetRelocatedSymbol ((UINTN)&mVmxHostStackPoolBase)  = PoolBase;
      *(volatile UINTN *)VmxHostGetRelocatedSymbol ((UINTN)&mVmxHostStackPoolSlots) = Slots;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] host stacks: one %lu-byte-stride pool at 0x%lx, %lu slot(s) "
              "- the VM-exit CPU index is pointer arithmetic from HOST_RSP\n",
              (UINT64)VMX_HOST_STACK_SIZE, (UINT64)PoolBase,
              (UINT64)Slots));
    } else {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] host stack pool allocation failed - falling back to "
              "per-CPU stacks and the CPUID index path\n"));
    }
  }

  Cr0 = AsmReadCr0 ();
  Cr4 = AsmReadCr4 ();
  // VMCS host-state loads GDTR/IDTR bases but not limits. The VM-exit
  // trampoline executes LGDT/LIDT immediately on entry to restore both.
  if (gVmxHostBlock.Pml4Phys == 0 || gVmxHostBlock.GuestGdt == NULL ||
      gVmxHostBlock.Tss == NULL || gVmxHostBlock.Idt == NULL ||
      gVmxHostBlock.IdtLimit != 0x0FFF) {
    return EFI_UNSUPPORTED;
  }

  // All VMX-root CPUs use the private flat GDT/TSS and private IDT.  This
  // avoids depending on firmware/OS descriptor tables after ExitBootServices.
  //
  // #J: every field write is checked.  Ignoring the result meant a refused
  // host-state field (e.g. a selector the CPU does not accept, or a TR base the
  // VMCS cannot hold) turned into a non-obvious "VM-entry failure" later, with
  // the real VMWRITE error lost.
  //
#define HOST_WRITE_OR_FAIL(Field, Value)                                      \
  do {                                                                        \
    if (EFI_ERROR (VmxWrite ((UINT32)(Field), (UINTN)(Value)))) {              \
      DEBUG ((DEBUG_ERROR,                                                     \
              "[Sse42Hv] VmxSetupVmcsHost: VMWRITE field 0x%x failed\n",       \
              (UINT32)(Field)));                                              \
      return EFI_DEVICE_ERROR;                                                \
    }                                                                         \
  } while (0)

  HOST_WRITE_OR_FAIL (VMCS_HOST_CS_SELECTOR, VMX_GDT_CODE_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_SS_SELECTOR, VMX_GDT_DATA_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_DS_SELECTOR, VMX_GDT_DATA_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_ES_SELECTOR, VMX_GDT_DATA_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_FS_SELECTOR, VMX_GDT_DATA_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_GS_SELECTOR, VMX_GDT_DATA_SEL);
  HOST_WRITE_OR_FAIL (VMCS_HOST_TR_SELECTOR, gVmxHostBlock.GuestTrSelector);

  HOST_WRITE_OR_FAIL (VMCS_HOST_CR0, Cr0);
  HOST_WRITE_OR_FAIL (VMCS_HOST_CR3, gVmxHostBlock.Pml4Phys);
  HOST_WRITE_OR_FAIL (VMCS_HOST_CR4, Cr4 | CR4_VMXE);
  HOST_WRITE_OR_FAIL (VMCS_HOST_GDTR_BASE, (UINTN)gVmxHostBlock.GuestGdt);
  HOST_WRITE_OR_FAIL (VMCS_HOST_IDTR_BASE, (UINTN)gVmxHostBlock.Idt);
  HOST_WRITE_OR_FAIL (VMCS_HOST_FS_BASE, AsmReadMsr64 (MSR_IA32_FS_BASE));
  HOST_WRITE_OR_FAIL (VMCS_HOST_GS_BASE,
                      VmxHostGetRelocatedSymbol ((UINTN)&gGuest[CpuIndex]));
  //
  // H-2: this CPU's own host TSS slot.  The GDT descriptor at 0x18 is shared
  // (VM exit takes the base from this field, not from the descriptor), but
  // the page/bytes are no longer shared by every vCPU.
  //
  HOST_WRITE_OR_FAIL (VMCS_HOST_TR_BASE,
                      (UINTN)VmxHostTssForCpu (CpuIndex, FALSE));

  // Host RIP is the relocated VM-exit entry; host RSP is private runtime data.
  HOST_WRITE_OR_FAIL (VMCS_HOST_RIP,
                      VmxHostGetRelocatedSymbol ((UINTN)VmxAsmHostEntry));
  //
  // The host stack: this CPU's slot of the contiguous pool when the pool exists
  // (the fast index path depends on exactly this placement), otherwise the old
  // per-CPU allocation.  This helper is called again when the S3 park VMCS is
  // built for an AP (S3ResumeArm/S3BuildParkSlots), and the park VMCS is a clone
  // that must share the AP's host stack: re-allocating 32 KiB per call exhausted
  // the per-CPU
  // arena and made S3 arming fail with "park VMCS setup failed: Out of
  // Resources" on a multi-CPU system.  Computing the slot address is idempotent,
  // so the clone gets the same stack.
  //
  if ((mVmxHostStackPoolBase != 0) && (CpuIndex < mVmxHostStackPoolSlots)) {
    Ctx->HostStack = (VOID *)(mVmxHostStackPoolBase +
                              (CpuIndex << VMX_HOST_STACK_SHIFT));
  } else if (Ctx->HostStack == NULL) {
    Ctx->HostStack = VmxHostAllocAlignedRuntimePages (
                       EFI_SIZE_TO_PAGES (8 * VMCS_ALIGNMENT));
    if (Ctx->HostStack == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }
  HostRsp = (UINTN)Ctx->HostStack + 8 * VMCS_ALIGNMENT - 0x100;
  HOST_WRITE_OR_FAIL (VMCS_HOST_RSP, HostRsp);
#undef HOST_WRITE_OR_FAIL
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Configure the guest-state area of the VMCS.  Since we are virtualizing
// the *currently running* environment, we mirror the host state into the
// guest fields.  The guest will resume at the RIP/RSP saved by the caller
// (VmxLaunchGuest) - the trick is that VMLAUNCH takes over from the
// current execution context, so we capture the caller's RIP via a tiny
// calling-convention shim.
// ---------------------------------------------------------------------------
//
// DIAGNOSTIC: raw progress markers on Bochs's port 0xE9 (its debug console,
// enabled with "port_e9_hack: enabled=1").  The DEBUG() path needs the
// emulated UART to be healthy, which is exactly what is in doubt on the
// CloverEFI/SeaBIOS boot, so init progress is signalled independently.
//
// Gated by SSE42HV_PORT_E9_MARKERS (Internal.h) so a RELEASE build performs
// no unconditional port writes: the macro compiles to nothing when the flag
// is 0.  Set the flag to 1 in Internal.h to reproduce a bring-up trace.
//
#if SSE42HV_PORT_E9_MARKERS
#define VMX_MARK(c)  IoWrite8 (0xE9, (UINT8)(c))
#else
#define VMX_MARK(c)  do { } while (0)
#endif

STATIC
EFI_STATUS
VmxSetupVmcsGuest (
  VMX_CPU_CONTEXT  *Ctx,
  UINTN            GuestRip,
  UINTN            GuestRsp,
  UINTN            GuestRflags
  )
{
  UINTN               Cr0;
  UINTN               Cr3;
  UINTN               Cr4;
  UINTN               TssCpu;
  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxSetupVmcsGuest ENTER: GuestRip=0x%Lx Rsp=0x%Lx Rflags=0x%Lx\n", (UINT64)GuestRip, (UINT64)GuestRsp, (UINT64)GuestRflags));
  IA32_DESCRIPTOR     Gdtr;
  IA32_DESCRIPTOR     Idtr;
  UINT64              Efer;

  TssCpu = (UINTN)(Ctx - gVmxContext);
  if (TssCpu < SSE42HV_MAX_VCPU) {
    //
    // v52 (audit H-3b): every launch rebuilds the VMCS guest state, and the
    // exit-path diagnostics/ratchets must not survive that.  This is the one
    // point every launch funnels through (BSP cold boot, every AP, and both
    // S3 re-launches).  The counters live in the RELOCATED image - the copy
    // the exit path updates - so call through VmxHostGetRelocatedSymbol();
    // a direct call would clear the original image's copies instead.  CPU 0
    // also clears the file-scope log budgets; APs clear only their own slot,
    // so concurrent AP launches cannot clobber the BSP's counters.
    //
    if (TssCpu == 0) {
      ((VOID (*)(VOID))(UINTN)VmxHostGetRelocatedSymbol (
         (UINTN)VmxExitResetAllDiagnostics)) ();
    } else {
      ((VOID (*)(UINTN))(UINTN)VmxHostGetRelocatedSymbol (
         (UINTN)VmxExitResetDiagnostics)) (TssCpu);
    }
  }

  //
  // Segment access-rights descriptor encoding (SDM Vol. 3C, -24.4.1).
  // We construct the descriptor for a flat, present, data/code segment.
  //
  #define SEG_AR(Type, S, Dpl, P, L, D, G) \
    ( ((Type) & 0xF) | (((S) & 0x1) << 4) | (((Dpl) & 0x3) << 5) \
    | (((P) & 0x1) << 7) | (((L) & 0x1) << 13) | (((D) & 0x1) << 14) \
    | (((G) & 0x1) << 15) | (0x1 << 12) /* must be 1 */ )

  Cr0 = AsmReadCr0 ();
  Cr3 = AsmReadCr3 ();
  Cr4 = AsmReadCr4 ();
  Efer = AsmReadMsr64 (MSR_IA32_EFER);
  AsmReadGdtr (&Gdtr);
  AsmReadIdtr (&Idtr);

  //
  // CR0 / CR4 guest/host masks.  We let the guest own most bits, but trap
  // CR4.OSXSAVE writes: CPUID.01H now advertises XSAVE/OSXSAVE (the four
  // XSAVE-family instructions are emulated in Xsave.c), but the host hardware
  // is a Core 2 with no XSAVE at all - a root-mode `mov cr4` with OSXSAVE set
  // would #GP.  So OSXSAVE stays host-owned in the mask: the real
  // VMCS_GUEST_CR4 never carries the bit, the read shadow carries exactly what
  // the guest wrote, and HandleCrAccess() reflects every guest CR4 write into
  // both (guest bits into the shadow, only host-legal bits into the real
  // field).  CPUID.01H:ECX[27] is derived from the read shadow through
  // VmxGetGuestCr4View(), so "set OSXSAVE, read it back, CPUID agrees" holds.
  //
  // The bit is NOT set in VMCS_GUEST_CR4 itself: on a non-XSAVE host it is
  // reserved-0 and VM-entry's CR4_FIXED consistency check would fail.
  //
  {
  // CR4.VMXE is host state: the guest must never see that VMX is enabled.
  UINT64  Cr4Mask   = SSE42HV_GUEST_CR4_HOST_MASK;
    //
    // The guest starts with CR4.OSXSAVE clear - the architectural reset state
    // for the virtual CPU, regardless of what the root-mode CR4 contains.  The
    // CR4-write handler flips it in this shadow as soon as the guest enables
    // it; keeping it in the guest/host mask is what stops the write from
    // reaching the hardware.
    //
    UINT64  Cr4Shadow = Cr4 & ~CR4_OSXSAVE;     // guest-visible CR4

    //
    // N1 (v0.25.10): CR0 guest/host mask.  The prior code set this to
    // 0, so every CR0 bit was guest-owned - a guest `mov cr0, rax`
    // that cleared CR0.PG/PE/CD/NW mutated the host's CR0 directly,
    // and on the next VM-exit the host ran unpaged (triple-fault) or
    // with caches desynced.  We now host-own the paging/cache bits so
    // guest CR0 writes to them are trapped and emulated (or refused)
    // by HandleCrAccess, and guest reads see the read shadow.
    //
    UINT64  Cr0Mask   = SSE42HV_GUEST_CR0_HOST_MASK;
    VmxWrite (VMCS_CR0_GUEST_HOST_MASK, Cr0Mask);
    VmxWrite (VMCS_CR4_GUEST_HOST_MASK, Cr4Mask);
    VmxWrite (VMCS_CR0_READ_SHADOW, Cr0);
    //
    // One builder for the guest's CR4 view: VMXE never appears, OSXSAVE comes
    // from the guest's own request (clear at reset).  See VmxGuestCr4Shadow.
    //
    VmxWrite (VMCS_CR4_READ_SHADOW, VmxGuestCr4Shadow (Cr4Shadow, Cr4Shadow));
  }

  VmxWrite (VMCS_GUEST_CR0, Cr0);
  VmxWrite (VMCS_GUEST_CR3, Cr3);
  VmxWrite (VMCS_GUEST_CR4, Cr4);
  VmxWrite (VMCS_GUEST_DR7, 0x400);

  //
  // GUEST_LINK_POINTER: must be either 0xFFFFFFFFFFFFFFFF (the "no
  // shadow VMCS" sentinel) or a valid 4 KiB-aligned physical address
  // of a VMCS whose revision ID matches the current VMCS's.  Leaving
  // it at 0 makes Bochs try to dereference phys 0 as a VMCS and fail
  // VM-entry with "VMCS link pointer incorrect revision ID 0 != N".
  // We don't use VMCS shadowing, so write the sentinel.
  //
  VmxWrite (VMCS_GUEST_LINK_POINTER, 0xFFFFFFFFFFFFFFFFull);

  VmxWrite (VMCS_GUEST_RIP, GuestRip);
  VmxWrite (VMCS_GUEST_RSP, GuestRsp);
  VmxWrite (VMCS_GUEST_RFLAGS, GuestRflags);

  //
  // Segment selectors and bases.  In long mode CS/SS/DS/ES/FS/GS bases
  // all live at selector << 16 in the GDT (CS) or at the FS_BASE /
  // KERNEL_GS_BASE MSR.  Easiest path: read them from where the CPU
  // caches them and write the VMCS fields directly.
  //
  VmxWrite (VMCS_GUEST_CS_SELECTOR,  (UINTN)AsmReadCs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_SS_SELECTOR,  (UINTN)AsmReadSs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_DS_SELECTOR,  (UINTN)AsmReadDs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_ES_SELECTOR,  (UINTN)AsmReadEs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_FS_SELECTOR,  (UINTN)AsmReadFs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_GS_SELECTOR,  (UINTN)AsmReadGs () & 0xFFF8);
  VmxWrite (VMCS_GUEST_TR_SELECTOR, (UINTN)AsmReadTr () & 0xFFF8);
  VmxWrite (VMCS_GUEST_LDTR_SELECTOR, 0);

  VmxWrite (VMCS_GUEST_CS_BASE, 0);
  VmxWrite (VMCS_GUEST_SS_BASE, 0);
  VmxWrite (VMCS_GUEST_DS_BASE, 0);
  VmxWrite (VMCS_GUEST_ES_BASE, 0);
  VmxWrite (VMCS_GUEST_FS_BASE, AsmReadMsr64 (MSR_IA32_FS_BASE));
  VmxWrite (VMCS_GUEST_GS_BASE, AsmReadMsr64 (MSR_IA32_GS_BASE));

  //
  // TR - do NOT derive this from the firmware state.  OVMF never loads a TSS,
  // so AsmReadTr() returns 0 and the descriptor at GDTR+0 is the null
  // descriptor: TR would end up with a null selector while claiming usable
  // access rights (0x8B), which fails the VM-entry guest-state checks with
  // "InvalidGuestState".  The guest GDTR written below points at the
  // hypervisor's own GDT, which holds a busy 64-bit TSS descriptor at
  // VMX_GDT_TSS_SEL, so point TR there.
  //
  {
    UINTN  GuestTssCpu = (TssCpu < SSE42HV_MAX_VCPU) ? TssCpu : 0;

    //
    // H-2: the guest TR gets its own slot, not the host TR's page.  For a VM86
    // guest the CPU walks the VME interrupt-redirection bitmap at TR base
    // +0x48..+0x67; keeping that bitmap in a per-CPU guest slot means one
    // vCPU's VM86 phase can never rewrite what another vCPU (or the host TR)
    // is using.
    //
    VmxWrite (VMCS_GUEST_TR_SELECTOR,      (UINTN)gVmxHostBlock.GuestTrSelector);
    VmxWrite (VMCS_GUEST_TR_BASE,          (UINTN)VmxHostTssForCpu (GuestTssCpu, TRUE));
    VmxWrite (VMCS_GUEST_TR_LIMIT,         0x67);   // sizeof(VMX_TSS_64) - 1
    VmxWrite (VMCS_GUEST_TR_ACCESS_RIGHTS, 0x8b);   // 64-bit, busy TSS
  }

  VmxWrite (VMCS_GUEST_GDTR_BASE,  (UINTN)Gdtr.Base);
  VmxWrite (VMCS_GUEST_GDTR_LIMIT, Gdtr.Limit);
  VmxWrite (VMCS_GUEST_IDTR_BASE,  (UINTN)Idtr.Base);
  VmxWrite (VMCS_GUEST_IDTR_LIMIT, Idtr.Limit);

  //
  // Access rights for the standard segments.  All flat, present, 32/64-bit.
  //
  VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, SEG_AR (0xB, 1, 0, 1, 1, 0, 1));
  VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, SEG_AR (0x3, 1, 0, 1, 0, 1, 1));
  VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, SEG_AR (0x3, 1, 0, 1, 0, 1, 1));
  VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, SEG_AR (0x3, 1, 0, 1, 0, 1, 1));
  VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, SEG_AR (0x3, 1, 0, 1, 0, 1, 1));
  VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, SEG_AR (0x3, 1, 0, 1, 0, 1, 1));
  VmxWrite (VMCS_GUEST_LDTR_ACCESS_RIGHTS, BIT16);  // VMCS unusable bit
  //
  // Segment limits - 0xFFFFFFFF for everything flat.
  //
  VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFFFFFF);
  VmxWrite (VMCS_GUEST_SS_LIMIT, 0xFFFFFFFF);
  VmxWrite (VMCS_GUEST_DS_LIMIT, 0xFFFFFFFF);
  VmxWrite (VMCS_GUEST_ES_LIMIT, 0xFFFFFFFF);
  VmxWrite (VMCS_GUEST_FS_LIMIT, 0xFFFFFFFF);
  VmxWrite (VMCS_GUEST_GS_LIMIT, 0xFFFFFFFF);

  VmxWrite (VMCS_GUEST_IA32_DEBUGCTL, 0);
  VmxWrite (VMCS_GUEST_SYSENTER_CS, 0);
  VmxWrite (VMCS_GUEST_SYSENTER_EIP, 0);
  VmxWrite (VMCS_GUEST_SYSENTER_ESP, 0);
  //
  // GUEST_IA32_EFER is only consulted by VM-entry when the
  // "load IA32_EFER" VM-entry control is set. VmxSetupVmcsControls
  // requests EFER switching when the CPU/VMX implementation supports it.
  // Some Bochs CPU models (e.g.
  // core2_penryn_t9600 - exactly the Wolfdale-class target this driver
  // is designed for) gate GUEST_IA32_EFER access on the BX_VMX_EFER
  // extension and reject the VMWRITE with insnerr=12
  // (VMXERR_UNSUPPORTED_VMCS_COMPONENT_ACCESS).  The control setup
  // retries the field writes after reading the allowed-control MSRs;
  // if the fields still fail, it clears the EFER save/load controls.
  // This preserves BSP-only boot while making the AP SIPI path fail closed.
  //
  {
    EFI_STATUS  EferStatus;
    EFI_STATUS  EferReadStatus;
    UINT64      EferCheck = 0;

    //
    // V35/JOB2: this write + readback IS the field-capability probe.  Its
    // verdict is recorded in the per-CPU context and honoured by VmxRead, so
    // a VMCS that rejects GUEST_IA32_EFER (0x2806) is never VMREAD for it
    // again - the 538k Bochs "VMREAD: not supported field" lines per Windows
    // boot came from the per-VM86-thunk readers, all of which fall back to
    // Ctx->GuestEfer.  The verdict is re-probed at every VMCS setup because
    // support can differ per VMCS (the known Bochs core2 quirk: the BSP's
    // write fails while a fresh AP VMCS accepts it).  The readback is only
    // issued when the write succeeded, so a rejected field costs the probe
    // nothing.
    //
    Ctx->EferFieldState = SSE42HV_EFER_FIELD_UNPROBED;
    EferStatus = VmxWrite (VMCS_GUEST_IA32_EFER, Efer);
    if (!EFI_ERROR (EferStatus)) {
      EferReadStatus = VmxRead (VMCS_GUEST_IA32_EFER, &EferCheck);
    } else {
      EferReadStatus = EFI_DEVICE_ERROR;
    }
    Ctx->EferFieldState = !EFI_ERROR (EferReadStatus)
                            ? SSE42HV_EFER_FIELD_PRESENT
                            : SSE42HV_EFER_FIELD_ABSENT;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] EFER: local=0x%lx live_msr=0x%lx write_status=%r readback=0x%lx VMCS field %a\n",
            Efer, AsmReadMsr64 (MSR_IA32_EFER), EferStatus, EferCheck,
            (Ctx->EferFieldState == SSE42HV_EFER_FIELD_PRESENT)
              ? "usable" : "absent - shadow used, no further VMREAD"));
    if (EFI_ERROR (EferStatus)) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] GUEST_IA32_EFER VMWRITE failed (%r) - field "
              "unsupported on this CPU model; controls will be disabled if needed)\n", EferStatus));
    }
  }

  //
  // Guest activity state at VM entry.
  //
  // The BSP and every firmware-started AP are launched ACTIVE: they have a
  // long-mode continue point and an interrupt-driven park loop.
  //
  // A SELF-STARTED AP is different.  It has no firmware-provided park loop -
  // the only thing the OS will ever do with it is the standard
  // INIT-SIPI-SIPI sequence - so it is launched straight into the
  // WAIT_FOR_SIPI activity state: the VM entry suspends it, it executes not
  // one guest instruction, and the very first thing that can happen to it is
  // the SIPI VM exit (reason 4) that HandleSipi turns into the OS trampoline
  // launch.  That is exactly the state the INIT-SIPI protocol is built around,
  // and it does not depend on an INIT being delivered to a halted non-root CPU
  // (the HLT park, which the INIT path requires and which implementations may
  // mask).
  //
  // WAIT_FOR_SIPI is only legal when IA32_VMX_MISC bit 8 says so.  This is a
  // CAPABILITY test, not a per-part assumption: the bit is read from the CPU
  // and both branches are implemented.  (This comment used to assert "Bochs:
  // yes, Penryn/Wolfdale: no".  The audit's reading of a real Wolfdale
  // IA32_VMX_MISC = 0x403C0 has bits 6/7/8 SET, i.e. WAIT_FOR_SIPI supported -
  // so the per-part claim was at best unverified and the "Bochs-only" label
  // was wrong.  See docs/S3_REAL_HARDWARE_UNVALIDATED.md.  Never re-introduce
  // a hard-coded per-part answer here.)
  //
  // When the hardware does not support it the launch stays ACTIVE and the AP
  // is parked by its guest stub, so the INIT kick remains the wake-up.
  //
  if (Ctx->SelfStarted && gVmxHostBlock.VmxMiscWaitForSipiHw) {
    VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
  } else {
    VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] VmxSetupVmcsGuest EXIT: returning EFI_SUCCESS\n"));
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// VmxInitialize: bring VMX up on the BSP.  Allocates the VMXON region,
// the VMCS, and the bitmaps; loads the VMCS; populates the host, guest,
// and control areas; leaves the VMCS in the CLEAR state ready for
// VMPTRLD + VMLAUNCH in VmxLaunchGuest.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// VmxInitializeForCpu: bring VMX up on one logical CPU.  Allocates the
// VMXON region, the VMCS, and the bitmaps for that CPU; loads the
// VMCS; populates the host, guest, and control areas; leaves the VMCS
// in the CLEAR state ready for VMPTRLD + VMLAUNCH in
// VmxLaunchGuestForCpu.
//
// CpuIndex selects the slot in gVmxContext[].  Pass 0 for the BSP,
// 1..N-1 for APs.
// ---------------------------------------------------------------------------

/**
  v53 (audit F-04/F-22): undo a PARTIAL first-time bring-up on the CPU that
  ran it.

  Every failure after CR4.VMXE was set used to return with the CPU in VMX
  root, CR4.VMXE still set, and SavedCr4 captured AFTER the enable (so even
  the teardown path could not clear VMXE).  This restores the pre-driver
  CR4/CR0/RFLAGS - captured before VmxEnableCr4 - and leaves VMX operation.
  Must run on the CPU it restores (VmxInitializeForCpu always is).
**/
STATIC
VOID
VmxInitializeFailure (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  if (Ctx->VmxOn) {
    (VOID)AsmVmxoff ();
    Ctx->VmxOn = FALSE;
  }
  //
  // CR4 first (drop VMXE), then CR0: writing CR0 while VMXE is still set can
  // #GP if the new CR0 clears PE (the same order VmxTeardownCpu documents).
  //
  AsmWriteCr4 (Ctx->SavedCr4);
  AsmWriteCr0 (Ctx->SavedCr0);
  AsmSetRflags (Ctx->SavedRflags);
}

EFI_STATUS
VmxInitializeForCpu (
  UINTN  CpuIndex
  )
{
  EFI_STATUS         Status;
  VMX_CPU_CONTEXT    *Ctx;
  UINT32             Err;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // ONE IMAGE, BOTH BACK-ENDS (Sse42HvBackend.h).  This function is the point
  // where a CPU commits to VT-x (the first CR4.VMXE write / VMXON / VMLAUNCH).
  // If the CPU gate selected AMD-V, no VMX instruction may be executed here:
  // refuse by name instead.  On a K8 the VMCB backend is the only one whose
  // instructions exist, so this is a correctness backstop, not a formality -
  // and it makes "the VMX path does not execute on AMD" a property of the code
  // rather than of the dispatch that happens to call it.
  //
  if (gSse42HvBackend != Sse42HvBackendVmx) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VMX: REFUSE - VmxInitializeForCpu entered with the %a "
            "backend selected; no VMX instruction was executed on this CPU\n",
            Sse42HvBackendName (gSse42HvBackend)));
    Sse42HvRefuse (
      Sse42HvRefusalStageCpuGate,
      "VMX path on the wrong backend",
      EFI_UNSUPPORTED,
      "the VT-x path was entered while the %a backend was selected; the CPU "
      "gate must select one backend and only that one may execute",
      Sse42HvBackendName (gSse42HvBackend)
      );
    return EFI_UNSUPPORTED;
  }
  gSse42HvVmxEntryCalls++;

  Ctx = &gVmxContext[CpuIndex];

  //
  // Idempotency: if VMX is already on for this CPU (Ctx->VmxOn == TRUE),
  // the VMXON region / VMCS / bitmaps were already allocated and the
  // VMCS was already loaded.  This happens when the ExitBootServices
  // callback fires a second time (winload re-fires EBS after the
  // memory-map key changed) - the first invocation brought VMX up, the
  // second must NOT re-allocate (which would leak the first arena
  // sub-alloc AND, if the arena is exhausted, fall through to the
  // AllocateAlignedPages gBS path inside the EBS callback - undefined
  // behaviour).  This path re-VMPTRLDs the existing VMCS; the guest-state
  // setup is NOT repeated here because VmxLaunchGuestForCpu() calls
  // VmxSetupVmcsGuest() with the caller's captured RIP/RSP/RFLAGS
  // immediately before every VMLAUNCH, including the re-fire.  (v48 audit
  // L-05: the old comment promised a re-setup this function never did.)
  // The primary defense against the re-fire is the mExitBsVmxArmed flag
  // in Sse42HvExitBootServicesCallback; this is the secondary defense.
  //
  if (Ctx->VmxOn) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VMX already on for cpu%lu - re-VMPTRLD existing "
            "VMCS (idempotent re-entry)\n", CpuIndex));
    VMX_MARK ('B');
  Err = AsmVmptrld (Ctx->VmcsPhys);
    if (Err != 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VMPTRLD err=%u on re-entry (cpu%lu)\n",
              Err, CpuIndex));
      return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
  }

  //
  // First-time bring-up: zero the per-CPU context, then allocate.  We
  // only ZeroMem when VmxOn is FALSE, so the existing-pointer check
  // above stays meaningful across re-entries.
  //
  // SelfStarted/SelfStartVector are the exception: they are published by the
  // BSP BEFORE this CPU was started (Sse42HvApSelfStart), because the AP's own
  // launch has to enter the guest in WAIT_FOR_SIPI instead of ACTIVE, and the
  // BSP needs the stub's SIPI vector for its readiness probe.  Keep them across
  // the ZeroMem - VmxSetupVmcsGuest below reads SelfStarted on this CPU.
  //
  // SipiPark/WaitForSipi are published in the same pre-launch window (the AP
  // can take the latched self-start INIT as its very first VM exit), so they
  // must survive the ZeroMem too: dropping them would make HandleInit take the
  // generic INIT path instead of the park-preserving one on that first exit.
  //
  // V38A: Present and ApicId are published by DxeMain BEFORE the CPU's own
  // bring-up (the firmware-CPU loop fills them for every MP-services CPU, and
  // the self-start/post-launch paths fill them for a provisioned AP).  ZeroMem
  // used to discard them on every CPU, which was invisible while nothing read
  // the fields afterwards - but the H-03 launch gate and the sender-side
  // SIPI/INIT kick do read them, and an APIC ID of 0 aliases the BSP.  Keep
  // them across the zeroing, exactly like SelfStarted.
  //
  {
    BOOLEAN  SelfStarted     = Ctx->SelfStarted;
    UINT8    SelfStartVector = Ctx->SelfStartVector;
    BOOLEAN  SipiPark        = Ctx->SipiPark;
    BOOLEAN  WaitForSipi     = Ctx->WaitForSipi;
    BOOLEAN  Present         = Ctx->Present;
    UINT32   ApicId          = Ctx->ApicId;
    //
    // v42 (S3 split): S3ResumePrepare/S3WakeChainPrepare now run BEFORE this
    // first-time bring-up (they must not call boot services inside the root-mode
    // window), so the FACS cache and the wake-chain addresses they publish must
    // survive this ZeroMem.  Without this the BSP context came out with
    // S3FacsPhys = 0 and the SLP_EN trap refused the wake chain ("no FACS
    // (0x0) ... refusing the S3 write"), which is exactly the Clover 1-CPU S3
    // regression the v42 rig caught.  S3Armed is still set later by
    // S3ResumeArm/S3ResumeFinish, so preserving FALSE here is correct.
    //
    BOOLEAN  S3WakeChain      = Ctx->S3WakeChain;
    BOOLEAN  S3Armed          = Ctx->S3Armed;
    UINT64   S3WakePagePhys   = Ctx->S3WakePagePhys;
    UINT64   S3WakePml4Phys   = Ctx->S3WakePml4Phys;
    UINT64   S3WakePdpt32Phys = Ctx->S3WakePdpt32Phys;
    UINT64   S3FacsPhys       = Ctx->S3FacsPhys;
    UINT32   S3FacsLength     = Ctx->S3FacsLength;
    UINT32   S3FacsVersion    = Ctx->S3FacsVersion;
    UINT32   S3NumCpus        = Ctx->S3NumCpus;

    ZeroMem (Ctx, sizeof (*Ctx));
    Ctx->SelfStarted     = SelfStarted;
    Ctx->SelfStartVector = SelfStartVector;
    Ctx->SipiPark        = SipiPark;
    Ctx->WaitForSipi     = WaitForSipi;
    Ctx->Present         = Present;
    Ctx->ApicId          = ApicId;
    Ctx->S3WakeChain      = S3WakeChain;
    Ctx->S3Armed          = S3Armed;
    Ctx->S3WakePagePhys   = S3WakePagePhys;
    Ctx->S3WakePml4Phys   = S3WakePml4Phys;
    Ctx->S3WakePdpt32Phys = S3WakePdpt32Phys;
    Ctx->S3FacsPhys       = S3FacsPhys;
    Ctx->S3FacsLength     = S3FacsLength;
    Ctx->S3FacsVersion    = S3FacsVersion;
    Ctx->S3NumCpus        = S3NumCpus;
  }

  //
  // The entry-time ACPI scan runs BEFORE this per-CPU bring-up, and ZeroMem just
  // discarded what it published: re-apply the learned sleep state (PM1a_CNT port,
  // \_S3/\_S5 SLP_TYP) so the SLP_EN trap compares the guest's write against the
  // firmware's real port.  Without this the context field is 0 for the whole
  // boot and Sse42HvAcpiResolveSleepPort() falls back to the PCD port - on
  // Clover/SeaBIOS that made the OS's 0xB004 suspend write pass through to the
  // hardware unvirtualised (measured: "S3 IO" never logged, "ACPI control:
  // suspend to ram" in the emulator log, no wake vector published).
  //
  Sse42HvAcpiPublishToContext (Ctx);

  if (!VmxSupported ()) {
    return EFI_UNSUPPORTED;
  }

  //
  // v53 (audit F-22): capture the CPU state BEFORE the driver changes it.  The
  // old order read CR4 after VmxEnableCr4, so SavedCr4 already contained
  // VMXE and the teardown that claims to clear it restored the bit.  These
  // values are also what VmxInitializeFailure restores on every partial
  // bring-up failure.
  //
  Ctx->SavedCr0    = AsmReadCr0 ();
  Ctx->SavedCr4    = AsmReadCr4 ();
  Ctx->SavedRflags = AsmGetRflags ();

  //
  // CR4.VMXE must be set on this CPU before VMXON.  The BSP sets it
  // via VmxEnableCr4(); each AP also calls this - it's idempotent
  // and safe to call from the AP's startup function.
  //
  Status = VmxEnableCr4 ();
  if (EFI_ERROR (Status)) {
    VmxInitializeFailure (Ctx);
    return Status;
  }

  //
  // Batch D (v0.25.10): initialise the per-CPU guest MSR shadows from
  // the host's current MSR values.  The guest starts with the same
  // view the host had at VMXON - subsequent guest WRMSRs to these
  // intercepted MSRs update only the shadow (and the VMCS guest-state
  // field for EFER/FS_BASE/GS_BASE/SYSENTER_*), never the host MSR.
  //
  // This is the prerequisite for the syscall / segment / control MSR
  // isolation: a guest can no longer corrupt the host's LSTAR / FS_BASE
  // / EFER / etc.
  //
  Ctx->GuestEfer          = AsmReadMsr64 (MSR_IA32_EFER);
  Ctx->GuestStar          = AsmReadMsr64 (MSR_IA32_STAR);
  Ctx->GuestLstar         = AsmReadMsr64 (MSR_IA32_LSTAR);
  Ctx->GuestCstar         = 0;   // IA32_CSTAR is AMD-only; RDMSR would #GP on Intel
  Ctx->GuestFmask         = AsmReadMsr64 (MSR_IA32_FMASK);
  Ctx->GuestSysenterCs    = AsmReadMsr64 (MSR_IA32_SYSENTER_CS);
  Ctx->GuestSysenterEsp   = AsmReadMsr64 (MSR_IA32_SYSENTER_ESP);
  Ctx->GuestSysenterEip   = AsmReadMsr64 (MSR_IA32_SYSENTER_EIP);
  Ctx->GuestFsBase        = AsmReadMsr64 (MSR_IA32_FS_BASE);
  Ctx->GuestGsBase        = AsmReadMsr64 (MSR_IA32_GS_BASE);
  Ctx->GuestKernelGsBase  = AsmReadMsr64 (MSR_IA32_KERNEL_GS_BASE);
  Ctx->GuestTscAdjust     = 0;
  //
  // v33 (P1.2): the VMX TSC offset starts at 0, i.e. the guest sees the host
  // TSC exactly as before TSC offsetting was armed.  TscOffsettingArmed is set
  // by VmxSetupVmcsControls after the control readback.
  //
  Ctx->GuestTscOffset     = 0;
  Ctx->TscOffsettingArmed = FALSE;
  Ctx->GuestDebugCtl       = 0;     // force LBR/BTF off in the guest
  //
  // V38A: the host-integrity MSRs that used to pass through.  PAT exists on
  // every Intel 64 part (and on the Bochs core2 model), so read the real value
  // the guest would have seen.  IA32_MISC_ENABLE and IA32_PERF_GLOBAL_CTRL do
  // not exist on the Bochs model (a bare RDMSR would #GP in VMX root before the
  // #GP recovery is installed on an AP), and a virtual CPU with no PMU has no
  // PERF_GLOBAL_CTRL state to preserve: both shadows start at 0, the value a
  // guest sees on a part that does not implement them.
  //
  Ctx->GuestPat             = AsmReadMsr64 (MSR_IA32_CR_PAT);
  Ctx->GuestMiscEnable      = 0;
  Ctx->GuestPerfGlobalCtrl  = 0;

  Status = VmxAllocateVmxonRegion (Ctx);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMXON region alloc failed (cpu%lu): %r\n",
            CpuIndex, Status));
    Sse42HvRefuse (
      Sse42HvRefusalStageVmxOn,
      "VMXON region",
      Status,
      "the 4 KiB VMXON region for cpu%lu could not be allocated (alignment %u)",
      CpuIndex,
      (UINT32)VMCS_ALIGNMENT
      );
    VmxInitializeFailure (Ctx);
    return Status;
  }

  {
    //
    // VMXON requires CR0 and CR4 to satisfy their fixed-bit constraints; a
    // #GP from VMXON here (inside ExitBootServices) is unrecoverable.  Apply
    // IA32_VMX_CR0_FIXED0/1 and CR4_FIXED0/1 first - cheap insurance against a
    // firmware that left an unconstrained bit clear.
    //
    UINT64  Cr0Fix0 = AsmReadMsr64 (0x486);
    UINT64  Cr0Fix1 = AsmReadMsr64 (0x487);
    UINT64  Cr4Fix0 = AsmReadMsr64 (0x488);
    UINT64  Cr4Fix1 = AsmReadMsr64 (0x489);
    UINT64  Cr0Val  = AsmReadCr0 ();
    UINT64  Cr4Val  = AsmReadCr4 ();

    Cr0Val = (Cr0Val | Cr0Fix0) & Cr0Fix1;
    Cr4Val = (Cr4Val | Cr4Fix0) & Cr4Fix1;
    if (Cr0Val != AsmReadCr0 ()) {
      AsmWriteCr0 (Cr0Val);
    }
    if (Cr4Val != AsmReadCr4 ()) {
      AsmWriteCr4 (Cr4Val);
    }
  }

  Err = AsmVmxon (Ctx->VmxonRegionPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMXON err=%u (cpu%lu)\n", Err, CpuIndex));
    //
    // v60 (E7500/Wolfdale board): the board has no serial port, so these five
    // facts go into the refusal record the boot menu prints: the capability
    // word, the revision ID written into the region, CR4 before/after VMXE and
    // the VMXON instruction's own error code.
    //
    Sse42HvRefuseEx (
      Sse42HvRefusalStageVmxOn,
      "VMXON",
      EFI_DEVICE_ERROR,
      mVmxBasic,
      (UINT64)mVmxRevId,
      mVmxCr4Before,
      mVmxCr4After,
      (UINT32)Err,
      0,
      0,
      "VMXON failed on cpu%lu: IA32_VMX_BASIC=0x%lx RevId=0x%x err=%u "
      "CR4 before=0x%lx after=0x%lx",
      CpuIndex,
      mVmxBasic,
      (UINT32)mVmxRevId,
      (UINT32)Err,
      mVmxCr4Before,
      mVmxCr4After
      );
    VmxInitializeFailure (Ctx);
    return EFI_DEVICE_ERROR;
  }
  Ctx->VmxOn = TRUE;

  Status = VmxAllocateVmcs (Ctx);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMCS alloc failed (cpu%lu): %r\n",
            CpuIndex, Status));
    Sse42HvRefuse (
      Sse42HvRefusalStageVmcs,
      "VMCS allocation",
      Status,
      "the 4 KiB VMCS for cpu%lu could not be allocated",
      CpuIndex
      );
    VmxInitializeFailure (Ctx);
    return Status;
  }

  //
  // VMCLEAR before VMPTRLD, then load and configure.
  //
  VMX_MARK ('A');
  Err = AsmVmclear (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMCLEAR err=%u (cpu%lu)\n", Err, CpuIndex));
    Sse42HvRefuse (
      Sse42HvRefusalStageVmcs,
      "VMCLEAR",
      EFI_DEVICE_ERROR,
      "VMCLEAR returned VMX error %u on cpu%lu",
      (UINT32)Err,
      CpuIndex
      );
    VmxInitializeFailure (Ctx);
    return EFI_DEVICE_ERROR;
  }

  Err = AsmVmptrld (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMPTRLD err=%u (cpu%lu)\n", Err, CpuIndex));
    Sse42HvRefuse (
      Sse42HvRefusalStageVmcs,
      "VMPTRLD",
      EFI_DEVICE_ERROR,
      "VMPTRLD returned VMX error %u on cpu%lu (the VMCS was not loaded)",
      (UINT32)Err,
      CpuIndex
      );
    VmxInitializeFailure (Ctx);
    return EFI_DEVICE_ERROR;
  }

  VMX_MARK ('C');
  Status = VmxSetupVmcsHost (Ctx);
  if (EFI_ERROR (Status)) {
    VmxInitializeFailure (Ctx);
    return Status;
  }

  //
  // Guest RIP/RSP/RFLAGS are filled in by VmxLaunchGuestForCpu - we
  // leave them at 0 here, then re-write them at launch time so the
  // most current register state is used.
  //
  VMX_MARK ('D');
  Status = VmxSetupVmcsGuest (Ctx, 0, 0, 0);
  if (EFI_ERROR (Status)) {
    VmxInitializeFailure (Ctx);
    return Status;
  }

  VMX_MARK ('E');
  Status = VmxSetupVmcsControls (Ctx);
  if (EFI_ERROR (Status)) {
    VmxInitializeFailure (Ctx);
    return Status;
  }

  //
  // V28: a firmware-started AP is left by its firmware in a `cli; hlt` park,
  // and a SIPI delivered to a CPU in the HLT activity state is dropped by the
  // SIPI model this driver runs on (Bochs deliver_SIPI acts only in
  // WAIT_FOR_SIPI).  Arm HLT exiting on this CPU's VMCS so HandleHlt can turn
  // that park into WAIT_FOR_SIPI.  The BSP is excluded on purpose: its idle is
  // `sti; hlt` and arming HLT exiting there turns the idle into an exit storm
  // (measured: the machine went silent).  Self-started APs are already launched
  // into WAIT_FOR_SIPI, so they need no trap either.
  //
  if (CpuIndex != 0) {
    VmxArmApHltExiting (CpuIndex);
  }

  // The VM-exit C handler executes from the relocated image and reads
  // that image's copy of gVmxContext[].  Refresh this CPU's initialized
  // context before VMLAUNCH; syncing only after StartupAllAPs returns is
  // too late because an AP can take a VM-exit immediately after launch.
  VMX_MARK ('F');
  VmxHostSyncCpuState (CpuIndex);

  VMX_MARK ('G');
  DEBUG ((DEBUG_INFO, "[Sse42Hv] VMX initialised on cpu%lu\n", CpuIndex));
  return EFI_SUCCESS;
}

//
// Back-compat wrapper for the BSP (CpuIndex = 0).
//
EFI_STATUS
VmxInitialize (
  VOID
  )
{
  return VmxInitializeForCpu (0);
}

// ---------------------------------------------------------------------------
// VmxLaunchGuestForCpu: take the caller's RIP/RSP/RFLAGS (captured by
// the asm trampoline and passed as register arguments) and write them
// into this CPU's VMCS guest-state area.  This function does NOT issue
// VMLAUNCH - it returns EFI_SUCCESS once the VMCS is loaded, and the
// caller (AsmVmxLaunchTrampoline in VmxAsm.S) then restores the
// caller's callee-saved registers and executes `vmlaunch` directly in
// asm.  See the "v0.23.0 design" comment in the body for why.
//
// In the SSE4.2 hypervisor we don't actually launch a *new* guest; we
// virtualise the *current* execution context.  The guest is the OS
// loader, and the hypervisor's job is to remain transparent until the
// first #UD.
//
// CpuIndex selects which CPU's VMCS / gGuest slot to use.  GuestRip /
// GuestRsp / GuestRflags are the caller's RIP/RSP/RFLAGS captured by
// AsmVmxLaunchTrampoline (VmxAsm.S) immediately on entry, BEFORE any
// compiler prologue could touch them.
//
// IMPORTANT: the captured RIP/RSP/RFLAGS are passed as REGISTER args
// (rsi/rdx/rcx) rather than through the gLaunch* BSS globals.  The
// previous design used `movabs $gLaunchRip, %rbx` in the trampoline
// and `movabs` reads in this C function (compiled with -mcmodel=large
// without -fpie).  Both forms emit IMAGE_REL_BASED_DIR64 relocations
// whose PE-loader fixup we could not reliably exercise inside Bochs's
// OVMF - the writes landed at the wrong address, so gLaunchRip[0]
// stayed 0 and CpuIndex came through as garbage.  Passing them as
// register args removes every absolute reference from the launch
// path; the values live only in registers and on the stack until
// VmxSetupVmcsGuest writes them into the VMCS.
//
// IMPORTANT #2 (v0.23.0 redesign, root cause of the v0.22.7
// "GUESTEN never reached" bug): in v0.22.x this function ALSO issued
// AsmVmlaunch from C.  That had two compounding defects:
//   (a) the captured RIP/RSP/RFLAGS were pinned in r8/r9/r10 via
//       `register asm()` + `asm volatile` clobber.  The pin only
//       forces GCC to USE those registers for the named variable -
//       it does NOT prevent a function CALL (DebugPrintEnabled,
//       DebugVPrint) from clobbering them, because r8/r9/r10 are
//       caller-saved in the SysV ABI.  After the ENTER DEBUG print,
//       the pinned values were gone, VmxSetupVmcsGuest was called
//       with GuestRsp=0 and GuestRflags=garbage, VMLAUNCH entered
//       the guest at a bogus RIP, and the post-launch code in
//       DxeMain never ran.
//   (b) GCC's prologue pushed the caller's callee-saved registers
//       (RBP/RBX/R12/R13/R14/R15) and reused them as scratch (for
//       the captured state AND for cached DebugPrintEnabled /
//       DebugVPrint addresses).  On VMLAUNCH-success the function
//       never returns, so GCC's epilogue never restored the caller's
//       callee-saved values - the guest saw VmxLaunchGuestForCpu's
//       scratch values, not DxeMain's.  DxeMain's post-launch code
//       then `call *r12` (GCC's DEBUG macro expansion) with R12 =
//       a stale scratch value and crashed.
//
// The v0.23.0 fix addresses both:
//   (a) The captured state is now ordinary stack locals; GCC spills
//       them to memory across DEBUG calls and reloads them at the
//       VmxSetupVmcsGuest call site.
//   (b) VmxLaunchGuestForCpu no longer issues VMLAUNCH - it just
//       loads the VMCS and returns.  AsmVmxLaunchTrampoline then
//       restores the caller's callee-saved registers from its own
//       saved copies and executes `vmlaunch` directly in asm.  The
//       guest therefore inherits the trampoline's freshly-restored
//       callee-saved values, which are exactly what DxeMain had at
//       the call to AsmVmxLaunchTrampoline.
//
// The trampoline resolves the current CPU index via CPUID 0xB at
// VM-exit entry, so even if the launch path and the exit path
// disagree on the index, they'll converge - but they won't, because
// VmxLaunchGuestForCpu is called on the CPU it targets.
// ---------------------------------------------------------------------------
EFI_STATUS
VmxLaunchGuestForCpu (
  UINTN  CpuIndex,
  UINTN  GuestRip,
  UINTN  GuestRsp,
  UINTN  GuestRflags
  )
{
  EFI_STATUS  Status;
  //
  // IMPORTANT (root cause of the v0.22.7 "GUESTEN never reached" bug,
  // found 2026-11-20): the captured RIP/RSP/RFLAGS must live in MEMORY
  // (ordinary local variables), NOT in `register asm()`-pinned caller-
  // saved registers.  The previous design pinned them in r8/r9/r10 via
  //   register UINTN GuestRipReg asm("r8") = GuestRip;
  //   ...
  // and added an `asm volatile("" : "+r"(...))` clobber to force GCC to
  // keep them in those registers.  GCC honoured the pin - but the pin
  // only forces GCC to USE those registers for the named variable; it
  // does NOT prevent a function CALL (DebugPrintEnabled, DebugVPrint)
  // from clobbering them, because r8/r9/r10 are caller-saved in the
  // SysV ABI and GCC treats any call as free to write them.
  //
  // The DEBUG((... "VmxLaunchGuestForCpu ENTER ..." ...)) macro expands
  // to a call to DebugPrintEnabled() (and, if it returns true, a call to
  // DebugVPrint()).  Both are normal C functions that follow the SysV
  // ABI and DO clobber r8/r9/r10.  After the ENTER print, the pinned
  // values were gone - VmxSetupVmcsGuest was being called with
  // GuestRsp=0 and GuestRflags=<garbage>.  VMLAUNCH then either failed
  // or entered the guest at a bogus RIP/RSP, so the post-launch code in
  // DxeMain never executed (the "GUESTEN" diagnostic never appeared in
  // the serial log).  Bochs still showed ~1000M ips because the CPU was
  // executing *something* in non-root mode - just not our code.
  //
  // The fix is to make the captured state ordinary stack locals.  GCC
  // is then free to load them into any register at the point of use,
  // and - critically - to SPILL them to memory across the DEBUG calls
  // and RELOAD them afterward.  Local variables in memory survive
  // function calls by definition.
  //
  // Side benefit: with the captured state no longer pinned to
  // r8/r9/r10, GCC has no reason to reach for callee-saved R12-R15 to
  // hold them, which removes one source of callee-saved clobbering on
  // the VMLAUNCH-success path (GCC still uses R12/R13/R14 as scratch
  // for the DEBUG helper addresses, but the trampoline's caller's R12
  // is restored by the trampoline's own epilogue on the failure path;
  // on the success path the guest resumes in DxeMain, which set up its
  // own R12 fresh, so a stale value would be fine too).
  //
  UINTN  CapturedRip    = GuestRip;
  UINTN  CapturedRsp    = GuestRsp;
  UINTN  CapturedRflags = GuestRflags;

  DEBUG ((
    DEBUG_INFO,
    "[Sse42Hv] VmxLaunchGuestForCpu ENTER: CpuIndex=%lu "
    "GuestRip=0x%Lx GuestRsp=0x%Lx GuestRflags=0x%Lx\n",
    (UINT64)CpuIndex, (UINT64)CapturedRip,
    (UINT64)CapturedRsp, (UINT64)CapturedRflags
    ));

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // No process-global current-vCPU pointer is published here.  Outside
  // VMX root, VmxGetCurrentGuestState() resolves the APIC ID; after VM
  // exit, HOST_GS_BASE identifies this CPU's relocated guest-state slot.
  //

  Status = VmxSetupVmcsGuest (&gVmxContext[CpuIndex], CapturedRip, CapturedRsp, CapturedRflags);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // GUEST STATE DUMP: the VM-entry checks are failing; print every field that
  // participates so the offending one is visible on the serial line.
  //
  {
    UINT64  V;
    VmxRead (VMCS_GUEST_CR0, &V);        DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CR0=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CR4, &V);        DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CR4=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CR3, &V);        DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CR3=0x%lx\n", V));
    VmxRead (VMCS_GUEST_IA32_EFER, &V);  DEBUG ((DEBUG_INFO, "[Sse42Hv] GS EFER=0x%lx\n", V));
    VmxRead (VMCS_GUEST_RIP, &V);        DEBUG ((DEBUG_INFO, "[Sse42Hv] GS RIP=0x%lx\n", V));
    VmxRead (VMCS_GUEST_RSP, &V);        DEBUG ((DEBUG_INFO, "[Sse42Hv] GS RSP=0x%lx\n", V));
    VmxRead (VMCS_GUEST_RFLAGS, &V);     DEBUG ((DEBUG_INFO, "[Sse42Hv] GS RFLAGS=0x%lx\n", V));
    VmxRead (VMCS_GUEST_ACTIVITY_STATE, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS ACTIVITY=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CS_SELECTOR, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CS_SEL=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CS_BASE, &V);     DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CS_BASE=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CS_LIMIT, &V);    DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CS_LIMIT=0x%lx\n", V));
    VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS CS_AR=0x%lx\n", V));
    VmxRead (VMCS_GUEST_SS_SELECTOR, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS SS_SEL=0x%lx\n", V));
    VmxRead (VMCS_GUEST_SS_BASE, &V);     DEBUG ((DEBUG_INFO, "[Sse42Hv] GS SS_BASE=0x%lx\n", V));
    VmxRead (VMCS_GUEST_SS_LIMIT, &V);    DEBUG ((DEBUG_INFO, "[Sse42Hv] GS SS_LIMIT=0x%lx\n", V));
    VmxRead (VMCS_GUEST_SS_ACCESS_RIGHTS, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS SS_AR=0x%lx\n", V));
    VmxRead (VMCS_GUEST_TR_SELECTOR, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS TR_SEL=0x%lx\n", V));
    VmxRead (VMCS_GUEST_TR_BASE, &V);     DEBUG ((DEBUG_INFO, "[Sse42Hv] GS TR_BASE=0x%lx\n", V));
    VmxRead (VMCS_GUEST_TR_LIMIT, &V);    DEBUG ((DEBUG_INFO, "[Sse42Hv] GS TR_LIMIT=0x%lx\n", V));
    VmxRead (VMCS_GUEST_TR_ACCESS_RIGHTS, &V); DEBUG ((DEBUG_INFO, "[Sse42Hv] GS TR_AR=0x%lx\n", V));
    VmxRead (VMCS_GUEST_GDTR_BASE, &V);   DEBUG ((DEBUG_INFO, "[Sse42Hv] GS GDTR_BASE=0x%lx\n", V));
    VmxRead (VMCS_GUEST_GDTR_LIMIT, &V);  DEBUG ((DEBUG_INFO, "[Sse42Hv] GS GDTR_LIMIT=0x%lx\n", V));
    VmxRead (VMCS_GUEST_IDTR_BASE, &V);   DEBUG ((DEBUG_INFO, "[Sse42Hv] GS IDTR_BASE=0x%lx\n", V));
    VmxRead (VMCS_GUEST_IDTR_LIMIT, &V);  DEBUG ((DEBUG_INFO, "[Sse42Hv] GS IDTR_LIMIT=0x%lx\n", V));
    (VOID)V;
  }
  DEBUG ((DEBUG_INFO, "[Sse42Hv] VMCS guest-state loaded; trampoline will issue vmlaunch\n"));

  //
  // NOTE: this function intentionally does NOT call AsmVmlaunch().
  // The v0.22.7 design had VmxLaunchGuestForCpu call AsmVmlaunch from
  // C, which meant GCC's prologue had pushed the caller's callee-saved
  // registers (RBP/RBX/R12/R13/R14/R15) onto VmxLaunchGuestForCpu's
  // own stack and reloaded them with scratch values (the captured
  // state, cached DEBUG helper addresses, etc.).  On VMLAUNCH-success
  // the function never returns, so GCC's epilogue (which would `pop`
  // the original caller values back into R12-R15) never runs - the
  // guest inherited VmxLaunchGuestForCpu's scratch values, not
  // DxeMain's.  DxeMain's post-launch code expects R12 to hold the
  // PIC base (or the cached DebugPrintEnabled address); a stale value
  // made the next `call *r12` (GCC's DEBUG macro expansion) jump to
  // garbage and crash the guest.
  //
  // The fix (v0.23.0): VmxLaunchGuestForCpu sets up the VMCS and
  // returns; AsmVmxLaunchTrampoline then restores the caller's
  // callee-saved registers FROM ITS OWN SAVED COPIES and executes
  // `vmlaunch` directly in asm.  Because the trampoline saved the
  // caller's R12/R13/R14/R15 at entry (before any C code ran) and
  // restores them immediately before `vmlaunch`, the guest sees the
  // exact callee-saved register values DxeMain had when it called
  // AsmVmxLaunchTrampoline - as if the trampoline had been a normal
  // function that preserved them.  The VMCS guest-state fields for
  // RIP/RSP/RFLAGS are already set from the captured values, so
  // VMLAUNCH transfers control to the captured RIP with the right
  // stack and the right callee-saved registers.
  //
  return EFI_SUCCESS;
}

//
// Back-compat wrapper for the BSP (CpuIndex = 0).
//
// NOTE: this wrapper can no longer drive a VMLAUNCH by itself.  The
// captured RIP/RSP/RFLAGS MUST come from AsmVmxLaunchTrampoline's
// register args; there is no portable way to read them from pure C
// without a compiler prologue clobbering them.  The only correct way
// to launch is via AsmVmxLaunchTrampoline, which captures them and
// calls VmxLaunchGuestForCpu directly.  This stub exists only so old
// callers continue to compile; if you hit this return, the bug is at
// the call site (it should be calling AsmVmxLaunchTrampoline instead).
//
EFI_STATUS
VmxLaunchGuest (
  VOID
  )
{
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] VmxLaunchGuest() called directly - use "
          "AsmVmxLaunchTrampoline() so the caller's RIP/RSP/RFLAGS are "
          "captured\n"));
  return EFI_UNSUPPORTED;
}

// ---------------------------------------------------------------------------
// VmxTeardown: VMXOFF and free everything on the BSP.
//
// Multi-CPU note: a complete teardown would also have to VMXOFF every
// AP we brought up.  That requires sending each AP back into a state
// where it can execute VMXOFF, which in turn requires an IPI /
// StartupAllAPs round-trip - non-trivial and rarely exercised in the
// boot-loader window this module targets (the OS takes over before
// teardown is ever called).  We VMXOFF the BSP only and leave the
// APs' VMXON regions in place; they will be reclaimed when the OS
// reinitialises VMX or the platform resets.
// ---------------------------------------------------------------------------
EFI_STATUS
VmxTeardown (
  VOID
  )
{
  //
  // H1 (v0.25.9): VmxTeardown now delegates to the per-CPU core.
  // The BSP path (CpuIndex=0, executed on the BSP) does the full
  // VMXOFF + CR4 restore; the AP sweep path (called from the BSP
  // for a failed AP) calls VmxTeardownCpu(index, FALSE) which frees
  // the AP's allocations but cannot VMXOFF it (that must happen on
  // the AP itself).
  //
  return VmxTeardownCpu (0, TRUE);
}

//
// H1 (v0.25.9): per-CPU teardown core.  Frees the VMCS, VMXON region,
// MSR/IO bitmaps, MSR-load/store lists and host stack for the given
// CPU index.  When IssueVmxOff is TRUE (the BSP path, called on the
// CPU itself), also issues VMXOFF and restores CR4/RFLAGS.
//
// When IssueVmxOff is FALSE (the AP sweep path, called from the BSP), a CPU
// that is still in VMX operation CANNOT be torn down: VMCLEAR/VMXOFF are
// per-CPU instructions, so issuing them here would operate on the BSP.  v53
// (audit F-04) refuses that case instead of pretending the slot was released:
// the AP now tears itself down on its own failure path (ApVmxEntry), so a
// leftover VmxOn here means a CPU that never ran the entry procedure.  The
// slot is left intact, EFI_DEVICE_ERROR is returned, and the caller treats the
// machine as unsafe rather than continuing to a native fallback with a CPU in
// VMX root.
//
// Non-static so the H1 AP sweep in DxeMain.c can call it.
//
EFI_STATUS
VmxTeardownCpu (
  UINTN    CpuIndex,
  BOOLEAN  IssueVmxOff
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT32           Err;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }
  Ctx = &gVmxContext[CpuIndex];
  if (!Ctx->VmxOn) {
    return EFI_SUCCESS;
  }

  if (!IssueVmxOff) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VmxTeardownCpu(%lu): CPU is still in VMX root and this "
            "is not its own CPU - refusing to free live VMX state\n",
            (UINT64)CpuIndex));
    return EFI_DEVICE_ERROR;
  }

  Err = AsmVmxoff ();
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMXOFF err=%u (CPU%lu)\n", Err, (UINT64)CpuIndex));
    return EFI_DEVICE_ERROR;
  }
  Ctx->VmxOn = FALSE;

  //
  // A2 (v0.25.10): the per-CPU VMX resources (Vmcs, VmxonRegion,
  // MsrBitmap, IoBitmapA/B, MsrExitStore/Load, MsrEntryLoad, HostStack)
  // are sub-allocated from the single bump-pointer runtime arena in
  // VmxHost.c (VmxHostAllocAlignedRuntimePages - "bump-pointer, no free").
  //
  // The prior v0.25.9 implementation called gBS->FreePages() on each
  // of these pointers, but gBS->FreePages only releases pages that
  // were allocated via gBS->AllocatePages - it cannot release arena
  // sub-allocations.  On EDK2 this either ASSERTs (CoreFreePages walks
  // the UEFI memory map and fails to find a matching entry) or
  // silently returns EFI_NOT_FOUND, leaking the pages AND clearing
  // the VmxOn flag so callers believe the state is gone.
  //
  // The correct behaviour: NULL out the per-CPU pointers so the slot
  // is logically released for reuse, and let VmxHostTeardown free the
  // whole arena in one shot when the driver unloads.  The arena is
  // monotonic by design (VmxHost.c:481).
  //
  Ctx->Vmcs         = NULL;
  Ctx->VmxonRegion   = NULL;
  Ctx->MsrBitmap     = NULL;
  Ctx->IoBitmapA     = NULL;
  Ctx->IoBitmapB     = NULL;
  //
  // C5 (v0.25.8): MSR auto-load/store lists - also arena-backed.
  //
  Ctx->MsrExitStore  = NULL;
  Ctx->MsrExitLoad   = NULL;
  Ctx->MsrEntryLoad  = NULL;
  Ctx->MsrListCount  = 0;
  Ctx->HostStack     = NULL;

  //
  // Restore CR0, CR4 (clear VMXE) and RFLAGS - only valid when called
  // on the current CPU, which the IssueVmxOff guard above now guarantees.
  // M11 (v0.25.10 residual): SavedCr0 was captured at VmxInitializeForCpu but
  // never restored; added here.
  //
  // K3 (v0.25.10 fix): the prior code wrote CR0 BEFORE CR4, which is
  // the wrong order.  Per SDM Vol. 3 -23.8, CR4.VMXE must be CLEARED
  // (via VMXOFF already done above, then this CR4 write that drops
  // the VMXE bit) BEFORE CR0.PE/PG are touched.  Writing CR0 while
  // VMXE is still set can #GP if the new CR0 clears PE.  Clear CR4
  // (drop VMXE) first, then write CR0, then RFLAGS.  This matches
  // the S5 path in VmxExit.c (VMXOFF -> clear CR4.VMXE).
  //
  AsmWriteCr4 (Ctx->SavedCr4);
  AsmWriteCr0 (Ctx->SavedCr0);
  AsmSetRflags (Ctx->SavedRflags);

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VmxTeardownCpu(%lu): slot released + VMXOFF\n",
          (UINT64)CpuIndex));
  return EFI_SUCCESS;
}
//
// Non-static: S3Resume.c's VmxSetupVmcsParkGuest calls this to populate
// the park VMCS's control fields.
//
// ---------------------------------------------------------------------------
// EFER handling.
//
// GUEST_IA32_EFER is only a usable VMCS field when the CPU supports the
// "load IA32_EFER" VM-entry control and the EFER save/load VM-exit controls.
// Penryn/Wolfdale - the entire point of this driver - does not have them, so on
// the real target the field cannot be written at all and the guest's EFER would
// never be switched.
//
// What those processors DO have is the MSR load/store lists: a list of
// (MSR index, value) pairs the CPU loads at VM entry and at VM exit.  EFER goes
// in both lists - the guest's value on entry, the host's on exit - which gives
// the same effect as the dedicated controls using only baseline VMX.
// ---------------------------------------------------------------------------

/**
  The EFER value the processor may actually load at VM entry.

  The guest's architectural EFER (Ctx->GuestEfer) is not always loadable: while
  the PG=0 illusion is armed the REAL CR0.PG is forced to 1, and loading
  IA32_EFER with LME=1 (or LMA=1) while CR0.PG=1 is illegal - the processor
  reports VM-entry failure reason 34 ("loading IA32_EFER with LME=1 while
  paging is enabled").  The guest, meanwhile, believes paging is off and is
  allowed to have LME=1 with LMA=0.

  Measured on the Windows 11 25H2 boot manager's 64->32-bit thunk: it clears
  CR0.PG with LME=1 still set (rip 0x6D0F93).  Loading the shadow verbatim made
  the very next VM entry die with basic=34 (MsrLoading) at rip 0x6D0F96.

  While the illusion is armed the hardware therefore loads LME=LMA=0 and the
  guest keeps its own LME bit in the shadow (its RDMSR sees it).  The moment the
  guest writes CR0.PG=1 the illusion ends, VmxSyncGuestLma derives LMA=1 from
  the real CR0 and the loadable value becomes the guest's full EFER again.
**/
STATIC
UINT64
VmxEferForMsrLoad (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  if (Ctx->ShadowPaging) {
    return Ctx->GuestEfer & ~(UINT64)(EFER_LME | EFER_LMA);
  }
  return Ctx->GuestEfer;
}

/**
  V35/JOB2 KAT: pin the EFER shadow fallback.

  GUEST_IA32_EFER (VMCS field 0x2806) is not implemented on this CPU class, so
  every reader falls back to Ctx->GuestEfer and the VM-entry MSR-load value
  computed by VmxEferForMsrLoad().  VmxRead now skips the rejected access
  entirely, which makes that fallback load-bearing.  Its one non-obvious rule
  is the PG=0 illusion: while ShadowPaging is armed the real CR0.PG is forced
  to 1, so the value loaded at VM entry must not carry LME/LMA (VM entry would
  fail with reason 34) while the shadow keeps them (the guest's RDMSR must see
  its own bit).  A regression here is a boot-stopping VM-entry failure, and the
  rigs cannot catch it on a part where the field IS supported - hence this pure
  self-test, run before the guest is launched.

  @retval TRUE   the fallback obeys the table.
  @retval FALSE  a case failed (the caller refuses to launch the guest).
**/
BOOLEAN
VmxEferFallbackSelfTest (
  VOID
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64           SavedEfer;
  BOOLEAN          SavedShadow;
  UINT32           Checks;
  UINT32           Fails;

  Ctx         = &gVmxContext[0];
  SavedEfer   = Ctx->GuestEfer;
  SavedShadow = Ctx->ShadowPaging;
  Checks      = 0;
  Fails       = 0;

  //
  // Table: (ShadowPaging, guest EFER) -> the value the MSR-load list may load.
  //
  Ctx->ShadowPaging = TRUE;
  Ctx->GuestEfer    = EFER_LME | EFER_LMA | BIT0;
  Checks++; if (VmxEferForMsrLoad (Ctx) != BIT0) Fails++;
  Checks++; if (Ctx->GuestEfer != (EFER_LME | EFER_LMA | BIT0)) Fails++;
  Ctx->GuestEfer    = EFER_LME;
  Checks++; if (VmxEferForMsrLoad (Ctx) != 0) Fails++;
  Ctx->ShadowPaging = FALSE;
  Checks++; if (VmxEferForMsrLoad (Ctx) != EFER_LME) Fails++;
  Ctx->GuestEfer    = EFER_LME | EFER_LMA;
  Checks++; if (VmxEferForMsrLoad (Ctx) != (EFER_LME | EFER_LMA)) Fails++;
  Ctx->GuestEfer    = 0;
  Checks++; if (VmxEferForMsrLoad (Ctx) != 0) Fails++;

  Ctx->GuestEfer    = SavedEfer;
  Ctx->ShadowPaging = SavedShadow;

  if (Fails == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT EFER fallback (PG=0 mask, shadow retained): PASS (%u/%u)\n",
            Checks, Checks));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] KAT EFER fallback FAILED: %u of %u case(s)\n",
            Fails, Checks));
  }
  return (BOOLEAN)(Fails == 0);
}

/**
  Refresh the VM-entry MSR-load list entry for IA32_CR_PAT from the guest
  shadow.  Called whenever the guest writes PAT (Msr.c) and at setup.

  V41/P2: PAT used to be shadowed and NEVER applied, so a guest's PAT indices
  4..7 (and Windows' index 1 = write-combining) silently resolved through the
  HOST PAT - index 1 there is write-through, so WC mappings behaved as WT and
  cached reads of non-snooped device memory could go stale.  The value is now
  loaded by the processor itself at VM entry and the host's value restored at
  VM exit, which is the architectural mechanism and costs no per-exit software.
**/
VOID
VmxRefreshPatMsrList (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  if ((Ctx == NULL) || (Ctx->MsrEntryLoad == NULL)) {
    return;
  }
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_PAT].MsrIndex  = SSE42HV_MSR_IA32_CR_PAT;
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_PAT].Reserved  = 0;
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_PAT].MsrValue  = Ctx->GuestPat;
}

/**
  Refresh the VM-entry MSR-load list entry for EFER from the current shadow.

  Needed whenever Ctx->ShadowPaging flips: the value to load changes even when
  the guest's EFER does not.
**/
VOID
VmxRefreshEferMsrList (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  if ((Ctx == NULL) || (Ctx->MsrEntryLoad == NULL)) {
    return;
  }
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_EFER].MsrIndex = (UINT32)MSR_IA32_EFER;
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_EFER].Reserved = 0;
  Ctx->MsrEntryLoad[SSE42HV_VMX_MSR_LIST_EFER].MsrValue  = VmxEferForMsrLoad (Ctx);
}

/**
  Set the guest's EFER shadow and keep the VM-entry MSR-load list in step.

  Called by WRMSR emulation and by the SIPI path, i.e. every time the guest's
  architectural EFER changes.
**/
VOID
VmxSetGuestEfer (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINT64            Efer
  )
{
  if (Ctx == NULL) {
    return;
  }

  Ctx->GuestEfer = Efer;

  VmxRefreshEferMsrList (Ctx);

  //
  // Best effort: on some VMCS instances / CPU models this field does not exist
  // and the write fails with "VMWRITE to a field that is not supported"
  // (instruction error 12).  The guest's EFER actually travels through the
  // VM-entry/VM-exit MSR-load lists (see VmxEnableEferMsrLists), so the failed
  // write is harmless.  The write is STILL ATTEMPTED every time: on the Bochs
  // core2 model the first BSP write fails while CPU1's writes succeed, so a
  // global "field unsupported" cache that skipped the write left CPU1's VMCS
  // EFER field at 0 and broke AP bring-up (measured: 2-CPU Clover cold boot,
  // CPU1 failed to report alive state).  Only the repeated log is suppressed
  // after the first failure.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_IA32_EFER, Efer)) &&
      !mEferWriteLogSuppressed) {
    mEferWriteLogSuppressed = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VMX: GUEST_IA32_EFER VMCS field rejected on this VMCS "
            "(penryn-class VMX / Bochs core2) - guest EFER is carried by the "
            "MSR-load lists; further failures of this write are not logged\n"));
  }
}

/**
  EFER.LMA as the architecture derives it: 1 only while paging is on and
  long mode is enabled, 0 otherwise (SDM Vol. 3A 4.1.4 / Vol. 3C 25.2).

  LMA is a read-only bit: WRMSR cannot set it, and hardware updates it as a
  side effect of changing CR0.PG or EFER.LME.  The shadow has to mirror that
  derivation because it drives both the VM-entry MSR-load list and the
  "IA-32e mode guest" VM-entry control.  A guest that sets LME and then
  PG=1 must therefore end up with LMA=1; leaving LMA=0 makes the next VM
  entry load LME=1 while CR0.PG=1 (which the processor treats as illegal -
  "attempt to change LME when CR0.PG=1") and clears the IA-32e entry
  control, so VM entry fails with invalid guest state.

  GuestCr0 is the CR0 the processor will actually load at VM entry (the
  VMCS GUEST_CR0 field), not the read shadow: on this platform PG stays
  forced on while shadow paging lets the guest believe it cleared PG, and the
  EFER consistency rule is evaluated against the real CR0.
**/
UINT64
VmxDeriveGuestLma (
  IN UINT64  GuestCr0,
  IN UINT64  GuestEfer
  )
{
  if (((GuestCr0 & CR0_PG) != 0) && ((GuestEfer & EFER_LME) != 0)) {
    return EFER_LMA;
  }
  return 0;
}

STATIC UINT32  mVmxSyncGuestLmaFailures;

/**
  Bring the shadow's LMA bit back in line with CR0.PG & EFER.LME.  Ctx must be
  the current CPU's context (the CR0 comes from the current VMCS).

  CR0.PG here is the paging the GUEST believes in, not the value the processor
  loads: while the PG=0 illusion is armed the real CR0.PG is forced to 1 so the
  VM entry stays legal, but architecturally the guest has turned paging OFF and
  LMA must be 0.  See the derivation below.
**/
VOID
VmxSyncGuestLma (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  UINTN   Cr0;
  UINTN   Cr0View;
  UINT64  Efer;
  UINT64  NewEfer;

  if (Ctx == NULL || VmxRead (VMCS_GUEST_CR0, &Cr0) != EFI_SUCCESS) {
    //
    // v48 (audit L-03): do not return silently.  A failed VMREAD here leaves
    // EFER.LMA stale and the next VM entry dies with reason 33 (invalid guest
    // state) - the classic "mysterious livelock".  Counting and naming the
    // failure once per CPU turns it into a diagnosable fault; the caller
    // cannot recover (there is no valid CR0 to derive from), so the count is
    // the honest answer.  This field is architecturally present on every CPU
    // this driver supports, so a failure is a hypervisor/VMCS defect.
    //
    mVmxSyncGuestLmaFailures++;
    if (mVmxSyncGuestLmaFailures <= 8) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VmxSyncGuestLma: VMREAD GUEST_CR0 failed - EFER.LMA "
              "cannot be re-derived (failure #%lu; the next VM entry may fail "
              "reason 33)\n", (UINT64)mVmxSyncGuestLmaFailures));
    }
    return;
  }
  Efer = Ctx->GuestEfer;
  //
  // LMA follows the paging mode the guest is in, not the forced real CR0.PG.
  //
  // Measured (Windows 11 25H2 boot manager, 2026-11-30): after bootmgfw loads
  // its own page tables it switches to 32-bit working code with
  //
  //   rip=0x6D0F93  mov eax,0x10033 ; mov cr0,eax   (PE=1, PG=0)
  //   rip=0x6D0FA3  wrmsr EFER = LME=0, NXE=1
  //
  // i.e. exactly the architectural "leave long mode" sequence (clear PG, then
  // clear LME, then run unpaged).  The CR0 write arms the PG=0 illusion
  // (ShadowPaging, real CR0.PG forced to 1, CR3 -> identity PAE tables,
  // read-shadow PG=0).  Deriving LMA from the REAL CR0 then kept LMA=1 and the
  // very same VmxPrepareGuestEntryMode/HandleCrAccess call committed the
  // deferred CR3 (0x1AB000) and rewrote the read shadow to PG=1, ending the
  // illusion before the guest ever ran an instruction of its unpaged code.  The
  // guest then resumed in 32-bit *PAE* with its long-mode PML4 in CR3: RIP
  // 0x6D0FA5 is not mapped by that table interpreted as a PAE PDPT, the #PF
  // could not be delivered (bootmgr's IDT is for its own context) and the
  // machine triple-faulted.
  //
  // With the guest-visible CR0 the sequence is coherent: clearing PG clears
  // LMA, the deferred CR3 stays deferred, and the "unpaged" 32-bit code really
  // runs on the identity tables (which map RAM 1:1) until the guest turns
  // paging back on.
  //
  Cr0View = Cr0;
  if (Ctx->ShadowPaging) {
    Cr0View &= ~(UINTN)CR0_PG;
  }
  NewEfer = (Efer & ~(UINT64)EFER_LMA) | VmxDeriveGuestLma ((UINT64)Cr0View, Efer);
  if (NewEfer != Efer) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] LMA derived from CR0.PG=%u EFER.LME=%u (real PG=%u): "
            "guest EFER 0x%lx -> 0x%lx\n",
            (UINT32)((((UINT64)Cr0View & CR0_PG) != 0) ? 1 : 0),
            (UINT32)(((Efer & EFER_LME) != 0) ? 1 : 0),
            (UINT32)((((UINT64)Cr0 & CR0_PG) != 0) ? 1 : 0),
            Efer, NewEfer));
    VmxSetGuestEfer (Ctx, NewEfer);
    VmxTraceModeEvent ("LMA", Efer, NewEfer, (UINT64)Cr0View);
  }

  //
  // NOTE: the deferred-CR3 commit that used to live here ("LMA set while shadow
  // paging was on: deferred CR3 committed") is gone.  With the guest-visible
  // paging derivation above it can no longer be the right place: the guest's
  // CR0.PG=1 write IS the architectural commit point and it always traps -
  // the processor compares the value being written with the CR0 READ SHADOW,
  // not with the real CR0 (SDM Vol. 3C 25.6.2; Bochs implements exactly that in
  // cpu/vmexit.cc VMexit_CR0_Write: `(mask & read_shadow) != (mask & val)`),
  // and the shadow reports PG=0 while the illusion is armed.  HandleCrAccess'
  // shadow-paging-OFF branch therefore installs ShadowCr3, and the
  // VmxSyncGuestLma call that follows derives LMA=1 from the real CR0.  The
  // old commit was a workaround for the wrong PG source and it is what broke
  // the Windows 64->32-bit thunk.
  //
}

/**
  Arm the VM-entry/VM-exit MSR-load lists with EFER.

  Entry list  : guest EFER (whatever Ctx->GuestEfer currently is)
  Exit list   : host EFER (restored on every exit)
  No MSR store list is needed: guest WRMSR EFER is intercepted, so the real EFER
  never changes behind our back.
**/
VOID
VmxEnableEferMsrLists (
  IN VMX_CPU_CONTEXT  *Ctx
  )
{
  UINT64  HostEfer;
  UINT64  HostPat;

  if (Ctx == NULL || Ctx->MsrEntryLoad == NULL || Ctx->MsrExitLoad == NULL) {
    return;
  }

  HostEfer = AsmReadMsr64 (MSR_IA32_EFER);
  HostPat  = AsmReadMsr64 (SSE42HV_MSR_IA32_CR_PAT);

  VmxRefreshEferMsrList (Ctx);
  VmxRefreshPatMsrList (Ctx);

  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_EFER].MsrIndex = (UINT32)MSR_IA32_EFER;
  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_EFER].Reserved = 0;
  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_EFER].MsrValue = HostEfer;

  //
  // Restore the host's PAT after every exit: root-mode page tables (and the
  // guest page-table walker) resolve their memory types with it, and a guest
  // is free to program PAT[1] = WC / PAT[4..7] for its own mappings.
  //
  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_PAT].MsrIndex = SSE42HV_MSR_IA32_CR_PAT;
  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_PAT].Reserved = 0;
  Ctx->MsrExitLoad[SSE42HV_VMX_MSR_LIST_PAT].MsrValue = HostPat;

  if (Ctx->GuestPat == 0) {
    //
    // A context created before the shadow was seeded (or a guest that never
    // wrote PAT) keeps the host value, which is the architectural reset
    // configuration.
    //
    Ctx->GuestPat = HostPat;
    VmxRefreshPatMsrList (Ctx);
  }

  //
  // V32/C2.4: VMCS address fields hold PHYSICAL addresses.  DXE identity-maps
  // RAM today, so the raw pointers happen to work - but that is a platform
  // accident, not a VMX contract.  Translate explicitly so a future
  // non-identity host map cannot hand the hardware a virtual address.
  //
  VmxWrite (VMCS_ADDR_ENTRY_MSR_LOAD,
            (UINTN)VmxHostVaToPa (Ctx->MsrEntryLoad));
  VmxWrite (VMCS_ADDR_EXIT_MSR_LOAD,
            (UINTN)VmxHostVaToPa (Ctx->MsrExitLoad));
  VmxWrite (VMCS_CTRL_ENTRY_MSR_LOAD_COUNT, SSE42HV_VMX_MSR_LIST_COUNT);
  VmxWrite (VMCS_CTRL_EXIT_MSR_LOAD_COUNT,  SSE42HV_VMX_MSR_LIST_COUNT);
  VmxWrite (VMCS_CTRL_EXIT_MSR_STORE_COUNT, 0);
  Ctx->MsrListCount = SSE42HV_VMX_MSR_LIST_COUNT;

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] VMX: EFER+PAT via MSR-load lists (guest EFER=0x%lx "
          "PAT=0x%lx, host EFER=0x%lx PAT=0x%lx)\n",
          Ctx->GuestEfer, Ctx->GuestPat, HostEfer, HostPat));
}

EFI_STATUS
VmxSetupVmcsControls (
  VMX_CPU_CONTEXT  *Ctx
  )
{
  UINT32   PinCtrls;
  UINT32   ProcCtrls;
  UINT32   ProcCtrls2 = 0;
  UINT32   ExitCtrls;
  UINT32   EntryCtrls;
  UINT64   Basic;
  BOOLEAN  TrueCtrls;

  Basic = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
  TrueCtrls = (Basic & VMX_BASIC_TRUE_CTLS_AVAILABLE) != 0;

  //
  // Pin-based controls.
  //
  // V32: EXTERNAL_INTERRUPT_EXITING IS NOT ARMED HERE.
  //
  // The old H13 rationale ("without these, a physical interrupt or NMI during
  // VMX root is delivered directly to the host IDT, whose fatal sink halts the
  // machine") conflates the two controls and is wrong for external interrupts:
  // a VM exit loads RFLAGS with 0x2 (IF=0), and no root-mode code path executes
  // STI (the only POPF/IRET in the root image are the #GP/NMI handlers
  // restoring the flags the CPU pushed while IF was already 0).  A maskable
  // interrupt that arrives while root runs therefore stays pending in the local
  // APIC's IRR and the next VM entry lets the guest take it with its own
  // IF/TPR/EOI semantics, exactly as if the guest had been running.
  //
  // The one mode that genuinely needs the exit is VM86: a VM86 guest's hardware
  // interrupt must be pushed as a real-mode frame through the IVT
  // (EmulateVm86HardwareInterrupt in VmxExit.c), because the VM-entry
  // interruption-information path would deliver it through the IDT - which for
  // a VM86 guest is the 4-byte IVT and therefore not a valid gate.  That is
  // what VmxSetVm86InterruptArming() arms per CPU, only for as long as a VM86
  // phase lasts.  In every other mode, intercepting the interrupt bought two
  // VM exits per interrupt plus the ACK/queue/re-inject machinery, and a vector
  // the guest could not take at the instant of the exit had its LAPIC ISR bit
  // owned by the hypervisor until the reinjection happened.
  //
  // NMI exiting stays unconditionally armed: an NMI is NOT maskable by IF, so
  // without the exit a guest NMI would run the host's fatal sink and the
  // guest's own NMI handler would never run.  The exit path reinjects it.
  //
  // The preemption timer (pin bit 6) is only *requested*, never forced:
  // VmxReadCtlMsr masks the request with the capability MSR's allowed sets, so
  // hardware/emulators that do not implement the timer drop the bit instead of
  // failing VM entry (Bochs VMfails a control bit that is not in allowed-1).
  // Its expiry is the only exit that can sample a guest spinning with
  // interrupts disabled (VmxExit.c's reason-52 RIP sampler).
  //
  PinCtrls = PIN_NMI_EXITING | PIN_PREEMPTION_TIMER;
  {
    UINT32  PinMsrIdx = TrueCtrls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS
                                  : MSR_IA32_VMX_PINBASED_CTLS;
    UINT64  PinMsr    = AsmReadMsr64 (PinMsrIdx);

    //
    // allowed-0 (low half) = must-be-1 bits, allowed-1 (high half) = may-be-1
    // bits.  External-interrupt exiting must be BOTH clearable (not must-be-1)
    // and settable (in allowed-1) for the VM86-only strategy; report a part
    // that forces it on, because there the long-mode path keeps the old
    // intercept-everything behaviour.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VMX: pin MSR 0x%x=0x%Lx allowed0=0x%x allowed1=0x%x "
            "request=0x%x extint=%a ptimer-allowed=%a\n",
            (UINT32)PinMsrIdx, PinMsr,
            (UINT32)(PinMsr & 0xFFFFFFFF), (UINT32)(PinMsr >> 32),
            (UINT32)PinCtrls,
            (((UINT32)(PinMsr & 0xFFFFFFFF) & PIN_EXTERNAL_INTERRUPT_EXITING) != 0)
              ? "MUST-BE-1 (VM86-only arming impossible)"
              : ((((UINT32)(PinMsr >> 32)) & PIN_EXTERNAL_INTERRUPT_EXITING) != 0)
                ? "optional (VM86-only arming)"
                : "UNSUPPORTED",
            ((((UINT32)(PinMsr >> 32)) & PIN_PREEMPTION_TIMER) != 0)
              ? "yes" : "no"));
  }
  PinCtrls = VmxReadCtlMsr (TrueCtrls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS
                                      : MSR_IA32_VMX_PINBASED_CTLS,
                            PinCtrls, TrueCtrls);
  VmxWrite (VMCS_CTRL_PIN, PinCtrls);

  //
  // Arm the VMX-preemption timer at its maximum so it expires every few seconds:
  // each expiry samples GUEST_RIP, which is how a guest spinning with
  // interrupts disabled becomes visible at all.
  //
  {
    UINTN  PinReadback = 0;
    if (AsmVmread (VMCS_CTRL_PIN, &PinReadback) == 0) {
      if ((PinReadback & PIN_NMI_EXITING) == 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: pin-ctrls readback=0x%Lx - NMI exiting NOT "
                "armed; a guest NMI would reach the host fatal sink\n",
                (UINT64)PinReadback));
      } else {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] VMX: pin-ctrls=0x%Lx (NMI exiting armed; external-"
                "interrupt exiting disarmed until a VM86 phase arms it)\n",
                (UINT64)PinReadback));
      }
      if ((PinReadback & PIN_EXTERNAL_INTERRUPT_EXITING) != 0) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: pin-ctrls readback=0x%Lx - external-interrupt "
                "exiting is FORCED on by this CPU; long mode keeps the "
                "interrupt-intercept path\n", (UINT64)PinReadback));
      }
      if ((PinReadback & PIN_PREEMPTION_TIMER) != 0) {
        VmxWrite (VMCS_GUEST_PREEMPTION_TIMER, 0x7FFFFFFF);
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: pin-ctrls after mask=0x%Lx - preemption timer "
                "ARMED counter=0x7FFFFFFF\n",
                (UINT64)PinReadback));
      } else {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: pin-ctrls after mask=0x%Lx - preemption timer "
                "REFUSED (bit 6 not in allowed-1): reason-52 sampling unavailable\n",
                (UINT64)PinReadback));
      }
    }
  }

  //
  // Primary processor-based: enable MSR bitmaps (we set the whole
  // bitmap to 0xFF so they still trap), enable TSC offsetting = 0,
  // and - most importantly - enable #UD exiting so the SSE4.2 storm
  // comes through.
  //
  //
  // Primary processor-based: enable MSR bitmaps (we set the whole
  // bitmap to 0xFF so they still trap), enable TSC offsetting = 0,
  // enable #UD exiting so the SSE4.2 storm comes through, and enable
  // CPUID exiting so we can lie about SSE4.2 / XSAVE / OSXSAVE
  // capability.
  //
  //
  // E1/E2 (v0.25.10): arm IO exiting + INVD exiting in the primary
  // processor-based controls.
  //
  //   * PROC_USE_IO_BITMAPS (bit 24) - V21 fix.  Without this, guest
  //     IN/OUT execute natively and the S3/S5 PM1a_CNT policy in
  //     HandleIoInstruction never runs: a guest `OUT 0x604, SLP_EN`
  //     reaches the hardware directly, suspending the machine with VMX
  //     armed.  We use unconditional IO exiting (rather than IO bitmaps)
  //     for correctness-first bring-up; the performance cost of trapping
  //     every IN/OUT is acceptable for this hypervisor's use case.
  //
  //   * PROC_INVD_EXITING is not a primary control bit (INVD exits via
  //     a separate mechanism); WBINVD/INVD are handled in the dispatcher
  //     default path (N2 fix below - they fall through to the
  //     ExitActionHalt default, which is now safe per V20).
  //
  //   * PROC_USE_TSC_OFFSETTING (bit 3): armed here as of v33.  A guest WRMSR
  //     to IA32_TSC cannot be allowed to write the physical TSC (the host uses
  //     it too), so the guest's write is turned into a TSC offset.  Windows'
  //     HalpRestoreTsc writes the TSC on resume to synchronise CPUs; dropping
  //     it left per-CPU skew and made QueryUnbiasedInterruptTime go backwards
  //     (CLOCK_WATCHDOG_TIMEOUT).  See Msr.c (MsrApplyTscWrite) and
  //     VmxSetupVmcsControls (TSC_OFFSET write + readback).
  //
  // CR3-load/store exiting.  The shadow-paging model (and the SIPI AP launch
  // that now depends on it) intercepts every guest `mov cr3`; on this CPU
  // class neither exit is mandatory: IA32_VMX_PROCBASED_CTLS allows bits 15
  // and 16 to be 0, and the readback below shows the hardware accepted exactly
  // what was requested.  Without the load exiting, a guest `mov cr3` writes the
  // guest's own page-table base into the live CR3, replacing the identity PDPT
  // the PG=0 illusion runs on.  Measured on the SIPI AP: `mov cr3,
  // trampoline_pgd` at 0x9A036 executed natively in 32-bit PAE, the CPU then
  // walked the long-mode PML4 as a PDPT and triple-faulted.  CR3-store exiting
  // keeps `mov reg, cr3` reads consistent with the shadow (HandleCrAccess
  // already implements both directions).
  //
  ProcCtrls = PROC_USE_MSR_BITMAPS
            | PROC_USE_IO_BITMAPS
            | PROC_USE_TSC_OFFSETTING
            | PROC_CR3_LOAD_EXITING
            | PROC_CR3_STORE_EXITING
  //
  // v37: INVLPG exiting, for the instruction-fetch translation cache.
  //
  // The cache is a software TLB (FetchCache.h): it may only keep a translation
  // while every architectural invalidation is visible, and INVLPG is the one
  // event that is invisible without this control.  CR0 (PE/PG) and CR3 writes
  // already exit, CR4 is part of the cache key, EFER WRMSR is trapped by the
  // MSR bitmap - INVLPG is the missing one.
  //
  // It is REQUESTED unconditionally and the readback below decides: if the
  // processor refuses the bit (it is not in allowed-1), VmxFetchCacheSetUsable
  // (FALSE) keeps the cache off and every fetch takes the walk.  A part that
  // cannot report INVLPG therefore cannot get a stale translation - the
  // invalidation set is verified on the hardware, not assumed from a datasheet.
  //
            | PROC_INVLPG_EXITING;
  ProcCtrls = VmxReadCtlMsr (TrueCtrls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS
                                       : MSR_IA32_VMX_PROCBASED_CTLS,
                            ProcCtrls, TrueCtrls);
  VmxWrite (VMCS_CTRL_PROCESSOR, ProcCtrls);
  {
    UINTN  ReadBack = 0;
    if (AsmVmread (VMCS_CTRL_PROCESSOR, &ReadBack) == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] VMX: procbased ctrls readback=0x%Lx (USE_MSR_BITMAPS bit 28 = %u, "
              "CR3-load bit15 = %u, CR3-store bit16 = %u, INVLPG bit9 = %u, "
              "PAUSE bit27 = %u, ACTIVATE_SECONDARY bit 31 = %u)\n",
              (UINT64)ReadBack,
              (UINT32)((ReadBack >> 28) & 1),
              (UINT32)((ReadBack >> 15) & 1),
              (UINT32)((ReadBack >> 16) & 1),
              (UINT32)((ReadBack >> 9) & 1),
              (UINT32)((ReadBack >> 27) & 1),
              (UINT32)((ReadBack >> 31) & 1)));
      //
      // v37: the instruction-fetch cache is usable only with a complete
      // invalidation set, and INVLPG exiting is the part the hardware can
      // refuse.  Nothing is assumed: the readback decides.
      //
      VmxFetchCacheSetUsable ((ReadBack & PROC_INVLPG_EXITING) != 0);
      //
      // v56 (audit L-2): CR3-load/store exiting is NOT optional on this
      // design.  The shadow-paging model installs the deferred CR3 at the
      // guest's CR0.PG write and keeps the identity tables in place until
      // then; a guest `mov cr3` that ran natively would replace those tables
      // with its own (measured triple fault on the SIPI AP).  The control
      // request was already masked against allowed-1, so a part that refuses
      // bits 15/16 silently produced a request without them - and the old code
      // only logged it.  Fail the setup instead: a VMCS without these exits
      // must never be launched.
      //
      if ((ReadBack & (UINTN)(PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)) !=
          (UINTN)(PROC_CR3_LOAD_EXITING | PROC_CR3_STORE_EXITING)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: procbased ctrls 0x%lx lost CR3-load/store "
                "exiting (bits 15/16) - refusing the VMCS: a guest `mov cr3` "
                "would run natively on the PG=0 illusion\n",
                (UINT64)ReadBack));
        return EFI_DEVICE_ERROR;
      }
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] fetch cache: %a (INVLPG exiting %a; CR3 load/store and "
              "CR0 PE/PG already exit, CR4 is in the key, EFER WRMSR is trapped)\n",
              VmxFetchCacheUsable () ? "ENABLED - CR0/CR3/CR4 writes, INVLPG and "
                                       "EFER invalidate"
                                     : "DISABLED - this part refuses INVLPG "
                                       "exiting, so every fetch walks",
              ((ReadBack & PROC_INVLPG_EXITING) != 0) ? "accepted" : "REFUSED"));
    } else {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] VMX: procbased ctrls VMREAD failed\n"));
      VmxFetchCacheSetUsable (FALSE);
    }
  }

  //
  // v33 (P1.2): TSC offsetting.  The control was *requested* above and masked
  // against the capability MSRs by VmxReadCtlMsr; only the readback proves the
  // hardware accepted it.  With the bit set, RDTSC/RDTSCP in non-root add
  // VMCS_CTRL_TSC_OFFSET, so a guest WRMSR to IA32_TSC becomes "change the
  // offset" and the physical TSC (which the host and the other vCPUs use) is
  // never written.  If the bit was refused, keep the old behaviour but say so
  // loudly: Msr.c then logs every dropped TSC/TSC_ADJUST write, which is the
  // minimum the audit asks for to prove whether Windows issues the write.
  //
  {
    UINTN  TscReadBack = 0;

    if ((AsmVmread (VMCS_CTRL_PROCESSOR, &TscReadBack) == 0) &&
        ((TscReadBack & PROC_USE_TSC_OFFSETTING) != 0)) {
      Ctx->TscOffsettingArmed = TRUE;
      (VOID)VmxWrite (VMCS_CTRL_TSC_OFFSET, (UINTN)Ctx->GuestTscOffset);
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VMX: TSC offsetting ARMED (proc=0x%lx, TSC_OFFSET=0x%lx) "
              "- guest WRMSR IA32_TSC is honoured through the offset\n",
              (UINT64)TscReadBack, (UINT64)Ctx->GuestTscOffset));
    } else {
      Ctx->TscOffsettingArmed = FALSE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VMX: TSC offsetting REFUSED by hardware (proc=0x%lx, "
              "bit 3=0) - guest WRMSR IA32_TSC/TSC_ADJUST will be DROPPED and "
              "logged\n", (UINT64)TscReadBack));
    }
  }

  //
  // Exception bitmap: #UD is armed for every CPU at launch and is the whole
  // reason this driver exists.  #GP is NOT armed here: it is needed only
  // while a CPU runs a VM86 thunk, and that path arms and clears it per CPU
  // (VmxEnterVm86RealMode / VmxLeaveVm86RealMode, and SipiSetupVm86Guest for
  // an AP).  Arming it at launch as well, then clearing it on the first VM86
  // leave, is what made the bitmaps diverge between CPUs: every CPU now
  // starts from the #UD-only baseline and every CPU that runs a thunk puts it
  // back, so the bitmap means the same thing on every CPU.  #PF is
  // deliberately NOT intercepted: it was a diagnostic, and trapping every
  // guest page fault costs a VM exit plus a TLB flush on each one.
  //
  VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
            EXCEPTION_BITMAP_UD
#if SSE42HV_TRAP_GUEST_PF
            | EXCEPTION_BITMAP_PF
#endif
            );
  {
    UINTN  ReadBack = 0;
    if (AsmVmread (VMCS_CTRL_EXCEPTION_BITMAP, &ReadBack) == 0) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] VMX: exception bitmap readback=0x%Lx (armed #UD=0x%x; "
              "#GP is armed only while this CPU is in VM86, not at launch)\n",
              (UINT64)ReadBack, (UINT32)EXCEPTION_BITMAP_UD));
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VMX: exception bitmap VMREAD failed (field not supported by Bochs?)\n"));
    }
  }
#if SSE42HV_TRAP_GUEST_PF
  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] DIAG: #PF interception ARMED (exception bitmap bit 14) - "
          "every guest page fault is now a reason-0 exit through "
          "HandleException() re-injection\n"));
#endif

  //
  // FIX (audit #4): CPUID exits unconditionally on Intel; there is no
  // "CPUID exiting" control.  Secondary bit 0 is "virtualize APIC
  // accesses", which the old code enabled by mistake with a zero
  // APIC-access address.  No secondary controls are needed (and reading
  // IA32_VMX_PROCBASED_CTLS2 on a CPU without them would #GP).
  //
  (VOID)ProcCtrls2;

  //
  // Exit controls.  ACK_INTR_ON_EXIT (bit 15) is armed together with
  // external-interrupt exiting for a VM86 phase and never otherwise: with the
  // exit disabled the ACK bit has no effect, and keeping it clear in steady
  // state documents that the hypervisor never owns an ACKed vector outside
  // VM86.  See VmxSetVm86InterruptArming().
  //
  ExitCtrls = BIT9;       // HOST_ADDR_SPACE_SIZE
  ExitCtrls = VmxReadCtlMsr (TrueCtrls ? MSR_IA32_VMX_TRUE_EXIT_CTLS
                                       : MSR_IA32_VMX_EXIT_CTLS,
                            ExitCtrls, TrueCtrls);

  //
  // VM-entry controls: IA-32e mode guest.
  //
  EntryCtrls = VM_ENTRY_LONG_MODE;
  EntryCtrls = VmxReadCtlMsr (TrueCtrls ? MSR_IA32_VMX_TRUE_ENTRY_CTLS
                                       : MSR_IA32_VMX_ENTRY_CTLS,
                            EntryCtrls, TrueCtrls);

  //
  // EFER switching is deliberately NOT done through the dedicated
  // VM_ENTRY_LOAD_IA32_EFER / VM_EXIT_SAVE+LOAD_IA32_EFER control trio.
  // On the target CPU class (Penryn/Wolfdale, and Bochs's core2 model) those
  // controls are not even in the allowed-1 set and the guest/host IA32_EFER
  // VMCS fields may be unsupported; the guest's EFER travels through the
  // VM-entry/VM-exit MSR-load lists armed by VmxEnableEferMsrLists() below,
  // which the SIPI launch, the S3 re-arm and the LMA maintenance all rely on.
  //
  // The two mechanisms must NEVER be active together: SDM Vol. 3C 26.4
  // ("Loading MSRs") makes an IA32_EFER entry in the VM-entry MSR-load list
  // invalid while the "load IA32_EFER" VM-entry control is 1, and the
  // processor then fails the entry (reason 34, MSR loading).  An earlier shape
  // of this function requested the trio AND armed the list, and relied on a
  // VMCS-field probe to disable the trio afterwards; on any CPU where the EFER
  // VMCS fields exist the probe succeeds and leaves the illegal combination
  // armed, so the first VMLAUNCH would die with reason 34.  The probe is gone:
  // the list is the one and only EFER path, exactly as every rig and KAT
  // exercises it.
  //

  VmxWrite (VMCS_CTRL_EX, ExitCtrls);
  VmxWrite (VMCS_CTRL_ENTRY, EntryCtrls);

  //
  // C5 (v0.25.8): wire the VMCS MSR auto-load/store lists.  The lists were
  // allocated and populated in VmcsAllocate - here we just point the VMCS at
  // them.  Per SDM Vol. 3C 26.4 / 26.6 the CPU performs the save/load
  // automatically when the count field is non-zero; no additional control bit
  // is required.  EFER is carried HERE and not by the dedicated trio (see the
  // entry/exit controls above), so the illegal "both at once" combination
  // cannot be reached.
  //
  // If the per-CPU context has no lists (older build / allocation failure),
  // leave the counts at 0 - the VMCS fields default to 0 and no save/load
  // happens, preserving the prior (buggy) behaviour rather than failing the
  // launch.
  //
  VmxEnableEferMsrLists (Ctx);

  if (Ctx->MsrListCount > 0 && Ctx->MsrExitStore != NULL &&
      Ctx->MsrExitLoad != NULL && Ctx->MsrEntryLoad != NULL) {
    //
    // Physical addresses: see the note in VmxEnableEferMsrLists (V32/C2.4).
    //
    VmxWrite (VMCS_ADDR_EXIT_MSR_STORE,
              (UINTN)VmxHostVaToPa (Ctx->MsrExitStore));
    VmxWrite (VMCS_ADDR_EXIT_MSR_LOAD,
              (UINTN)VmxHostVaToPa (Ctx->MsrExitLoad));
    VmxWrite (VMCS_ADDR_ENTRY_MSR_LOAD,
              (UINTN)VmxHostVaToPa (Ctx->MsrEntryLoad));
    VmxWrite (VMCS_CTRL_EXIT_MSR_STORE_COUNT, 0);
    VmxWrite (VMCS_CTRL_EXIT_MSR_LOAD_COUNT,  Ctx->MsrListCount);
    VmxWrite (VMCS_CTRL_ENTRY_MSR_LOAD_COUNT, Ctx->MsrListCount);
    //
    // v48 (audit L-04): the counts are load-critical (a wrong count either
    // skips the EFER load and dies reason-34/33, or loads stale stack data).
    // The old code ignored every VMWRITE result and the comment above claimed
    // the counts were "left at 0"; read them back and fail the setup instead
    // of launching with a VMCS the CPU will reject later.
    //
    {
      UINTN  RbStore = 0;
      UINTN  RbLoad  = 0;
      UINTN  RbEntry = 0;

      if (EFI_ERROR (VmxRead (VMCS_CTRL_EXIT_MSR_STORE_COUNT, &RbStore)) ||
          EFI_ERROR (VmxRead (VMCS_CTRL_EXIT_MSR_LOAD_COUNT, &RbLoad)) ||
          EFI_ERROR (VmxRead (VMCS_CTRL_ENTRY_MSR_LOAD_COUNT, &RbEntry)) ||
          (RbStore != 0) ||
          (RbLoad != Ctx->MsrListCount) ||
          (RbEntry != Ctx->MsrListCount)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: MSR-list count readback mismatch (want 0/%u/%u, "
                "got %lu/%lu/%lu) - refusing the VMCS\n",
                (UINT32)Ctx->MsrListCount, (UINT32)Ctx->MsrListCount,
                (UINT64)RbStore, (UINT64)RbLoad, (UINT64)RbEntry));
        return EFI_DEVICE_ERROR;
      }
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VMX: MSR auto-load/store lists armed and read back "
            "(%u entries)\n",
            (UINT32)Ctx->MsrListCount));
  } else {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] VMX: MSR lists not allocated - guest MSR state will not be preserved\n"));
  }

  //
  // Wire up the I/O and MSR bitmaps.
  //
  // #J: the bitmap addresses are useless unless PROC_USE_IO_BITMAPS stayed set.
  // VmxReadCtlMsr masks every requested control bit against the capability
  // MSR's allowed-1 set, so a host that refuses bit 25 would silently run the
  // guest's IN/OUT natively - and the whole S3 policy (trapping writes to
  // PM1a_CNT so the hypervisor can tear VMX down before the platform loses
  // power) would never run.  Verify the bit in the VMCS after the addresses
  // are written.
  //
  if (EFI_ERROR (VmxWrite (VMCS_ADDR_IO_BITMAP_A,
                           (UINTN)VmxHostVaToPa (Ctx->IoBitmapA))) ||
      EFI_ERROR (VmxWrite (VMCS_ADDR_IO_BITMAP_B,
                           (UINTN)VmxHostVaToPa (Ctx->IoBitmapB))) ||
      EFI_ERROR (VmxWrite (VMCS_ADDR_MSR_BITMAP,
                           (UINTN)VmxHostVaToPa (Ctx->MsrBitmap)))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VMX: bitmap-address VMWRITE failed (A=%p B=%p MSR=%p)\n",
            Ctx->IoBitmapA, Ctx->IoBitmapB, Ctx->MsrBitmap));
    return EFI_DEVICE_ERROR;
  }
  {
    UINTN  IoBitmapCtrls = 0;

    if (EFI_ERROR (VmxRead (VMCS_CTRL_PROCESSOR, &IoBitmapCtrls)) ||
        ((IoBitmapCtrls & PROC_USE_IO_BITMAPS) == 0)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] VMX: PROC_USE_IO_BITMAPS lost after the IO bitmaps were "
              "installed (proc=0x%lx) - guest IN/OUT and PM1a_CNT S3 trapping "
              "would not run\n", (UINT64)IoBitmapCtrls));
      return EFI_DEVICE_ERROR;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] VMX: IO bitmaps installed and PROC_USE_IO_BITMAPS (bit 25) "
            "set (proc=0x%lx, A=%p B=%p)\n",
            (UINT64)IoBitmapCtrls, Ctx->IoBitmapA, Ctx->IoBitmapB));
  }

  return EFI_SUCCESS;
}

//
// V32: one-time diagnostic flags for the VM86-only interrupt arming.  Each
// condition is a property of the CPU, so one line per boot is enough.
//
STATIC BOOLEAN  mExtIntUnavailableLogged;
STATIC BOOLEAN  mExtIntForcedLogged;
STATIC BOOLEAN  mExtIntNoAckLogged;
STATIC UINT32   mExtIntArmLogged;

/**
  Arm or disarm the external-interrupt VM-exit path for the CURRENT CPU's
  loaded VMCS.

  This is the whole of V32's "external-interrupt exiting is a VM86 feature"
  change.  The long argument for why disarming it everywhere else is safe is
  in VmxSetupVmcsControls() above; in one line: VM exits run with IF=0 and root
  never STI, so a pending maskable interrupt waits in the LAPIC IRR and the
  guest takes it natively on the next entry.

  The two controls MUST move together:
    * PIN_EXTERNAL_INTERRUPT_EXITING makes the interrupt a VM exit;
    * EXIT_CTRL_ACK_INTR_ON_EXIT (bit 15) makes the CPU acknowledge it at the
      LAPIC on exit and record the vector in VM-exit interruption information.
  With the exit armed but ACK clear, the vector would stay pending in the IRR
  and the CPU would then deliver it to the VM86 guest through the IVT itself -
  exactly the invalid-gate failure this path exists to prevent.  So the arming
  is all-or-nothing and the readback verifies both bits.

  @param[in] CpuIndex  Logical CPU whose loaded VMCS to update.
  @param[in] Enable    TRUE for a VM86 phase, FALSE for every other mode.

  @retval EFI_SUCCESS       wanted state achieved (or the CPU forces the
                            intercept on, in which case the old behaviour is
                            kept and reported once).
  @retval EFI_UNSUPPORTED   the CPU does not offer the controls this path
                            needs; logged once, VM86 interrupt delivery falls
                            back to whatever the hardware does natively.
  @retval EFI_DEVICE_ERROR  VMREAD/VMWRITE failed.
**/
EFI_STATUS
VmxSetVm86InterruptArming (
  IN UINTN    CpuIndex,
  IN BOOLEAN  Enable
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            Basic;
  BOOLEAN           TrueCtrls;
  UINT64            PinMsr;
  UINT64            ExitMsr;
  UINT32            PinMustBe1;
  UINT32            PinAllowed1;
  UINT32            ExitAllowed1;
  UINTN             Pin = 0;
  UINTN             ExitCtl = 0;
  UINTN             NewPin;
  UINTN             NewExitCtl;
  UINTN             ReadPin = 0;
  UINTN             ReadExit = 0;
  EFI_STATUS        Status;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }
  Ctx = &gVmxContext[CpuIndex];

  if (EFI_ERROR (VmxRead (VMCS_CTRL_PIN, &Pin)) ||
      EFI_ERROR (VmxRead (VMCS_CTRL_EX, &ExitCtl))) {
    return EFI_DEVICE_ERROR;
  }

  Basic     = AsmReadMsr64 (MSR_IA32_VMX_BASIC);
  TrueCtrls = (Basic & VMX_BASIC_TRUE_CTLS_AVAILABLE) != 0;
  PinMsr    = AsmReadMsr64 (TrueCtrls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS
                                      : MSR_IA32_VMX_PINBASED_CTLS);
  ExitMsr   = AsmReadMsr64 (TrueCtrls ? MSR_IA32_VMX_TRUE_EXIT_CTLS
                                      : MSR_IA32_VMX_EXIT_CTLS);
  //
  // allowed-0 (low half) = must-be-1 bits, allowed-1 (high half) = may-be-1.
  //
  PinMustBe1   = (UINT32)(PinMsr & 0xFFFFFFFF);
  PinAllowed1  = (UINT32)(PinMsr >> 32);
  ExitAllowed1 = (UINT32)(ExitMsr >> 32);

  NewPin     = Pin;
  NewExitCtl = ExitCtl;
  if (Enable) {
    if ((PinAllowed1 & PIN_EXTERNAL_INTERRUPT_EXITING) == 0) {
      if (!mExtIntUnavailableLogged) {
        mExtIntUnavailableLogged = TRUE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: external-interrupt exiting not offered by this "
                "CPU (allowed1=0x%x) - a VM86 phase cannot ACK/queue its "
                "interrupts; relying on native delivery\n",
                (UINT32)PinAllowed1));
      }
      Ctx->IntrExitArmed = FALSE;
      return EFI_UNSUPPORTED;
    }
    if ((ExitAllowed1 & BIT15) == 0) {
      if (!mExtIntNoAckLogged) {
        mExtIntNoAckLogged = TRUE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: ACK_INTR_ON_EXIT not allowed by this CPU "
                "(exit allowed1=0x%x) - leaving external-interrupt exiting OFF "
                "rather than ACK-less (the vector would be delivered through "
                "the IVT by the CPU itself)\n", (UINT32)ExitAllowed1));
      }
      Ctx->IntrExitArmed = FALSE;
      return EFI_UNSUPPORTED;
    }
    NewPin     |= (UINTN)PIN_EXTERNAL_INTERRUPT_EXITING;
    NewExitCtl |= (UINTN)BIT15;
  } else {
    if ((PinMustBe1 & PIN_EXTERNAL_INTERRUPT_EXITING) != 0) {
      //
      // This CPU cannot run without the intercept (the control is a
      // must-be-1 bit).  Keep the current state - the long-mode path then
      // behaves exactly like the pre-V32 build - and do not retry per exit.
      //
      if (!mExtIntForcedLogged) {
        mExtIntForcedLogged = TRUE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] VMX: external-interrupt exiting is a must-be-1 bit "
                "on this CPU (allowed0=0x%x) - it stays armed in every mode; "
                "the interrupt-intercept path is still exercised\n",
                (UINT32)PinMustBe1));
      }
      Ctx->IntrExitArmed = TRUE;
      return EFI_SUCCESS;
    }
    NewPin     &= ~(UINTN)PIN_EXTERNAL_INTERRUPT_EXITING;
    NewExitCtl &= ~(UINTN)BIT15;
  }

  if (NewPin != Pin) {
    Status = VmxWrite (VMCS_CTRL_PIN, NewPin);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: VM86 interrupt arming: PIN ctrls 0x%lx -> "
              "0x%lx failed (%r)\n",
              (UINT64)CpuIndex, (UINT64)Pin, (UINT64)NewPin, Status));
      return Status;
    }
  }
  if (NewExitCtl != ExitCtl) {
    Status = VmxWrite (VMCS_CTRL_EX, NewExitCtl);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: VM86 interrupt arming: EXIT ctrls 0x%lx -> "
              "0x%lx failed (%r)\n",
              (UINT64)CpuIndex, (UINT64)ExitCtl, (UINT64)NewExitCtl, Status));
      return Status;
    }
  }

  //
  // Verify both bits: a control the CPU refused would otherwise be discovered
  // only as a wedged VM86 interrupt class much later.
  //
  if (EFI_ERROR (VmxRead (VMCS_CTRL_PIN, &ReadPin)) ||
      EFI_ERROR (VmxRead (VMCS_CTRL_EX, &ReadExit))) {
    return EFI_DEVICE_ERROR;
  }
  if ((ReadPin & PIN_EXTERNAL_INTERRUPT_EXITING) != 0 &&
      (ReadExit & BIT15) != 0) {
    Ctx->IntrExitArmed = TRUE;
    if (mExtIntArmLogged < 12) {
      mExtIntArmLogged++;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPU%lu: VM86 interrupt arming ON (pin=0x%lx exit=0x%lx)"
              " - external interrupts for this VM86 phase come through the IVT "
              "emulation\n",
              (UINT64)CpuIndex, (UINT64)ReadPin, (UINT64)ReadExit));
    }
    return EFI_SUCCESS;
  }
  Ctx->IntrExitArmed = FALSE;
  if (Enable) {
    if (!mExtIntUnavailableLogged) {
      mExtIntUnavailableLogged = TRUE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: VM86 interrupt arming did not stick "
              "(pin=0x%lx exit=0x%lx) - VM86 hardware interrupts will not be "
              "delivered by the IVT emulation\n",
              (UINT64)CpuIndex, (UINT64)ReadPin, (UINT64)ReadExit));
    }
    return EFI_UNSUPPORTED;
  }
  //
  // Disarm desired but the CPU kept the intercept: forced-on part.  Keep the
  // cache in step with what the VMCS actually holds so the dispatcher does not
  // retry on every exit.
  //
  Ctx->IntrExitArmed = (BOOLEAN)((ReadPin & PIN_EXTERNAL_INTERRUPT_EXITING) != 0);
  if (!Ctx->IntrExitArmed && (mExtIntArmLogged < 12)) {
    mExtIntArmLogged++;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] CPU%lu: VM86 interrupt arming OFF (pin=0x%lx exit=0x%lx)"
            " - external interrupts back to native guest delivery\n",
            (UINT64)CpuIndex, (UINT64)ReadPin, (UINT64)ReadExit));
  }
  if (Ctx->IntrExitArmed && !mExtIntForcedLogged) {
    mExtIntForcedLogged = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] VMX: external-interrupt exiting stayed armed after "
            "disarm (pin=0x%lx exit=0x%lx) - this CPU forces the intercept\n",
            (UINT64)ReadPin, (UINT64)ReadExit));
  }
  return EFI_SUCCESS;
}
