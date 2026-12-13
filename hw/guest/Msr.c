/** @file
  MSR (Model-Specific Register) VM-exit handler.

  The host's MSR bitmap is initialised by VmxSetupMsrBitmap() in Vmx.c
  so that:

    - MSRs that EXIST on the Wolfdale Core 2 host (EFER, STAR, LSTAR,
      CSTAR, FMASK, FS_BASE, GS_BASE, KERNEL_GS_BASE, SYSENTER_*,
      APIC_BASE, TSC, MISC_ENABLE, MTRR_*, PERF_*, MCG_*, FEATURE_CONTROL,
      BIOS_SIGN_ID, BIOS_UPDT_TRIG, ...) are pass-through: a guest
      RDMSR / WRMSR executes the real instruction on the host and never
      exits.  This covers the bulk of Windows's early-boot MSR traffic
      with zero hypervisor overhead.

    - MSRs that DO NOT EXIST on the Wolfdale host but that Windows 11
      25H2 probes during boot (IA32_SPEC_CTRL, IA32_PRED_CMD,
      IA32_ARCH_CAPABILITIES, IA32_FLUSH_CMD, IA32_CORE_CAPABILITIES,
      IA32_TSX_CTRL, IA32_UMWAIT_CONTROL, IA32_XSS, IA32_XFD, ...) trap
      to VMX root and reach HandleMsrRead / HandleMsrWrite here.  We
      emulate them conservatively so that the guest sees a CPU with no
      Spectre / TSX / WAITPKG / AMX features - which is the honest truth
      for a 2008 Core 2.

  Without this handler the guest's first RDMSR would hit the dispatcher's
  default case and the guest would loop forever (the dispatcher resumes
  without advancing RIP, so the same RDMSR re-executes and re-exits).
  That is the single biggest boot blocker on a Core 2.

  SDM references
  --------------
    -27.6.5  MSR access-control bitmap
    -35.1   MSR ranges 0x00000000..0x00001FFF and 0xC0000000..0xC0001FFF
    -25.8   VM-exit reason 31 (RDMSR) / 32 (WRMSR)
    Vol 4   per-MSR definitions

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/SynchronizationLib.h>
#include <Register/Intel/Msr.h>
#include "Internal.h"
#include "Vmx.h"

//
// H2/V29: the guest-indexed MSR pass-through instructions.  These live in
// VmxExitAsm.S, not in BaseLib, because VmxHostGpHandler (root IDT vector 13)
// recovers a #GP ONLY when the faulting RIP is inside one of these two exact
// instruction ranges.  A bare AsmReadMsr64/AsmWriteMsr64 here would fault at a
// call-site-dependent address the handler cannot recognise, and any other root
// #GP now halts instead of skipping two bytes.  Do not "simplify" these back to
// the BaseLib intrinsics.
//
extern UINT64  EFIAPI VmxMsrPassThroughRead (UINT32 Msr, UINT32 CpuIndex);
extern VOID    EFIAPI VmxMsrPassThroughWrite (UINT32 Msr, UINT64 Value, UINT32 CpuIndex);

//
// V31 (C-3): set by VmxHostGpHandler (VmxExitAsm.S) when the pass-through WRMSR
// itself faulted, i.e. when this CPU rejected an MSR the pre-validation list
// believed present.  Per CPU, consumed immediately by HandleMsrWrite.
//
UINT8  mMsrWriteGpFault[SSE42HV_MAX_VCPU];

//
// v48 (audit M-05): same idea for a pass-through RDMSR that #GPs in root.  The
// old recovery zeroed EDX:EAX and resumed, so a guest feature probe concluded
// that an absent MSR existed and read 0.  Silicon raises #GP; record the fault
// per CPU and let HandleMsrRead deliver #GP(0) with RIP unadvanced instead.
// The handler gets the CPU index in R10 (the wrapper saves the second EFIAPI
// argument there before RDMSR clobbers EDX).
//
UINT8  mMsrReadGpFault[SSE42HV_MAX_VCPU];

//
// E2: ICR/IPI accounting.  The serial log must not become the guest's
// bottleneck: fixed/NMI IPIs are counted only, INIT/SIPI get a few detailed
// lines, and one summary line is emitted every SSE42HV_IPI_SUMMARY ICR writes.
//
// The counters are shared by every CPU: each one's WRMSR exit runs this code,
// so a plain read-modify-write loses increments and skews the periodic summary
// (the per-AP state machine next to them already uses Interlocked* and is
// correct).  Every increment below is therefore an InterlockedIncrement - the
// returned value is the ticket the throttling decisions use, which also means
// two CPUs cannot both decide they are "the first four".
//
#define SSE42HV_IPI_DETAILS   8
#define SSE42HV_IPI_SUMMARY   512

STATIC UINT32  mIpiTotal;
STATIC UINT32  mIpiFixed;
STATIC UINT32  mIpiNmi;
STATIC UINT32  mIpiInit;
STATIC UINT32  mIpiSipi;
STATIC UINT32  mIpiOther;
STATIC UINT32  mIpiKicks;
#include "VmxExit.h"
#include "Msr.h"
#include "Apic.h"

//
// Three MSRs that the MdePkg on this EDK II checkout does not define
// but that the kernel reads on Wolfdale.  Define them numerically.
//
//   IA32_CR_PAT (0x277)   - Page Attribute Table.  Exists on every
//                           Intel 64 CPU since Pentium III; the kernel
//                           programs it during early paging setup.
//   IA32_EBC     (0x2E0)   - Event-Based Sampling calibration.  Benign
//                           on Wolfdale.
//   IA32_MCG_CTRL (0x17B)  - Machine-Check Global Control.  The kernel
//                           writes it to disable machine-check
//                           exceptions during early boot before it
//                           has set up the MCE handler.
//
#ifndef MSR_IA32_CR_PAT
#define MSR_IA32_CR_PAT       0x00000277
#endif
#ifndef MSR_IA32_EBC
#define MSR_IA32_EBC          0x000002E0
#endif
#ifndef MSR_IA32_MCG_CTRL
#define MSR_IA32_MCG_CTRL     0x0000017B
#endif

//
// MSRs that Windows 11 25H2 probes during boot but that DO NOT EXIST on
// a Wolfdale Core 2 (any pre-Nehalem / pre-2018 part).  The host's
// RDMSR / WRMSR would #GP on each of these, so the host CPU cannot
// pass them through - we MUST intercept and synthesise the answer.
//
// The values chosen below are the conservative "feature not present"
// answers that Windows accepts and continues booting with mitigations
// disabled.  This matches what the kernel would see on a 2008-era
// Intel part that predates the Spectre/Meltdown/MDS/L1TF/TSX/WAITPKG
// mitigations.
//
// The MdePkg on this EDK II checkout predates the Spectre era, so the
// corresponding #defines do not exist in <Register/Intel/Msr.h>; we
// define the addresses numerically here.  The values are the canonical
// Intel-SDM addresses (Vol. 4, "MSR Table").
//
//   0x0000004E  (reserved on Intel; some kernels probe it) - see below
//   0x000000CF  IA32_CORE_CAPABILITIES   (Whiskey Lake / Goldmont Plus+).
//                                          v56 (audit H-11): this list used to
//                                          say 0x4E; the SDM address is 0xCF
//                                          (0xCE is IA32_PLATFORM_INFO), which
//                                          the #define below already used.
//   0x000000CD  IA32_FSB_FREQ             (Core 2 - PRESENT, see below)
//   0x000000CE  IA32_PLATFORM_INFO        (Core 2 / Yonah - PRESENT, see
//                                          below; also the post-Nehalem
//                                          max-non-turbo-ratio MSR)
//   0x00000122  IA32_TURBO_RATIO_LIMIT    (Nehalem+)
//   0x000001A4  IA32_BNDCFGS              (MPX; Broadwell+)
//   0x000001AD  IA32_TURBO_RATIO_LIMIT2   (Skylake+)
//   0x000001AE  IA32_TURBO_RATIO_LIMIT3   (Skylake+)
//   0x00000345  IA32_PERF_LIMIT_REASONS   (Sandy Bridge+)
//   0x00000480  IA32_VMX_BASIC *          - exists on Wolfdale, but
//                                          the kernel reads it; it
//                                          passes through via the
//                                          bitmap and never reaches
//                                          us.  Listed here only for
//                                          documentation.
//   0x000004E0  IA32_TME_ACTIVATE         (Ice Lake+)
//   0x000004E1  IA32_TME_EXCLUDE_MASK     (Ice Lake+)
//   0x00000C80  IA32_VIRT_SPEC_CTL        (AMD; alias used by some
//                                          kernels for SPEC_CTRL on
//                                          non-Intel)
//   0x000000D0  IA32_PSFD                 (Zen3+; cross-vendor probe)
//   0x00000DC0  IA32_LBR_DEPTH            (Architectural LBR; Ice Lake+)
//   0x0000150E  IA32_ARCH_LBR_CTL         (Architectural LBR; Ice Lake+)
//   0x0000151E  MSR_LASTBRANCH_FROM_IP    (depends on host LBR support;
//                                          the kernel always reads up to
//                                          ~32 of these on context switch)
//
// We handle a focused subset here: the Spectre / TSX / WAITPKG / AMX
// mitigations, plus a few platform-info MSRs that the kernel probes
// unconditionally.  Anything else unhandled still exits (the bitmap
// covers it) and falls through to the default "return 0 / discard
// write" path, which is the safest single answer.
//
//   Spectre / Meltdown / MDS / L1TF
#define MSR_IA32_SPEC_CTRL                0x00000048   // SDM Vol 4; was 0x4E (CORE_CAPABILITIES)
#define MSR_IA32_PRED_CMD                 0x00000049
#define MSR_IA32_ARCH_CAPABILITIES        0x0000010A
#define MSR_IA32_FLUSH_CMD                0x0000010B
#define MSR_IA32_MCU_OPT_CTRL             0x00000123   // a.k.a. IA32_TSX_CTRL
#define MSR_IA32_CORE_CAPABILITIES        0x000000CF   // SDM: 0xCF (0xCE is IA32_PLATFORM_INFO)
//
// Virtual-platform MSRs for the x2APIC-only mode (see Apic.c
// ApicLockX2ApicPlatform).  IA32_XAPIC_DISABLE_STATUS reports
// LEGACY_XAPIC_DISABLED[0] while the platform lock is in force, and
// IA32_ARCH_CAPABILITIES reports ARCH_CAP_XAPIC_DISABLE[21] - which is the
// architectural contract Linux's x2apic_hw_locked() looks for before it
// decides it cannot turn x2APIC back off.
//
#define MSR_IA32_XAPIC_DISABLE_STATUS     0x000000BD
#define ARCH_CAP_XAPIC_DISABLE            BIT21
#define LEGACY_XAPIC_DISABLED             BIT0
//
//   WAITPKG (UMONITOR/UMWAIT/TPAUSE) - advertised only if we set the
//   WAITPKG bit in CPUID; we do NOT advertise it, but Windows 11 still
//   probes the MSR in case the underlying CPU exposes it via firmware.
#define MSR_IA32_UMWAIT_CONTROL           0x000000E1
//
//   AMX (Advanced Matrix Extensions) - XFD (eXtended Feature Disable).
//   Same reasoning: not advertised in CPUID, but the kernel reads XFD
//   during context-switch setup.  Return 0 / accept writes.
#define MSR_IA32_XFD                      0x00001C4
#define MSR_IA32_XFD_ERR                  0x00001C5
//
//   Architectural LBR - Ice Lake+.  Not on Wolfdale; emulate as absent.
#define MSR_IA32_LBR_DEPTH                0x0000DC0
#define MSR_IA32_ARCH_LBR_CTL             0x0000150E
//
//   TSX CPUID-clear / RTM_DISABLE.  TSX does not exist on Wolfdale, so
//   writes are accepted and reads return 0.
#define MSR_IA32_TSX_CTRL                 MSR_IA32_MCU_OPT_CTRL
//
//   Per-core PMU config / LBR stack - Windows 11 reads the last-branch
//   record MSRs unconditionally when it initialises the kernel debugger
//   support, even if KD is not active.  We allow reads (return 0) and
//   accept writes (discard).  Address range 0x680..0x6FF is the
//   LBR_FROM_IP / LBR_TO_IP / LBR_INFO_TOS pair set, 32 entries each.
#define MSR_LASTBRANCH_FROM_IP_BASE       0x00000680
#define MSR_LASTBRANCH_TO_IP_BASE         0x000006C0
#define MSR_LASTBRANCH_INFO_BASE          0x000006E0
#define MSR_LASTBRANCH_TOS                0x000001C9
#define MSR_LASTBRANCH_SELECT             0x00001C8
//
//   SWAPGS / kernel-GS MSRs.  0xC0000102 is IA32_KERNEL_GS_BASE: the guest's
//   SWAPGS executes against the real MSR (VMX does not virtualise it), so this
//   MSR is INTERCEPTED and handled, not passed through.  Writes update the real
//   MSR (plus the shadow) and reads return the live value, because a cached
//   copy cannot see a SWAPGS.  0xC0000103 is IA32_TSC_AUX, a different MSR; it
//   is not enabled/advertised here (RDTSCP is hidden), so it stays trapped and
//   answers 0.
//
//   IA32_TME_ACTIVATE / IA32_TME_EXCLUDE_MASK (Ice Lake+ multi-key
//   total memory encryption).  Not on Wolfdale.
#ifndef MSR_IA32_TME_ACTIVATE
#define MSR_IA32_TME_ACTIVATE             0x00000982
#endif
#ifndef MSR_IA32_TME_EXCLUDE_MASK
#define MSR_IA32_TME_EXCLUDE_MASK         0x00000983
#endif
#ifndef MSR_IA32_TME_EXCLUDE_BASE
#define MSR_IA32_TME_EXCLUDE_BASE         0x00000984
#endif
//
//   IA32_BNDCFGS / IA32_BNDCFGS_HI (MPX).  Not on Wolfdale.
#ifndef MSR_IA32_BNDCFGS
#define MSR_IA32_BNDCFGS                  0x00000D90
#endif
#ifndef MSR_IA32_BNDCFGS_HI
#define MSR_IA32_BNDCFGS_HI               0x00000DC1
#endif
//
//   IA32_PERF_LIMIT_REASONS - Sandy Bridge+.  Kernel reads it on boot
//   to log turbo-throttling state.  Not on Wolfdale.
#define MSR_IA32_PERF_LIMIT_REASONS       0x0000064F
//
//   IA32_PLATFORM_INFO (0xCE) - an architectural Core 2 MSR, not a
//   Sandy Bridge invention: Yonah/Core/Core 2 expose the maximum
//   non-turbo ratio in bits 15:8 (and the processor's own FSB strap
//   information).  Windows 11 reads it to calibrate the base/bus ratio
//   it uses for TSC timekeeping, so answering 0 makes it believe the
//   part has no P-states and it disables dynamic frequency control
//   (docs/PRODUCTION_AUDIT.md).  It is PASS-THROUGH in
//   mWolfdalePassthroughMsrs[] below - the hardware answer is the only
//   correct one.
#define MSR_IA32_PLATFORM_INFO            0x000000CE
//
//   IA32_FSB_FREQ (0xCD) - the Core 2 companion of PLATFORM_INFO: bits
//   2:0 strap the front-side-bus frequency (0=266 MHz, 1=333 MHz,
//   2=400 MHz, 3=166 MHz, ... per the SDM's Core 2 table).  Also
//   PASS-THROUGH: it exists on Wolfdale and the guest's answer must be
//   the real strap.
#define MSR_CORE2_FSB_FREQ                0x000000CD
//
//   IA32_TURBO_RATIO_LIMIT (0x1AD) - Nehalem+.  Wolfdale has no turbo.
//   STAYS TRAPPED (not pass-through): a bare RDMSR of it in VMX root
//   would #GP on this CPU.  HandleMsrRead's "not in the emulated table"
//   fallback answers 0, which is the correct "no turbo" answer.
#define MSR_IA32_TURBO_RATIO_LIMIT        0x000001AD
//
//   IA32_UCODE_REV alias for clarity.
//
//   IA32_SMBASE - only on legacy / non-Intel-64.  Trapped-but-zero.
//
//   IA32_SGXLEPUBKEYHASH0..3 - SGX launch-enclave hashes; Ice Lake+.
#ifndef MSR_IA32_SGXLEPUBKEYHASH0
#define MSR_IA32_SGXLEPUBKEYHASH0         0x0000008C
#endif
//
//   IA32_DEBUGCTL - exists on Wolfdale, but the kernel writes a
//   non-zero value to enable LBR / BTF.  Because the kernel's write
//   request goes through the bitmap and is pass-through, it never
//   reaches us.  Listed here for documentation.
//   (Defined as MSR_IA32_DEBUGCTL by MdePkg; do not redefine here.)
//
//   Cross-vendor alias: AMD's VIRT_SPEC_CTL at 0xC001011F.  Windows 11
//   probes this regardless of vendor; we treat it as absent.
#define MSR_AMD_VIRT_SPEC_CTL             0xC001011F

//
// ===========================================================================
//  Bitmap helpers
// ===========================================================================
//
// The MSR bitmap is a single 4 KiB page, laid out (Intel SDM -27.6.5):
//
//   [   0 .. 1023 ]  read bitmap  for low  MSRs (0x00000000..0x00001FFF)
//   [1024 .. 2047 ]  read bitmap  for high MSRs (0xC0000000..0xC0001FFF)
//   [2048 .. 3071 ]  write bitmap for low  MSRs
//   [3072 .. 4095 ]  write bitmap for high MSRs
//
// For MSR address M, the bit is:
//   bit index = M & 0x1FFF
//   which 1-KiB sub-table = (M < 0xC0000000) ? low : high  (for reads)
//                                                   + 2   (for writes)
//
// Bit value: 1 = trap (exit on access), 0 = pass-through (no exit).
// Vmx.c's VmxSetupMsrBitmap() initialises everything to 0xFF (trap all).
// We then walk the per-MSR lists below and CLEAR bits for MSRs that
// exist on the Wolfdale host so they pass through.

//
// Read the bit for MSR address M in the bitmap.
//
STATIC
BOOLEAN
MsrBitmapReadBit (
  IN CONST UINT8  *Bitmap,
  IN UINT32       Msr
  )
{
  UINTN  BitIndex;
  UINTN  ByteIndex;
  UINTN  ByteOffset;

  BitIndex = Msr & 0x1FFF;
  if (Msr < 0xC0000000u) {
    ByteOffset = 0;
  } else {
    ByteOffset = 1024;
  }
  ByteIndex = BitIndex >> 3;
  return (Bitmap[ByteOffset + ByteIndex] & (1u << (BitIndex & 7))) != 0;
}

//
// The write-path counterpart of MsrBitmapReadBit: returns TRUE when a WRMSR
// to Msr traps (the WRITE half, byte offset 2048/3072).  HandleMsrWrite must
// use this and not MsrBitmapReadBit: the two halves are programmed
// identically today, but they are independent architectural tables, and a
// future MSR that passes reads through while trapping writes would otherwise
// be propagated to the host MSR by the write handler.
//
BOOLEAN
MsrBitmapTrapsOnWrite (
  IN CONST UINT8  *Bitmap,
  IN UINT32        Msr
  )
{
  UINTN  BitIndex;
  UINTN  ByteIndex;
  UINTN  ByteOffset;

  BitIndex = Msr & 0x1FFF;
  if (Msr < 0xC0000000u) {
    ByteOffset = 2048;
  } else {
    ByteOffset = 3072;
  }
  ByteIndex = BitIndex >> 3;
  return (Bitmap[ByteOffset + ByteIndex] & (1u << (BitIndex & 7))) != 0;
}

//
// Set the bit for MSR address M (isTrap == TRUE) or clear it (FALSE).
// The bitmap is allocated by Vmx.c and is 4 KiB aligned / 4 KiB sized.
//
STATIC
VOID
MsrBitmapWriteBit (
  IN OUT UINT8  *Bitmap,
  IN UINT32     Msr,
  IN BOOLEAN    IsTrap
  )
{
  UINTN  BitIndex;
  UINTN  ByteIndex;
  UINTN  ByteOffset;

  BitIndex = Msr & 0x1FFF;
  if (Msr < 0xC0000000u) {
    ByteOffset = 0;
  } else {
    ByteOffset = 1024;
  }
  ByteIndex = BitIndex >> 3;
  if (IsTrap) {
    Bitmap[ByteOffset + ByteIndex] |= (UINT8)(1u << (BitIndex & 7));
  } else {
    Bitmap[ByteOffset + ByteIndex] &= (UINT8)~(1u << (BitIndex & 7));
  }
}

//
// Same for the WRITE half of the bitmap (ByteOffset += 2048).
//
STATIC
VOID
MsrBitmapWriteBitWrite (
  IN OUT UINT8  *Bitmap,
  IN UINT32    Msr,
  IN BOOLEAN   IsTrap
  )
{
  UINTN  BitIndex;
  UINTN  ByteIndex;
  UINTN  ByteOffset;

  BitIndex = Msr & 0x1FFF;
  if (Msr < 0xC0000000u) {
    ByteOffset = 2048;
  } else {
    ByteOffset = 3072;
  }
  ByteIndex = BitIndex >> 3;
  if (IsTrap) {
    Bitmap[ByteOffset + ByteIndex] |= (UINT8)(1u << (BitIndex & 7));
  } else {
    Bitmap[ByteOffset + ByteIndex] &= (UINT8)~(1u << (BitIndex & 7));
  }
}

//
// ===========================================================================
//  MSR whitelist - MSRs that EXIST on Wolfdale and should pass through.
// ===========================================================================
//
// Wolfdale (Penryn-45nm, E8x00) is an Intel Core microarchitecture part
// with Intel 64 and VT-x but no EPT / VPID / SSE4.2 / AES-NI / RDRAND.
// The MSRs below all exist on Wolfdale and are safe to expose directly
// to the guest: every value Windows 11 reads from them is the genuine
// hardware answer, and every value Windows writes is a legitimate
// hardware write (no need to gate on host safety, because VMX root has
// already disarmed anything sensitive by owning CR4, CR0 and the pin /
// proc controls).
//
// We list them explicitly so a future maintainer can audit what the
// guest is allowed to see.  Range names follow the Intel SDM Vol. 4.
//
STATIC CONST UINT32  mWolfdalePassthroughMsrs[] = {
  //
  //  Batch D (v0.25.10): the syscall / segment / control MSRs that
  //  previously appeared here (EFER, STAR, LSTAR, CSTAR, FMASK,
  //  SYSENTER_CS/ESP/EIP, FS_BASE, GS_BASE, KERNEL_GS_BASE, TSC,
  //  TSC_ADJUST, DEBUGCTL) have been REMOVED from the pass-through
  //  list and moved to mInterceptMsrs[] below.  A guest WRMSR to any
  //  of those used to mutate the host's MSR directly, corrupting the
  //  host's syscall entry point / segment bases on the next VM-exit.
  //  They now trap and route through per-CPU guest shadows in
  //  VMX_CPU_CONTEXT (GuestEfer, GuestLstar, ...).
  //
  //  Likewise XSS (0xDA0), BIOS_UPDT_TRIG (0x79), FEATURE_CONTROL
  //  (0x3A), and MCG_STATUS/MCG_CTRL are intercepted - see D5/D6/D7/D9.
  //
  //  APIC base - the kernel reads this to find the local APIC.  It is NOT
  //  pass-through any more: bit 10 (x2APIC enable) does not exist on Penryn
  //  and would #GP on write, and the hypervisor needs to see the bit to drive
  //  x2APIC forwarding (see Apic.c).  It is now in mInterceptMsrs with a
  //  software shadow.
  //

  //
  //  BIOS_SIGN_ID (microcode revision, read-only) stays pass-through.
  //  BIOS_UPDT_TRIG (0x79) was REMOVED - see mInterceptMsrs (D8).
  //
  MSR_IA32_BIOS_SIGN_ID,          // 0x0000008B

  //
  //  V38A: IA32_MISC_ENABLE (0x1A0) is NO LONGER pass-through.
  //
  //  A guest WRMSR to it changes a host-global MSR (FAST_STRING, the monitor
  //  FSM enable, ...) that has no VMCS host-state field, so the guest's value
  //  survived every VM exit and applied to the host's own string instructions.
  //  It is now intercepted with a per-CPU shadow (see mInterceptMsrs).
  //

  //
  //  Core 2 platform identification.  BOTH of these exist on Wolfdale and
  //  are read by Windows during TSC / P-state calibration; answering 0 made
  //  it disable dynamic frequency control.  V23-1: they are REAL hardware
  //  MSRs, so they belong in this pass-through list - the v20 audit
  //  correctly removed them from the emulated table but never added them
  //  here, so the bitmap kept trapping them and the "not in the emulated
  //  table -> 0" fallback answered 0.  IA32_TURBO_RATIO_LIMIT (0x1AD) and
  //  IA32_PERF_LIMIT_REASONS (0x64F) are NOT here: they are Nehalem+ /
  //  Sandy Bridge+, and a bare RDMSR of either in VMX root #GPs on Wolfdale
  //  (the H2 handler recovers, but the guest would be told 0 anyway).
  //
  MSR_CORE2_FSB_FREQ,             // 0x000000CD  IA32_FSB_FREQ
  MSR_IA32_PLATFORM_INFO,         // 0x000000CE  IA32_PLATFORM_INFO

  //
  //  MTRR - the kernel programs memory-type/range registers during early
  //  paging setup.  With no EPT, guest physical memory is the machine's
  //  physical memory, so the ACTUAL MTRRs must be the guest's: virtualizing
  //  them would tell the guest its pages have memory types the hardware does
  //  not use, and a trap-and-shadow MTRR has to intercept every WRMSR plus the
  //  MTTR-capability/MSR reads Windows uses to size the ranges.
  //
  //  THREAT MODEL, STATED HONESTLY: these writes reach the host's MTRRs.
  //  A guest WRMSR to an MTRR therefore changes the memory type the HOST's
  //  page tables get for that physical range.  That is a host-integrity
  //  exposure, not a performance hint: a range the host maps WB can be made UC
  //  (slow, coherent) or a WC/UC- range can be made WB (wrong for device
  //  memory).  It is ACCEPTED for now because trapping MTRRs on this CPU class
  //  requires emulating the whole MTRR surface (and the guest's MTRR values are
  //  what the hardware must use anyway - there is no EPT to give the guest its
  //  own memory types).  The guest DOES NOT "cannot affect" the host here: it
  //  can, within the MTRR register set.  What the hypervisor does guarantee is
  //  that it never writes MTRRs itself and that every other MSR below that has
  //  a host-state field or a host use is intercepted.
  //
  //  Wolfdale has eight variable MTRRs (0x200..0x20F), MTRRCAP (0xFE),
  //  three fixed-range MSRs (0x250/0x258/0x259), and eight 4-KiB-range
  //  fixed MSRs (0x268..0x26F), plus MTRR_DEF_TYPE (0x2FF).
  //
  0x000000FE,                      // IA32_MTRRCAP (read-only; HW rejects writes)
  0x00000200, 0x00000201,          // IA32_MTRR_PHYSBASE0 / PHYSMASK0
  0x00000202, 0x00000203,
  0x00000204, 0x00000205,
  0x00000206, 0x00000207,
  0x00000208, 0x00000209,
  0x0000020A, 0x0000020B,
  0x0000020C, 0x0000020D,
  0x0000020E, 0x0000020F,
  0x00000250,                      // IA32_MTRR_FIX64K_00000
  0x00000258, 0x00000259,          // IA32_MTRR_FIX16K_80000/A0000
  0x00000268, 0x00000269, 0x0000026A, 0x0000026B,
  0x0000026C, 0x0000026D, 0x0000026E, 0x0000026F,
  MSR_IA32_MTRR_DEF_TYPE,          // 0x000002FF
  MSR_IA32_EBC,                   // 0x000002E0  (event-based sampling;
                                  //              benign on Wolfdale)

  //
  //  V38A: IA32_CR_PAT (0x277) is NO LONGER pass-through.  A guest WRMSR to
  //  PAT changed the host's page-attribute table; the host's own page tables
  //  resolve PTE PAT indices through the live MSR, and this CPU class has no
  //  "load IA32_PAT on VM exit" control, so nothing restored it.  It is now
  //  intercepted with a per-CPU shadow (mInterceptMsrs).
  //

  //
  //  MCG_CAP / MCG_STATUS / MCG_CTRL are intercepted (v33/P2.4) so the three
  //  machine-check globals are consistent: all shadowed, MCG_CAP reads 0 banks.
  //  See mInterceptMsrs.
  //

  //
  //  PERF_STATUS / PERF_CTL are the Core 2 P-state status/control pair; the
  //  guest's writes are the platform's real requests and there is no VMCS
  //  host-state field for them.  V38A leaves them pass-through so Windows'
  //  P-state calibration keeps seeing real hardware (answering 0 made it
  //  disable dynamic frequency control, see the v23 note above); the
  //  host-integrity consequence is the same class as MTRR and is documented
  //  there.  PERF_GLOBAL_CTRL (0x38F) IS intercepted - see below - because it
  //  gates the architectural PMU counters the host can be using.
  //
  MSR_IA32_PERF_STATUS,            // 0x00000198
  MSR_IA32_PERF_CTL,               // 0x00000199   (perf control / status pair)

  //
  //  VMX capability MSRs (0x00000480..0x0000048A).  These exist on
  //  any VT-x host (including Wolfdale) and the kernel reads them to
  //  size the VMXON region / VMCS.  Windows 11 reads them only when
  //  Hyper-V is being initialised, which we disable via policy -
  //  but pass-through is harmless if the kernel reads them anyway.
  //
  //  V38A/M-6: the TRUE_* capability MSRs (0x48D..0x490) are NOT listed here.
  //  They exist only when IA32_VMX_BASIC[55] is set, and this list is walked
  //  BEFORE that fact is known.  MsrBitmapSetup clears their bitmap bits only
  //  when the fact is true, and MsrIsPlausiblyPresent consults the same cached
  //  bit, so pass-through, the #GP-recovery pre-validation and the diagnostics
  //  all agree instead of contradicting each other.
  //
  MSR_IA32_VMX_BASIC,             // 0x00000480
  MSR_IA32_VMX_PINBASED_CTLS,     // 0x00000481
  MSR_IA32_VMX_PROCBASED_CTLS,    // 0x00000482
  MSR_IA32_VMX_EXIT_CTLS,         // 0x00000483
  MSR_IA32_VMX_ENTRY_CTLS,        // 0x00000484
  MSR_IA32_VMX_PROCBASED_CTLS2,   // 0x0000048B
  MSR_IA32_VMX_MISC,              // 0x00000485
  MSR_IA32_VMX_CR0_FIXED0,        // 0x00000486
  MSR_IA32_VMX_CR0_FIXED1,         // 0x00000487
  MSR_IA32_VMX_CR4_FIXED0,        // 0x00000488
  MSR_IA32_VMX_CR4_FIXED1,         // 0x00000489
  MSR_IA32_VMX_VMCS_ENUM,         // 0x0000048A
  MSR_IA32_VMX_EPT_VPID_CAP,      // 0x0000048C  (returns 0 - no EPT -
                                  //              but the MSR exists)
};

//
// ===========================================================================
//  Batch D (v0.25.10): intercept-and-validate MSR list.
//
//  These MSRs MUST trap (bitmap bit SET) so a guest RDMSR/WRMSR never
//  executes natively against the host MSR.  HandleMsrRead/Write route
//  them through per-CPU guest shadows in VMX_CPU_CONTEXT, so the
//  guest's view is independent of the host's MSR state.
//
//  For each MSR, the Read handler returns the guest's architectural value and
//  the Write handler updates the shadow.  MSRs with a VMCS guest-state field
//  (EFER, FS_BASE, GS_BASE, SYSENTER_*) also write that field so the next
//  VM-entry loads the guest's value.  The MSRs with no VMCS field are handled
//  differently depending on whether the hardware keeps architectural state:
//
//    * STAR / LSTAR / FMASK are written through to the real MSR (SYSCALL /
//      SYSRET execute against it) and also kept in the shadow; no
//      architectural event changes them behind the driver's back, so the
//      shadow is the read source.
//    * KERNEL_GS_BASE is written through to the real MSR AND read back live:
//      SWAPGS exchanges it with the GS base without any VM exit, so a cached
//      copy is stale the moment the guest executes its first SWAPGS.
//    * CSTAR / TSC_ADJUST / DEBUGCTL / XSS exist only in the shadow: nothing
//      architectural can change them behind the driver's back.
//
//  The VMCS MSR-load lists carry IA32_EFER only (see VmxSetupVmcsControls);
//  they do NOT restore these MSRs, which is why the write-through is required.
//
//  Read-only intercepted MSRs are modelled (v48 audit M-05) instead of
//  silently swallowing every write: MCG_CAP raises #GP(0) always,
//  FEATURE_CONTROL raises #GP(0) once its real lock bit is set (which is what
//  the guest reads), and BIOS_UPDT_TRIG is deliberately swallowed so a guest
//  can never trigger a microcode update.  The TSC/TSC_ADJUST writes are
//  honoured through the VMX TSC offset (v33), not propagated to the host TSC.
// ===========================================================================
//
typedef struct {
  UINT32       Msr;
  CONST CHAR8  *Name;
  BOOLEAN      ReadOnly;          ///< TRUE: guest writes are intercepted here
  //
  // v48 (audit M-05): "read-only" is not one behaviour.  Real silicon #GPs a
  // write to MCG_CAP unconditionally, #GPs FEATURE_CONTROL only once its lock
  // bit is set, and BIOS_UPDT_TRIG is write-only (a guest write must be
  // swallowed rather than forwarded to microcode).  Model all three instead of
  // silently discarding every write.
  //
  BOOLEAN      FaultOnWrite;      ///< #GP(0) always
  BOOLEAN      FaultIfLocked;     ///< #GP(0) when IA32_FEATURE_CONTROL.LOCK=1
} INTERCEPT_MSR;

STATIC CONST INTERCEPT_MSR  mInterceptMsrs[] = {
  { MSR_IA32_EFER,              "EFER",              FALSE },
  { MSR_IA32_STAR,              "STAR",              FALSE },
  { MSR_IA32_LSTAR,             "LSTAR",             FALSE },
  { MSR_IA32_CSTAR,             "CSTAR",             FALSE },
  { MSR_IA32_FMASK,             "FMASK",             FALSE },
  { MSR_IA32_SYSENTER_CS,       "SYSENTER_CS",       FALSE },
  { MSR_IA32_SYSENTER_ESP,      "SYSENTER_ESP",      FALSE },
  { MSR_IA32_SYSENTER_EIP,      "SYSENTER_EIP",      FALSE },
  { MSR_IA32_FS_BASE,           "FS_BASE",           FALSE },
  { MSR_IA32_GS_BASE,           "GS_BASE",           FALSE },
  { MSR_IA32_KERNEL_GS_BASE,    "KERNEL_GS_BASE",    FALSE },
  { 0x00000010,                 "TSC",               FALSE },  // IA32_TSC
  { 0x0000003B,                 "TSC_ADJUST",        FALSE },
  { MSR_IA32_DEBUGCTL,          "DEBUGCTL",          FALSE },
  { MSR_IA32_XSS,               "XSS",               FALSE },  // V6: returns shadow (0)
  { MSR_IA32_BIOS_UPDT_TRIG,    "BIOS_UPDT_TRIG",    TRUE,  FALSE, FALSE }, // D8: swallow guest ucode loads
  { MSR_IA32_FEATURE_CONTROL,   "FEATURE_CONTROL",   TRUE,  FALSE, TRUE  }, // D7: locked -> #GP(0)
  //
  // v33 (P2.4): the machine-check globals are now consistently SHADOWED.  The
  // trio used to be split: MCG_CAP passed through to the host while
  // MCG_STATUS/MCG_CTRL returned the host's values and discarded writes, so a
  // guest that saw real MCA banks (MCG_CAP != 0) would write MCG_CTRL and read
  // the old value back - an inconsistency real silicon cannot produce.  A
  // virtual CPU that does not deliver #MC into the guest has no business
  // advertising MCA banks anyway, so all three are shadowed and MCG_CAP reads 0
  // ("present, zero banks"), which is what the Bochs rigs already reported (the
  // MSR does not exist there and the pass-through #GP wrapper returned 0).
  //
  { MSR_IA32_MCG_CAP,           "MCG_CAP",           TRUE,  TRUE,  FALSE }, // read-only: 0 banks
  { MSR_IA32_MCG_STATUS,        "MCG_STATUS",        FALSE }, // software-writable shadow
  { MSR_IA32_MCG_CTRL,          "MCG_CTRL",          FALSE }, // writable shadow
    { MSR_IA32_APIC_BASE,       "APIC_BASE",         FALSE }, // route through ApicSetBaseMsr: the x2APIC gate must be virtualised
  { MSR_IA32_ARCH_CAPABILITIES, "ARCH_CAPABILITIES", FALSE }, // virtual platform: ARCH_CAP_XAPIC_DISABLE after the OS handoff.  THE ONLY entry for this MSR - do not also list it in mEmulatedMsrs[]: this table is consulted first and would make that one dead.
  { MSR_IA32_XAPIC_DISABLE_STATUS, "XAPIC_DISABLE_STATUS", FALSE }, // virtual platform: LEGACY_XAPIC_DISABLED
  //
  // V38A: host-integrity MSRs.  These used to be pass-through, so a guest
  // WRMSR changed the HOST's MSR while the host kept running on its own page
  // tables / PMU:
  //
  //   PAT - the host's page tables resolve PTE PAT indices through the live
  //   IA32_PAT.  This CPU class has no "load IA32_PAT on VM exit" control, so
  //   a guest write used to stay in the MSR and silently change the host's
  //   memory types.  V41/P2: the guest owns a shadow AND the shadow is applied
  //   architecturally - IA32_CR_PAT rides the VM-entry/VM-exit MSR-load lists
  //   (Internal.h: SSE42HV_VMX_MSR_LIST_PAT), so the processor loads the
  //   guest's PAT at VM entry and restores the host's at VM exit, with no
  //   per-exit software.  Guest PAT indices 4..7 therefore work, and Windows'
  //   PAT[1] = write-combining is honoured instead of silently degrading to
  //   the host PAT's write-through.  (That was a CORRECTNESS bug: a WC mapping
  //   behaving as WT may cache reads of non-snooped device memory.)
  //
  //   MISC_ENABLE - FAST_STRING / monitor-FSM are host-global and have no VMCS
  //   host-state field.  Shadowed; the host keeps its own value.
  //
  //   PERF_GLOBAL_CTRL - gates the architectural PMU counters the host may be
  //   using.  Shadowed; the host PMU stays as the firmware left it.
  //
  { MSR_IA32_CR_PAT,            "PAT",                FALSE },
  { MSR_IA32_MISC_ENABLE,       "MISC_ENABLE",        FALSE },
  { MSR_IA32_PERF_GLOBAL_CTRL,  "PERF_GLOBAL_CTRL",   FALSE },
};

//
// MsrFindIntercept - return the INTERCEPT_MSR entry for an MSR address,
// or NULL if it is not in the intercept list.
//
STATIC
CONST INTERCEPT_MSR *
MsrFindIntercept (
  UINT32  Msr
  )
{
  UINTN  i;
  for (i = 0; i < ARRAY_SIZE (mInterceptMsrs); i++) {
    if (mInterceptMsrs[i].Msr == Msr) {
      return &mInterceptMsrs[i];
    }
  }
  return NULL;
}

//
// MsrReadGuestShadow / MsrWriteGuestShadow - route an intercepted MSR
// access through the per-CPU guest shadow in gVmxContext[].  Returns
// EFI_SUCCESS if the MSR was handled, EFI_NOT_FOUND otherwise.
//
STATIC
EFI_STATUS
MsrReadGuestShadow (
  IN  UINT32   Msr,
  IN  UINTN    CpuIndex,
  OUT UINT64   *Value
  )
{
  VMX_CPU_CONTEXT  *Ctx;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_NOT_FOUND;
  }
  Ctx = &gVmxContext[CpuIndex];

  if (Msr == MSR_IA32_APIC_BASE)         { *Value = ApicGetBaseMsr (); }
  else if (Msr == MSR_IA32_ARCH_CAPABILITIES) {
    //
    // Virtual-platform MSR.  Before the OS handoff the value is 0 (no
    // architectural capabilities claimed); after ApicLockX2ApicPlatform() it
    // reports exactly ARCH_CAP_XAPIC_DISABLE, which is what makes Linux's
    // x2apic_hw_locked() true and stops x2apic_disable() from taking the
    // guest back off x2APIC.  Everything else (RDCL_NO, MDS_NO, ...) stays 0:
    // this is a 2008 Core 2 and the OS should apply its software mitigations.
    //
    *Value = ApicX2ApicPlatformLocked () ? ARCH_CAP_XAPIC_DISABLE : 0;
  }
  else if (Msr == MSR_IA32_XAPIC_DISABLE_STATUS) {
    *Value = ApicX2ApicPlatformLocked () ? LEGACY_XAPIC_DISABLED : 0;
  }
  else if (Msr == MSR_IA32_EFER)              { *Value = Ctx->GuestEfer; }
  else if (Msr == MSR_IA32_STAR)         { *Value = Ctx->GuestStar; }
  else if (Msr == MSR_IA32_LSTAR)        { *Value = Ctx->GuestLstar; }
  else if (Msr == MSR_IA32_CSTAR)        { *Value = Ctx->GuestCstar; }
  else if (Msr == MSR_IA32_FMASK)        { *Value = Ctx->GuestFmask; }
  else if (Msr == MSR_IA32_SYSENTER_CS)  { *Value = Ctx->GuestSysenterCs; }
  else if (Msr == MSR_IA32_SYSENTER_ESP) { *Value = Ctx->GuestSysenterEsp; }
  else if (Msr == MSR_IA32_SYSENTER_EIP) { *Value = Ctx->GuestSysenterEip; }
  //
  // FS_BASE / GS_BASE / KERNEL_GS_BASE must report the guest's LIVE base, not
  // the software shadow.  The shadow is only refreshed by our WRMSR handler,
  // while the architectural base also moves without any VM exit:
  //
  //   * SWAPGS exchanges the guest's GS base with IA32_KERNEL_GS_BASE.  That
  //     MSR is not part of the VMCS guest-state area, so the swap writes
  //     straight through to the real MSR - the shadow is stale the moment
  //     Windows executes its first SWAPGS (syscall/interrupt/exception entry).
  //   * `mov %fs/%gs, r/m` reloads the base from the descriptor and `wrfsbase`/
  //     `wrgsbase` change it directly; both update the VMCS guest state and
  //     neither reaches the shadow.
  //
  // So read the architectural state: VMCS_GUEST_FS_BASE / VMCS_GUEST_GS_BASE
  // for the two segment bases (VMX keeps those current), and the real
  // IA32_KERNEL_GS_BASE MSR for the kernel GS base (where SWAPGS leaves it -
  // the guest and the host share that one MSR, and root mode never touches it;
  // root-mode per-CPU addressing uses HOST_GS_BASE, i.e. IA32_GS_BASE).
  //
  // The shadows stay as the fallback: a VMREAD of a base field can fail on a
  // CPU that does not implement the field, and returning a stale value is still
  // better than failing an RDMSR the guest is entitled to.
  //
  else if (Msr == MSR_IA32_FS_BASE) {
    *Value = Ctx->GuestFsBase;
    if (VmxRead (VMCS_GUEST_FS_BASE, Value) == EFI_SUCCESS) {
      Ctx->GuestFsBase = *Value;
    }
  }
  else if (Msr == MSR_IA32_GS_BASE) {
    *Value = Ctx->GuestGsBase;
    if (VmxRead (VMCS_GUEST_GS_BASE, Value) == EFI_SUCCESS) {
      Ctx->GuestGsBase = *Value;
    }
  }
  else if (Msr == MSR_IA32_KERNEL_GS_BASE) {
    //
    // The real MSR holds the guest's kernel GS base: SWAPGS moved it there and
    // an intercepted WRMSR wrote it there too.  Do not cache it - a cached copy
    // cannot see a SWAPGS.
    //
    *Value = AsmReadMsr64 (MSR_IA32_KERNEL_GS_BASE);
    Ctx->GuestKernelGsBase = *Value;
  }
  else if (Msr == 0x10)                  {
    //
    // v33 (P1.2): the guest's TSC is (host TSC + this vCPU's VMX TSC offset).
    // The intercepted RDMSR must report exactly what RDTSC reports, so add the
    // offset here too; before TSC offsetting was armed this was the live host
    // TSC and the two agreed only because the offset was always 0.
    //
    *Value = AsmReadTsc () + (UINT64)Ctx->GuestTscOffset;
  }
  else if (Msr == 0x3B)                  { *Value = Ctx->GuestTscAdjust; }
  else if (Msr == MSR_IA32_DEBUGCTL)     { *Value = Ctx->GuestDebugCtl; }
  else if (Msr == MSR_IA32_XSS)          { *Value = 0; }   // V6: no XSAVE state
  else if (Msr == MSR_IA32_BIOS_UPDT_TRIG){ *Value = 0; }  // write-only
  else if (Msr == MSR_IA32_FEATURE_CONTROL) {
    // D7: return the host's real value (read-only for the guest).
    *Value = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
  }
  else if (Msr == MSR_IA32_MCG_CAP) {
    //
    // v33 (P2.4): shadowed with the other machine-check globals.  A virtual
    // CPU that never injects #MC into the guest reports zero MCA banks, so
    // MCG_STATUS/MCG_CTRL (shadowed below) are the only machine-check state
    // the guest ever sees, and the three cannot disagree.
    //
    *Value = 0;
  }
  else if (Msr == MSR_IA32_MCG_STATUS) {
    // v33 (P2.4): software-writable shadow (the #MC handler clears its bits).
    *Value = Ctx->GuestMcgStatus;
  }
  else if (Msr == MSR_IA32_MCG_CTRL) {
    // v33 (P2.4): writable shadow; the guest's MCE enable policy stays in the
    // guest and never touches the host's machine-check control.
    *Value = Ctx->GuestMcgCtrl;
  }
  else if (Msr == MSR_IA32_CR_PAT) {
    // V38A: shadowed; the live IA32_PAT stays the host's firmware value.
    *Value = Ctx->GuestPat;
  }
  else if (Msr == MSR_IA32_MISC_ENABLE) {
    // V38A: shadowed; FAST_STRING / monitor-FSM are host-global otherwise.
    *Value = Ctx->GuestMiscEnable;
  }
  else if (Msr == MSR_IA32_PERF_GLOBAL_CTRL) {
    // V38A: shadowed; the host PMU counters stay disabled/enabled as the
    // firmware left them.
    *Value = Ctx->GuestPerfGlobalCtrl;
  }
  else {
    return EFI_NOT_FOUND;
  }
  return EFI_SUCCESS;
}

//
// Is Value a canonical linear address?  Bits 63:48 must all equal bit 47, i.e.
// bits 63:47 are all zero or all one.
//
STATIC
BOOLEAN
MsrIsCanonicalAddress (
  IN UINT64  Value
  )
{
  UINT64  Top = Value >> 47;

  return (BOOLEAN)((Top == 0) || (Top == 0x1FFFFULL));
}

//
// v33 (P1.2): bounded evidence for the TSC/TSC_ADJUST write paths.  These are
// the counters the audit asks for: a serial capture must prove whether Windows
// (HalpRestoreTsc) actually issues the WRMSR, and whether it was honoured.
//
STATIC UINT32  mTscWritesArmed;
STATIC UINT32  mTscWritesDropped;
STATIC UINT32  mTscAdjustWrites;
STATIC UINT32  mTscAdjustWritesDropped;

STATIC
EFI_STATUS
MsrWriteGuestShadow (
  IN  UINT32  Msr,
  IN  UINTN   CpuIndex,
  IN  UINT64  Value
  )
{
  VMX_CPU_CONTEXT  *Ctx;

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_NOT_FOUND;
  }
  Ctx = &gVmxContext[CpuIndex];

  //
  // WRMSR canonicality (#GP(0), SDM Vol. 2B "WRMSR", exceptions for Protected,
  // Real-Address and 64-Bit modes): a non-canonical value written to
  // IA32_LSTAR, IA32_SYSENTER_EIP, IA32_SYSENTER_ESP, IA32_FS_BASE,
  // IA32_GS_BASE or IA32_KERNEL_GS_BASE faults and leaves the MSR unchanged on
  // real hardware.  The guest never saw that fault because these accesses are
  // intercepted, so without this check a non-canonical value would land in the
  // host MSR (LSTAR, KERNEL_GS_BASE) or in the VMCS guest state (the other
  // four), and a non-canonical VMCS guest field makes the NEXT VM entry fail
  // with "invalid guest state" - a guest-triggerable dead machine.  STAR,
  // FMASK and CSTAR are deliberately not checked: they are not in the SDM's
  // canonicality list, and CSTAR is kept in the shadow only.
  //
  // EFI_INVALID_PARAMETER is this function's "raise #GP(0)" result; the caller
  // (HandleMsrWrite) converts it with VmxInjectGuestGp0().
  //
  if ((Msr == MSR_IA32_LSTAR) ||
      (Msr == MSR_IA32_SYSENTER_ESP) ||
      (Msr == MSR_IA32_SYSENTER_EIP) ||
      (Msr == MSR_IA32_FS_BASE) ||
      (Msr == MSR_IA32_GS_BASE) ||
      (Msr == MSR_IA32_KERNEL_GS_BASE)) {
    if (!MsrIsCanonicalAddress (Value)) {
      return EFI_INVALID_PARAMETER;
    }
  }

  if (Msr == MSR_IA32_APIC_BASE) {
    ApicSetBaseMsr (Value);
    return EFI_SUCCESS;
  }
  if (Msr == MSR_IA32_ARCH_CAPABILITIES ||
      Msr == MSR_IA32_XAPIC_DISABLE_STATUS) {
    //
    // Read-only architectural MSRs; a guest write is ignored (never #GP).
    //
    return EFI_SUCCESS;
  }
  if (Msr == MSR_IA32_EFER) {
    //
    // The change has to reach the VM-entry MSR-load list: Penryn-class VMX has
    // no "load IA32_EFER" VM-entry control, so writing the VMCS field alone
    // does nothing on the real target.  VmxSetGuestEfer updates the shadow,
    // the list entry and (best effort) the VMCS field.
    //
    UINT64  OldEfer = Ctx->GuestEfer;

    VmxSetGuestEfer (Ctx, Value);
    //
    // WRMSR cannot set EFER.LMA (it is read-only): the architectural value is
    // derived from CR0.PG and EFER.LME.  Re-derive it now so an immediate
    // RDMSR sees the right bit and the next VM entry gets a consistent
    // MSR-load value + IA-32e entry control (e.g. a guest that sets LME while
    // PG is already on must end up with LMA=1, not 0).
    //
    VmxSyncGuestLma (Ctx);
    //
    // EFER writes are rare (they only happen at a mode transition), and this
    // is where the Windows boot's LME=1 / LME=0 pair was observed, so trace
    // the value and the shadow's reaction with the full triplet.
    //
    VmxTraceModeEvent ("EFER", Value, OldEfer, Ctx->GuestEfer);
#if SSE42HV_STEP_TRACE
    //
    // Diagnostic (STEP_TRACE builds only): one-shot single-step of the
    // instructions that follow this EFER write on an S3 wake AP.  Those
    // instructions run natively; the tracer is the only way to see the mode
    // switch they drive.  No-op unless this CPU is an S3-armed non-BSP that has
    // not been traced yet.
    //
    // v56 (audit H-12): both calls below are gated - this arm is compiled only
    // with SSE42HV_STEP_TRACE, and VmxTraceIllusionStack checks
    // PcdSse42HvExitDiag itself - so a shipped image pays nothing here.
    //
    VmxStepTraceArmWakeAp (48);
#endif
    //
    // While the PG=0 illusion is armed this WRMSR is the instruction pair just
    // before the 64->32-bit thunk's `pop rax / call rax`.  Print the stack again
    // so the push and the pop can be compared directly (bounded; see
    // VmxTraceIllusionStack).
    //
    if (Ctx->ShadowPaging) {
      VmxTraceIllusionStack ("POP");
    }
    //
    // v37: an EFER write is an architectural TLB invalidation event - it can
    // change the paging mode (LME/LMA) and the meaning of PTE.NX, while the
    // instruction-fetch translation cache is keyed on CR3/CR4/CPL.  Without this
    // flush a translation validated under the old EFER could be reused, for
    // example right after the guest enables NX.  Flush this CPU.
    //
    VmxFetchCacheFlushCpu (CpuIndex);
  }
  //
  // C7: the MSRs below have no VMCS guest-state field, so the shadow is
  // not enough - the guest's SYSCALL/SYSRET/SWAPGS execute against the
  // hardware MSR, which VMX does not virtualise.  Write it through.
  // (The VMCS MSR-load lists carry IA32_EFER only, so these values are not
  // overwritten at VM entry and persist in the hardware MSR.  Nothing that
  // runs in VMX root uses STAR/LSTAR/FMASK/KERNEL_GS_BASE.)
  //
  else if (Msr == MSR_IA32_STAR)         { Ctx->GuestStar = Value; AsmWriteMsr64 (Msr, Value); }
  else if (Msr == MSR_IA32_LSTAR)        { Ctx->GuestLstar = Value; AsmWriteMsr64 (Msr, Value); }
  else if (Msr == MSR_IA32_CSTAR)        { Ctx->GuestCstar = Value; }
  else if (Msr == MSR_IA32_FMASK)        { Ctx->GuestFmask = Value; AsmWriteMsr64 (Msr, Value); }
  else if (Msr == MSR_IA32_SYSENTER_CS)  {
    Ctx->GuestSysenterCs = Value;
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_CS, (UINT32)Value))) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VMWRITE GUEST_SYSENTER_CS failed (cpu%lu)\n", (UINT64)CpuIndex));
    }
  }
  else if (Msr == MSR_IA32_SYSENTER_ESP) {
    Ctx->GuestSysenterEsp = Value;
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_ESP, Value))) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VMWRITE GUEST_SYSENTER_ESP failed (cpu%lu)\n", (UINT64)CpuIndex));
    }
  }
  else if (Msr == MSR_IA32_SYSENTER_EIP) {
    Ctx->GuestSysenterEip = Value;
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_EIP, Value))) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VMWRITE GUEST_SYSENTER_EIP failed (cpu%lu)\n", (UINT64)CpuIndex));
    }
  }
  else if (Msr == MSR_IA32_FS_BASE) {
    Ctx->GuestFsBase = Value;
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_FS_BASE, Value))) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VMWRITE GUEST_FS_BASE failed (cpu%lu)\n", (UINT64)CpuIndex));
    }
  }
  else if (Msr == MSR_IA32_GS_BASE) {
    Ctx->GuestGsBase = Value;
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_GS_BASE, Value))) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] VMWRITE GUEST_GS_BASE failed (cpu%lu)\n", (UINT64)CpuIndex));
    }
  }
  else if (Msr == MSR_IA32_KERNEL_GS_BASE){ Ctx->GuestKernelGsBase = Value; AsmWriteMsr64 (Msr, Value); }
  else if (Msr == 0x10)                  {
    //
    // v33 (P1.2): honour the guest's TSC write through the VMX TSC offset.
    //
    // The physical TSC belongs to the host and to every other vCPU, so it must
    // never be written on a guest's behalf.  With PROC_USE_TSC_OFFSETTING armed
    // the processor computes the guest's RDTSC as (physical TSC + TSC_OFFSET),
    // so setting
    //     TSC_OFFSET = Value - host TSC
    // makes the guest observe exactly the value it wrote, with the host TSC
    // untouched.  Before v33 this WRMSR was silently discarded, which left the
    // per-CPU skew Windows' HalpRestoreTsc exists to remove: a TSC that goes
    // backwards across a resume is CLOCK_WATCHDOG_TIMEOUT or a timing assert.
    //
    // Hardware also folds the change into IA32_TSC_ADJUST (Bochs
    // set_TSC(): tsc_adjust += newval - get_TSC()), so the guest's later
    // RDMSR 0x3B sees the accumulated adjustment; model that in the shadow.
    //
    UINT64  Now        = AsmReadTsc ();
    UINT64  OldGuestTsc = Now + (UINT64)Ctx->GuestTscOffset;

    Ctx->GuestTscAdjust += Value - OldGuestTsc;
    if (Ctx->TscOffsettingArmed) {
      Ctx->GuestTscOffset = (INT64)(Value - Now);
      (VOID)VmxWrite (VMCS_CTRL_TSC_OFFSET, (UINTN)Ctx->GuestTscOffset);
      mTscWritesArmed++;
      if ((mTscWritesArmed <= 8) || ((mTscWritesArmed & 0xFFF) == 0)) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] WRMSR TSC <- 0x%lx on cpu%lu: TSC_OFFSET=0x%lx "
                "(adjust=0x%lx, %lu write(s) honoured)\n",
                Value, (UINT64)CpuIndex, (UINT64)Ctx->GuestTscOffset,
                Ctx->GuestTscAdjust, (UINT64)mTscWritesArmed));
      }
    } else {
      mTscWritesDropped++;
      if ((mTscWritesDropped <= 8) || ((mTscWritesDropped & 0xFFF) == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] WRMSR TSC <- 0x%lx on cpu%lu DROPPED (TSC offsetting "
                "not armed; the guest's clock will diverge - %lu dropped)\n",
                Value, (UINT64)CpuIndex, (UINT64)mTscWritesDropped));
      }
    }
  }
  else if (Msr == 0x3B)                  {
    //
    // v33 (P1.2): TSC_ADJUST changes the guest's view of the TSC by the delta,
    // so it composes with the offset exactly as it composes with the physical
    // TSC on real hardware: the new adjustment contributes to the same
    // (host TSC + offset) sum RDTSC returns.
    //
    UINT64  Delta = Value - Ctx->GuestTscAdjust;

    Ctx->GuestTscAdjust = Value;
    if (Ctx->TscOffsettingArmed) {
      Ctx->GuestTscOffset = (INT64)((UINT64)Ctx->GuestTscOffset + Delta);
      (VOID)VmxWrite (VMCS_CTRL_TSC_OFFSET, (UINTN)Ctx->GuestTscOffset);
      mTscAdjustWrites++;
      if ((mTscAdjustWrites <= 8) || ((mTscAdjustWrites & 0xFFF) == 0)) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] WRMSR TSC_ADJUST <- 0x%lx on cpu%lu: delta=0x%lx "
                "TSC_OFFSET=0x%lx (%lu write(s) honoured)\n",
                Value, (UINT64)CpuIndex, Delta,
                (UINT64)Ctx->GuestTscOffset, (UINT64)mTscAdjustWrites));
      }
    } else {
      mTscAdjustWritesDropped++;
      if ((mTscAdjustWritesDropped <= 8) ||
          ((mTscAdjustWritesDropped & 0xFFF) == 0)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] WRMSR TSC_ADJUST <- 0x%lx on cpu%lu accepted into the "
                "shadow but NOT applied (TSC offsetting not armed; %lu write(s))\n",
                Value, (UINT64)CpuIndex, (UINT64)mTscAdjustWritesDropped));
      }
    }
  }
  else if (Msr == MSR_IA32_DEBUGCTL)     { Ctx->GuestDebugCtl = Value; }
  else if (Msr == MSR_IA32_XSS)          { /* V6: no XSAVE - discard */ }
  else if (Msr == MSR_IA32_BIOS_UPDT_TRIG){ /* D8: discard guest ucode load */ }
  else if (Msr == MSR_IA32_FEATURE_CONTROL){ /* D7: read-only - discard */ }
  else if (Msr == MSR_IA32_MCG_CAP)      { /* v33: read-only - discard */ }
  else if (Msr == MSR_IA32_MCG_STATUS)   { Ctx->GuestMcgStatus = Value; }
  else if (Msr == MSR_IA32_MCG_CTRL)     { Ctx->GuestMcgCtrl = Value; }
  //
  // V38A: host-integrity MSRs.  Store the guest's value and NOTHING else: the
  // live MSR must keep the host's value.
  //
  // V41/P2: PAT is no longer "shadowed but not applied".  The guest's value is
  // also installed in the VM-entry MSR-load list (VmxRefreshPatMsrList) and the
  // host's value is restored by the VM-exit list, so guest PAT indices 4..7
  // really take effect while the guest runs and root mode keeps its own memory
  // types.  The log line is the evidence that a guest programs PAT at all and
  // what it programs (Windows: index 1 = WC, the audit's correctness claim).
  //
  else if (Msr == MSR_IA32_CR_PAT)          {
    Ctx->GuestPat = Value;
    VmxRefreshPatMsrList (Ctx);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] guest PAT <- 0x%016lx (applied at VM entry; PA0=0x%lx "
            "PA1=0x%lx PA4=0x%lx PA5=0x%lx)\n",
            Value, Value & 0xFF, (Value >> 8) & 0xFF,
            (Value >> 32) & 0xFF, (Value >> 40) & 0xFF));
  }
  else if (Msr == MSR_IA32_MISC_ENABLE)     { Ctx->GuestMiscEnable = Value; }
  else if (Msr == MSR_IA32_PERF_GLOBAL_CTRL){ Ctx->GuestPerfGlobalCtrl = Value; }
  else {
    return EFI_NOT_FOUND;
  }
  return EFI_SUCCESS;
}

