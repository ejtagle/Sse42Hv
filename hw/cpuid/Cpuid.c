/** @file
  CPUID exit handler.

  Every CPUID issued by the guest causes a VM exit with reason
  VmxExitReasonCpuId: CPUID is an instruction that exits unconditionally in
  VMX non-root (SDM Vol. 3C, "Instructions That Cause VM Exits
  Unconditionally"), so there is no control bit to set - not in the primary
  processor-based controls and not in the secondary ones either.  We read EAX
  (the leaf) and, where needed, ECX (the sub-leaf), issue the *real* CPUID on
  the host so we start from the CPU's actual answer, then patch the bits the
  guest must not see.

  The patches:

    CPUID.01H:ECX
      Clear   VMX (bit 5)  - we are running in VMX root; the guest cannot
             nest on top of us and must not attempt VMXON.  Windows 11
             gates Hyper-V / VBS bring-up on this bit; if it reads set,
             the kernel executes VMXON, which VM-exits with reason 20
             (VmxExitReasonVmxonInstruction) and we would have no handler
             other than a #UD-injection fallback.  Hiding the feature
             in CPUID is the architecturally-blessed mechanism every
             production hypervisor (KVM, Hyper-V, VMware, Xen) uses, and
             matches what Azure does for Windows guests that have not
             opted into nested virtualization.  The guest sees "no VT-x"
             and Hyper-V / VBS simply stay disabled - a graceful degraded
             mode, not a crash.
      Set    SSE4.1 (bit 19) and SSE4.2 (bit 20)
      Set    POPCNT (bit 23)
      Set    XSAVE (bit 26): Windows 11 25H2 requires it, and this driver
             emulates the whole XSAVE family it promises (Xsave.c).  The
             promise is deliberately narrow: x87 + SSE state only, a 576-byte
             standard area, XSAVEOPT.  CPUID.0DH enumerates exactly that.
      Set    OSXSAVE (bit 27) iff the guest's virtual CR4.OSXSAVE is set.
             CPUID.01H:ECX[27] is defined as "the OS has set CR4.OSXSAVE", so
             it is derived from the guest's CR4 view, not hard-coded.  The
             hardware bit itself is host-owned (Core 2 has no OSXSAVE, so a
             root-mode CR4 write with it set would #GP); the guest writes the
             read shadow and never the real CR4.

    CPUID.07H:EBX (sub-leaf 0)
      Pass through the host's enumerated structured features, but mask
      RDSEED because the fallback PRNG is not an architectural seed source.
      Do not invent features the CPU lacks - that path leads to
      unpredictable guest behaviour once the OS uses them.

    CPUID.04000000H / 04000001H
      Hypervisor present leaf.  We report:
        EAX = 0x40000001  (max hypervisor leaf)
        EBX/ECX/EDX = "Sse42HvDxe\0\0"  (our own vendor signature, NOT
                      "KVMKVMKVM" - there is no KVM interface behind it)
      04000001H returns all zeroes: no paravirtual feature is offered.
      The leaf stays because a guest only needs CPUID.1:ECX[31] plus a
      well-formed 0x40000000 leaf to know it is virtualised.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include "Emulator.h"
#include "Sse42HvCpuidEvidence.h"
#include "Vmx.h"
#include "Internal.h"
#include "Apic.h"

//
// Feature bits we manipulate in CPUID.01H:ECX.  Bit positions are
// verified against MdePkg/Include/Register/Intel/Cpuid.h (see
// scripts/validate_vmcs_fields.py).
//
#define CPUID_FEATURE_PCLMULQDQ  BIT1
#define CPUID_FEATURE_VMX          BIT5          // Intel VT-x (VMX). Hidden from guest.
#define CPUID_FEATURE_SSE41       BIT19
#define CPUID_FEATURE_SSE42       BIT20
#define CPUID_FEATURE_PCID        BIT17         // set by Nehalem+; never honoured here
#define CPUID_FEATURE_MOVBE       BIT22
#define CPUID_FEATURE_POPCNT      BIT23
#define CPUID_FEATURE_TSC_DEADLINE BIT24        // set by Haswell+; no MSR 0x6E0 emulation
#define CPUID_FEATURE_AESNI       BIT25
#define CPUID_FEATURE_XSAVE       BIT26
#define CPUID_FEATURE_OSXSAVE     BIT27
#define CPUID_FEATURE_X2APIC    BIT21         // faked: MSR path forwarded to the xAPIC
#define CPUID_FEATURE_HYPERVISOR  BIT31

//
// Standard-format XSAVE area size reported for XCR0 = 0x3 (x87 + SSE):
// 512-byte legacy FXSAVE64 region + 64-byte XSAVE header.
//
#define CPUID_XSAVE_AREA_SIZE_87_SSE  576u

//
// Test-only override of the guest CR4 view (see Emulator.h).  Never set by
// production code: the KAT harness sets it, runs the OSXSAVE-transition test,
// and clears it again.
//
STATIC BOOLEAN  mTestCr4ViewValid = FALSE;
STATIC UINT64   mTestCr4View      = 0;

//
// v49 (audit 3.1): test-only failure injection.  CpuidHandle has no natural
// error return (the host CPUID it starts from cannot fail), so the boot KAT
// needs a way to drive the VM-exit handler's failure path and prove that it
// faults with guest RIP unadvanced instead of skipping the instruction.  This
// is the same "synthetic boot harness may drive the real code" pattern as
// EmulatorSetTestControlState / CpuidSetTestCr4View; compiled in every build
// but only ever set by EmulatorKAT.c.
//
STATIC BOOLEAN  mTestForceFailure  = FALSE;

VOID
CpuidSetTestForceFailure (
  IN BOOLEAN  Force
  )
{
  mTestForceFailure = Force;
}

VOID
CpuidSetTestCr4View (
  IN UINT64  Cr4
  )
{
  mTestCr4View      = Cr4 & ~(UINT64)CR4_VMXE;
  mTestCr4ViewValid = TRUE;
}

VOID
CpuidClearTestCr4View (
  VOID
  )
{
  mTestCr4ViewValid = FALSE;
}

//
// The guest's CR4 as CPUID must see it.  OSXSAVE is host-owned in
// VMCS_CR4_GUEST_HOST_MASK (the host has no XSAVE, so loading it into the real
// CR4 would #GP), therefore the real VMCS_GUEST_CR4 always reads 0 for it and
// only the read shadow carries the guest's write.  Deriving CPUID.01H:ECX[27]
// from anything else would make Windows' "write CR4.OSXSAVE, read it back,
// then check CPUID" sequence fail with UNSUPPORTED_PROCESSOR.
//
STATIC
UINT64
CpuidGuestCr4View (
  VOID
  )
{
  if (mTestCr4ViewValid) {
    return mTestCr4View;
  }
  return VmxGetGuestCr4View ();
}

//
// Number of vCPUs the platform published.  Leaf 0BH reports all of them as one
// package (the MADT this driver builds advertises exactly the same set).
//
STATIC
UINT32
CpuidPresentCpuCount (
  VOID
  )
{
  UINT32  Count;
  UINTN   Index;

  Count = 0;
  for (Index = 0; Index < SSE42HV_MAX_VCPU; Index++) {
    if (gVmxContext[Index].Present) {
      Count++;
    }
  }
  if (Count == 0) {
    Count = 1;      // the BSP always exists, even before the map is built
  }
  return Count;
}

//
// CPUID.07H:EDX sub-leaf 0 feature bits we set.
//
// ARCH_CAPABILITIES (bit 29) is a virtual-platform claim, not a CPU-model
// claim: the hypervisor implements IA32_ARCH_CAPABILITIES (0x10A) and
// IA32_XAPIC_DISABLE_STATUS (0xBD), and reports ARCH_CAP_XAPIC_DISABLE so an
// OS knows legacy xAPIC is unavailable and x2APIC cannot be turned off.  That
// is exactly the platform this driver presents to the OS (see Apic.c
// ApicLockX2ApicPlatform).  Without it Linux's x2apic_disable() would turn
// x2APIC back off after check_x2apic()'s BIOS-enabled path, because
// try_to_enable_x2apic() insists on either interrupt remapping in x2APIC mode
// or a registered hypervisor's x2apic_available() hook - and this driver
// deliberately reports no vendor whose interface it does not implement.
//
#define CPUID_LEAF7_EDX_ARCH_CAPABILITIES  BIT29

//
// CPUID.0 (vendor) maximum standard leaf.
//
#define CPUID_HYPERVISOR_LEAF_BASE  0x40000000u

//
// Hypervisor vendor signature reported at leaf 0x40000000.
// The 12-byte signature is split across EBX/ECX/EDX (4 bytes each, packed
// little-endian).  We report our OWN vendor string, not "KVMKVMKVM", for a
// specific reason: the string is a claim about the interface behind the
// leaf, and this hypervisor implements no KVM interface at all - no
// hypercalls, no PV MSRs (the feature word at 0x40000001 is zero: no
// kvm-clock, steal-time, async-PF, PV-EOI, PV-TLB or PV-IPI), and no
// paravirtual interrupt controller.  Linux recognises KVM by comparing
// exactly these 12 bytes and would set up KVM paravirtualisation on the
// strength of the name, then find nothing behind it.  An unknown vendor
// makes it take the generic "hypervisor present" path and probe no PV
// interface, which is the truth.
//
// The leaf itself must stay: a guest only needs CPUID.1:ECX[31] (set below)
// plus a well-formed 0x40000000 leaf to know it is running virtualised, and
// Windows does not require the vendor to be one it knows.
//
//   EBX = "Sse4"   -> 0x34657353
//   ECX = "2HvD"   -> 0x44764832
//   EDX = "xe\0\0" -> 0x00006578
//
// The guest-mode self-test in DxeMain.c checks this same EBX value; both
// sides use the SSE42HV_HV_VENDOR_* macros from Internal.h so they cannot
// drift apart.
//
#define HV_VENDOR_EBX  SSE42HV_HV_VENDOR_EBX
#define HV_VENDOR_ECX  SSE42HV_HV_VENDOR_ECX
#define HV_VENDOR_EDX  SSE42HV_HV_VENDOR_EDX

//
// KVM compatibility shim (PcdSse42HvKvmCompat, default FALSE).
//
// WHY THIS EXISTS.  Linux 6.10 has no non-hypervisor x2APIC + IO-APIC
// configuration.  try_to_enable_x2apic() refuses x2APIC unless interrupt
// remapping is in x2APIC mode (CONFIG_IRQ_REMAP is not set in this guest) or
// x86_init.hyper.x2apic_available() returns true, and the ONLY hypervisor
// driver that installs that hook is KVM:
//
//     arch/x86/kernel/kvm.c:  const struct hypervisor_x86 x86_hyper_kvm = {
//                               .init.x2apic_available = kvm_para_available,
//
//     bool kvm_para_available(void)
//     {
//             return kvm_cpuid_base() != 0;
//     }
//
// kvm_cpuid_base() is a signature scan for "KVMKVMKVM" over
// 0x40000000..0x4000FF00, gated only on CPUID.1:ECX[31] (hypervisor
// present, already set).  **No KVM feature bit is involved**: the hook is
// true off the bare vendor string.  When it returns true, Linux enables
// x2APIC at runtime (IA32_APIC_BASE[10]), calls x2apic_set_max_apicid(255)
// (which is what keeps apic_id_valid(32768) false, so setup_IO_APIC() does
// not BUG_ON) and keeps the firmware IO-APIC.
//
// This driver still advertises a ZERO feature word at 0x40000001, so nothing
// else can activate: kvmclock (CLOCKSOURCE/CLOCKSOURCE2), steal time, PV EOI,
// async page faults, PV IPI/TLB flush/sched-yield and PV spinlocks are all
// kvm_para_has_feature() gates on that word.  The vendor string is a lie only
// about the name; every interface behind it is honestly absent, and
// kvm_para_available() is the one thing Linux keys on the name alone.
//
//   EBX = "KVMK"   -> 0x4B4D564B
//   ECX = "VMKV"   -> 0x564B4D56
//   EDX = "M\0\0\0" -> 0x0000004D
//
#define KVM_VENDOR_EBX  SSE42HV_KVM_VENDOR_EBX
#define KVM_VENDOR_ECX  SSE42HV_KVM_VENDOR_ECX
#define KVM_VENDOR_EDX  SSE42HV_KVM_VENDOR_EDX

//
// TRUE if the host implements CPUID leaf 7 (structured extended features).
//
// Leaf 7 was introduced with Sandy Bridge (family 6, model 0x2A).  Older
// parts - including every Core 2 / Penryn / Nehalem model this driver
// accepts - answer an out-of-range basic-leaf query with the contents of
// their highest implemented leaf (0xA on Penryn), which is a
// performance-monitoring leaf, not a feature bitmap.  Passing that
// through would advertise SGX/RTM/BMI/FSGSBASE-style bits to the guest.
//
STATIC
BOOLEAN
HostImplementsLeaf7 (
  VOID
  )
{
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  Family;
  UINT32  Model;

  AsmCpuid (0, &Eax, &Ebx, &Ecx, &Edx);
  if (Eax < 7) {
    return FALSE;
  }
  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  Family = (Eax >> 8) & 0xF;
  Model  = ((Eax >> 4) & 0xF) | (((Eax >> 16) & 0xF) << 4);
  return (BOOLEAN)(Family == 6 && Model >= 0x2A);
}

//
// CPUID.80000008H EAX[7:0] is the guest's MAXPHYADDR - a *platform* claim, not
// a host CPU-model detail.  This hypervisor has no EPT and enforces 36-bit
// physical addressing end to end: VmxHost.c builds the private identity map
// inside VMX_HOST_PHYSICAL_LIMIT (1 << 36) and GuestMemory.c masks every
// page-table address with PhysicalMask(), whose default is 36 bits.  Passing
// the host's value through unchanged lets a guest on a 40+-bit host form
// physical addresses this hypervisor truncates - a silent wrong-address class
// of bug.  Clamp the reported width to 36; a narrower host value is left
// alone (it is still a truthful, more restrictive answer).
//
// EAX[15:8] (linear-address bits) is deliberately untouched: the guest really
// does run with the host's virtual-address width.
//
UINT32
CpuidClampMaxPhyaddr (
  IN UINT32  Eax
  )
{
  if ((Eax & 0xFFu) > 36u) {
    return (Eax & ~0xFFu) | 36u;
  }
  return Eax;
}

//
// Number of APIC-ID bits that select a core inside one package: the shift that
// turns a linear x2APIC ID into the package ID.  With one thread per core and
// all cores in a single package, that is ceil(log2(Cpus)): 0 for one CPU, 1 for
// two, 2 for three or four (V41/F).  It must NOT be 0 for a multi-core package:
// that claims every core is its own package, and the old code's hard-coded 4
// claimed 16 cores per package while only publishing linear IDs 0..N-1.  Both
// were wrong.
//
STATIC
UINT32
CpuidCoreShift (
  IN UINT32  Cpus
  )
{
  UINT32  Shift;

  if (Cpus <= 1) {
    return 0;
  }
  Shift = 0;
  while (((UINT32)1 << Shift) < Cpus) {
    Shift++;
  }
  return Shift;
}

UINT32
CpuidTopologyCoreShift (
  IN UINT32  Cpus
  )
{
  return CpuidCoreShift (Cpus);
}

/**
  v46 (audit): the number of logical processors the Core level of CPUID leaf 0BH
  claims for the package.

  This must be consistent with the Core-level shift: EAX = ceil(log2(Cpus))
  means the level addresses 1 << EAX IDs, so EBX has to be 1 << EAX, not the
  raw CPU count.  With a non-power-of-two count (e.g. 3) the old EBX = Cpus and
  EAX = 2 disagreed: the shift said four IDs are addressable while EBX said
  three.  Unreachable on a single-package Wolfdale (1/2/4 cores), but the
  invariant is cheap to hold and the KAT pins it for 1..4 and 8.

  @param[in] Cpus  Number of threads in the package (>= 1).

  @return 1 << CpuidTopologyCoreShift (Cpus).
**/
UINT32
CpuidTopologyCoreCount (
  IN UINT32  Cpus
  )
{
  if (Cpus == 0) {
    return 1;
  }
  return (UINT32)1 << CpuidCoreShift (Cpus);
}

