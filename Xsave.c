/** @file
  XSAVE / XRSTOR / XGETBV / XSETBV software emulator.

  WHY THIS FILE EXISTS
  --------------------

  The host is a Core 2 class CPU (family 6 model 0xF/0x16/0x17/0x1A/
  0x1D/0x1F).  These parts predate the XSAVE architecture entirely:
  they have no XSAVE / XRSTOR / XGETBV / XSETBV instructions, no XCR0,
  and no CPUID.0DH leaf.  Windows 11 25H2 requires XSAVE+OSXSAVE and
  stops before the kernel without them, so this driver advertises both
  and emulates the four instructions here.  Because the host lacks the
  hardware we cannot delegate - every byte of the XSAVE area is built by
  hand.

  WHAT IS PROMISED, AND ONLY THAT
  -------------------------------

  CPUID.01H:ECX[26] (XSAVE) is set, and CPUID.0DH enumerates exactly the
  state this file implements (see Cpuid.c):

    * XCR0 supported mask 0x3 - x87 (bit 0) and SSE (bit 1) state only;
    * a 576-byte standard-format area (the 512-byte legacy FXSAVE64
      region plus the 64-byte XSAVE header);
    * CPUID.0DH sub-leaf 1 EAX bit 0 = XSAVEOPT, which XsaveSave handles.

  AVX and everything above it stay hidden in CPUID, and XSETBV of XCR0
  bit 2/3 (or any other unsupported bit) raises #GP: the host has no
  YMM/ZMM register file, and an OS that set a bit we cannot preserve
  would later restore a lie into registers that do not exist.  OSXSAVE
  (CPUID.01H:ECX[27]) follows the guest's virtual CR4.OSXSAVE via the CR4
  read shadow, and every XSAVE-family instruction traps as #UD on this
  CPU (exception-bitmap intercept), which is what dispatches here.

  STATE MODEL
  -----------

  The only XSAVE state this driver can track is the x87 FPU / MMX file and
  the 16 XMM registers.  The XMM file is spilled to gGuest by the VM-exit
  trampoline (gGuestCurrent->Xmm[0..7]); the x87/MMX/MXCSR state stays in
  the live FPU, which VMX never swaps, so the live FPU is the guest's x87
  state at all times (see the state-model comment further down).  We
  therefore report guest XCR0 = 0x3 (x87 + SSE state) once the OS has
  enabled SSE with XSETBV, and refuse to let it set bit 2 (AVX).

  XSAVE AREA LAYOUT (the 576-byte standard area we report)
  -------------------------------------------------------

    Offset  Size  Field
    0x000   512   Legacy region (identical to FXSAVE64 area):
                       0x000-0x01F  x87 environment and MXCSR
                       0x020-0x09F  x87/MMX register data
                       0x0A0-0x19F  XMM0..XMM15 (in 64-bit FXSAVE format)
                       0x1A0-0x1FF  reserved
    0x200   64    XSAVE header:
                       0x200  XSTATE_BV  (which state components are valid)
                       0x208  COMP_BV    (only used by XSAVEOPT / compaction)
                       0x210-0x23F  reserved
    0x240   --    (would be the AVX region, but we never report it)

  Total reported size: 576 bytes (0x240).  This matches what Windows
  expects to see in CPUID.0DH:EBX when XCR0 = 0x3.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include "Emulator.h"
#include "Vmx.h"
#include "Internal.h"

//
// XCR0 bits we accept from the guest.
//
#define XCR0_X87    BIT0     // x87 + MMX state
#define XCR0_SSE    BIT1     // XMM state
#define XCR0_AVX    BIT2     // AVX YMM high bits (REJECTED on this host)
#define XCR0_MASK_SUPPORTED  (XCR0_X87 | XCR0_SSE)

//
// XSAVE-area layout offsets.
//
#define XSAVE_LEGACY_SIZE   512u
#define XSAVE_HEADER_OFFSET 512u
#define XSAVE_HEADER_SIZE   64u
#define XSAVE_TOTAL_SIZE    (XSAVE_LEGACY_SIZE + XSAVE_HEADER_SIZE)
#define XSAVE_XSTATE_BV_OFF 0x200u
#define XSAVE_COMP_BV_OFF   0x208u

//
// Per-vCPU XCR0 (extended control register 0).  Architectural reset
// state is x87-only (bit 0).  Windows enables SSE state with XSETBV
// after checking CPUID.(D,0) and setting the virtual CR4.OSXSAVE bit.
//
STATIC UINT64  mGuestXcr0PerCpu[SSE42HV_MAX_VCPU];

//
// Test hook (V41/D): record every XSAVE-area offset the emulation reads or
// writes.  The architectural access set *is* the contract that XSAVE/XRSTOR
// with RFBM = 0 must not touch the legacy region, and a boot KAT can observe
// it directly instead of relying on a rig with a PROT_NONE page (which a DXE
// driver cannot create without editing the live firmware page tables).
//
#define XSAVE_ACCESS_READ   0x01u
#define XSAVE_ACCESS_WRITE  0x02u
STATIC BOOLEAN  mXsaveAccessLog;
STATIC UINT8    mXsaveAccess[XSAVE_TOTAL_SIZE];

VOID
XsaveTestAccessLogReset (
  VOID
  )
{
  ZeroMem (mXsaveAccess, sizeof (mXsaveAccess));
  mXsaveAccessLog = TRUE;
}

VOID
XsaveTestAccessLogStop (
  VOID
  )
{
  mXsaveAccessLog = FALSE;
}

UINT8
XsaveTestAccessLogGet (
  IN UINTN  Offset
  )
{
  if (Offset >= XSAVE_TOTAL_SIZE) {
    return 0;
  }
  return mXsaveAccess[Offset];
}

STATIC
EFI_STATUS
XsaveGuestRead (
  IN  UINT64  Base,
  IN  UINTN   Offset,
  OUT VOID   *Buffer,
  IN  UINTN   Length
  )
{
  if (mXsaveAccessLog) {
    for (UINTN i = 0; i < Length && (Offset + i) < XSAVE_TOTAL_SIZE; i++) {
      mXsaveAccess[Offset + i] |= XSAVE_ACCESS_READ;
    }
  }
  return EmulatorReadGuestMemory (Base + Offset, Buffer, Length);
}

STATIC
EFI_STATUS
XsaveGuestWrite (
  IN UINT64  Base,
  IN UINTN   Offset,
  IN CONST VOID  *Buffer,
  IN UINTN   Length
  )
{
  if (mXsaveAccessLog) {
    for (UINTN i = 0; i < Length && (Offset + i) < XSAVE_TOTAL_SIZE; i++) {
      mXsaveAccess[Offset + i] |= XSAVE_ACCESS_WRITE;
    }
  }
  return EmulatorWriteGuestMemory (Base + Offset, Buffer, Length);
}

STATIC
UINTN
XsaveCurrentCpuIndex (
  VOID
  )
{
  UINTN  CpuIndex;
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    CpuDeadLoop ();
    return 0; // unreachable; prevents compiler from assuming a value
  }
  return CpuIndex;
}

STATIC
UINT64 *
XsaveCurrentXcr0 (
  VOID
  )
{
  UINT64  *Value;
  Value = &mGuestXcr0PerCpu[XsaveCurrentCpuIndex ()];
  // Architectural reset value: x87 is enabled; the OS enables SSE
  // state with XSETBV after it has established the OSXSAVE contract.
  if (*Value == 0) {
    *Value = XCR0_X87;
  }
  return Value;
}

#define mGuestXcr0  (*XsaveCurrentXcr0 ())

//
// Reset one CPU's XCR0 to its architectural reset value (x87 only).
//
// XCR0 is reset by a power-on RESET - and only by a RESET.  INIT does NOT touch
// XCR0 (or IA32_XSS); the SDM's INIT description lists the internal state it
// resets and XCR0 is not part of it, and Bochs' init.cc resets XCR0 only on
// RESET.  This per-CPU shadow is plain memory and does not reset itself, so the
// one place the driver must mirror the architecture is the platform reset that
// precedes an S3 resume: after it the CPU really does read XCR0 = 0x1, and a
// stale 0x3 in the shadow would let the guest assume state that no longer
// exists.
//
// Called from both S3 re-arm entries (S3Resume.c) and MUST NOT be called from
// the INIT exit handler: doing that demoted a guest that had established
// XCR0 = 0x3 behind its back, and every later XSAVE then computed RFBM = 1 and
// skipped the XMM state (V26-1).  The caller passes the logical CPU index;
// out-of-range is a no-op so a stale/unknown CPU can never index the array.
//
VOID
XsaveResetCpu (
  IN UINTN  CpuIndex
  )
{
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return;
  }
  mGuestXcr0PerCpu[CpuIndex] = XCR0_X87;
}

//
// Scratch FXSAVE area used to produce / consume the legacy region of an
// XSAVE area.  AsmFxSave/AsmFxRestore take an IA32_FX_BUFFER* (not a raw
// UINT8*), so we declare it as such.  Aligned to 16 bytes as FXSAVE
// requires.  "mFxArea" is per CPU and reused across calls; nothing reads it
// between calls.
//
STATIC
IA32_FX_BUFFER  mFxAreaPerCpu[SSE42HV_MAX_VCPU] __attribute__((aligned (16)));

#define mFxArea  (mFxAreaPerCpu[XsaveCurrentCpuIndex ()])

//
// FP/SSE state model - read this before changing any FXSAVE below.
//
// VMX does not switch x87/SSE state on VM entry/exit: those registers are not
// in the guest/host state area, so the live FPU always holds the GUEST's
// state.  That is deliberate here.  The guest is the continuation of the
// thread that executed VMLAUNCH (the trampoline restores the caller's
// registers and jumps into it), so the guest's initial FP state is exactly the
// caller's, and the root-mode exit handler keeps no x87/SSE values of its own.
// There is therefore no separate "host FPU state" to save before VMLAUNCH for
// this design.
//
// What the area below IS for: root-mode handler code may execute library code
// that uses SSE (and, on a differently configured build, MMX, which aliases
// the x87 stack).  The XMM registers are spilled to and restored from
// gGuest by the VM-exit trampoline, but x87/MXCSR have no such copy.  The
// dispatcher therefore snapshots the live FPU into this per-CPU area at exit
// entry and reinstates it before VMRESUME, so the guest resumes with the
// x87/MXCSR value it had at exit regardless of what the handler executed.
//
// The names say "guest", not "host": the area holds the guest's state.  A true
// host-state save would have to run before VMLAUNCH (inside
// VmxAsm_sysv.S / VmxAsm_ms.S, which own the VMLAUNCH instruction), pair with
// a restore when the guest finally returns to host context, and carry a
// separate guest x87 image through every exit.  That is a redesign rather
// than a fix, it is not needed for the "guest is the launching thread" model,
// and it would be required if a guest were ever launched from a context other
// than the one it returns to.
//
STATIC
IA32_FX_BUFFER  mGuestFxAreaPerCpu[SSE42HV_MAX_VCPU] __attribute__((aligned (16)));

/**
  TRUE when the current guest instruction is executing in 64-bit mode (CS.L=1).

  This is ONE of the two independent layout decisions:

    * XMM8..XMM15 (legacy-region bytes 0x120..0x19F) exist only in 64-bit mode.
      SDM Vol. 1 13.4.1: "Bytes 415:288 are used for the registers XMM8-XMM15.
      These fields are used only in 64-bit mode. Executions of XSAVE and
      XSAVEOPT outside 64-bit mode do not write to these bytes; executions of
      XRSTOR outside 64-bit mode do not read these bytes and do not update
      XMM8-XMM15."
    * The x87 pointer format (32-bit FIP/FCS/FDP/FDS vs 64-bit FIP/FDP) follows
      the instruction's REX.W prefix - "Like FXRSTOR and FXSAVE, the memory
      format used for x87 state depends on a REX.W prefix" (XSAVE/XRSTOR
      instruction pages, Vol. 2A).  That decision is made by the caller and is
      deliberately NOT derived from this function: XSAVE64 is only encodable in
      64-bit mode, but plain XSAVE in 64-bit mode produces the 32-bit x87
      layout while still saving XMM8..XMM15.  Coupling the two (the old code
      did) got both cases wrong.  V41/C.

  The mode comes from the decoder, which EmulatorEmulate sets from the guest's
  CS access rights before every instruction.  Before the first instruction (the
  KAT harness, DXE self-test) the mode defaults to 64-bit, which is what the
  driver itself runs in.
**/
STATIC
BOOLEAN
XsaveGuestIn64BitMode (
  VOID
  )
{
  return (BOOLEAN)(EmulatorGetDecodeMode () == X86_DECODE_MODE_64);
}