//
// ===========================================================================
//  MSR emulation list - MSRs that DO NOT EXIST on Wolfdale and must be
//  emulated so the guest gets a deterministic, boot-continuing answer.
// ===========================================================================
//
// Each entry:  (MSR address, read-back value, write-accepted-flag).
//
//  read-back value:  the value returned to the guest's RDMSR.  We use 0
//  for almost everything - the kernel interprets "RDMSR returns 0" as
//  "feature present but disabled", which is what we want for the
//  Spectre / TSX / WAITPKG / AMX mitigation MSRs.
//
//  write-accepted-flag:  if TRUE, the guest's WRMSR is silently
//  discarded (the value is not propagated to the host).  All of the
//  entries below accept writes, because Windows writes to several of
//  them unconditionally during boot and a #GP from a write would
//  crash the kernel with a TRAP_NMI_KERNEL_CHECK.
//
//  In a few cases we return a non-zero value:
//
//    IA32_ARCH_CAPABILITIES (0x10A):  NOT listed here.  It is an intercepted
//      MSR (mInterceptMsrs), and MsrReadGuestShadow returns the dynamic value
//      the x2APIC lock contract needs: 0 before the OS handoff, then
//      ARCH_CAP_XAPIC_DISABLE so Linux's x2apic_hw_locked() stays true.  An
//      entry in this table would be dead code - HandleMsrRead/HandleMsrWrite
//      consult the intercept table first and both return EFI_SUCCESS for this
//      MSR - and it used to invite exactly that mistake: a future edit that
//      moved the MSR out of the intercept table would silently report 0 and
//      let the guest take the platform off x2APIC while CPUID.7.0:EDX[29]
//      still advertises it.
//
//    IA32_CORE_CAPABILITIES (0xCF):  return 0 ->  no split-lock detection,
//      no indirect-branch predictor barrier constraints.  Wolfdale does
//      not expose split-lock detection.  (0xCE is IA32_PLATFORM_INFO and
//      is pass-through - do not confuse the two addresses.)
//
typedef struct {
  UINT32    Msr;
  UINT64    ReadValue;
  BOOLEAN   AcceptWrite;
  CONST CHAR8  *Name;   // for DEBUG print only; not enforced
} EMULATED_MSR;

