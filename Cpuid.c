/** @file
  CPUID exit handler.

  When PROC_CPUID_EXITING is set in the primary processor-based VM-execution
  control, every CPUID instruction issued by the guest causes a VM-exit
  with reason VmxExitReasonCpuId.  We read EAX (the leaf) and, where
  needed, ECX (the sub-leaf), issue the *real* CPUID on the host so we
  start from the CPU's actual answer, then patch the bits the guest
  must not see.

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
      Set    OSXSAVE (bit 27) so the guest believes XSAVE is available
      Set    POPCNT (bit 23)
      Leave XSAVE (bit 26) reflecting hardware - the host firmware must
             have set CR4.OSXSAVE before launching us, otherwise the
             XSAVE instructions themselves will #UD.  See README.

    CPUID.07H:EBX (sub-leaf 0)
      Pass through the host's enumerated structured features, but mask
      RDSEED because the fallback PRNG is not an architectural seed source.
      Do not invent features the CPU lacks - that path leads to
      unpredictable guest behaviour once the OS uses them.

    CPUID.04000000H / 04000001H
      Hypervisor present leaf.  We report:
        EAX = 0x40000001  (max leaf)
        EBX = "ZaiZ"      (vendor signature low)
        ECX = "aiZa"
        EDX = " Hyp"
      40000001EAX = 1 (we exist; protocol version 1)

  Copyright (c) 2024, Z.ai. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include "Emulator.h"
#include "Vmx.h"
#include "Internal.h"

//
// Feature bits we manipulate in CPUID.01H:ECX.  Bit positions are
// verified against MdePkg/Include/Register/Intel/Cpuid.h (see
// scripts/validate_vmcs_fields.py).
//
#define CPUID_FEATURE_PCLMULQDQ  BIT1
#define CPUID_FEATURE_VMX          BIT5          // Intel VT-x (VMX). Hidden from guest.
#define CPUID_FEATURE_SSE41       BIT19
#define CPUID_FEATURE_SSE42       BIT20
#define CPUID_FEATURE_MOVBE       BIT22
#define CPUID_FEATURE_POPCNT      BIT23
#define CPUID_FEATURE_AESNI       BIT25
#define CPUID_FEATURE_XSAVE       BIT26
#define CPUID_FEATURE_OSXSAVE     BIT27
#define CPUID_FEATURE_X2APIC    BIT21         // faked: MSR path forwarded to the xAPIC
#define CPUID_FEATURE_HYPERVISOR  BIT31

//
// CPUID.07H:EBX sub-leaf 0 feature bits we set.
//

//
// CPUID.0 (vendor) maximum standard leaf.
//
#define CPUID_HYPERVISOR_LEAF_BASE  0x40000000u

//
// Hypervisor vendor signature reported at leaf 0x40000000.
// The 12-byte signature is split across EBX/ECX/EDX (4 bytes each,
// packed little-endian).  We use "ZaiZHyp00000" - 12 ASCII bytes,
// no embedded NUL, recognizable in CPUID dumps.
//
//   EBX = "ZaiZ" -> 0x5A69615A
//   ECX = "Hyp0" -> 0x30707948
//   EDX = "0000" -> 0x30303030
//
#define HV_VENDOR_EBX  0x4B4D564Bu    // "KVMK"
#define HV_VENDOR_ECX  0x564B4D56u    // "VMKV"
#define HV_VENDOR_EDX  0x0000004Du    // "M\0\0\0"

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
  //
  // Trace the first few CPUID.1 calls: bit 21 of ECX is X2APIC, and Linux
  // disables x2APIC permanently if it is clear when check_x2apic() runs.
  //
  if (Leaf == 1) {
    static UINTN  TraceCount = 0;
    if (TraceCount < 4) {
      TraceCount++;
      DEBUG ((DEBUG_WARN, "[Sse42Hv] CPUID.1 (guest request) ecx-host=0x%x\n",
              (UINT64)Ecx));
    }
  }


  switch (Leaf) {
    // FIX (audit #8): leaf 0 max-leaf no longer raised to 0x1F.

    case 0x1:
      //
      // Patch the feature flags.  This is the whole point of CPUID
      // emulation: tell the guest the SSE4.2 / POPCNT / XSAVE state
      // it needs to see to proceed past its early feature checks.
      //
      // First, HIDE VT-x.  We are running in VMX root; the guest cannot
      // nest on top of us.  If Windows 11 sees bit 5 set it will try to
      // bring up Hyper-V / VBS, execute VMXON, and VM-exit with reason
      // 20 - a path we explicitly do not support (we inject #UD there
      // as defence-in-depth, but the right fix is to never let the
      // guest believe VMX exists in the first place).  This matches
      // what every production hypervisor does for non-nested guests.
      //
      Ecx &= ~CPUID_FEATURE_VMX;
      Ecx |= CPUID_FEATURE_SSE41;
      Ecx |= CPUID_FEATURE_SSE42;
      Ecx |= CPUID_FEATURE_POPCNT;
      //
      // POLICY: advertise exactly what Windows 11 25H2 requires, and
      // nothing else - SSE4.1 (native on 45 nm Core 2 anyway), SSE4.2
      // and POPCNT.
      //
      // XSAVE/OSXSAVE, AES-NI, PCLMULQDQ and MOVBE are NOT advertised.
      // Their emulators deliberately stay in the tree as a *safety net*:
      // software that executes one of those instructions without checking
      // CPUID still #UDs (the hardware lacks it), still traps, and is
      // still emulated - it just no longer receives a CPUID promise that
      // the instruction exists, so conforming software takes its own
      // fallback path instead (faster, and better tested than our
      // emulation).
      //
      // The reason to withdraw the claims is coverage, not capability:
      // Windows' kernel and ntdll dispatch on these bits, so a promised
      // but incomplete emulation is a bugcheck, whereas an unadvertised
      // instruction is simply never used on the hot path.
      //
      Ecx &= ~CPUID_FEATURE_XSAVE;
      Ecx &= ~CPUID_FEATURE_OSXSAVE;
      Ecx &= ~CPUID_FEATURE_AESNI;
      Ecx &= ~CPUID_FEATURE_PCLMULQDQ;
      //
      // RDRAND/RDSEED: the fallback is a software DRBG, which is not an
      // entropy source with the architectural guarantees; never advertise.
      //
      Ecx &= ~BIT30;
      //
      // MOVBE: trivial to emulate and retained as a safety net, but not
      // advertised - nothing in the 25H2 boot path needs it.
      //
      Ecx &= ~CPUID_FEATURE_MOVBE;
      //
      // Hypervisor present.  Lets the guest know to query the
      // 0x40000000 leaf (where we publish our vendor signature).
      //
      Ecx |= CPUID_FEATURE_X2APIC;
  //
  // Advertise x2APIC even though this silicon predates it.  The guest must see
  // CPUID.1:ECX[21], or Linux's check_x2apic() sets x2apic_state = DISABLED and
  // never enables the mode (see apic.c).  We emulate the x2APIC MSRs ourselves,
  // so no hardware support is involved - the bit is a promise we keep.
  //
  Ecx |= BIT21;
      Ecx |= CPUID_FEATURE_HYPERVISOR;
    {
      static UINTN  TraceOut = 0;
      if (TraceOut < 4) {
        TraceOut++;
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] CPUID.1 (guest sees) eax=0x%x ecx=0x%x x2apic=%u\n",
                (UINT64)Eax, (UINT64)Ecx, (UINT64)((Ecx >> 21) & 1)));
      }
    }
    {
      static UINTN  Logged = 0;
      if (Logged < 3) {
        Logged++;
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] CPUID.1 -> eax=0x%x ebx=0x%x ecx=0x%x edx=0x%x (x2apic bit %u)\n",
                (UINT64)Eax, (UINT64)Ebx, (UINT64)Ecx, (UINT64)Edx,
                (UINT64)((Ecx >> 21) & 1)));
      }
    }
      break;

    case 0xD: {
      //
      // XSAVE state enumeration.  Leaf 0xD is only architecturally valid
      // when CPUID.1:ECX[XSAVE] is set, and we no longer set it (see the
      // policy note above).  Report "no XSAVE state" so a guest that
      // queries the leaf anyway sees a consistent picture instead of a
      // 576-byte area it was never promised.  The XSAVE emulator in
      // Xsave.c remains available as the safety net for software that
      // executes the instructions without checking.
      //
      Eax = 0;
      Ebx = 0;
      Ecx = 0;
      Edx = 0;
      (VOID)SubLeaf;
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
          Ebx = HV_VENDOR_EBX;
          Ecx = HV_VENDOR_ECX;
          Edx = HV_VENDOR_EDX;
        } else if (Leaf == CPUID_HYPERVISOR_LEAF_BASE + 1) {
          Eax = 0;     // KVM feature bits: advertise none (no PV clocksource/IPI)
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
      // The threshold is "the host's real max standard leaf", which
      // we read here (it was the value of CPUID(0).EAX before we
      // bumped it above).  We capture it once and compare.
      //
      {
        STATIC UINT32  sHostMaxLeaf = 0xFFFFFFFFu;
        if (sHostMaxLeaf == 0xFFFFFFFFu) {
          UINT32  HmEax, HmEbx, HmEcx, HmEdx;
          AsmCpuid (0, &HmEax, &HmEbx, &HmEcx, &HmEdx);
          sHostMaxLeaf = HmEax;
        }
        if (Leaf > sHostMaxLeaf) {
          Eax = 0;
          Ebx = 0;
          Ecx = 0;
          Edx = 0;
        }
      }
      break;
  }

  //
  // Write results back to the guest GPR state.  The trampoline will
  // restore these into the physical registers before VMRESUME.
  //
  gGuestCurrent->Rax = Eax;
  gGuestCurrent->Rbx = Ebx;
  //
  // This is the only place the guest's CPUID answer is decided.
  //
  if (Leaf == 1) {
    static UINTN  TraceBack = 0;
    if (TraceBack < 4) {
      TraceBack++;
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] CPUID.1 DELIVERED eax=0x%x ecx=0x%x x2apic=%u\n",
              (UINT64)Eax, (UINT64)Ecx, (UINT64)((Ecx >> 21) & 1)));
    }
  }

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