/**
  v60: the values the platform's own vCPU set produces.  The guest-visible
  CPUID.0BH is synthesized from CpuidPresentCpuCount(), so anything that wants
  to check the guest's answer (the guest-mode self-test, the KAT) must derive
  the expectation through the same helper instead of hard-coding it.  The rig
  that exposed this runs a single vCPU: EAX = 0, EBX = 1 there, while a 4-vCPU
  package reports EAX = 2, EBX = 4.
**/
UINT32
CpuidPlatformCoreShift (
  VOID
  )
{
  return CpuidCoreShift (CpuidPresentCpuCount ());
}

UINT32
CpuidPlatformCoreCount (
  VOID
  )
{
  return CpuidTopologyCoreCount (CpuidPresentCpuCount ());
}

/**
  The guest-visible CPUID.01H:ECX for a given host answer and guest CR4.

  THIS IS THE ONE IMPLEMENTATION of the CPUID.01H:ECX overlay.  The VM-exit
  handler below, the boot-time evidence line (CpuidLogGuestLeaf1) and the
  self-tests all go through it, so no two of them can disagree about what a
  guest sees.  It used to live inline in the handler, which is why the
  guest-mode self-test could keep a hard-coded expectation that contradicted
  the shipped xAPIC profile (DxeMain.c, fixed 2026-12-11).

  The policy, and why each part of it exists:

    VMX (bit 5): always cleared.  We run in VMX root; the guest must not try to
    nest.  Windows 11 gates Hyper-V/VBS bring-up on this bit and would execute
    VMXON, which exits with reason 20 into a path we do not support.

    PDCM (bit 15): cleared.  It promises IA32_PERF_CAPABILITIES (0x345), which
    this virtual CPU does not implement (V41/P2).  Leaf 0AH is zeroed for the
    same reason - there is no PMU.

    SSE4.1 (19) / SSE4.2 (20) / POPCNT (23): advertised.  SSE4.1 is native on
    45 nm Core 2 and *emulated* on the 65 nm parts this driver also installs
    on; the emulator implements the whole set and the boot KAT replays oracle
    vectors for every one of them, so the bit is honest on both.  SSE4.2 and
    POPCNT are the reason the driver exists.

    XSAVE (26): advertised because Windows 11 25H2 treats it as a hard
    prerequisite.  The promise is deliberately narrow and exactly what
    CPUID.0DH enumerates: x87 + SSE state, XCR0 = 0x3, a 576-byte standard
    area, XSAVEOPT.  XSETBV of XCR0 bit 2/3 raises #GP (Xsave.c).

    OSXSAVE (27): NOT a capability bit - it reports the guest's own
    CR4.OSXSAVE (SDM CPUID.01H:ECX[27]), so it is derived from the guest's CR4
    view and never hard-coded.  The real bit is host-owned in
    VMCS_CR4_GUEST_HOST_MASK, so the read shadow is the only place it exists.
    A guest that sets CR4.OSXSAVE and cannot read it back here concludes the
    XSAVE contract failed and disables XSAVE again.

    AES-NI (25), PCLMULQDQ (1), AVX (28), AVX-512F (16), RDRAND (30), MOVBE
    (22): withdrawn.  Their emulators stay in the tree as a safety net, but a
    promised-but-incomplete emulation is a bugcheck in Windows' kernel (it
    dispatches on these bits), whereas an unadvertised instruction is simply
    never used on the hot path.

    PCID (17): withdrawn (2026-12-11).  CPUID.01H:ECX[17] would let the guest
    set CR4.PCIDE; the VM-entry repair clears CR4.PCIDE unconditionally
    (VmxExit.c: "Cr4 &= ~CR4_PCIDE") and nothing else in the VMCS virtualizes
    PCID, so a guest that trusted the bit would read back a CR4 that
    contradicts CPUID - the same class of failure as an OSXSAVE bit that does
    not follow CR4.  No accepted host reports it (PCID starts at Nehalem, and
    every Nehalem-class part has SSE4.2 in hardware, so the CPU gate in
    CpuGate.h never installs this driver there), so this is defence in depth,
    not a behaviour change on any board this driver supports.

    TSC_DEADLINE (24): withdrawn (2026-12-11).  It promises the per-CPU timer
    MSR 0x6E0, which this driver does not emulate; 0x6E0 falls inside the
    "plausibly present on Wolfdale" 0x600..0x6FF window of
    MsrIsPlausiblyPresent(), so a write there is forwarded to real silicon,
    where the MSR does not exist: the host WRMSR #GPs, the recoverable-GP
    wrapper catches it, and (V31, Msr.c) the guest is handed a #GP(0) on the
    WRMSR - i.e. exactly the "CPU told me this register exists, then faulted"
    divergence that a CPUID promise must never create.  TSC_DEADLINE starts at
    Haswell (model 0x3C), which the CPU gate rejects, so again this is
    unreachable today and only closes the hole for a future host.

    x2APIC (21): advertised ONLY when the virtual platform really is x2APIC
    (ApicX2ApicPlatformLocked(), i.e. PcdSse42HvForceX2ApicPlatform).  In the
    default profile the MADT keeps the firmware's type-0 (xAPIC) entries and
    the guest drives the real 0xFEE00000 LAPIC page, so an x2APIC capability
    bit would describe a platform that does not exist - and on a machine with
    no VT-d / no interrupt remapping, Windows' HAL makes interrupt remapping
    mandatory as soon as it sees a firmware-enabled x2APIC (IA32_APIC_BASE[10]
    or type-9 MADT entries) and bugchecks 0x5C HAL_INITIALIZATION_FAILED with
    "Iommu" (measured; hw/docs/project/WIN_IOMMU_5C_FIX.md).  The bit is
    therefore a *platform* claim driven by the profile, NOT a capability that
    leaks through from the host.

    HYPERVISOR (31): always advertised.  The guest needs it to know it may ask
    for leaf 0x40000000, where this driver reports its own vendor string and a
    zero feature word - no Microsoft Hv#1 signature, no paravirtual interface.
    That combination is what every past run measured: Windows identifies
    "hypervisor present, unknown vendor", probes no enlightenment, and boots
    (hw/docs/project/WIN_IOMMU_5C_FIX.md records WinPE 25H2 reaching user mode
    with exactly these leaves).

  @param[in] HostEcx  The host's own CPUID.01H:ECX, the answer to start from.
  @param[in] Cr4View  The guest's CR4 as CPUID must report it (bit 27 only).

  @return The ECX value the guest receives.
**/
UINT32
CpuidGuestEcx (
  IN UINT32  HostEcx,
  IN UINT64  Cr4View
  )
{
  UINT32  Ecx;

  Ecx = HostEcx;

  //
  // Hidden, because this virtual CPU cannot honour them.
  //
  Ecx &= ~CPUID_FEATURE_VMX;
  Ecx &= ~BIT15;                        // PDCM
  Ecx &= ~CPUID_FEATURE_PCID;
  Ecx &= ~CPUID_FEATURE_TSC_DEADLINE;

  //
  // Advertised: the emulated / native feature set the guest needs.
  //
  if (FeaturePcdGet (PcdSse42HvHideSse41)) {
    Ecx &= ~CPUID_FEATURE_SSE41;
  } else {
    Ecx |= CPUID_FEATURE_SSE41;
  }
  Ecx |= CPUID_FEATURE_SSE42;
  Ecx |= CPUID_FEATURE_POPCNT;
  Ecx |= CPUID_FEATURE_XSAVE;

  //
  // OSXSAVE mirrors the guest's CR4, never a constant.
  //
  if ((Cr4View & CR4_OSXSAVE) != 0) {
    Ecx |= CPUID_FEATURE_OSXSAVE;
  } else {
    Ecx &= ~CPUID_FEATURE_OSXSAVE;
  }

  //
  // Withdrawn: emulators exist as a safety net, but no CPUID promise.
  //
  Ecx &= ~CPUID_FEATURE_AESNI;
  Ecx &= ~CPUID_FEATURE_PCLMULQDQ;
  Ecx &= ~BIT28;                        // AVX
  Ecx &= ~BIT16;                        // AVX512F
  Ecx &= ~BIT30;                        // RDRAND
  Ecx &= ~CPUID_FEATURE_MOVBE;

  //
  // The platform claim: x2APIC exists only in the opt-in profile.
  //
  if (ApicX2ApicPlatformLocked ()) {
    Ecx |= CPUID_FEATURE_X2APIC;
  } else {
    Ecx &= ~CPUID_FEATURE_X2APIC;
  }

  Ecx |= CPUID_FEATURE_HYPERVISOR;

  return Ecx;
}