STATIC CONST EMULATED_MSR  mEmulatedMsrs[] = {
  //
  //  Spectre / Meltdown / MDS / L1TF mitigation MSRs.
  //  All absent on Wolfdale -> return 0 / discard writes.
  //  IA32_ARCH_CAPABILITIES is deliberately NOT here: it is intercepted, and
  //  the intercept path is the only definition (see the comment above).
  //
  { MSR_IA32_SPEC_CTRL,           0, TRUE,  "IA32_SPEC_CTRL"           },
  { MSR_IA32_PRED_CMD,            0, TRUE,  "IA32_PRED_CMD"            },
  { MSR_IA32_FLUSH_CMD,           0, TRUE,  "IA32_FLUSH_CMD"           },
  { MSR_IA32_CORE_CAPABILITIES,   0, TRUE,  "IA32_CORE_CAPABILITIES"   },
  { MSR_AMD_VIRT_SPEC_CTL,        0, TRUE,  "AMD_VIRT_SPEC_CTL"        },

  //
  //  TSX control.  TSX is absent on Wolfdale; the kernel may write
  //  RTM_DISABLE here.  Accept the write, return 0.
  //
  { MSR_IA32_TSX_CTRL,            0, TRUE,  "IA32_TSX_CTRL"            },
  { MSR_IA32_MCU_OPT_CTRL,        0, TRUE,  "IA32_MCU_OPT_CTRL"         },

  //
  //  WAITPKG (UMWAIT / UMONITOR / TPAUSE).
  //
  { MSR_IA32_UMWAIT_CONTROL,      0, TRUE,  "IA32_UMWAIT_CONTROL"      },

  //
  //  AMX (Advanced Matrix Extensions) - XFD.
  //
  { MSR_IA32_XFD,                 0, TRUE,  "IA32_XFD"                 },
  { MSR_IA32_XFD_ERR,             0, TRUE,  "IA32_XFD_ERR"             },

  //
  //  Architectural LBR (Ice Lake+).  Absent on Wolfdale.
  //
  { MSR_IA32_LBR_DEPTH,           0, TRUE,  "IA32_LBR_DEPTH"           },
  { MSR_IA32_ARCH_LBR_CTL,        0, TRUE,  "IA32_ARCH_LBR_CTL"        },
  { MSR_LASTBRANCH_TOS,           0, TRUE,  "IA32_LASTBRANCH_TOS"      },
  { MSR_LASTBRANCH_SELECT,        0, TRUE,  "IA32_LASTBRANCH_FROM_IP"  },

  //
  //  TME (Total Memory Encryption - Ice Lake+).  Absent on Wolfdale.
  //
  { MSR_IA32_TME_ACTIVATE,        0, TRUE,  "IA32_TME_ACTIVATE"         },
  { MSR_IA32_TME_EXCLUDE_MASK,    0, TRUE,  "IA32_TME_EXCLUDE_MASK"    },
  { MSR_IA32_TME_EXCLUDE_BASE,    0, TRUE,  "IA32_TME_EXCLUDE_BASE"    },

  //
  //  MPX bounds-config MSRs (Broadwell+).  Absent on Wolfdale.
  //
  { MSR_IA32_BNDCFGS,             0, TRUE,  "IA32_BNDCFGS"             },
  { MSR_IA32_BNDCFGS_HI,          0, TRUE,  "IA32_BNDCFGS_HI"          },

  //
  //  NOTE (prior review M3, corrected by v23 V23-1): IA32_PLATFORM_INFO
  //  (0xCE), IA32_TURBO_RATIO_LIMIT (0x1AD) and IA32_PERF_LIMIT_REASONS
  //  (0x64F) were previously listed here as "emulated = 0".  That was a bug
  //  and they were rightly removed - but the old comment below claimed
  //  "they are already in the mWolfdalePassthroughMsrs[] list", and they
  //  were NOT.  With the entries gone from BOTH tables the bitmap still
  //  trapped them and the generic fallback answered 0, so Windows still saw
  //  no P-states.  The correct split is address-specific:
  //
  //    0xCD  IA32_FSB_FREQ       - EXISTS on Wolfdale -> pass-through
  //    0xCE  IA32_PLATFORM_INFO  - EXISTS on Wolfdale -> pass-through
  //    0x1AD IA32_TURBO_RATIO_LIMIT    - Nehalem+ -> trap, answer 0
  //    0x64F IA32_PERF_LIMIT_REASONS   - Sandy Bridge+ -> trap, answer 0
  //
  //  The first two are now in mWolfdalePassthroughMsrs[]; the last two stay
  //  out of it on purpose (0x64F does not exist on Wolfdale and a bare
  //  RDMSR in VMX root would #GP; VmxHostGpHandler would recover, but the
  //  trap-and-answer-0 path is cleaner and is what the guest should see).
  //

  //
  //  SGX launch-enclave pubkey hash (Ice Lake+).  Absent on Wolfdale.
  //
  { MSR_IA32_SGXLEPUBKEYHASH0,    0, TRUE,  "IA32_SGXLEPUBKEYHASH0"     },
};