//
// Snapshot the guest's live FPU/SSE state at VM-exit entry, before any
// root-mode code can touch it.  Called first thing in VmxExitDispatch.
//
VOID
XsaveGuestFpuSave (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = XsaveCurrentCpuIndex ();
  //
  // V32/B4: FXSAVE64, not EDK II's AsmFxSave (the 32-bit legacy form).  VMX
  // does not switch x87 state, so this is the guest's live state; the 32-bit
  // form would silently truncate FIP/FDP to 32 bits and the next VM entry
  // would resume with the truncated values.
  //
  VMX_BENCH_OP (VmxBenchOpFxSave);
  VmxFxSave64 (&mGuestFxAreaPerCpu[CpuIndex]);
}

//
// Reinstate the snapshot taken at VM-exit entry, just before VMRESUME.  This
// is what makes the guest's x87/MXCSR state survive the handler; the XMM
// registers are restored separately, from gGuest, by the trampoline.
//
VOID
XsaveGuestFpuRestore (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = XsaveCurrentCpuIndex ();
  VMX_BENCH_OP (VmxBenchOpFxRestore);
  VmxFxRestore64 (&mGuestFxAreaPerCpu[CpuIndex]);
}

//
// MXCSR accessors for the SSE4.1 floating-point emulators (ROUNDPS/PD/SS/SD,
// DPPS, DPPD).  The value lives in the FXSAVE snapshot, so an emulated
// instruction sees the guest's rounding mode and its flag updates reach the
// guest through the restore above.  Outside VMX operation there is no guest
// snapshot (and no guest): report the architectural reset value, ignore
// writes, and let the KAT harness supply its own MXCSR through
// EmulatorSetTestMxcsr().
//
UINT32
XsaveGetGuestMxcsr (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return 0x1F80;
  }
  if (!gVmxContext[CpuIndex].VmxOn) {
    return 0x1F80;
  }
  // MXCSR lives at offset 0x18 of the FXSAVE image (SDM Vol. 1, 10.5.1).
  return *(UINT32 *)(mGuestFxAreaPerCpu[CpuIndex].Buffer + 0x18);
}