/**
  Boot evidence: print the CPUID.01H:ECX a guest will read, next to the host's
  own answer, at the moment the virtual platform is fixed.

  This exists because the honest answer to "which CPUID did the board's guest
  see?" had to be reconstructed from the code: the diagnostic page prints the
  *host* word (it runs before any guest exists and reads CPUID.1 itself) and
  the board image has no serial port, so the guest-visible value was never in
  any capture.  One ERROR-level line fixes that: it goes through the same
  CpuidGuestEcx() the exit handler uses, so it cannot describe a policy the
  handler does not apply.

  Called from ApicLockX2ApicPlatform(), i.e. once per boot at the point the
  x2APIC profile is decided (driver entry in the x2APIC profile, OS handoff in
  the default one), and once from the driver entry point after the launch
  decision, so the boot menu's [D] page can show the word before the OS handoff
  ever happens.  The first call wins: the word is a boot fact, and the platform
  profile does not change after the first call that sees it fixed.

  The word is also published as SSE42HV_CPUID1_EVIDENCE_VARIABLE (see
  Sse42HvCpuidEvidence.h) because the [D] page runs in a different image and
  must not re-derive a policy it cannot see.
**/
VOID
CpuidLogGuestLeaf1 (
  VOID
  )
{
  STATIC BOOLEAN  Published;
  UINT32          HostEax;
  UINT32          HostEbx;
  UINT32          HostEcx;
  UINT32          HostEdx;
  UINT32          GuestEcx;
  EFI_STATUS      Status;
  EFI_GUID        EvidenceGuid = SSE42HV_CPUID1_EVIDENCE_GUID;
  SSE42HV_CPUID1_EVIDENCE  Evidence;

  if (Published) {
    return;
  }

  Published = TRUE;

  AsmCpuid (1, &HostEax, &HostEbx, &HostEcx, &HostEdx);
  GuestEcx = CpuidGuestEcx (HostEcx, CpuidGuestCr4View ());
  DEBUG ((
    DEBUG_ERROR,
    "[Sse42Hv] guest CPUID.1:ECX=0x%08x (host 0x%08x): x2APIC=%d VMX=%d "
    "SSE4.1=%d SSE4.2=%d POPCNT=%d XSAVE=%d OSXSAVE=%d HYPERVISOR=%d\n",
    GuestEcx,
    HostEcx,
    (GuestEcx & CPUID_FEATURE_X2APIC) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_VMX) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_SSE41) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_SSE42) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_POPCNT) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_XSAVE) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_OSXSAVE) ? 1 : 0,
    (GuestEcx & CPUID_FEATURE_HYPERVISOR) ? 1 : 0));

  //
  // Publish the same two words for the boot menu's [D] page.  The page cannot
  // call CpuidGuestEcx() - it is a different image - and it must not duplicate
  // the policy, so it reads what this function computed.  A failure here is
  // recorded and tolerated: the page then says "not published", which is true.
  //
  ZeroMem (&Evidence, sizeof (Evidence));
  Evidence.Signature = SSE42HV_CPUID1_EVIDENCE_SIGNATURE;
  Evidence.GuestEcx  = GuestEcx;
  Evidence.HostEcx   = HostEcx;
  Status = gRT->SetVariable (
                  SSE42HV_CPUID1_EVIDENCE_VARIABLE,
                  &EvidenceGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  sizeof (Evidence),
                  &Evidence
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "[Sse42Hv] guest CPUID.1:ECX not published for the boot menu: %r\n",
      Status
      ));
  }
}