//
// Find an emulated-MSR entry by address.  Returns NULL if not in the
// table.
//
STATIC
CONST EMULATED_MSR *
MsrFindEmulated (
  IN UINT32  Msr
  )
{
  UINTN  i;

  for (i = 0; i < ARRAY_SIZE (mEmulatedMsrs); i++) {
    if (mEmulatedMsrs[i].Msr == Msr) {
      return &mEmulatedMsrs[i];
    }
  }
  return NULL;
}

//
// ===========================================================================
//  Public API
// ===========================================================================
//

//
// V34 (audit 2.10): unknown/unemulated-MSR logging is rate-limited.
//
// The four sites below were plain DEBUG_WARN: a debug build with WARN enabled
// prints one line per trapped access, and a guest that polls an unimplemented
// MSR turns the serial line into a hang from VMX root with interrupts disabled.
// The first few sites print in full (a NEW unknown MSR is a finding), later
// ones are summarised with the running total, which is the number a maintainer
// needs to decide what to add to the table.
//
STATIC UINT32  mMsrUnknownLogs;

//
// ===========================================================================
//  V41/P2 (audit-2 #4): unknown MSRs raise #GP(0)
// ===========================================================================
//
// RDMSR/WRMSR of an MSR the processor does not implement raises #GP(0) (SDM
// Vol. 2B, RDMSR/WRMSR exceptions).  The old default answered 0 and silently
// discarded writes, which is wrong in a way that matters: kernels probe MSRs
// inside exception handlers to *discover* features, and a probe that should
// fail instead "succeeds" reading 0 - so the kernel takes an absent-feature
// path believing the register exists.
//
// Every MSR this platform really has is either (a) in the Wolfdale pass-through
// list, so it never traps and the hardware answers it, (b) explicitly emulated
// (mEmulatedMsrs, where 0 is the architecturally correct answer for a feature
// the virtual CPU does not advertise), or (c) routed through the intercept
// shadow.  Anything else is architecturally absent and now faults.
//
// Intentional deviations from "absent means #GP" MUST be listed here, with the
// reason and the measurement that requires them.  There are two today (the
// IA32_PLATFORM_ID read the UEFI boot path needs, and the thermal /
// clock-modulation block a KD-enabled kernel reads).  A new unknown MSR is a
// qualification failure: every such access is counted and the first eight
// print an "MSR-UNKNOWN-GP" ERROR line, which the rig harness greps for.
//
typedef struct {
  UINT32       Msr;
  BOOLEAN      ReadZero;
  BOOLEAN      IgnoreWrite;
  CONST CHAR8  *Why;
} MSR_DEVIATION;