/**
  Update the guest's MXCSR shadow.

  V38A: MXCSR bits 31:16 are reserved (SDM Vol. 1 10.2.3, MXCSR).  LDMXCSR,
  FXRSTOR and XRSTOR raise #GP(0) when a reserved bit is set, and the
  architecture never produces such a value.  The internal setter still has to
  reject it: it is the single write point for the shadow, and a garbage value
  here would be loaded into the live MXCSR by the resume path (where a #GP
  would land in the fatal root handler) and would also defeat the legacy-SSE
  m128 alignment check that bit 17 used to suppress (V38A removed that
  non-architectural "MM" behaviour).

  @param[in] Mxcsr  Candidate MXCSR value; bits 31:16 must be clear.

  @retval EFI_SUCCESS            Value accepted (stored, or ignored outside
                                 VMX operation where there is no guest shadow).
  @retval EFI_INVALID_PARAMETER  Reserved bit set: the guest-visible write that
                                 produced it must be a #GP.
**/
EFI_STATUS
XsaveSetGuestMxcsr (
  IN UINT32  Mxcsr
  )
{
  UINTN  CpuIndex;

  //
  // Checked BEFORE the "no guest here" early return so the KAT harness can
  // exercise the architectural rejection without VMX.
  //
  if ((Mxcsr & 0xFFFF0000u) != 0) {
    return EFI_INVALID_PARAMETER;
  }
  CpuIndex = VmxGetCurrentCpuIndex ();
  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return EFI_UNSUPPORTED;
  }
  if (!gVmxContext[CpuIndex].VmxOn) {
    return EFI_UNSUPPORTED;
  }
  *(UINT32 *)(mGuestFxAreaPerCpu[CpuIndex].Buffer + 0x18) = Mxcsr;
  return EFI_SUCCESS;
}

//
// Public accessors used by Cpuid.c to report the guest's view of the
// XSAVE state.
//
UINT64
XsaveGetGuestXcr0 (
  VOID
  )
{
  return mGuestXcr0;
}

//
// Core XSETBV logic, parameterised on the source of EDX:EAX/ECX.
//   Selector   - ECX value (must be 0 for XCR0)
//   Value      - EDX:EAX packed 64-bit value the guest wants to write
//
// Returns EFI_SUCCESS or EFI_DEVICE_ERROR (the latter means the guest
// would have taken #GP - CPL != 0, bit 0 cleared, or unsupported selector).
//
STATIC
EFI_STATUS
XsaveXsetbvCore (
  UINT32  Selector,
  UINT64  Value
  )
{
  //
  // V26-2: XSETBV is a ring-0 instruction.  The SDM's #GP(0) list starts with
  // "if the current privilege level is not 0" (real-address mode is CPL 0, so
  // it is allowed).  The #UD intercept that dispatches here fires at every
  // CPL, so without this check a ring-3 guest executing 0F 01 D1 would rewrite
  // XCR0 - a privileged write the architecture never lets it make.  A VM86
  // task counts as CPL 3 (same rule as EmulatorGetPagingState), so it faults
  // here too; the SDM lists XSETBV as #UD in VM86, a distinction no guest this
  // driver supports can observe.
  //
  if (EmulatorGuestCpl () != 0) {
    return EFI_DEVICE_ERROR;     // would #GP(0)
  }
  if (Selector != 0) {
    return EFI_DEVICE_ERROR;     // would #GP
  }

  //
  // SDM rule: XCR0[0] (x87) must always remain 1 once set.  We enforce
  // it here too - if the guest tries to clear bit 0, #GP.
  //
  if ((Value & XCR0_X87) == 0) {
    return EFI_DEVICE_ERROR;
  }

  // Setting an XCR0 bit that CPUID does not advertise causes #GP.
  // Do not silently mask unsupported bits; Windows relies on this
  // architectural validation when building its processor state mask.
  if ((Value & ~((UINT64)XCR0_MASK_SUPPORTED)) != 0) {
    return EFI_DEVICE_ERROR;
  }
  if ((Value & XCR0_SSE) != 0 && (Value & XCR0_X87) == 0) {
    return EFI_DEVICE_ERROR;
  }
  mGuestXcr0 = Value;

  DEBUG ((DEBUG_VERBOSE,
          "[Sse42Hv] XSETBV: requested 0x%lx, accepted 0x%lx\n",
          Value, mGuestXcr0));

  return EFI_SUCCESS;
}