//
// PUBLIC API.
//
EFI_STATUS
CpuidHandle (
  VOID
  )
{
  UINT32  Leaf;
  UINT32  SubLeaf;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;
  UINT32  InsnLen;

  if (mTestForceFailure) {
    return EFI_DEVICE_ERROR;
  }

  //
  // The guest's EAX holds the leaf, ECX the sub-leaf (where meaningful).
  // The trampoline has already spilled them into gGuestCurrent->
  //
  Leaf     = (UINT32)gGuestCurrent->Rax;
  SubLeaf  = (UINT32)gGuestCurrent->Rcx;

  //
  // Issue the real CPUID on the host so we start from the CPU's answer.
  // On the host (root mode) CPUID is not trapped, so this works.
  //
  AsmCpuidEx (Leaf, SubLeaf, &Eax, &Ebx, &Ecx, &Edx);

  switch (Leaf) {
    case 0:
      //
      // Maximum basic input value.  The host (a Penryn-class part) tops out at
      // 0xAH, which hides both the topology leaf 0BH and the XSAVE state leaf
      // 0DH this driver now implements - and a guest that sizes its CPUID
      // walk from CPUID.0 would never query them.  Raise the reported maximum
      // to exactly the highest leaf synthesized here:
      //
      //   0x9/0xA - passed through from the host (both valid on this CPU),
      //   0xB     - synthesized below (extended topology enumeration),
      //   0xC     - reserved: reported as zero,
      //   0xD     - synthesized below (XSAVE state enumeration).
      //
      if (Eax < 0xD) {
        Eax = 0xD;
      }
      break;

    // FIX (audit #8): leaf 0 max-leaf no longer raised to 0x1F.

    case 0x1:
      //
      // CPUID.01H:ECX.  Which bits are forced on, which are withdrawn, which
      // follow the guest's CR4 and which follow the platform profile is decided
      // in ONE place - CpuidGuestEcx() above - so this handler, the boot
      // evidence line and the self-tests cannot disagree about the answer.
      // The long policy justification is on that function.
      //
      Ecx = CpuidGuestEcx (Ecx, CpuidGuestCr4View ());
      break;

    case 0xA:
      //
      // V41/P2: no architectural PMU on this virtual CPU (kept by V43;
      // this was not the AP-bring-up regression).
      //
      Eax = 0;
      Ebx = 0;
      Ecx = 0;
      Edx = 0;
      break;

    case 0x6:
      //
      // Thermal / power-management leaf.  This one is passed through from the
      // HOST (Bochs forwards its own CPUID leaf 6), so on a modern host the
      // guest sees APERF/MPERF support and Linux then reads IA32_APERF (0xE8)
      // and IA32_MPERF (0xE7) on EVERY scheduler tick
      // (arch_scale_freq_tick()).  Those MSRs are not implemented by this
      // driver's MSR emulation and, more importantly, do not exist on the
      // Wolfdale-class CPU this platform claims to be: every read is
      // synthesised as 0, and each read is a VM exit.
      //
      // Measured consequence on the x2APIC-only Clover platform, where the
      // LAPIC timer is the guest's only tick source: 4 VM exits per tick
      // (timer delivery + EOI WRMSR + the two APERF/MPERF RDMSRs) and the
      // guest's entire throughput went into servicing them - a livelock at
      // "PM: RTC time".  Half of that cost is a feature this virtual CPU does
      // not have, so hide it: an unadvertised feature is never read.
      //
      Ecx &= ~BIT0;    // APERF/MPERF (hardware coordination feedback)
      Ecx &= ~BIT1;    // APERF/MPERF "is a linear function" (implies bit 0)
      break;

    case 0xB: {
      //
      // Extended topology enumeration (SDM Vol. 2A, CPUID leaf 0BH).  This
      // does not exist on a Wolfdale, so before this was synthesized the leaf
      // returned the host's highest-leaf data and, on Windows, hal.dll could
      // not map the CPUs it found to the type-9 (Local x2APIC) MADT entries
      // this driver advertises - a failure inside HalpSetupAcpiPhase0, i.e.
      // after the handoff and before any console or debugger exists.
      //
      // Two levels, one package, LINEAR APIC IDs:
      //   sub-leaf 0 (SMT)  : 1 logical processor per core, shift 0
      //   sub-leaf 1 (Core) : all vCPUs of the platform, shift ceil(log2(Cpus))
      //   sub-leaf >= 2     : level type 0, EBX 0 - terminates the walk
      //
      // V31 (H-5) correctly removed the hard-coded shift 4, but replaced it
      // with 0 at BOTH levels and a comment claiming that was right.  It is
      // not: at the core level EAX is the number of APIC-ID bits that select a
      // core, i.e. the shift that yields the next-level (package) ID.  With
      // two dense cores in one package that shift is 1; with four it is 2.
      // Zero makes every core its own package, which contradicts EBX=Cpus and
      // the single-package MADT (V41/F).
      //
      // EDX is the x2APIC ID of the CPU executing the CPUID, from the same
      // per-vCPU source as MSR 0x802 (ApicCpuApicId): hal.dll matches those
      // IDs against the MADT, so the two must never be able to disagree.
      //
      UINT32  ApicId;
      UINT32  Cpus;
      UINT32  CoreShift;

      ApicId    = ApicCpuApicId (VmxGetCurrentCpuIndex ());
      Cpus      = CpuidPresentCpuCount ();
      CoreShift = CpuidCoreShift (Cpus);
      Eax    = 0;
      Ebx    = 0;
      Ecx    = SubLeaf;
      Edx    = ApicId;
      if (SubLeaf == 0) {
        Eax = 0;                    // SMT: linear IDs, no thread bits
        Ebx = 1;                    // one logical processor per core
        Ecx = (1u << 8) | 0;        // level type 1 (SMT), level number 0
      } else if (SubLeaf == 1) {
        Eax = CoreShift;            // bits that select a core in the package
        //
        // EBX is the number of logical processors at this level.  It MUST be
        // 1 << EAX (the level's addressable IDs), not the raw CPU count: with
        // a non-power-of-two count the two disagree and the topology is
        // self-contradictory.  Identical to Cpus for 1/2/4, which is what a
        // single-package Wolfdale has.
        //
        Ebx = CpuidTopologyCoreCount (Cpus);
        Ecx = (2u << 8) | 1;        // level type 2 (Core), level number 1
      } else {
        Eax = 0;
        Ebx = 0;
        Ecx = SubLeaf;              // level type 0: invalid, walk ends
      }
      break;
    }

    case 0xC:
      //
      // Reserved in Intel's basic CPUID space (AMD uses it for SVM features).
      // Never echo the host's highest-leaf data here: a guest that walks up to
      // the raised maximum would otherwise read a PMU leaf as a feature map.
      //
      Eax = 0;
      Ebx = 0;
      Ecx = 0;
      Edx = 0;
      break;

    case 0xD: {
      //
      // XSAVE state enumeration (SDM Vol. 2A, CPUID leaf 0DH).  This leaf is
      // architecturally valid only when CPUID.01H:ECX[XSAVE] is set, and it
      // now is: the four instructions are emulated in Xsave.c and this leaf
      // is the contract that tells a guest which state they cover.
      //
      // Sub-leaf 0 - supported state components and area size.  Only x87
      // (bit 0) and SSE (bit 1) state exist, so EDX:EAX = 0x3 and XSETBV of
      // any other bit raises #GP (Xsave.c).  EBX and ECX are the 576-byte
      // standard area (512-byte legacy FXSAVE64 region + 64-byte XSAVE
      // header); that size is the same for XCR0=0x1 and XCR0=0x3, because the
      // SSE state lives inside the legacy region.
      //
      // Sub-leaf 1 - XSAVE features.  Bit 0 is XSAVEOPT, which XsaveSave
      // implements (it always writes, which XSAVEOPT permits).  Bits 1/2/3
      // (XSAVEC, XGETBV with ECX=1, XSAVES) stay clear: those instructions
      // are not emulated and must keep #UD-ing rather than be promised.
      //
      // Sub-leaves 2..63 (state components 2..63) are all zero, and that is
      // architectural rather than a gap.  A sub-leaf describes state component
      // i, and CPUID leaf 0DH reports zeros for a component whose bit is clear
      // in sub-leaf 0's EDX:EAX.  Bits 2 and 3 (AVX/YMM, MPX) are clear here -
      // XCR0 is 0x3 - so 0DH.2 = 0DH.3 = 0 is exactly right.  Component 1
      // (SSE) is not enumerated by a sub-leaf at all (sub-leaf 1 is the
      // features leaf): its size/offset (256 bytes at offset 160) live in the
      // legacy FXSAVE region.  Reporting those numbers in 0DH.3 would describe
      // MPX BNDREGS - which this CPU does not have - and advertising AVX-sized
      // components while hiding AVX would be worse than the zeros.  Pinned by
      // KatCpuidLeaf0D.
      //
      Eax = 0;
      Ebx = 0;
      Ecx = 0;
      Edx = 0;
      if (SubLeaf == 0) {
        Eax = 0x3;                              // x87 + SSE
        Ebx = CPUID_XSAVE_AREA_SIZE_87_SSE;     // area for XCR0 = 0x3
        Ecx = CPUID_XSAVE_AREA_SIZE_87_SSE;     // area for all supported state
      } else if (SubLeaf == 1) {
        Eax = 0x1;                              // XSAVEOPT
        Ebx = CPUID_XSAVE_AREA_SIZE_87_SSE;     // same area size as sub-leaf 0
      }
      break;
    }

    case 0x7:
      //
      // C8: leaf 7 does not exist on any host this driver accepts, and an
      // unimplemented leaf is not zero on Intel - it echoes the highest
      // implemented leaf.  Zero it rather than reinterpret that data as
      // structured feature flags.
      //
      if (!HostImplementsLeaf7 ()) {
        Eax = 0;
        Ebx = 0;
        Ecx = 0;
        Edx = 0;
        //
        // ... except ARCH_CAPABILITIES, which is a feature of the virtual
        // platform (we emulate the MSRs), not of the host CPU model.  Sub-leaf
        // 0 is the only valid one here.
        //
        // The bit is gated on the same profile as the MSR value
        // (Msr.c: ApicX2ApicPlatformLocked() ? ARCH_CAP_XAPIC_DISABLE : 0):
        // advertising a capability MSR while it reads 0 describes a different
        // virtual CPU from the one the guest is running on.  In the default
        // xAPIC profile there is no lock and the MSR is 0, so the bit is clear.
        //
        if ((SubLeaf == 0) && ApicX2ApicPlatformLocked ()) {
          Edx |= CPUID_LEAF7_EDX_ARCH_CAPABILITIES;
        }
        break;
      }
      //
      // Structured-extended-feature enumeration is passed through, but
      // RDSEED is explicitly hidden: the software fallback is not
      // equivalent to the architectural entropy instruction.
      //
      // V17 (v0.25.10): also mask AVX (BIT5), AVX512 family, and AMX
      // bits so a future host with these features does not advertise
      // instructions the XSAVE emulator rejects (XCR0 bit 2/3/7).
      // Wolfdale lacks all of these so the host returns 0 anyway, but
      // the masking is defence-in-depth.
      //
      if (SubLeaf == 0) {
        Ebx &= ~BIT18;   // RDSEED
        Ebx &= ~BIT5;    // AVX
        Ebx &= ~BIT16;   // AVX512F
        Ebx &= ~BIT17;   // AVX512DQ
        Ebx &= ~BIT21;   // AVX512_IFMA
        Ebx &= ~BIT28;   // AVX512CD
        Ebx &= ~BIT29;   // AVX512BW
        Ebx &= ~BIT30;   // AVX512VL
        Ebx &= ~BIT23;   // AVX512VBMI
        Ebx &= ~BIT31;   // AVX512VBMI2
        Ebx &= ~BIT22;   // AMX-BF16
        Ebx &= ~BIT24;   // AMX-TILE
        //
        // v49 (audit 3.17a): GFNI / VAES / VPCLMULQDQ / VNNI / BITALG are
        // leaf-7 ECX bits 8..12 and are deliberately NOT masked.  VAES,
        // VPCLMULQDQ, VNNI and BITALG are AVX/AVX-512 encodings, and the AVX
        // capability bits are cleared above, so a guest cannot reach them;
        // GFNI also has legacy-SSE encodings that run natively on a host that
        // reports it, so hiding it would remove a working instruction.  All
        // of them are zero on the target CPU anyway.
        //
        //
        // Same profile gate as the no-leaf-7 path above and as the MSR
        // (Msr.c): the virtual platform only claims ARCH_CAPABILITIES with
        // the x2APIC profile locked, where the MSR actually reports
        // ARCH_CAP_XAPIC_DISABLE.
        //
        if (ApicX2ApicPlatformLocked ()) {
          Edx |= CPUID_LEAF7_EDX_ARCH_CAPABILITIES;
        }
      }
      break;

    //
    // V15 (v0.25.10): Extended Topology Enumeration leaf 0xB and the
    // V2 leaf 0x1F.  Windows 11 25H2 probes these to size the
    // scheduler's SMT/core topology.  The prior code returned 0 (the
    // default pass-through for leaves above the host's max), which
    // Windows interpreted as "no topology enumeration" and treated
    // the guest as single-threaded - breaking SMT-aware scheduling.
    //
    // We synthesise a single-core/single-thread topology: sub-leaf 0
    // (SMT level) returns 1 logical processor at level type SMT;
    // sub-leaves >= 1 return level type 0 (invalid) to terminate.
    //
    // FIX (audit #8): leaf 0xB/0x1F no longer fabricated; host values pass through.

    case 0x80000000u:
    case 0x80000001u:
    case 0x80000002u:
    case 0x80000003u:
    case 0x80000004u:
      //
      // Extended leaves (brand string, max extended leaf).  Pass
      // through unchanged.
      //
      break;

    default:
      //
      // Hypervisor leaves 0x40000000..0x4FFFFFFF: we own these.
      //
      if (Leaf >= CPUID_HYPERVISOR_LEAF_BASE && Leaf <= 0x4FFFFFFFu) {
        if (Leaf == CPUID_HYPERVISOR_LEAF_BASE) {
          Eax = CPUID_HYPERVISOR_LEAF_BASE + 1;   // max hypervisor leaf
          if (FeaturePcdGet (PcdSse42HvKvmCompat)) {
            //
            // KVM compatibility shim: the vendor signature is what makes
            // Linux's x86_hyper_kvm register kvm_para_available as
            // x2apic_available.  The feature word below stays zero.
            //
            Ebx = KVM_VENDOR_EBX;
            Ecx = KVM_VENDOR_ECX;
            Edx = KVM_VENDOR_EDX;
          } else {
            Ebx = HV_VENDOR_EBX;
            Ecx = HV_VENDOR_ECX;
            Edx = HV_VENDOR_EDX;
          }
        } else if (Leaf == CPUID_HYPERVISOR_LEAF_BASE + 1) {
          //
          // Feature word: honestly zero.  There is no KVM (or other PV)
          // interface in this driver - no hypercalls, no PV MSRs, no PV
          // IPI/TLB/EOI - so claiming any feature here would send a guest
          // down a paravirtualisation path that does not exist.  With
          // PcdSse42HvKvmCompat on, the vendor string above says "KVM" while
          // this word still says "no interface": Linux's kvmclock, steal
          // time, PV EOI, async PF, PV IPI/TLB and PV spinlocks are all
          // kvm_para_has_feature() gates, so none of them can activate.
          //
          Eax = 0;
          Ebx = 0;
          Ecx = 0;
          Edx = 0;
        } else {
          Eax = 0;
          Ebx = 0;
          Ecx = 0;
          Edx = 0;
        }
        break;
      }

      //
      // Standard leaves above the host's real max (Intel CPUs return
      // EAX = the highest valid leaf's EAX for out-of-range queries -
      // the SDM says this is implementation-defined; in practice the
      // guest would see stale data, not 0).  Win11 25H2 probes leaves
      // 0x14 (processor trace), 0x18 (TLB geometry), 0x1F (topology v2)
      // during boot; if the host does not implement them we must
      // answer 0 so the OS treats them as "absent" rather than seeing
      // garbage.  Without this fix the OS would think it had processor
      // trace / new topology fields the hypervisor does not provide.
      //
      // The threshold is "the host's real max leaf", which we read here
      // (it was the value of CPUID(0).EAX before we bumped it above).  We
      // capture it once and compare.
      //
      // DEFECT (S3 wake chain, M4): the tests must be done in the right
      // *space*.  Extended leaves 0x80000005..0x80000008 are NOT covered by
      // the explicit cases above (only 0x80000000..0x80000004 are), so they
      // used to fall through to here and be compared against the host's max
      // *standard* leaf - which is ~0x0D on Penryn.  0x80000008 > 0x0D, so
      // CPUID.80000008H returned ZERO, the guest measured
      // boot_cpu_data.x86_phys_bits == 0, phys_addr_valid() rejected every
      // address and *every ioremap in the kernel failed*:
      //
      //   ioremap: invalid physical address 3fff0034      (the RSDT page)
      //   ACPI Error: AE_NO_ACPI_TABLES, While loading namespace ...
      //   ACPI: PM: (supports S0)                          (no \_S3 at all)
      //
      // i.e. the guest had no ACPI namespace on this platform, which is why
      // no OS ever offered suspend-to-RAM here.  Compare extended leaves
      // against the host's max extended leaf instead, and keep the zeroing
      // for leaves the host really does not implement.
      //
      {
        STATIC UINT32  sHostMaxLeaf    = 0xFFFFFFFFu;
        STATIC UINT32  sHostMaxExtLeaf = 0xFFFFFFFFu;
        BOOLEAN        Implemented;

        if (sHostMaxLeaf == 0xFFFFFFFFu) {
          UINT32  HmEax, HmEbx, HmEcx, HmEdx;
          AsmCpuid (0, &HmEax, &HmEbx, &HmEcx, &HmEdx);
          sHostMaxLeaf = HmEax;
          AsmCpuid (0x80000000u, &HmEax, &HmEbx, &HmEcx, &HmEdx);
          sHostMaxExtLeaf = HmEax;
        }
        if (Leaf >= 0x80000000u) {
          Implemented = (BOOLEAN)(Leaf <= sHostMaxExtLeaf);
        } else {
          Implemented = (BOOLEAN)(Leaf <= sHostMaxLeaf);
        }
        if (!Implemented) {
          Eax = 0;
          Ebx = 0;
          Ecx = 0;
          Edx = 0;
        }
      }
      break;
  }

  //
  // Gate the MAXPHYADDR clamp on the leaf *after* the switch: an
  // unimplemented extended leaf has already been zeroed by the default arm,
  // and 0 stays 0 (clamping must not resurrect data).
  //
  if (Leaf == 0x80000008u) {
    Eax = CpuidClampMaxPhyaddr (Eax);
  }

  //
  // Write results back to the guest GPR state.  The trampoline will
  // restore these into the physical registers before VMRESUME.
  //
  //
  // v13 diagnostic: log leaf 1 results to see the APIC ID the guest receives.
  // Hot-path trace (CPUID leaf 1 is frequent in early Windows init), so it is
  // behind PcdSse42HvHotPathTrace (default FALSE): a COM line stalls the vCPU
  // for ~9 ms inside the exit path.
  //
  if ((Leaf == 1) && FeaturePcdGet (PcdSse42HvHotPathTrace)) {
    static UINTN  Diag = 0;
    if (Diag < 16) {
      Diag++;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CPUID.1 -> eax=0x%x ebx=0x%x (apicid=%u) ecx=0x%x\n",
              (UINT64)Eax, (UINT64)Ebx, (UINT64)((Ebx >> 24) & 0xFF), (UINT64)Ecx));
    }
  }

  gGuestCurrent->Rax = Eax;
  gGuestCurrent->Rbx = Ebx;
  gGuestCurrent->Rcx = Ecx;
  gGuestCurrent->Rdx = Edx;

  //
  // CPUID has no ModR/M, no SIB, no displacement, no immediate.  Total
  // length is 2 bytes (0F A2) unless there were legacy prefixes, in
  // which case it's 2 + prefix count.  We compute the actual length
  // here so RIP advances correctly.
  //
  // For the common case there are no prefixes, so length = 2.
  //
  //
  // FIX (audit #2): never dereference the guest RIP from host context;
  // use the architectural VM-exit instruction length (valid for CPUID).
  //
  {
    UINTN  Len = 0;
    if (EFI_ERROR (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &Len)) || Len == 0 || Len > 15) {
      Len = 2;
    }
    InsnLen = (UINT32)Len;
  }

  gGuestCurrent->OrigRip += InsnLen;
  return EFI_SUCCESS;
}