STATIC CONST MSR_DEVIATION  mMsrDeviations[] = {
  //
  // IA32_PLATFORM_ID (0x17).  Absent on this CPU class (a bare RDMSR #GPs on
  // Wolfdale/Penryn), but the UEFI boot path (OVMF's Bds/bootmgfw as the VMX
  // guest) reads it WITHOUT an exception handler: with the default #GP the
  // boot manager retried the read five times and never left the firmware
  // splash (measured on v41w2/v41w3, 2026-12-03).  Returning 0 is the
  // virtual-platform answer ("no platform ID"), it is what the pre-V41 code
  // did, and it is exactly the kind of intentional deviation this list exists
  // for.  Reads only; a WRMSR to it still faults.
  //
  { 0x00000017, TRUE, FALSE, "IA32_PLATFORM_ID: read by the UEFI boot path without a #GP handler" },
  //
  // IA32_CLOCK_MODULATION (0x19A), IA32_THERM_INTERRUPT (0x19B),
  // IA32_THERM_STATUS (0x19C) and IA32_THERM2_CTL (0x19D): the thermal /
  // clock-modulation block a kernel reads to learn whether the package reports
  // thermal events, and (0x19B) writes to arm the thermal LVT.  This virtual
  // CPU has no thermal hardware and does not emulate these registers, so the
  // architectural answer is #GP - which is what v41 shipped, and it broke the
  // debugger path.
  //
  // Measurement (2026-12-03): Windows 11 25H2's HAL reads all four (twice each,
  // eight accesses) during every boot - the normal-media arms v43w1b/v43w2b
  // show the eight "MSR-UNKNOWN-GP" lines and recover, but with
  // KernelDebuggerEnabled=TRUE the same fault on the debugger-init path leaves
  // the KD pipe dead (v43kd2: 0 packets, the 0x62 break-in was never latched
  // across 80 s of retries), so the kernel-online probe could not run.
  //
  // Answering 0 is the coherent virtual-platform value: "below threshold, no
  // thermal interrupt armed, no throttling".  A write is accepted and
  // discarded because there is no duty cycle or thermal LVT here to program
  // (Linux's therm_throt writes 0x19B=3 on the rigs).  Reads and writes both;
  // this is the only deviation that weakens the write direction.
  //
  { 0x0000019A, TRUE, TRUE, "IA32_CLOCK_MODULATION: no thermal/clock hardware; read by the KD-enabled HAL" },
  { 0x0000019B, TRUE, TRUE, "IA32_THERM_INTERRUPT: no thermal LVT to arm; read/written by the HAL and Linux therm_throt" },
  { 0x0000019C, TRUE, TRUE, "IA32_THERM_STATUS: no DTS; answers 'below threshold'" },
  { 0x0000019D, TRUE, TRUE, "IA32_THERM2_CTL: no thermal hardware to control" },
};

STATIC UINT32  mMsrUnknownGpCount;

//
// Exported (Msr.h) so the boot KAT can pin the allowlist: an over-broad list
// silently turns "absent means #GP" back into "absent reads 0", which is the
// v41 bug for kernel feature probes.  A NULL Why is accepted.
//
BOOLEAN
MsrDeviationAllows (
  IN  UINT32   Msr,
  IN  BOOLEAN  Write,
  OUT CONST CHAR8 **Why
  )
{
  UINTN  i;

  for (i = 0; i < ARRAY_SIZE (mMsrDeviations); i++) {
    if (mMsrDeviations[i].Msr == Msr) {
      if (Write && !mMsrDeviations[i].IgnoreWrite) {
        continue;
      }
      if (!Write && !mMsrDeviations[i].ReadZero) {
        continue;
      }
      if (Why != NULL) {
        *Why = mMsrDeviations[i].Why;
      }
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
EXIT_ACTION
MsrUnknownGp (
  IN BOOLEAN  Write,
  IN UINT32   Msr,
  IN UINT64   Value
  )
{
  UINT32  N = ++mMsrUnknownGpCount;

  if ((N <= 8) || ((N & 0x3FF) == 0)) {
    if (Write) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] MSR-UNKNOWN-GP: WRMSR 0x%08x <- 0x%016lx is not an "
              "MSR this CPU has (#GP delivered, site #%lu)\n",
              Msr, Value, (UINT64)N));
    } else {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] MSR-UNKNOWN-GP: RDMSR 0x%08x is not an MSR this CPU "
              "has (#GP delivered, site #%lu)\n",
              Msr, (UINT64)N));
    }
  }
  //
  // RIP is not advanced: the fault is reported against the RDMSR/WRMSR itself,
  // exactly as the architecture does.
  //
  return VmxInjectGuestGp0 ();
}

STATIC
VOID
MsrLogUnknown (
  IN BOOLEAN      Write,
  IN UINT32       Msr,
  IN UINT64       Value,
  IN CONST CHAR8  *Why
  )
{
  UINT32  N = ++mMsrUnknownLogs;

  if ((N <= 8) || ((N & 0x3FF) == 0)) {
    if (Write) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] WRMSR 0x%08x <- 0x%016lx %a (site #%lu)\n",
              Msr, Value, Why, (UINT64)N));
    } else {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] RDMSR 0x%08x -> 0 %a (site #%lu)\n",
              Msr, Why, (UINT64)N));
    }
  }
}

//
// V38A/M-6: do the IA32_VMX_TRUE_* capability MSRs (0x48D..0x490) exist?
//
// IA32_VMX_BASIC[55] says whether the processor implements them.  The
// pass-through list, the MSR bitmap and MsrIsPlausiblyPresent all have to
// answer the same question: the list used to contain 0x48D..0x490
// unconditionally while the pre-validation range stopped at 0x48A, so on a
// Wolfdale (no TRUE_* MSRs) a guest read of 0x48D took the pass-through path,
// #GPat in VMX root and produced a "not in known-present list" diagnostic that
// contradicted the bitmap.  Cache the bit once - it is a property of the CPU.
//
STATIC
BOOLEAN
MsrVmxTrueCtrlsPresent (
  VOID
  )
{
  STATIC INTN  Cached = -1;

  if (Cached < 0) {
    Cached = ((AsmReadMsr64 (MSR_IA32_VMX_BASIC) & BIT55) != 0) ? 1 : 0;
  }
  return (BOOLEAN)(Cached == 1);
}

//
// v49 (audit 3.9): IA32_VMX_BASIC[55] is the wrong capability bit for
// IA32_VMX_PROCBASED_CTLS2 (0x48B) and IA32_VMX_EPT_VPID_CAP (0x48C).  The
// SDM's existence rules are:
//
//   0x48B exists iff IA32_VMX_PROCBASED_CTLS[31] ("activate secondary
//         processor-based VM-execution controls") is 1;
//   0x48C exists iff EPT is supported, i.e. 0x48B exists and its bit 1
//         ("enable EPT") is 1.
//
// Reading 0x48B is only safe once the first fact is known, and those two
// reads are the only ones this cache performs.  On a Wolfdale-class part
// without secondary controls both MSRs are absent; the bitmap leaves them
// pass-through (the guest then receives the hardware's own #GP, exactly as on
// bare metal), and this predicate only governs the stale-trap pre-validation
// path, which must not issue a root RDMSR that is known to fault.
//
STATIC
BOOLEAN
MsrVmxSecondaryCtrlsPresent (
  VOID
  )
{
  STATIC INTN  Cached = -1;

  if (Cached < 0) {
    Cached = ((AsmReadMsr64 (MSR_IA32_VMX_PROCBASED_CTLS) & BIT31) != 0) ? 1 : 0;
  }
  return (BOOLEAN)(Cached == 1);
}

STATIC
BOOLEAN
MsrVmxEptVpidCapPresent (
  VOID
  )
{
  STATIC INTN  Cached = -1;

  if (Cached < 0) {
    Cached = 0;
    if (MsrVmxSecondaryCtrlsPresent () &&
        ((AsmReadMsr64 (MSR_IA32_VMX_PROCBASED_CTLS2) & BIT1) != 0)) {
      Cached = 1;
    }
  }
  return (BOOLEAN)(Cached == 1);
}

