/** @file
  XSAVE / XRSTOR / XGETBV / XSETBV software emulator.

  WHY THIS FILE EXISTS
  --------------------

  The host is a Core 2 class CPU (family 6 model 0xF/0x16/0x17/0x1A/
  0x1D/0x1F).  These parts predate the XSAVE architecture entirely:
  they have no XSAVE / XRSTOR / XGETBV / XSETBV instructions, no XCR0,
  and no CPUID.0DH leaf.  Windows 11 25H2's loader, however, treats
  XSAVE as a hard prerequisite (it gates the early context-switch
  setup on CPUID.01H:ECX[XSAVE|OSXSAVE] and then issues XGETBV /
  XSETBV / XSAVE / XRSTOR for real).

  So we lie in CPUID (see Cpuid.c: leaf 1 reports XSAVE+OSXSAVE set,
  leaf 0DH reports x87+SSE state) and we *emulate the four instructions
  in software* here.  Because the host lacks the hardware, we cannot
  delegate - every byte of the XSAVE area is built by hand.

  STATE MODEL
  -----------

  The only XSAVE state the host can plausibly track is the x87 FPU /
  MMX file and the 16 XMM registers.  Both of those are already
  spilled to gGuest by the VM-exit trampoline (the XMM file in
  gGuestCurrent->Xmm[0..7]; the x87 state is implied by the host's FPU, which
  we save/restore around the emulation with FXSAVE / FXRSTOR).  We
  therefore report guest XCR0 = 0x3 (x87 + SSE state) and refuse to
  let the guest set bit 2 (AVX) - the host has no YMM register file,
  so any AVX save would be a lie that the OS would later crash on
  when it executed a real VEX-prefixed instruction.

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

  Copyright (c) 2024, Z.ai. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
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
// Scratch buffer used for the host FXSAVE64 / FXRSTOR64 we issue to
// produce / consume the legacy region of the XSAVE area.  Aligned to
// 16 bytes as FXSAVE requires.  Reused across calls - we never read
// it between calls.  EDK2 has no portable ALIGN macro for stack/global
// data, so we use the GCC attribute (the same one EDK2's own IA32/X64
// BaseLib uses internally for the FXSAVE helpers).
//
//
// Scratch FXSAVE area for the host's FP/SSE state.  AsmFxSave/AsmFxRestore
// take an IA32_FX_BUFFER* (not a raw UINT8*), so we declare it as such.
//
STATIC
IA32_FX_BUFFER  mFxAreaPerCpu[SSE42HV_MAX_VCPU] __attribute__((aligned (16)));

#define mFxArea  (mFxAreaPerCpu[XsaveCurrentCpuIndex ()])

//
// H6 (v0.25.9): dedicated host FPU save area, per CPU.
//
// The guest runs real FP/SSE instructions in VMX non-root.  After a
// VM-exit the live FPU holds whatever the guest left - the host's
// original x87/SSE state was lost at VMLAUNCH and never restored.
// This corrupts every host-side AsmFxSave/AsmFxRestore in this file
// (they capture the guest's polluted state) and any host code that
// uses the FPU between VM-exit and VMRESUME.
//
// XsaveHostFpuSave() is called at VM-exit entry (VmxExitDispatch,
// before any host FP code runs); XsaveHostFpuRestore() is called
// before VMRESUME / return to host context.  The guest's XMM state
// is handled separately (gGuest XMM spill in VmxExitAsm.S), so this
// area only needs to carry the x87 environment + x87/MMX register
// file + MXCSR - but FXSAVE/FXRSTOR are atomic over the whole 512-
// byte legacy region, so we save/restore all of it.
//
STATIC
IA32_FX_BUFFER  mHostFxAreaPerCpu[SSE42HV_MAX_VCPU] __attribute__((aligned (16)));

//
// H6 (v0.25.9): save the host's live FPU/SSE state into the per-CPU
// host save area.  Called at VM-exit entry (VmxExitDispatch) before
// any host-side FP code runs, so the host's original state is
// preserved across the guest's execution.
//
// CR0.TS must be clear (it is - VMX root never sets it) and CR0.EM
// must be clear (it is - long mode requires it).  We do NOT issue
// #EM emulation; the host FXSAVE is unconditional.
//
VOID
XsaveHostFpuSave (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = XsaveCurrentCpuIndex ();
  AsmFxSave (&mHostFxAreaPerCpu[CpuIndex]);
}

//
// H6 (v0.25.9): restore the host's FPU/SSE state from the per-CPU
// host save area.  Called before VMRESUME (so the guest sees a clean
// FPU) and before returning to host context after teardown.
//
// This must run BEFORE the guest's XMM registers are restored from
// gGuest (VmxExitAsm.S VMRESUME path), because FXRSTOR would
// overwrite XMM0..XMM15 with the host's values - but the guest's
// XMM state lives in gGuest and is loaded by the asm path
// independently.  The host FXRSTOR here restores only the x87/MMX
// and MXCSR state the host cares about; the XMM fields it writes
// are immediately overwritten by the asm restore loop.
//
VOID
XsaveHostFpuRestore (
  VOID
  )
{
  UINTN  CpuIndex;

  CpuIndex = XsaveCurrentCpuIndex ();
  AsmFxRestore (&mHostFxAreaPerCpu[CpuIndex]);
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
// would have taken #GP - bit 0 cleared, or unsupported selector).
//
STATIC
EFI_STATUS
XsaveXsetbvCore (
  UINT32  Selector,
  UINT64  Value
  )
{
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
//   ECX == 1 -> XSS (supervisor-state) - we report 0
//   else     -> #GP (we leave the guest's EAX/EDX untouched and
//               return EFI_DEVICE_ERROR; caller injects #GP).
//
// Returns EFI_SUCCESS or EFI_DEVICE_ERROR.
//
STATIC
EFI_STATUS
XsaveXgetbv (
  X86_DECODED_INSN  *In
  )
{
  UINT32  Selector;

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

  Selector = X86GetGpr32 (REG_RCX);
  if (Selector == 0) {
    X86SetGpr64 (REG_RAX, mGuestXcr0 & 0xFFFFFFFFu);
    X86SetGpr64 (REG_RDX, mGuestXcr0 >> 32);
    return EFI_SUCCESS;
  }
  if (Selector == 1) {
    //
    // XSS - supervisor state.  We support no supervisor state, so
    // report 0.
    //
    X86SetGpr64 (REG_RAX, 0);
    X86SetGpr64 (REG_RDX, 0);
    return EFI_SUCCESS;
  }
  //
  // Unknown selector - guest would get #GP.
  //
  return EFI_DEVICE_ERROR;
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
// over the FXSAVE result (FXSAVE64 saves all 16 XMM registers in
// 64-bit mode; in 32-bit mode it only saves XMM0..XMM7).  Because
// we're running in long mode by the time the loader issues XSAVE,
// FXSAVE64 is what the loader would have used too.
//
STATIC
VOID
XsaveBuildLegacy (
  UINT8  *Dest     // 512 bytes
  )
{
  UINT8  Xmm[16];

  //
  // Issue FXSAVE64 on the host.  We have to ensure CR4.OSFXSR is set
  // (it should be - UEFI sets it during DXE init).  The destination
  // must be 16-byte aligned; mFxArea is ALIGN_64BYTE so that's fine.
  //
  AsmFxSave (&mFxArea);

  //
  // Copy the legacy region verbatim.  This includes FCW/FSW/FTW/FOP/
  // FIP/FDP and the host's current ST0..ST7 (which is what the guest
  // last left there - the guest's x87 state is the host's, since we
  // never swap them).
  //
  CopyMem (Dest, &mFxArea, XSAVE_LEGACY_SIZE);

  //
  // Overwrite XMM0..XMM15 from the guest's view.  FXSAVE64 already
  // wrote the host's XMM values, but the
  // authoritative copy is gGuestCurrent->Xmm[] (the emulator may have
  // modified XMM0 via PCMPESTRI etc. before this XSAVE).
  //
  // FXSAVE64 legacy layout: the XMM register bank begins at byte
  // offset 0x0A0.  XMM0..XMM15 occupy 0x0A0..0x19F.  The 0x040
  // region contains x87/MMX register state, so writing XMM values there
  // corrupts the x87 save image.
  for (UINTN i = 0; i < XMM_COUNT; i++) {
    X86GetXmm ((UINT8)i, Xmm);
    CopyMem (Dest + 0x0A0 + i * 16, Xmm, 16);
  }

  //
  // Mark the MXCSR field valid (FXSAVE already wrote it).  No
  // additional patching needed.
  //
}

//
// Apply a 512-byte legacy region back into the live x87 + XMM state.
// Inverse of XsaveBuildLegacy.  We FXRSTOR64 the buffer the guest
// supplied (after copying it into our aligned scratch area, since the
// guest's buffer may not be 16-byte aligned), then re-read XMM0..15
// from it into gGuestCurrent->Xmm[].
//
STATIC
VOID
XsaveApplyLegacy (
  CONST UINT8  *Src,
  UINT64        RestoreMask,
  UINT64        XstateBv
  )
{
  UINT8  *Current;
  UINT8   Xmm[16];
  UINT16  Fcw;
  UINT32  Mxcsr;

  // Begin with the current live hardware state so unrequested XSAVE
  // components remain untouched, as required by XRSTOR semantics.
  AsmFxSave (&mFxArea);
  Current = (UINT8 *)&mFxArea;

  if ((RestoreMask & XCR0_X87) != 0) {
    if ((XstateBv & XCR0_X87) != 0) {
      CopyMem (Current + 0x00, Src + 0x00, 0x18); // x87 environment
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
      CopyMem (Current + 0xA0, Src + 0xA0, 0x100); // XMM0..XMM15
    } else {
      Mxcsr = 0x1F80;
      CopyMem (Current + 0x18, &Mxcsr, sizeof (Mxcsr));
      ZeroMem (Current + 0xA0, 0x100);
    }
  }

  AsmFxRestore (&mFxArea);

  // Synchronize the software XMM image with the restored hardware state.
  for (UINTN i = 0; i < XMM_COUNT; i++) {
    CopyMem (Xmm, Current + 0x0A0 + i * 16, 16);
    X86SetXmm ((UINT8)i, Xmm);
  }
}

//
// XSAVE family - write an XSAVE area to the guest memory operand.
//   XSAVE    0F AE /4   mask by guest RFBM = AND(XCR0, CR4.OSXSAVE?0x3:0)
//   XSAVEOPT 0F AE /6   same, may skip writing unchanged state (we
//                        always write - simpler and correct)
//   XSAVES   0F 38 C7 /4  supervisor variant; not emulated
//
STATIC
EFI_STATUS
XsaveSave (
  X86_DECODED_INSN  *In,
  UINT8              RegField
  )
{
  __attribute__((aligned (64))) UINT8 Area[XSAVE_TOTAL_SIZE];
  UINT64  Rfbm;
  UINT64  XstateBv;
  UINT64  OldXstateBv;

  if (In->Map != 2 || In->Opcode != 0xAE) {
    return EFI_UNSUPPORTED;
  }
  if (In->Reg != RegField) {
    return EFI_UNSUPPORTED;
  }
  if (In->Mod == 3) {
    //
    // XSAVE / XSAVEOPT require a memory operand - register-direct
    // form is a #UD on real hardware.
    //
    return EFI_DEVICE_ERROR;
  }

  if ((In->MemAddr & 63) != 0) return EFI_DEVICE_ERROR;
  GUEST_MEM_READ (In->MemAddr, Area, sizeof (Area));

  //
  // Per SDM -13.6: the requested-feature-bit-mask (RFBM) is the set
  // of state components the instruction will save.  For XSAVE it is
  // XCR0 & (CR4.OSXSAVE ? XCR0 : 0).  We always have OSXSAVE "set"
  // (we lied about it in CPUID.1), so RFBM == XCR0.
  //
  Rfbm = mGuestXcr0 & XCR0_MASK_SUPPORTED;

  //
  // Save only components selected by RFBM; preserve unrequested state
  // bytes in the destination XSAVE area.
  if (Rfbm != 0) {
    XsaveBuildLegacy ((UINT8 *)&mFxArea);
    if ((Rfbm & XCR0_X87) != 0) {
      CopyMem (Area + 0x00, (UINT8 *)&mFxArea + 0x00, 0x18);
      CopyMem (Area + 0x20, (UINT8 *)&mFxArea + 0x20, 0x80);
    }
    if ((Rfbm & XCR0_SSE) != 0) {
      CopyMem (Area + 0x18, (UINT8 *)&mFxArea + 0x18, 0x08);
      CopyMem (Area + 0xA0, (UINT8 *)&mFxArea + 0xA0, 0x100);
    }
  }

  // Preserve XSTATE_BV bits not selected by RFBM.  Selected components
  // are marked present by this implementation.  The standard-format
  // XCOMP_BV and reserved header bytes are zero.
  OldXstateBv = *(UINT64 *)(Area + XSAVE_XSTATE_BV_OFF);
  XstateBv = (OldXstateBv & ~Rfbm) | Rfbm;
  ZeroMem (Area + XSAVE_HEADER_OFFSET, XSAVE_HEADER_SIZE);
  *(UINT64 *)(Area + XSAVE_XSTATE_BV_OFF) = XstateBv;
  GUEST_MEM_WRITE (In->MemAddr, Area, sizeof (Area));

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
  __attribute__((aligned (64))) UINT8 Area[XSAVE_TOTAL_SIZE];
  UINT64        XstateBv;
  UINT64        Mask;

  if (In->Map != 2 || In->Opcode != 0xAE) {
    return EFI_UNSUPPORTED;
  }
  if (In->Reg != 5) {
    return EFI_UNSUPPORTED;
  }
  if (In->Mod == 3) {
    return EFI_DEVICE_ERROR;
  }

  if ((In->MemAddr & 63) != 0) return EFI_DEVICE_ERROR;
  GUEST_MEM_READ (In->MemAddr, Area, sizeof (Area));

  //
  // The EDX:EAX operand of XRSTOR is the *restore mask* (which bits
  // of the saved state to actually load).  If EDX:EAX bit i is 0,
  // component i is left untouched.
  //
  Mask = (X86GetGpr64 (REG_RDX) << 32) | (X86GetGpr32 (REG_RAX) & 0xFFFFFFFFu);
  Mask &= mGuestXcr0;

  //
  // Read XSTATE_BV from the area to know which components are
  // actually present in the saved image.
  //
  XstateBv = *(CONST UINT64 *)(Area + XSAVE_XSTATE_BV_OFF);

  // XRSTOR restores present selected components and initializes
  // selected components whose XSTATE_BV bit is clear.  Components not
  // selected by the request mask remain untouched.
  //
  // Validate the MXCSR image before applying the SSE component.  XRSTOR on
  // real hardware raises #GP for an MXCSR with reserved bits 31:16 set; the
  // emulator must not FXRSTOR such a value in VMX root, where the #GP would
  // land in the fatal root handler instead of the guest.
  if ((Mask & XCR0_SSE) != 0 && (XstateBv & XCR0_SSE) != 0) {
    UINT32  Mxcsr = *(CONST UINT32 *)(Area + 0x18);
    if ((Mxcsr & 0xFFFF0000u) != 0) {
      return EFI_DEVICE_ERROR;
    }
  }

  XsaveApplyLegacy (Area, Mask, XstateBv);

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