//
// VM-exit reason 55 handler.  Called when the host has XSAVE hardware
// and the guest's XSETBV trapped directly to VMX root (rather than
// #UD-ing).  Reads EDX:EAX and ECX from the saved guest GPR state,
// applies the same logic the #UD path uses, and advances guest RIP
// past the XSETBV (3 bytes: 0F 01 D1).
//
EFI_STATUS
XsaveHandleXsetbvExit (
  VOID
  )
{
  UINT32  Selector;
  UINT64  Value;
  EFI_STATUS  Status;

  Selector = (UINT32)gGuestCurrent->Rcx;
  Value    = (gGuestCurrent->Rdx << 32) | (gGuestCurrent->Rax & 0xFFFFFFFFu);

  Status = XsaveXsetbvCore (Selector, Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // XSETBV is 3 bytes (0F 01 D1), no ModR/M, no immediates.  On a host
  // that lacks XSAVE hardware, the #UD path computes the same length
  // via the decoder; here we hard-code it.
  //
  gGuestCurrent->OrigRip += 3;
  return EFI_SUCCESS;
}

//
// XGETBV (0F 01 D0) - return the value of an extended control
// register into EDX:EAX.  ECX selects the register:
//   ECX == 0 -> XCR0
//   else     -> #GP (we leave the guest's EAX/EDX untouched and
//               return EFI_DEVICE_ERROR; caller injects #GP).
//
// V26-2: ECX == 1 is NOT valid here.  It would select XSS, but XGETBV with
// ECX = 1 is architecturally available only when CPUID.(EAX=0DH,ECX=1):EAX[2]
// (XG1) is 1 - and this driver reports that bit as 0 because it implements no
// supervisor state (no XSAVES, no IA32_XSS).  The SDM's XGETBV #GP list spells
// this out: "If an invalid XCR is specified in ECX (includes ECX = 1 if
// CPUID.(EAX=0DH,ECX=1):EAX.XG1[bit 2] = 0)".  Returning 0 instead let a guest
// read a non-existent XCR silently.
//
// Returns EFI_SUCCESS or EFI_DEVICE_ERROR.
//
/**
  v53 (audit F-13) / v56 (audit H-1): architectural validity of XGETBV.

  XGETBV is NOT a ring-0 instruction.  The SDM's #GP list for XGETBV is
  "if an invalid XCR is specified in ECX (includes ECX = 1 if
  CPUID.(EAX=0DH,ECX=1):EAX.XG1[bit 2] = 0)" - it has no CPL condition, and
  ring-3 XGETBV(0) is how glibc/OpenSSL probe AVX.  The v53 F-13 "fix"
  imported XSETBV's "#GP if CPL != 0" rule into this function and made every
  ring-3 XGETBV a spurious #GP (a Linux user process dies).  The CPL check
  belongs to XSETBV only (XsaveXsetbvCore keeps it).  This function therefore
  validates the selector and nothing else; the boot KAT runs the real
  instruction at CPL 3 to keep the mistake from coming back.

  @param[in] Selector  ECX (the XCR index).

  @retval EFI_SUCCESS        XGETBV(Selector) would succeed.
  @retval EFI_DEVICE_ERROR   it would take #GP(0).
**/
EFI_STATUS
XsaveXgetbvAllowed (
  IN UINT32  Selector
  )
{
  if (Selector != 0) {
    return EFI_DEVICE_ERROR;     // XSS (ECX=1) is not advertised; others absent
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
XsaveXgetbv (
  X86_DECODED_INSN  *In
  )
{
  UINT32  Selector;
  EFI_STATUS  Status;

  if (In->Map != 2 || In->Opcode != 0x01) {
    return EFI_UNSUPPORTED;
  }
  //
  // The decoder treats the trailing D0/D1 byte as a ModR/M with
  // Mod=3, Reg=2, Rm=0 (XGETBV) or Rm=1 (XSETBV).
  //
  if (In->Mod != 3 || In->Reg != 2) {
    return EFI_UNSUPPORTED;
  }
  if (In->Rm != 0) {
    return EFI_UNSUPPORTED;     // not XGETBV
  }

  //
  // v53 (audit F-13): the wrong-CPL claim is gone - see XsaveXgetbvAllowed.
  // XGETBV is legal at every CPL; the #UD intercept fires at every CPL and
  // only ECX selects the register.
  //
  Selector = X86GetGpr32 (REG_RCX);
  Status   = XsaveXgetbvAllowed (Selector);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  X86SetGpr64 (REG_RAX, mGuestXcr0 & 0xFFFFFFFFu);
  X86SetGpr64 (REG_RDX, mGuestXcr0 >> 32);
  return EFI_SUCCESS;
}

//
// XSETBV (0F 01 D1) - set XCR0 from EDX:EAX.  ECX must be 0; any
// unsupported selector or XCR0 bit causes #GP.  We advertise only
// x87 and SSE state, so a request to enable AVX is architecturally
// rejected rather than silently masking an unsupported component.
//
STATIC
EFI_STATUS
XsaveXsetbv (
  X86_DECODED_INSN  *In
  )
{
  UINT32  Selector;
  UINT64  Value;

  if (In->Map != 2 || In->Opcode != 0x01) {
    return EFI_UNSUPPORTED;
  }
  if (In->Mod != 3 || In->Reg != 2) {
    return EFI_UNSUPPORTED;
  }
  if (In->Rm != 1) {
    return EFI_UNSUPPORTED;     // not XSETBV
  }

  Selector = X86GetGpr32 (REG_RCX);
  Value = (X86GetGpr64 (REG_RDX) << 32) | (X86GetGpr32 (REG_RAX) & 0xFFFFFFFFu);

  return XsaveXsetbvCore (Selector, Value);
}

//
// Build the legacy region (bytes 0..511) of an XSAVE area from the
// current x87 + XMM state.  We do this by issuing FXSAVE64 on the
// host into a scratch buffer, then copying the XMM0..XMM15 fields
// over the FXSAVE result.
//
// V32/B4: FXSAVE64 (not EDK II's legacy 32-bit AsmFxSave) captures the full
// 64-bit FIP/FDP and XMM8..XMM15.
//
// V41/C: two independent conversions from that 64-bit image:
//   * the x87 pointer format follows the instruction's REX.W (RexW parameter):
//     32-bit form -> FIP at 0x08, FCS at 0x0C, FDP at 0x10, FDS at 0x14;
//     64-bit form -> FIP at 0x08 (64-bit), FDP at 0x10 (64-bit).
//     The old conversion wrote FDP to 0x0C (over FCS) and left 0x10 zero - the
//     audit's witness: FDP low dword 0x55667788 appeared at 0x0C.
//   * XMM8..XMM15 are written only in 64-bit mode.  They are not zeroed
//     either: outside 64-bit mode XSAVE simply does not write those bytes.
//
STATIC
VOID
XsaveBuildLegacy (
  OUT UINT8    *Dest,     // 512 bytes
  IN  BOOLEAN   RexW
  )
{
  UINT8    Xmm[16];
  UINT64   Fip64;
  UINT64   Fdp64;
  UINT32   Fip32;
  UINT32   Fdp32;
  BOOLEAN  Guest64 = XsaveGuestIn64BitMode ();

  //
  // Issue FXSAVE64 against the live FPU.  Per the state model above, the live
  // FPU holds the guest's x87/MMX state (VMX never swaps it), so this is the
  // guest's x87 state - not a "host" copy of anything else.  The destination
  // must be 16-byte aligned (mFxArea is).
  //
  VmxFxSave64 (&mFxArea);

  //
  // Copy the legacy region verbatim.  This includes FCW/FSW/FTW/FOP/
  // FIP/FDP and the guest's current ST0..ST7, which is exactly what the
  // guest would have saved itself.
  //
  CopyMem (Dest, &mFxArea, XSAVE_LEGACY_SIZE);

  if (!RexW) {
    //
    // 32-bit x87 layout (REX.W = 0): FIP at 0x08, FCS at 0x0C, FDP at 0x10,
    // FDS at 0x14 - all 32-bit.  FXSAVE64 produced FIP (8 bytes) at 0x08 and
    // FDP (8 bytes) at 0x10, so the low dwords move down and the selector
    // slots are zero: the 64-bit image does not carry FCS/FDS, and the
    // architecture allows software to see 0 there (the FCS/FDS fields are
    // deprecated and saved as 0 when CPUID.7:EBX[13]=1; our hosts do not
    // restore the selectors either).
    //
    CopyMem (&Fip64, Dest + 0x08, sizeof (Fip64));
    CopyMem (&Fdp64, Dest + 0x10, sizeof (Fdp64));
    Fip32 = (UINT32)Fip64;
    Fdp32 = (UINT32)Fdp64;
    ZeroMem (Dest + 0x08, 0x10);                  // FIP, FCS, FDP, FDS
    CopyMem (Dest + 0x08, &Fip32, sizeof (Fip32));
    CopyMem (Dest + 0x10, &Fdp32, sizeof (Fdp32));
  }

  //
  // Overwrite the XMM bank from the guest's view.  FXSAVE64 already wrote the
  // live XMM values, but the authoritative copy is gGuestCurrent->Xmm[] (the
  // emulator may have modified XMM0 via PCMPESTRI etc. before this XSAVE).
  //
  // XMM0..XMM7 occupy 0x0A0..0x11F in both layouts.  XMM8..XMM15
  // (0x120..0x19F) exist only in 64-bit mode and are left untouched outside
  // it - XSAVE there does not write those bytes at all (SDM Vol. 1 13.4.1).
  //
  for (UINTN i = 0; i < XMM_COUNT; i++) {
    if (!Guest64 && (i >= 8)) {
      continue;
    }
    X86GetXmm ((UINT8)i, Xmm);
    CopyMem (Dest + 0x0A0 + i * 16, Xmm, 16);
  }
}

//
// Apply a 512-byte legacy region back into the live x87 + XMM state.
// Inverse of XsaveBuildLegacy.  We FXRSTOR64 the buffer the guest
// supplied (after copying it into our aligned scratch area, since the
// guest's buffer may not be 16-byte aligned), then re-read XMM0..15
// from it into gGuestCurrent->Xmm[].
//
// V41/C: the two layout decisions are independent.  The x87 pointer format
// follows the instruction's REX.W (RexW): the 32-bit form has FIP at 0x08,
// FCS at 0x0C, FDP at 0x10, FDS at 0x14; the 64-bit form has FIP/FDP at
// 0x08/0x10.  XMM8..XMM15 are read back only in 64-bit mode, where they exist.
//
STATIC
VOID
XsaveApplyLegacy (
  CONST UINT8  *Src,
  UINT64        RestoreMask,
  UINT64        XstateBv,
  BOOLEAN       RexW
  )
{
  UINT8    *Current;
  UINT8     Xmm[16];
  UINT16    Fcw;
  UINTN     i;
  UINT32    Fip;
  UINT32    Fdp;
  BOOLEAN   Guest64 = XsaveGuestIn64BitMode ();

  // Begin with the current live hardware state so unrequested XSAVE
  // components remain untouched, as required by XRSTOR semantics.
  VmxFxSave64 (&mFxArea);
  Current = (UINT8 *)&mFxArea;

  //
  // V30-B: the XMM bank of the FXSAVE image is NOT authoritative.  FXSAVE
  // reads the live hardware XMM registers, but the guest's XMM state lives in
  // gGuestCurrent->Xmm[]: the emulator changes it with X86SetXmm (a pure
  // software write: e.g. an emulated PCMPESTRI never executes an SSE
  // instruction), and the trampoline only reloads the live registers from
  // gGuest at VMRESUME.  So at this point the live XMM registers may be a
  // root-mode value or a stale pre-emulation value.
  //
  // Overlay the software image before the restore mask is applied, so:
  //   * RFBM[1] = 0 leaves the guest's XMM untouched (the old code copied the
  //     live hardware registers back into gGuest - a partial XRSTOR that
  //     selected only x87 silently clobbered all sixteen XMM registers), and
  //   * RFBM[1] = 1 still loads or initializes them from the guest's area,
  //     because the code below overwrites the overlay in both XSTATE_BV cases.
  //
  // XsaveBuildLegacy (the XSAVE direction) already does exactly this overlay,
  // which is why save and restore now agree on the source of truth.
  //
  for (i = 0; i < XMM_COUNT; i++) {
    if (!Guest64 && (i >= 8)) {
      continue;                       // live XMM8..15 stay untouched
    }
    X86GetXmm ((UINT8)i, Xmm);
    CopyMem (Current + 0x0A0 + i * 16, Xmm, 16);
  }

  if ((RestoreMask & XCR0_X87) != 0) {
    if ((XstateBv & XCR0_X87) != 0) {
      if (RexW) {
        CopyMem (Current + 0x00, Src + 0x00, 0x18); // 64-bit x87 environment
      } else {
        //
        // 32-bit FXSAVE layout: FIP at 0x08, FCS at 0x0C, FDP at 0x10, FDS at
        // 0x14.  Widen the two 32-bit pointers into the 64-bit live layout
        // (FIP at 0x08, FDP at 0x10) so FXRSTOR64 installs the right values.
        // The FCS/FDS selectors are not part of the 64-bit FPU image and are
        // not consumed by FXRSTOR64; the pointers are what hardware restores.
        //
        CopyMem (Current + 0x00, Src + 0x00, 0x08); // FCW/FSW/FTW/FOP
        CopyMem (&Fip, Src + 0x08, sizeof (Fip));
        CopyMem (&Fdp, Src + 0x10, sizeof (Fdp));
        ZeroMem (Current + 0x08, 0x10);
        CopyMem (Current + 0x08, &Fip, sizeof (Fip));
        CopyMem (Current + 0x10, &Fdp, sizeof (Fdp));
      }
      CopyMem (Current + 0x20, Src + 0x20, 0x80); // ST0..ST7/MMX
    } else {
      // Architectural initial x87 state: FCW=037Fh and all other
      // environment fields and data registers zero/empty.
      ZeroMem (Current + 0x00, 0x18);
      Fcw = 0x037F;
      CopyMem (Current + 0x00, &Fcw, sizeof (Fcw));
      ZeroMem (Current + 0x20, 0x80);
    }
  }

  if ((RestoreMask & XCR0_SSE) != 0) {
    if ((XstateBv & XCR0_SSE) != 0) {
      CopyMem (Current + 0x18, Src + 0x18, 0x08); // MXCSR and mask
      CopyMem (Current + 0xA0, Src + 0xA0, Guest64 ? 0x100 : 0x80);
    } else {
      //
      // XSTATE_BV[1] = 0 initializes the XMM registers only.  MXCSR is still
      // loaded from the area because RFBM[1] is set - the SDM's XRSTOR
      // pseudocode loads it before the XSTATE_BV decision and notes "this step
      // does not initialize MXCSR".  The caller validated the value (reserved
      // bits 31:16 clear) before reaching here.
      //
      CopyMem (Current + 0x18, Src + 0x18, sizeof (UINT32));
      ZeroMem (Current + 0xA0, Guest64 ? 0x100 : 0x80);
    }
  }

  VmxFxRestore64 (&mFxArea);

  //
  // The dispatcher reinstates the exit-entry FPU snapshot before VMRESUME,
  // and that snapshot predates this XRSTOR.  Publish the restored state into
  // it as well, otherwise the x87/MXCSR half of the XRSTOR would be silently
  // reverted at resume (the XMM half survives because the trampoline reloads
  // XMM0..15 from gGuest).  With this, an emulated XRSTOR updates both the
  // live FPU and the state the guest actually resumes with.
  //
  CopyMem (&mGuestFxAreaPerCpu[XsaveCurrentCpuIndex ()], &mFxArea, sizeof (mFxArea));

  // Synchronize the software XMM image with the restored hardware state.
  for (i = 0; i < XMM_COUNT; i++) {
    if (!Guest64 && (i >= 8)) {
      continue;
    }
    CopyMem (Xmm, Current + 0x0A0 + i * 16, 16);
    X86SetXmm ((UINT8)i, Xmm);
  }
}

//
// XSAVE family - write an XSAVE area to the guest memory operand.
//   XSAVE    0F AE /4   RFBM = XCR0 AND EDX:EAX (the guest's request mask)
//   XSAVEOPT 0F AE /6   same RFBM; SDM Vol. 1 13.7 permits - does not
//                        require - skipping components that are in the
//                        initial state or unchanged since the previous save.
//                        This implementation always writes every
//                        RFBM-selected component and marks it in XSTATE_BV.
//                        That is a deliberate choice, not an omission: the
//                        skip is an optimisation, and a guest cannot observe
//                        a difference in the state it restores, because every
//                        component the area claims is present, and a
//                        component XSAVEOPT leaves unclaimed is one the
//                        architecture says software must not rely on (the
//                        KatXsaveopt "skip-freedom" check pins the coherence).
//   XSAVES   0F 38 C7 /4  supervisor variant; not emulated
//
STATIC
EFI_STATUS
XsaveSave (
  X86_DECODED_INSN  *In,
  UINT8              RegField
  )
{
  __attribute__((aligned (64))) UINT8 Image[XSAVE_LEGACY_SIZE];
  UINT64   ReqMask;
  UINT64   Rfbm;
  UINT64   XstateBv;
  UINT64   OldXstateBv;
  BOOLEAN  Guest64;
  BOOLEAN  RexW;
  EFI_STATUS  Status;

  if (In->Map != 2 || In->Opcode != 0xAE) {
    return EFI_UNSUPPORTED;
  }
  if (In->Reg != RegField) {
    return EFI_UNSUPPORTED;
  }
  if (In->Mod == 3) {
    //
    // 0F AE /4 with Mod=3 is an unassigned encoding and hardware raises #UD
    // for it - measured on an Intel i7-4790 (Haswell, CR4.OSXSAVE=1):
    // `0f ae e0` (#UD, Windows 0xC000001D); scripts/kat_fault_probe.c.
    // EFI_UNSUPPORTED is the "not one of my opcodes" result, which the #UD
    // dispatcher re-injects as #UD.  EFI_DEVICE_ERROR would inject #GP(0)
    // instead and hand the guest the wrong exception class.
    //
    // The /6 Mod=3 encoding is MFENCE, not XSAVEOPT, so it is not ours either
    // (that path reaches this same test and must also return UNSUPPORTED).
    //
    return EFI_UNSUPPORTED;
  }

  if ((In->MemAddr & 63) != 0) return EFI_DEVICE_ERROR;

  //
  // SDM Vol. 1, 13.7 (XSAVE): RFBM := XCR0 AND EDX:EAX.  EDX:EAX is the
  // instruction's own request mask, and partial saves are architectural - the
  // OS context-switch code uses them (EAX=1 for x87 state, EAX=2 for SSE
  // state, EAX=3 for both).  The caller only reaches here when the guest's
  // CR4.OSXSAVE is set (EmulatorCheckXmmGuards raises #UD otherwise, reading
  // the CR4 read shadow), so no further OSXSAVE gating is needed.
  //
  // Read the request mask from the GUEST's decoded registers, never from the
  // host's: the host RAX/RDX at this point are the hypervisor's own (in the
  // DXE self-test RAX even holds the XSAVE-area pointer), so using them would
  // silently reintroduce the ignore-the-mask bug.
  //
  ReqMask = ((UINT64)X86GetGpr32 (REG_RDX) << 32) | X86GetGpr32 (REG_RAX);
  Rfbm    = mGuestXcr0 & ReqMask & XCR0_MASK_SUPPORTED;
  Guest64 = XsaveGuestIn64BitMode ();
  RexW    = (BOOLEAN)((In->Rex & REX_W) != 0);

  //
  // V41/D: access only the bytes the instruction architecturally accesses.
  // XSAVE with RFBM = 0 must touch the XSAVE header (XSTATE_BV) and nothing in
  // the legacy region - native XSAVE64/XRSTOR64 with mask zero succeed with the
  // legacy 512 bytes in a PROT_NONE page.  The old code read and wrote all 576
  // bytes unconditionally, so a legal mask-zero XSAVE took a #PF.
  //
  Status = XsaveGuestRead (In->MemAddr, XSAVE_XSTATE_BV_OFF, &OldXstateBv,
                           sizeof (OldXstateBv));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Rfbm != 0) {
    XsaveBuildLegacy (Image, RexW);
    if ((Rfbm & XCR0_X87) != 0) {
      Status = XsaveGuestWrite (In->MemAddr, 0x00, Image + 0x00, 0x18);
      if (EFI_ERROR (Status)) return Status;
      Status = XsaveGuestWrite (In->MemAddr, 0x20, Image + 0x20, 0x80);
      if (EFI_ERROR (Status)) return Status;
    }
    if ((Rfbm & XCR0_SSE) != 0) {
      //
      // MXCSR and MXCSR_MASK are saved when RFBM[1] (or RFBM[2]) is set; the
      // XMM bank only up to XMM7 outside 64-bit mode, because those bytes are
      // not part of the area's layout there.
      //
      Status = XsaveGuestWrite (In->MemAddr, 0x18, Image + 0x18, 0x08);
      if (EFI_ERROR (Status)) return Status;
      Status = XsaveGuestWrite (In->MemAddr, 0xA0, Image + 0xA0,
                                Guest64 ? 0x100 : 0x80);
      if (EFI_ERROR (Status)) return Status;
    }
  }

  //
  // V41/E: XSAVE reads XSTATE_BV and writes a modified value back, and "does
  // not write to any part of the XSAVE header other than the XSTATE_BV field"
  // (SDM Vol. 2A, XSAVE).  XCOMP_BV and header bytes 24..63 belong to the
  // guest (a compacted-form area a later XRSTOR must reject, software flags
  // and so on) and must be preserved - the old code zeroed all 64 header bytes.
  // XSTATE_BV keeps the bits not selected by RFBM and marks the selected
  // components present.  This is the always-write XSAVEOPT contract: we save
  // exactly what RFBM selects, so every one of those bits is truthful.  A
  // hardware XSAVEOPT may skip an initial-state or unchanged component and
  // clear its bit; both are permitted, and a guest that restores the area gets
  // the same architectural state either way (SDM Vol. 1 13.7).
  //
  XstateBv = (OldXstateBv & ~Rfbm) | Rfbm;
  Status = XsaveGuestWrite (In->MemAddr, XSAVE_XSTATE_BV_OFF, &XstateBv,
                            sizeof (XstateBv));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return EFI_SUCCESS;
}

//
// XRSTOR (0F AE /5) - read an XSAVE area from the guest memory
// operand and restore the x87 + XMM state.
//
STATIC
EFI_STATUS
XsaveRestore (
  X86_DECODED_INSN  *In
  )
{
  __attribute__((aligned (64))) UINT8 Area[XSAVE_LEGACY_SIZE];
  UINT8         Header[24];
  UINT64        XstateBv;
  UINT64        Mask;
  UINT32        Mxcsr;
  BOOLEAN       Guest64;

  EFI_STATUS    Status;

  if (In->Map != 2 || In->Opcode != 0xAE) {
    return EFI_UNSUPPORTED;
  }
  if (In->Reg != 5) {
    return EFI_UNSUPPORTED;
  }
  if (In->Mod == 3) {
    //
    // 0F AE /5 with Mod=3 is LFENCE, not XRSTOR (measured on the same i7-4790:
    // `0f ae e8` executes with no fault; scripts/kat_fault_probe.c).  LFENCE
    // runs natively on every supported host, so this emulator should never see
    // it; if it does, do not claim the encoding - return EFI_UNSUPPORTED so
    // the #UD dispatcher re-injects #UD, never a fabricated #GP(0).
    //
    return EFI_UNSUPPORTED;
  }

  if ((In->MemAddr & 63) != 0) return EFI_DEVICE_ERROR;

  //
  // The EDX:EAX operand of XRSTOR is the *restore mask* (which bits
  // of the saved state to actually load).  If EDX:EAX bit i is 0,
  // component i is left untouched.  Match XSAVE's RFBM exactly: the
  // architectural mask is XCR0 AND EDX:EAX, further limited to the state
  // this emulator actually implements (bits 0 and 1).
  //
  Mask = (X86GetGpr64 (REG_RDX) << 32) | (X86GetGpr32 (REG_RAX) & 0xFFFFFFFFu);
  Mask &= mGuestXcr0 & XCR0_MASK_SUPPORTED;
  Guest64 = XsaveGuestIn64BitMode ();

  ZeroMem (Area, sizeof (Area));

  //
  // V41/D: XRSTOR reads only what it needs.  The header fields it validates
  // are XSTATE_BV, XCOMP_BV and reserved bytes 16..23 (SDM checks bytes 23:8
  // in the standard form; 24..63 are ignored).  With RFBM = 0 nothing in the
  // legacy region is accessed at all - the audit's witness puts those 512
  // bytes in a PROT_NONE page and native XRSTOR64 still succeeds.
  //
  Status = XsaveGuestRead (In->MemAddr, XSAVE_HEADER_OFFSET, Header,
                           sizeof (Header));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  XstateBv = *(CONST UINT64 *)(Header + 0x00);

  //
  // XSAVE-header validation (SDM Vol. 1, 13.8 "Operation of XRSTOR", and the
  // #GP list on the XRSTOR instruction page).  The real CPU never performed
  // these checks for the guest because XRSTOR is #UD on this host (the
  // instruction is emulated), so a malformed area would otherwise be accepted
  // silently instead of faulting.  Every rejection below returns
  // EFI_DEVICE_ERROR, which VmxExit.c converts into #GP(0) with guest RIP
  // left at the XRSTOR.
  //
  //   * compacted form (XCOMP_BV[63] = 1) requires CPUID.(EAX=0DH,ECX=1):EAX
  //     bit 1 (XSAVEC); this driver reports that bit as 0, so #GP(0).
  //   * standard form: XCOMP_BV (bits 62:0) must be zero, and SDM also
  //     requires header bytes 23:8 to be zero ("bytes 23:8 of the XSAVE
  //     header are not all zero" -> #GP(0)).
  //   * standard form: no XSTATE_BV bit may be set for a component whose
  //     XCR0 bit is 0.
  //
  {
    UINT64  CompBv;
    UINTN   i;

    CompBv = *(CONST UINT64 *)(Header + 0x08);
    if ((CompBv & BIT63) != 0) {
      return EFI_DEVICE_ERROR;           // compacted form, XSAVEC not supported
    }
    if (CompBv != 0) {
      return EFI_DEVICE_ERROR;           // standard form: XCOMP_BV must be 0
    }
    for (i = 16; i < 24; i++) {
      if (Header[i] != 0) {
        return EFI_DEVICE_ERROR;
      }
    }
    if ((XstateBv & ~mGuestXcr0) != 0) {
      return EFI_DEVICE_ERROR;           // component not enabled by XCR0
    }
  }

  //
  // Validate the MXCSR image before applying anything.  XRSTOR on real
  // hardware raises #GP for an MXCSR with reserved bits 31:16 set; the
  // emulator must not FXRSTOR such a value in VMX root, where the #GP would
  // land in the fatal root handler instead of the guest.
  //
  // V26-2: the condition is RFBM[1] alone, not "RFBM[1] AND XSTATE_BV[1]".
  // The SDM's XRSTOR operation (Vol. 1, 13.8, standard form) loads MXCSR from
  // the legacy region whenever RFBM[1] = 1 OR RFBM[2] = 1 - even when
  // XSTATE_BV[1] = 0, in which case only the XMM registers are initialized
  // ("this step does not initialize MXCSR").  RFBM[2] cannot be set here
  // because XCR0[2] can never be set (XSETBV rejects it), so RFBM[1] is the
  // whole condition.  XSAVE already saves MXCSR on RFBM[1] alone (its
  // RFBM[1] OR RFBM[2] rule), so conditioning the check on XSTATE_BV also
  // made a save/restore pair asymmetric: a save with mask 3 writes a legal
  // MXCSR that a restore with XSTATE_BV[1]=0 then refused to validate.
  //
  if ((Mask & XCR0_SSE) != 0) {
    Status = XsaveGuestRead (In->MemAddr, 0x18, &Mxcsr, sizeof (Mxcsr));
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((Mxcsr & 0xFFFF0000u) != 0) {
      return EFI_DEVICE_ERROR;
    }
  }

  //
  // Read exactly the legacy bytes the restore will consume.  A component that
  // RFBM selects and XSTATE_BV says is not present is *initialized*, not read
  // (SDM 13.8); MXCSR is the exception - it is loaded whenever RFBM[1] is set.
  //
  if (((Mask & XCR0_X87) != 0) && ((XstateBv & XCR0_X87) != 0)) {
    Status = XsaveGuestRead (In->MemAddr, 0x00, Area + 0x00, 0x18);
    if (EFI_ERROR (Status)) return Status;
    Status = XsaveGuestRead (In->MemAddr, 0x20, Area + 0x20, 0x80);
    if (EFI_ERROR (Status)) return Status;
  }
  if ((Mask & XCR0_SSE) != 0) {
    if ((XstateBv & XCR0_SSE) != 0) {
      Status = XsaveGuestRead (In->MemAddr, 0x18, Area + 0x18, 0x08);
      if (EFI_ERROR (Status)) return Status;
      Status = XsaveGuestRead (In->MemAddr, 0xA0, Area + 0xA0,
                               Guest64 ? 0x100 : 0x80);
      if (EFI_ERROR (Status)) return Status;
    } else {
      //
      // XSTATE_BV[1] = 0: only MXCSR is loaded (the XMM registers are
      // initialized to zero without reading the area).
      //
      Status = XsaveGuestRead (In->MemAddr, 0x18, Area + 0x18,
                               sizeof (UINT32));
      if (EFI_ERROR (Status)) return Status;
    }
  }

  //
  // XRSTOR restores the selected components whose XSTATE_BV bit is set and
  // initializes the selected components whose bit is clear; components not
  // selected by the request mask are left untouched.
  //
  XsaveApplyLegacy (Area, Mask, XstateBv, (BOOLEAN)((In->Rex & REX_W) != 0));

  return EFI_SUCCESS;
}

//
// Public entry: dispatch any XSAVE-family instruction.  Returns
//   EFI_SUCCESS     - emulated
//   EFI_UNSUPPORTED - not an XSAVE-family instruction we recognise
//   EFI_DEVICE_ERROR - recognised but operands illegal (would #GP/#UD)
//
EFI_STATUS
XsaveEmulate (
  X86_DECODED_INSN  *In
  )
{
  EFI_STATUS  Status;

  //
  // XGETBV / XSETBV (0F 01 D0 / D1).  These have no ModR/M, but the
  // decoder in Emulator.c unconditionally reads one byte and parses
  // it as ModR/M.  The trailing 0xD0 / 0xD1 byte decodes as
  // Mod=3, Reg=2, Rm=0/1 - a unique signature we can detect.
  //
  Status = XsaveXgetbv (In);
  if (Status != EFI_UNSUPPORTED) {
    return Status;
  }

  Status = XsaveXsetbv (In);
  if (Status != EFI_UNSUPPORTED) {
    return Status;
  }

  //
  // XSAVE / XSAVEOPT (0F AE /4 or /6).
  //
  Status = XsaveSave (In, 4);     // XSAVE
  if (Status != EFI_UNSUPPORTED) {
    return Status;
  }
  Status = XsaveSave (In, 6);     // XSAVEOPT
  if (Status != EFI_UNSUPPORTED) {
    return Status;
  }

  //
  // XRSTOR (0F AE /5).
  //
  Status = XsaveRestore (In);
  if (Status != EFI_UNSUPPORTED) {
    return Status;
  }

  return EFI_UNSUPPORTED;
}