//
// Walk the Wolfdale pass-through list and clear every bit so the
// guest's accesses to those MSRs never trap.  Called from
// VmxSetupVmcsGuest() AFTER the SetMem (..., 0xFF) initialisation.
//
// We do NOT clear the bits for the emulated MSRs - those stay 0xFF so
// they continue to trap and reach HandleMsrRead / HandleMsrWrite below.
//
VOID
MsrBitmapSetup (
  IN OUT UINT8  *Bitmap
  )
{
  UINTN  i;

  if (Bitmap == NULL) {
    return;
  }

  for (i = 0; i < ARRAY_SIZE (mWolfdalePassthroughMsrs); i++) {
    UINT32  M = mWolfdalePassthroughMsrs[i];
    MsrBitmapWriteBit      (Bitmap, M, FALSE);   // read  pass-through
    MsrBitmapWriteBitWrite (Bitmap, M, FALSE);   // write pass-through
  }

  //
  // V38A/M-6: the TRUE_* capability MSRs are pass-through only on a CPU that
  // reports them (IA32_VMX_BASIC[55]).  On a part without them they stay
  // trapped, which is what the pre-validation list has always assumed.
  //
  if (MsrVmxTrueCtrlsPresent ()) {
    for (i = 0; i < 4; i++) {
      UINT32  M = (UINT32)(MSR_IA32_VMX_TRUE_PINBASED_CTLS + i);

      MsrBitmapWriteBit      (Bitmap, M, FALSE);
      MsrBitmapWriteBitWrite (Bitmap, M, FALSE);
    }
  }

  //
  // Batch D (v0.25.10): force-trap every MSR in mInterceptMsrs[].
  // These must exit so HandleMsrRead/Write route them through the
  // per-CPU guest shadows instead of touching the host MSR.
  //
  for (i = 0; i < ARRAY_SIZE (mInterceptMsrs); i++) {
    UINT32  M = mInterceptMsrs[i].Msr;
    MsrBitmapWriteBit      (Bitmap, M, TRUE);    // read  traps
    MsrBitmapWriteBitWrite (Bitmap, M, TRUE);    // write traps
  }

  //
  // The LBR stack MSRs 0x680..0x6FF (32 entries * 3 fields) - pass
  // through reads so the guest sees the host's (empty) LBR state;
  // trap writes so we can discard them safely.  Actually we also
  // pass through writes, because on Wolfdale these MSRs exist and
  // are benign.
  //
  // D5 (v0.25.10): DEBUGCTL is now intercepted (above), but the LBR
  // *stack* MSRs remain pass-through for now; with DEBUGCTL trapped,
  // the guest cannot enable LBR recording, so the stack reads as 0
  // regardless.  This is a defense-in-depth leftover.
  //
  for (i = 0; i < 32; i++) {
    MsrBitmapWriteBit      (Bitmap, (UINT32)(MSR_LASTBRANCH_FROM_IP_BASE + i), FALSE);
    MsrBitmapWriteBitWrite (Bitmap, (UINT32)(MSR_LASTBRANCH_FROM_IP_BASE + i), FALSE);
    MsrBitmapWriteBit      (Bitmap, (UINT32)(MSR_LASTBRANCH_TO_IP_BASE   + i), FALSE);
    MsrBitmapWriteBitWrite (Bitmap, (UINT32)(MSR_LASTBRANCH_TO_IP_BASE   + i), FALSE);
    MsrBitmapWriteBit      (Bitmap, (UINT32)(MSR_LASTBRANCH_INFO_BASE    + i), FALSE);
    MsrBitmapWriteBitWrite (Bitmap, (UINT32)(MSR_LASTBRANCH_INFO_BASE    + i), FALSE);
  }
}

//
// H2 (v0.25.8): pre-validate an MSR index before issuing a bare
// AsmReadMsr64/AsmWriteMsr64 against it in VMX root.
//
// The dedicated #GP handler (VmxHostGpHandler, IDT vector 13) recovers
// if a bare access faults anyway, but the pre-validation is the primary
// defense: it avoids the cost of the exception and gives a clean
// diagnostic log line ("MSR 0xNNN not in known-present list") instead
// of relying on the handler's RIP-skip-and-zero recovery.
//
// Returns TRUE if the MSR is plausibly present on a Wolfdale-class
// Core 2 / x86-64 CPU and a bare access is expected to succeed.
// Returns FALSE for MSRs that are either reserved, model-specific on
// newer CPUs, or known-absent on the target hardware - the caller
// returns 0 (read) or discards (write) instead of accessing hardware.
//
// The list is intentionally permissive in the architectural ranges
// (0x00000000-0x00000FFF and 0xC0000000-0xC000FFFF) because the guest
// may legitimately probe any of these; the bitmap already filtered
// the emulated ones.  Only clearly out-of-range or reserved-MSR
// indices are rejected.
//
STATIC
BOOLEAN
MsrIsPlausiblyPresent (
  UINT32  Msr
  )
{
  //
  // E2 (v0.25.10): the prior implementation accepted any MSR in
  // 0x0..0xBFF, 0x174..0x38F, 0x250..0x2FF, 0x680..0x6FF, and
  // 0xC0000000..0xC000FFFF.  Many addresses in those ranges do NOT
  // exist on Wolfdale (e.g. 0x1A0 layout bits, 0x8F, 0xC1, the
  // 0x400+ MCi bank range that the prior code rejected).  A bare
  // RDMSR/WRMSR against a non-existent MSR #GPs in VMX root, relying
  // on the #GP handler to recover.
  //
  // The fix: only accept MSRs that are (a) in the pass-through list,
  // (b) in the intercept list, or (c) in the architectural ranges that
  // are known-present on Wolfdale (the syscall range 0xC0000080-
  // 0xC0000102, the MTRR range 0x200-0x2FF, the LBR stack 0x680-
  // 0x6FF).  Everything else returns FALSE so the caller returns 0
  // (read) or discards (write) without touching hardware.
  //
  UINTN  i;

  // (a) pass-through list
  for (i = 0; i < ARRAY_SIZE (mWolfdalePassthroughMsrs); i++) {
    if (mWolfdalePassthroughMsrs[i] == Msr) {
      return TRUE;
    }
  }
  // (b) intercept list (these are trapped, but the #GP handler may
  //     still reach here on a stale bitmap; accept so the shadow
  //     path runs)
  for (i = 0; i < ARRAY_SIZE (mInterceptMsrs); i++) {
    if (mInterceptMsrs[i].Msr == Msr) {
      return TRUE;
    }
  }

  // (c) known-present architectural ranges on Wolfdale:
  //     - 0x10 (TSC), 0x1B (APIC_BASE), 0x3A (FEATURE_CONTROL)
  //     - 0x79 (BIOS_UPDT_TRIG), 0x8B (BIOS_SIGN_ID), 0xFE (MTRRCAP)
  //     - 0x174..0x17B (SYSENTER_*, MCG_CAP/STATUS/CTRL)
  //     - 0x198/0x199 (PERF_STATUS/CTL), 0x1A0 (MISC_ENABLE)
  //     - 0x1D9 (DEBUGCTL), 0x1DA/0x1DB (LASTBRANCH_*)
  //     - 0x200..0x2FF (MTRR variable/fixed + DEF_TYPE + PAT 0x277)
  //     - 0x300..0x311 (PERF_FIXED_CTR*/CTRL - present on Wolfdale)
  //     - 0x38F (PERF_GLOBAL_CTRL)
  //     - 0x480..0x48A (VMX capability MSRs present on any VT-x host), 0x48B
  //       only when IA32_VMX_PROCBASED_CTLS[31] says secondary controls exist,
  //       0x48C only when EPT is supported; then 0x48D..0x490 (TRUE_* controls)
  //       only when IA32_VMX_BASIC[55] says they exist - V38A/M-6, v49/3.9
  //     - 0x600..0x6FF (LBR / DEBUGCTL-aux - present, benign)
  //     - 0xC0000080..0xC0000102 (EFER..KERNEL_GS_BASE)
  //
  if (Msr == 0x10 || Msr == 0x1B || Msr == 0x3A ||
      Msr == 0x79 || Msr == 0x8B || Msr == 0xFE ||
      (Msr >= 0x174u && Msr <= 0x17Bu) ||
      Msr == 0x198 || Msr == 0x199 || Msr == 0x1A0 ||
      Msr == 0x1D9 || Msr == 0x1DA || Msr == 0x1DB ||
      (Msr >= 0x200u && Msr <= 0x2FFu) ||
      (Msr >= 0x300u && Msr <= 0x311u) ||
      Msr == 0x38F ||
      (Msr >= 0x480u && Msr <= 0x48Au) ||  // VMX capability MSRs present on any VT-x host
      (Msr == 0x48Bu && MsrVmxSecondaryCtrlsPresent ()) ||  // secondary controls exist
      (Msr == 0x48Cu && MsrVmxEptVpidCapPresent ()) ||      // EPT/VPID capability exists
      ((Msr >= 0x48Du && Msr <= 0x490u) && MsrVmxTrueCtrlsPresent ()) || // TRUE_* controls only if IA32_VMX_BASIC[55]
      (Msr >= 0x600u && Msr <= 0x6FFu) ||
      (Msr >= 0xC0000080u && Msr <= 0xC0000102u)) {
    return TRUE;
  }

  return FALSE;
}

//
// Handle a VM-exit with reason 31 (RDMSR).  The guest's RCX holds the
// MSR address; we must return the 64-bit value in EDX:EAX and advance
// guest RIP by 2 bytes (the length of the RDMSR instruction).
//
// If the MSR is one we emulate explicitly, return the synthesised
// value.  If it is in the pass-through list, we should never have
// exited - but if we did (race with a bitmap update), read the real
// MSR from the host and return that.  For anything else, return 0
// and log the probe (once per MSR) so we can extend the emulated list
// as Windows reveals what else it wants.
//
EXIT_ACTION
HandleMsrRead (
  VOID
  )
{
  UINTN              Msr;
  UINT64             Value;
  CONST EMULATED_MSR  *E;
  UINTN              InsnLen;
  UINTN              CpuIndex;
  UINT8              *Bitmap;

  Msr = (UINT32)gGuestCurrent->Rcx;   // RDMSR consults ECX only
  MsrTraceHot (Msr, FALSE, gGuestCurrent->OrigRip);

  //
  // Resolve this CPU's MSR bitmap.  gGuestCurrent only carries GPR /
  // XMM state; the bitmap lives in the per-CPU VMX_CPU_CONTEXT.
  //
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }
  Bitmap = gVmxContext[CpuIndex].MsrBitmap;

  //
  // x2APIC virtualization: MSRs 0x800-0x8FF are forwarded to the real local
  // APIC, which the platform keeps in xAPIC mode.  The guest believes it is in
  // x2APIC mode (CPUID.1:ECX[21] advertised, IA32_APIC_BASE[10] shadowed).
  //
  if ((Msr >= 0x800) && (Msr <= 0x8FF) && ApicIsX2ApicMsr ((UINT32)Msr)) {
    UINT64      ApicValue  = 0;
    EFI_STATUS  ApicStatus;

    ApicStatus = ApicMsrRead ((UINT32)Msr, &ApicValue);
    if (ApicStatus == EFI_UNSUPPORTED) {
      //
      // v49 (audit 3.4): ApicIsX2ApicMsr() has already accepted this MSR as an
      // architectural x2APIC register, so "the model does not implement it"
      // must be answered the way absent silicon answers: #GP(0), with guest
      // RIP still at the RDMSR.  The old code returned 0, which told a feature
      // probe the register exists and reads as zero - the same silent-lie
      // pattern as a skipped instruction.  (With the current register table
      // this branch is unreachable: ApicIsX2ApicMsr and ApicMsrRead share
      // ApicMsrToOffset.  It is kept as the contract, not as dead weight: a
      // future x2APIC register added to the filter but not to the reader must
      // fault, never alias zero.)
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] RDMSR 0x%08lx: x2APIC MSR is in the architectural map "
              "but not modelled - delivering #GP(0), RIP not advanced\n",
              (UINT64)Msr));
      return VmxInjectGuestGp0 ();
    }
    if (EFI_ERROR (ApicStatus)) {
      //
      // Present but broken (a real device error from the forwarded MMIO
      // access): keep the historical coherent value, but say so.  This is not
      // "unsupported", so a fault would be wrong.
      //
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] RDMSR 0x%08lx: x2APIC read failed (%r) - answering 0\n",
              (UINT64)Msr, ApicStatus));
      ApicValue = 0;
    }
    ApicTraceAccess ((UINT32)Msr, FALSE, ApicValue, gGuestCurrent->OrigRip);
    gGuestCurrent->Rdx = (UINT64)(ApicValue >> 32);
    gGuestCurrent->Rax = (UINT64)(ApicValue & 0xFFFFFFFFul);
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
      InsnLen = 2;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }

  //
  // Batch D (v0.25.10): is this an intercepted MSR (EFER, STAR, LSTAR,
  // ... FS_BASE, TSC, DEBUGCTL, ...)?  If so, route through the per-CPU
  // guest shadow - do NOT touch the host MSR.
  //
  {
    CONST INTERCEPT_MSR  *I = MsrFindIntercept ((UINT32)Msr);
    if (I != NULL) {
      EFI_STATUS  S = MsrReadGuestShadow ((UINT32)Msr, CpuIndex, &Value);
      if (S == EFI_SUCCESS) {
        gGuestCurrent->Rdx = (UINT64)(Value >> 32);
        gGuestCurrent->Rax = (UINT64)(Value & 0xFFFFFFFFul);
#if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_VERBOSE,
                "[Sse42Hv] RDMSR 0x%08lx (%a) -> 0x%016lx (intercept shadow)\n",
                (UINT64)Msr, I->Name, Value));
#endif
        if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
          InsnLen = 2;
        }
        gGuestCurrent->OrigRip += InsnLen;
        VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
        VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
        VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
        return ExitActionResume;
      }
    }
  }

  //
  // Is this an explicitly-emulated MSR?
  //
  E = MsrFindEmulated ((UINT32)Msr);
  if (E != NULL) {
    //
    // Synthesised value.  EDX:EAX = high32 : low32.
    //
    Value         = E->ReadValue;
    gGuestCurrent->Rdx = (UINT64)(Value >> 32);
    gGuestCurrent->Rax = (UINT64)(Value & 0xFFFFFFFFul);

#if SSE42HV_TRACE_EXITS
    DEBUG ((DEBUG_VERBOSE,
            "[Sse42Hv] RDMSR 0x%08lx (%a) -> 0x%016lx (emulated)\n",
            (UINT64)Msr, E->Name, Value));
#endif
  } else {
    //
    // Not in our emulated table.  Either (a) it is a passthrough MSR
    // that nonetheless trapped (race, or an MSR the BIOS exposed
    // which we didn't enumerate), or (b) it is a genuine unknown MSR.
    // In either case the safest single answer is "read the host MSR
    // and return what the hardware says".  If the host would #GP on
    // the read, fall back to returning 0.
    //
    // We must NOT propagate the #GP into the guest, because Windows
    // interprets an unexpected #GP during MSR read as a fatal CPU
    // error and bug-checks with INVALID_MSR_RANGE.
    //
    if (Bitmap != NULL && MsrBitmapReadBit (Bitmap, (UINT32)Msr) == 0) {
      //
      // Bit is CLEAR in the bitmap - this access should have been
      // pass-through.  Read the real MSR, but only after H2 pre-validation:
      // if the index is not in a known-present range, return 0 rather
      // than risk a #GP in VMX root.  The dedicated #GP handler
      // (VmxHostGpHandler) is the safety net for any case the
      // pre-validation misjudges.
      //
      if (MsrIsPlausiblyPresent ((UINT32)Msr)) {
        //
        // V29: dedicated wrapper whose RDMSR is the recoverable #GP range (see
        // VmxHostGpHandler).  AsmReadMsr64 here would fault inside BaseLib and
        // the root handler would (correctly) refuse to recover.
        //
        // v48 (audit M-05): if the CPU rejects it anyway, deliver a real
        // guest #GP(0) with RIP unadvanced instead of pretending the MSR read
        // as 0.  The wrapper records the fault per CPU (second argument).
        //
        if (CpuIndex < SSE42HV_MAX_VCPU) {
          mMsrReadGpFault[CpuIndex] = 0;
        }
        Value = VmxMsrPassThroughRead ((UINT32)Msr,
                                       (CpuIndex < SSE42HV_MAX_VCPU)
                                         ? (UINT32)CpuIndex : 0);
        if ((CpuIndex < SSE42HV_MAX_VCPU) && (mMsrReadGpFault[CpuIndex] != 0)) {
          mMsrReadGpFault[CpuIndex] = 0;
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] RDMSR 0x%08lx: the CPU rejected the read (#GP) - "
                  "delivering #GP(0) to the guest, RIP not advanced\n",
                  (UINT64)Msr));
          return VmxInjectGuestGp0 ();
        }
      } else {
        //
        // V41/P2: not a plausible host MSR and not in our tables.  Real
        // silicon #GPs here; answer the guest the same way unless a listed
        // deviation says otherwise.  (Returning 0 made kernel feature probes
        // succeed for registers that do not exist.)
        //
        CONST CHAR8  *Why = "not in known-present list (pre-validated)";

        if (MsrDeviationAllows ((UINT32)Msr, FALSE, &Why)) {
          Value = 0;
          MsrLogUnknown (FALSE, (UINT32)Msr, 0, Why);
        } else {
          return MsrUnknownGp (FALSE, (UINT32)Msr, 0);
        }
      }
    } else {
      //
      // Trapped and not emulated: an absent MSR.  V41/P2: #GP(0).
      //
      CONST CHAR8  *Why = "not in emulated table";

      if (MsrDeviationAllows ((UINT32)Msr, FALSE, &Why)) {
        Value = 0;
        MsrLogUnknown (FALSE, (UINT32)Msr, 0, Why);
      } else {
        return MsrUnknownGp (FALSE, (UINT32)Msr, 0);
      }
    }
    gGuestCurrent->Rdx = (UINT64)(Value >> 32);
    gGuestCurrent->Rax = (UINT64)(Value & 0xFFFFFFFFul);
  }

  //
  // RDMSR is a 2-byte instruction (0F 32).  Legacy prefixes are
  // illegal on RDMSR, so we always advance by exactly 2.  We still
  // consult VMCS_RO_EXIT_INSTR_LENGTH for safety.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
    InsnLen = 2;
  }
  gGuestCurrent->OrigRip += InsnLen;

  VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
  VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
  VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
  return ExitActionResume;
}

//
// Handle a VM-exit with reason 32 (WRMSR).  The guest's RCX holds the
// MSR address; EDX:EAX is the value being written.  Advance guest RIP
// by 2 bytes.
//
// If the MSR is in our emulated table and AcceptWrite is TRUE, we
// discard the write.  If it is a passthrough MSR that trapped (race),
// propagate the write to the host.  Otherwise, discard the write and
// log - same reasoning as the read path: returning a #GP would crash
// the kernel.
//
EXIT_ACTION
HandleMsrWrite (
  VOID
  )
{
  UINTN              Msr;
  UINT64             Value;
  CONST EMULATED_MSR  *E;
  UINTN              InsnLen;
  UINTN              CpuIndex;

  Msr   = (UINT32)gGuestCurrent->Rcx;   // WRMSR consults ECX only
  Value = ((UINT64)gGuestCurrent->Rdx << 32) |
          ((UINT64)gGuestCurrent->Rax & 0xFFFFFFFFul);
  MsrTraceHot (Msr, TRUE, gGuestCurrent->OrigRip);

  //
  // Resolve the per-CPU MSR bitmap pointer (the BSP path may have a
  // NULL gGuestCurrent->MsrBitmap; we reach into gVmxContext[] for
  // the right per-CPU bitmap).
  //
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }

  //
  // x2APIC virtualization (see HandleMsrRead): forward writes to the real APIC.
  //
  if ((Msr >= 0x800) && (Msr <= 0x8FF) && ApicIsX2ApicMsr ((UINT32)Msr)) {
    ApicTraceAccess ((UINT32)Msr, TRUE, Value, gGuestCurrent->OrigRip);
    //
    // Inter-Processor Interrupts are the one x2APIC MSR class the hypervisor
    // has to see: INIT and SIPI change the target CPU's execution state, and on
    // this CPU class a SIPI delivered to a CPU in VMX non-root is not modelled
    // as a VM exit.  Logging them here is the evidence needed to drive the AP
    // state machine from the sender side (delivery mode in bits 10:8:
    // 0 fixed, 4 NMI, 5 INIT, 6 SIPI; destination in bits 63:32, shorthand in
    // bits 19:18).
    //
    if (Msr == 0x830) {                      // IA32_X2APIC_ICR
      UINT32      Delivery = (UINT32)((Value >> 8) & 0x7);
      UINT32      Vector   = (UINT32)(Value & 0xFF);
      UINT32      Shorthand = (UINT32)((Value >> 18) & 0x3);
      UINT32      DestId   = (UINT32)(Value >> 32);
      UINT64      TargetMask = 0;
      UINT64      KickMask = 0;
      UINT64      SipiKickMask = 0;
      BOOLEAN     OwnSipi  = FALSE;
      BOOLEAN     AllParked = TRUE;
      BOOLEAN     AllOwned = TRUE;
      BOOLEAN     AllSipiClaimed = TRUE;
      UINTN       Targets  = 0;
      UINTN       Ap;
      EFI_STATUS  IpiStatus;
      UINT32      OldState;
      UINT32      IpiNo;
      UINT32      KickNo;

      //
      // xAPIC MMIO blind spot - KNOWN, ACCEPTED LIMITATION of the default
      // platform profile (PcdSse42HvForceX2ApicPlatform = FALSE, V30-H).
      //
      // With that PCD clear the guest's APIC is the physical xAPIC: the MADT
      // keeps the firmware's type-0 entries and the guest programs the real
      // LAPIC page at 0xFEE00000.  An xAPIC ICR store (0xFEE00300) is then an
      // ordinary memory write: this CPU class has no APIC-access
      // virtualization and no EPT, an MMIO store is not an I/O-port access,
      // and no VMCS control intercepts it.  It reaches the physical LAPIC
      // directly, so the hypervisor never sees the INIT/SIPI and this
      // sender-side branch (MSR 0x830) is never entered.
      //
      // What AP bring-up relies on in that profile is therefore the hardware
      // and the firmware, not HandleSipi()'s sender-side model:
      //
      //   * the INIT is delivered by the physical LAPIC (the target takes the
      //     architectural INIT-signal VM exit, reason 3 - HandleInit still
      //     runs, because that exit is mandatory), and
      //   * a SIPI is only delivered by the hardware to a logical processor in
      //     the WAIT_FOR_SIPI activity state; that delivery is exit reason 4,
      //     so HandleSipi() does still run for every CPU this driver parked
      //     there.  A CPU in any other state is not started by a SIPI at all,
      //     firmware or not.
      //
      // What is genuinely lost is the ability to *withhold* or redirect the
      // ICR write: in the x2APIC profile the trapped 0x830 write lets the
      // driver keep a parked AP parked instead of letting a hardware INIT
      // reset its VMX state.  The default profile cannot do that, and it does
      // not need to: the firmware/OS itself only sends INIT-SIPI-SIPI to CPUs
      // it owns, and the driver's own AP park is entered from the INIT/HLT
      // exit that the hardware does raise.  Linux additionally disables
      // x2APIC when interrupt remapping is not available
      // (try_to_enable_x2apic() -> x2apic_disable(): "IRQ remapping doesn't
      // support X2APIC mode"), so it always drives this MMIO window and never
      // reaches the branch below.
      //
      // Closing the blind spot would need shadow page tables for the LAPIC
      // page or APIC-access virtualization, neither of which this target CPU
      // provides.  It is a documented property of the default profile, not a
      // bug to fix here.
      //

      //
      // E2: bound the IPI logging.  On x2APIC every reschedule / TLB-shootdown
      // IPI writes this MSR, so an unconditional DEBUG line turns the
      // 115200-baud host log into the bottleneck.  INIT/SIPI are rare and are
      // the events that matter for AP bring-up: those keep a detailed line for
      // the first few and then once per summary window.  Fixed/NMI IPIs are
      // only counted; the periodic summary reports every class.
      //
      IpiNo = InterlockedIncrement (&mIpiTotal);
      switch (Delivery) {
        case 0:  InterlockedIncrement (&mIpiFixed); break;
        case 4:  InterlockedIncrement (&mIpiNmi);   break;
        case 5:  InterlockedIncrement (&mIpiInit);  break;
        case 6:  InterlockedIncrement (&mIpiSipi);  break;
        default: InterlockedIncrement (&mIpiOther); break;
      }

      //
      // Drive the per-AP state machine from the sender side: INIT puts the
      // target in wait-sipi, SIPI records the vector the trampoline must start
      // at.  Shorthand 0 uses the destination field; 1 is self; 2/3 are
      // all-including-self / all-excluding-self.
      //
      // Presence, not "APIC ID != 0": the BSP's APIC ID may legitimately be 0
      // (it is on this rig) and skipping it left the BSP untracked, while a CPU
      // the firmware did not expose must not be touched at all.  Present is
      // filled from EFI_MP_SERVICES at driver entry (DxeMain.c).
      //
      // Decode the destination exactly the way ApicMsrWrite() will: against
      // the virtual x2APIC (APIC ID + architectural LDR), not against the
      // guest's destination field interpreted as a physical ID.  In cluster
      // x2APIC mode the ICR destination is a logical ID ((cluster << 16) |
      // mask), so the old "ApicId == DestId" test saw no target at all.
      //
      ApicIcrTargetMask (Value, CpuIndex, &TargetMask);

      for (Ap = 0; Ap < SSE42HV_MAX_VCPU; Ap++) {
        BOOLEAN  Hit;

        if (!gVmxContext[Ap].Present) {
          continue;
        }
        Hit = ((TargetMask >> Ap) & 1) != 0;
        if (!Hit) {
          continue;
        }
        Targets++;
        //
        // Is every target a CPU this driver parked in WAIT_FOR_SIPI?  Only then
        // may the guest's INIT be withheld (see the INIT branch below).
        //
        if (!(gVmxContext[Ap].SipiPark && gVmxContext[Ap].VmxOn && Ap != CpuIndex)) {
          AllParked = FALSE;
        }
        //
        // Does the sender-side launch own every target's startup?  A target
        // this driver did not virtualize (or this CPU itself) must still get
        // the guest's ICR write, so the write may only be withheld when the
        // whole destination set is owned - the same all-or-nothing rule the
        // INIT branch applies through AllParked.
        //
        if (!(SSE42HV_SIPI_SENDER_LAUNCH && (Ap != CpuIndex) &&
              gVmxContext[Ap].VmxOn)) {
          AllOwned = FALSE;
        }
        if (Delivery == 5) {                 // INIT
          //
          // An INIT ASSERT starts a new INIT-SIPI sequence.  A plain 32-bit
          // store would be atomic on x86, but the state is also read by the
          // target CPU: use the interlocked exchange so the read-modify-write
          // is explicitly MP-safe.
          //
          // V23-6: ICR bit 14 is the level.  Only an ASSERT (level == 1) is an
          // INIT event; the deassert write that completes a level-triggered
          // INIT must not re-arm the state machine.  Cold boot never noticed
          // because nothing was in flight, but a re-INIT of an already-running
          // AP (state 3) followed by a SIPI would CAS 3 -> 1, let the SIPI
          // claim 1 -> 2 and launch the CPU a second time on top of itself.
          //
          if ((Value & BIT14) != 0) {
            do {
              OldState = gVmxContext[Ap].ApState;
              if (OldState == 3) {
                //
                // Already launched: a live re-INIT does not authorise another
                // INIT-SIPI launch, and the SIPI below must stay a physical
                // no-op for this AP (its state remains 3).
                //
                break;
              }
            } while (InterlockedCompareExchange32 (&gVmxContext[Ap].ApState,
                                                   OldState, 1) != OldState);
          }
        } else if (Delivery == 6) {          // SIPI
          //
          // Only the first SIPI of the INIT-SIPI-SIPI sequence owns the launch:
          // 1 -> 2 is the claim, and state 3 means this AP already launched, so
          // the second SIPI (and any late duplicate) is the architectural no-op.
          // The compare-exchange is also the double-launch guard against a SIPI
          // VM exit: a part that does deliver one advances the state itself, and
          // whoever loses the 2 -> 3 transition must not launch again.
          //
          // The whole sender-side state machine is compiled out when the launch
          // is disabled: with the switch OFF the SIPI must remain a plain
          // forwarded ICR write (the old, verified single-CPU behaviour).
          //
          if (SSE42HV_SIPI_SENDER_LAUNCH) {
            UINT32  PrevState;

            //
            // V34 (audit 2.5): publish the vector BEFORE the 1 -> 2 claim.
            // The target's HandleInit sees state 2 and reads ApLastSipiVector;
            // with the old order (claim, then store) the two CPUs could
            // interleave so that the target read the PREVIOUS vector (0 on the
            // first launch) and started the trampoline at address 0.  A store
            // is ordered before a locked CAS on x86, so this is sufficient
            // publication; the CAS's own result still decides who claims.
            //
            gVmxContext[Ap].ApLastSipiVector = Vector;
            MemoryFence ();
            PrevState = InterlockedCompareExchange32 (&gVmxContext[Ap].ApState,
                                                     1, 2);
            if (PrevState == 1) {
              DEBUG ((DEBUG_INFO,
                      "[Sse42Hv] AP %lu: SIPI 0x%02x claimed 1 -> 2 (vector "
                      "published before the claim)\n",
                      (UINT64)Ap, (UINT32)Vector));
            }
            if (PrevState == 0) {
              //
              // v42 (SIPI sender race, audit P3): state 0 means no INIT was
              // recorded for this target.  That is exactly a single-SIPI OS (or
              // a SIPI to a CPU this driver parked in WAIT_FOR_SIPI without
              // seeing an INIT first).  There is no sender-side kick in this
              // case - the CAS above only claims 1 -> 2 - so the physical ICR
              // write MUST go through: a SIPI delivered to a guest in the
              // WAIT_FOR_SIPI activity state is architectural exit reason 4 and
              // HandleSipi starts it.  Suppressing the write here (the old
              // behaviour, because the target was "owned") lost the CPU: the
              // guest's only wake-up signal was dropped and no kick replaced it.
              //
              AllSipiClaimed = FALSE;
              DEBUG ((DEBUG_INFO,
                      "[Sse42Hv] AP %lu: SIPI 0x%02x with no recorded INIT "
                      "(state 0) - the physical ICR write is forwarded instead "
                      "of suppressed\n", (UINT64)Ap, (UINT32)Vector));
            }
            //
            // Kick on the claiming SIPI and again on the duplicate one while
            // the AP has not launched yet.  The duplicate is architecturally a
            // no-op, but the kick itself is asynchronous with respect to the
            // target: the guest's INIT is forwarded and the AP's reason-3 exit
            // may still be in flight when the first SIPI is handled, in which
            // case a SIPI delivered while the AP is still in HLT is dropped.
            // Re-kicking on the duplicate (state 2 -> still not launched)
            // closes that race; once the AP launches, its state is 3 and the
            // late duplicate kicks nothing.
            //
            if ((PrevState == 1 || PrevState == 2) &&
                (Ap != CpuIndex) && gVmxContext[Ap].VmxOn) {
              //
              // The wake-up depends on how the AP is parked:
              //   * WAIT_FOR_SIPI: the kick is the OS's own signal - a SIPI at
              //     the OS trampoline vector - because a SIPI is the only event
              //     that leaves that state, and it arrives as the reason-4 VM
              //     exit HandleSipi turns into SipiEmulateAndLaunch.  An INIT
              //     delivered to a guest in WAIT_FOR_SIPI is architecturally
              //     held pending and Bochs masks it (measured: the OVMF
              //     firmware-started AP stayed in WAIT_FOR_SIPI and never took
              //     a reason-3 exit, so the OS saw "CPU1 failed to report
              //     alive" with only 1 CPU).
              //   * HLT (no WAIT_FOR_SIPI activity state on this part): a SIPI
              //     is not modelled as a VM exit, so the kick is an INIT, which
              //     always exits and whose HandleInit runs the same launch.
              //
              // The per-AP state is the one its park path actually used:
              // self-started APs follow the raw hardware bit (VmxSetupVmcsGuest
              // and HandleInit's SipiPark branch), firmware-started APs follow
              // the policy bit (HandleInit's generic branch).
              //
              if (gVmxContext[Ap].SipiPark
                    ? gVmxHostBlock.VmxMiscWaitForSipiHw
                    : gVmxHostBlock.VmxMiscWaitForSipiSupported) {
                SipiKickMask |= ((UINT64)1 << Ap);
              } else {
                KickMask |= ((UINT64)1 << Ap);
              }
            }
          }
        }
      }

      //
      // A SIPI whose destination set is entirely owned by the sender-side
      // launch must NOT be delivered physically as well.  Bochs does not model
      // a SIPI delivered to a VMX non-root CPU as a VM exit, so such an AP
      // would start natively at the trampoline vector in its stale firmware
      // context, concurrently with (and racing) the VM86 launch.  That race is
      // what made the "Booting SMP configuration" timeout layout-sensitive.
      // Suppressing for the whole INIT-SIPI-SIPI sequence (not just the
      // claiming SIPI) also keeps the duplicate SIPI from starting the AP.
      //
      // The all-or-nothing test is the point (LV12): a destination set that
      // names a mix of virtualized and non-virtualized CPUs must still be
      // forwarded, because withholding the write would deny the non-virtualized
      // target the interrupt the guest explicitly asked for.  The owned APs are
      // still woken by the kicks above.
      //
      if (Delivery == 6 && Targets != 0 && AllOwned && AllSipiClaimed) {
        OwnSipi = TRUE;
      }

      //
      // An INIT aimed ONLY at CPUs parked in WAIT_FOR_SIPI must not be
      // forwarded either.  The park already IS the post-INIT state (an INIT
      // resets an AP into wait-for-SIPI), and on hardware that latches an INIT
      // received in wait-for-SIPI the pending INIT would reset the AP right
      // after the SIPI that is about to start it.  The state machine above has
      // already recorded the INIT, and the SIPI kick below performs the launch.
      //
      if (Delivery == 5 && Targets != 0 && AllParked) {
        OwnSipi = TRUE;
      }

      //
      // Publish the state transition before the ICR write that can make another
      // CPU act on it (the INIT kick below, or a SIPI VM exit on other hardware).
      // The interlocked state update plus this fence also order
      // ApLastSipiVector, which the target reads only after it wins the 2 -> 3
      // transition.
      //
      MemoryFence ();
      if (!OwnSipi) {
        ApicMsrWrite ((UINT32)Msr, Value);
      } else {
        STATIC UINTN  OwnSipiLogs = 0;
        if (OwnSipiLogs++ < 4) {
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] %a: physical delivery suppressed to %u AP(s) the "
                  "driver owns - the sender-side launch starts this CPU\n",
                  (Delivery == 5) ? "INIT" : "SIPI", (UINT32)Targets));
        }
      }

      //
      // The wake-up kick.  A SIPI the guest sends is not modelled as a VM exit
      // on a HLT-parked CPU on this class, so such an AP is kicked with an INIT
      // (which always exits) and its HandleInit runs the trampoline.  A CPU
      // parked in WAIT_FOR_SIPI is the opposite: a SIPI is the only event that
      // leaves that state, so it is kicked with a SIPI at the OS's own vector
      // and its HandleSipi runs the same SipiEmulateAndLaunch.
      //
      for (Ap = 0; Ap < SSE42HV_MAX_VCPU; Ap++) {
        BOOLEAN  IsSipiKick;

        IsSipiKick = (SipiKickMask & ((UINT64)1 << Ap)) != 0;
        if (!IsSipiKick && (KickMask & ((UINT64)1 << Ap)) == 0) {
          continue;
        }
        //
        // H-3: the launch claim is a CAS on ApState (2 -> 3) won by the AP in
        // HandleInit, and the masks above were computed from the state as it
        // was when this ICR write was decoded.  A kick is only needed while
        // the AP is still parked.  If it has already claimed the launch, an
        // INIT sent now reaches a CPU that is executing in non-root and
        // HandleInit's state-3 branch resets it to 1 - a tear-down of a CPU
        // the guest never asked to reset (ApFreshLaunch only protects the one
        // latched INIT delivered as the first exit).  Re-read the CAS result
        // under the fence above and skip such a kick.
        //
        // Residual window: the AP can claim the launch between this load and
        // the ICR write reaching it.  Closing that needs a per-AP "kick in
        // flight" epoch that HandleInit consumes, i.e. a state-machine change
        // on the 2-CPU bring-up path; see docs/V31_AUDIT_FIXES.md (H-3).  The
        // check below removes the observed duplicate-kick teardown (the kick
        // is sent seconds after the claim on this rig).
        //
        if (gVmxContext[Ap].ApState == 3) {
          STATIC UINTN  mKickSkips = 0;
          mKickSkips++;
          if (mKickSkips <= 4 || (mKickSkips % 256) == 0) {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SIPI: kick to CPU%lu skipped - the AP already "
                    "claimed the launch (state 3, %lu skipped)\n",
                    (UINT64)Ap, (UINT64)mKickSkips));
          }
          continue;
        }
        if (IsSipiKick) {
          IpiStatus = ApicSendSipi (gVmxContext[Ap].ApicId, (UINT8)Vector);
        } else {
          IpiStatus = ApicSendInitIpi (gVmxContext[Ap].ApicId);
        }
        KickNo = InterlockedIncrement (&mIpiKicks);
        if (KickNo <= SSE42HV_IPI_DETAILS || (KickNo % 256) == 0) {
          if (EFI_ERROR (IpiStatus)) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] SIPI: %a kick to CPU%lu (APIC %u) failed: %r - "
                    "the AP cannot be started on this CPU\n",
                    IsSipiKick ? "SIPI" : "INIT",
                    (UINT64)Ap, gVmxContext[Ap].ApicId, IpiStatus));
          } else {
            DEBUG ((DEBUG_INFO,
                    "[Sse42Hv] SIPI: CPU%lu vector=0x%02x recorded -> %a kick to "
                    "APIC %u (sender-side launch, %a park)\n",
                    (UINT64)Ap, Vector, IsSipiKick ? "SIPI" : "INIT",
                    gVmxContext[Ap].ApicId,
                    IsSipiKick ? "WAIT_FOR_SIPI" : "HLT"));
          }
        }
      }

      if ((Delivery == 5 || Delivery == 6) &&
          (IpiNo <= SSE42HV_IPI_DETAILS || (IpiNo % SSE42HV_IPI_SUMMARY) == 0)) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] IPI: ICR=0x%lx mode=%u (%a) vector=0x%lx dest=0x%lx "
                "sh=%u -> %a\n",
                (UINT64)Value, Delivery,
                (Delivery == 0) ? "fixed" : (Delivery == 4) ? "NMI" :
                (Delivery == 5) ? "INIT" : (Delivery == 6) ? "SIPI" : "other",
                (UINT64)Vector, (UINT64)DestId, Shorthand,
                (Delivery == 5) ? "APs wait-sipi" :
                (Delivery == 6) ? "APs sipi-seen" : "no AP state change"));
      }
      if ((IpiNo % SSE42HV_IPI_SUMMARY) == 0) {
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] IPI summary #%lu: fixed=%lu NMI=%lu INIT=%lu SIPI=%lu "
                "other=%lu, %lu AP kick(s) sent\n",
                (UINT64)IpiNo, (UINT64)mIpiFixed, (UINT64)mIpiNmi,
                (UINT64)mIpiInit, (UINT64)mIpiSipi, (UINT64)mIpiOther,
                (UINT64)mIpiKicks));
      }
    } else {
      //
      // Every other x2APIC MSR (TPR, EOI, SVR, LVR, the LVT entries, the
      // timer and the self-IPI) is a plain forward to the real local APIC.
      // The first version of this code moved the single ApicMsrWrite() call
      // into the ICR branch above and thereby dropped these writes: the
      // guest's EOI never reached the APIC, its in-service bit stayed set,
      // and it stopped taking interrupts.  Linux then hung at "Booting SMP
      // configuration:" because the CPU-up timeout - which needs timer
      // interrupts - could never expire, while the single-CPU baseline
      // continues after that timeout.  Forward them here, unchanged.
      //
      //
      // v53 (audit F-15): TPR is the one forwarded register whose value the
      // exit path also snapshots.  Keep the CR8 shadow in step with the real
      // TPR the forward just wrote, or the pre-resume CR8 restore (see
      // VmxExit.c) puts the OLD priority class back and the guest's TPR write
      // is lost.  CR8 = TPR[7:4].
      //
      // v53 bisect note: the forward must stay UNCONDITIONAL - an earlier
      // version of this edit only called ApicMsrWrite for TPR and silently
      // dropped EOI/SVR/LVT/timer writes, which stopped the firmware's timer
      // interrupts and the OS from ever being booted on the x2APIC rig.
      //
      (VOID)ApicMsrWrite ((UINT32)Msr, Value);
      if (Msr == 0x808) {
        VmxUpdateGuestCr8Shadow ((Value >> 4) & 0xF);
      }
    }
    if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
      InsnLen = 2;
    }
    gGuestCurrent->OrigRip += InsnLen;
    VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
    VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
    VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
    return ExitActionResume;
  }
  {
    CONST INTERCEPT_MSR  *I = MsrFindIntercept ((UINT32)Msr);
    if (I != NULL) {
      if (I->ReadOnly) {
        //
        // v48 (audit M-05): architecturally faithful write policy instead of
        // "silently accept everything":
        //   * MCG_CAP is read-only on every part -> #GP(0).
        //   * FEATURE_CONTROL is writable until its LOCK bit is set; the guest
        //     reads the real (firmware-locked) value, so a write must #GP.
        //     If a platform leaves it unlocked, keep discarding the write (the
        //     guest cannot be allowed to enable/lock real VMX behind the
        //     hypervisor's back) and say so once.
        //   * BIOS_UPDT_TRIG is write-only and must never reach microcode ->
        //     swallow it deliberately.
        // RIP is not advanced for a #GP; the helper leaves it at the WRMSR.
        //
        if (I->FaultOnWrite) {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] WRMSR 0x%08lx (%a) is architecturally read-only - "
                  "delivering #GP(0)\n", (UINT64)Msr, I->Name));
          return VmxInjectGuestGp0 ();
        }
        if (I->FaultIfLocked) {
          UINT64  Fc = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
          if ((Fc & BIT0) != 0) {
            DEBUG ((DEBUG_ERROR,
                    "[Sse42Hv] WRMSR FEATURE_CONTROL 0x%016lx rejected: the "
                    "register is locked (0x%lx) - delivering #GP(0)\n",
                    Value, Fc));
            return VmxInjectGuestGp0 ();
          }
        }
#if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_VERBOSE,
                "[Sse42Hv] WRMSR 0x%08lx (%a) <- 0x%016lx (write-only/read-only; "
                "discarded)\n",
                (UINT64)Msr, I->Name, Value));
#endif
      } else {
        EFI_STATUS  S = MsrWriteGuestShadow ((UINT32)Msr, CpuIndex, Value);
        if (S == EFI_INVALID_PARAMETER) {
          //
          // The value is not canonical for a canonical-address MSR.  Real
          // hardware raises #GP(0) and leaves the MSR unchanged; the shadow
          // check above already ran before any state was touched.  Deliver the
          // fault with guest RIP still at the WRMSR (no advance!).
          //
          return VmxInjectGuestGp0 ();
        }
        if (S == EFI_SUCCESS) {
#if SSE42HV_TRACE_EXITS
          DEBUG ((DEBUG_VERBOSE,
                  "[Sse42Hv] WRMSR 0x%08lx (%a) <- 0x%016lx (intercept shadow)\n",
                  (UINT64)Msr, I->Name, Value));
#endif
        }
      }
      if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
        InsnLen = 2;
      }
      gGuestCurrent->OrigRip += InsnLen;
      VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
      VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
      VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
      return ExitActionResume;
    }
  }

  E = MsrFindEmulated ((UINT32)Msr);
  if (E != NULL) {
    if (E->AcceptWrite) {
#if SSE42HV_TRACE_EXITS
      DEBUG ((DEBUG_VERBOSE,
              "[Sse42Hv] WRMSR 0x%08lx (%a) <- 0x%016lx (discarded)\n",
              (UINT64)Msr, E->Name, Value));
#endif
    } else {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] WRMSR 0x%08lx (%a) <- 0x%016lx (REFUSED)\n",
              (UINT64)Msr, E->Name, Value));
      //
      // The only effect of refusing is that we don't propagate the
      // write to the host.  We do NOT inject #GP - the guest would
      // treat it as a fatal MSR-write error.
      //
    }
  } else {
    //
    // Not in our emulated table.  If the WRITE bit is CLEAR (pass-through),
    // propagate to the host.  Else discard with a warning.
    //
    // The WRITE half of the bitmap is the only correct source here: this
    // function was reached through a WRMSR exit, so the write bit is what
    // decided to trap.  Reading the READ half instead (the old bug) happens to
    // agree today only because MsrBitmapSetup programs both halves
    // identically; it would silently pass a write-trapped, read-passthrough
    // MSR through to the host MSR.
    //
    UINT8  *Bitmap = NULL;

    if (CpuIndex < SSE42HV_MAX_VCPU) {
      Bitmap = gVmxContext[CpuIndex].MsrBitmap;
    }

    if (Bitmap != NULL &&
        !MsrBitmapTrapsOnWrite (Bitmap, (UINT32)Msr)) {
      //
      // H2 (v0.25.8): pre-validate before the bare AsmWriteMsr64.
      // A #GP on WRMSR is recovered by VmxHostGpHandler (it skips
      // the instruction and the write is simply lost), but the
      // pre-validation avoids the exception entirely and logs the
      // discarded write for diagnosis.
      //
      if (MsrIsPlausiblyPresent ((UINT32)Msr)) {
        //
        // V29: dedicated wrapper whose WRMSR is the recoverable #GP range (see
        // VmxHostGpHandler).  AsmWriteMsr64 here would fault inside BaseLib and
        // the root handler would (correctly) refuse to recover.
        //
        // V31 (C-3): the wrapper's #GP recovery used to skip the instruction and
        // return as if the write had happened.  Silicon rejected it, so the
        // guest must see what a rejection means: a #GP(0) on the WRMSR itself.
        // Reporting success here made a per-AP MTRR/PAT/perf write diverge
        // silently between cores, which is delayed coherency corruption with
        // parameters that make no sense.  Clear the per-CPU flag, execute the
        // write, and if the flag came back set deliver the fault.
        //
        if (CpuIndex < SSE42HV_MAX_VCPU) {
          mMsrWriteGpFault[CpuIndex] = 0;
        }
        //
        // The wrapper stores the flag through the index it is given, so never
        // hand it an out-of-range one (an unresolved APIC ID has no slot).  A
        // clamp to 0 is safe: the caller below only *reads* the flag when its
        // own index is valid.
        //
        VmxMsrPassThroughWrite ((UINT32)Msr, Value,
                                (CpuIndex < SSE42HV_MAX_VCPU) ? (UINT32)CpuIndex : 0);
        if ((CpuIndex < SSE42HV_MAX_VCPU) && (mMsrWriteGpFault[CpuIndex] != 0)) {
          mMsrWriteGpFault[CpuIndex] = 0;
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] WRMSR 0x%08lx <- 0x%016lx: the CPU rejected the "
                  "write (#GP) - delivering #GP(0) to the guest, RIP not "
                  "advanced\n",
                  (UINT64)Msr, Value));
          //
          // Guest RIP is not advanced: VmxInjectGuestGp0 reports the fault
          // against the WRMSR itself, exactly as the architecture does.
          //
          return VmxInjectGuestGp0 ();
        }
#if SSE42HV_TRACE_EXITS
        DEBUG ((DEBUG_VERBOSE,
                "[Sse42Hv] WRMSR 0x%08lx <- 0x%016lx (host)\n",
                (UINT64)Msr, Value));
#endif
      } else {
        //
        // V41/P2: absent MSR -> #GP(0), with the deviation allowlist the only
        // way to answer "discarded" instead.
        //
        CONST CHAR8  *Why = "not in known-present list";

        if (MsrDeviationAllows ((UINT32)Msr, TRUE, &Why)) {
          MsrLogUnknown (TRUE, (UINT32)Msr, Value, Why);
        } else {
          return MsrUnknownGp (TRUE, (UINT32)Msr, Value);
        }
      }
    } else {
      CONST CHAR8  *Why = "not in table";

      if (MsrDeviationAllows ((UINT32)Msr, TRUE, &Why)) {
        MsrLogUnknown (TRUE, (UINT32)Msr, Value, Why);
      } else {
        return MsrUnknownGp (TRUE, (UINT32)Msr, Value);
      }
    }
  }

  //
  // WRMSR is a 2-byte instruction (0F 30).  No legacy prefixes legal.
  //
  if (VmxRead (VMCS_RO_EXIT_INSTR_LENGTH, &InsnLen) != EFI_SUCCESS || InsnLen == 0) {
    InsnLen = 2;
  }
  gGuestCurrent->OrigRip += InsnLen;

  VmxWrite (VMCS_GUEST_RIP,    gGuestCurrent->OrigRip);
  VmxWrite (VMCS_GUEST_RFLAGS, gGuestCurrent->OrigRflags);
  VmxWrite (VMCS_GUEST_RSP,    gGuestCurrent->OrigRsp);
  return ExitActionResume;
}