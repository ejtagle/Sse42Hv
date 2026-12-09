#/// @file
#  SVM instruction intrinsics, GNU as (AT&T syntax) - System V AMD64 variant.
#  Wraps VMRUN, VMMCALL, VMLOAD, VMSAVE, STGI and CLGI.  See Svm.h for why
#  these are not modelled after the VMX intrinsics: VMRUN takes its VMCB
#  physical address in RAX, and VMLOAD/VMSAVE take theirs in RAX as well.
#
#  CALLING CONVENTION - READ THIS BEFORE CHANGING A REGISTER.
#
#    argument     System V (this file)   MS x64 (SvmAsm_ms.S)
#    ----------   --------------------   -------------------
#    VmcbPhys     %rdi                  %rcx
#    return       none (VOID)
#
#  This file is compiled only when VmxAsmAbi.h selects the System V AMD64
#  ABI, and only when SSE42HV_SVM_LAUNCH is 1: the release profiles must not
#  contain a single SVM instruction.  The twin file, SvmAsm_ms.S, is the other
#  branch; both are listed in the INF and exactly one emits symbols.
#/
#
#  HOST STATE AND THE EXIT PATH
#  ============================
#  VMRUN saves the *host* state in the page named by MSR VM_HSAVE_PA and
#  #VMEXIT reloads it, so after the instruction the CPU is back on the host
#  stack at the instruction following `vmrun`.  The wrapper is therefore a
#  plain call: no trampoline is needed for the minimal test.  What is NOT
#  automatic is the guest's GPR file: VMRUN loads only RAX/RSP/RIP from the
#  VMCB, so a real backend must software-swap the other GPRs and the XMM
#  registers here.  The minimal test deliberately uses a guest whose only
#  native instruction writes RAX, which keeps this wrapper valid until that
#  trampoline exists (documented in Svm.c and docs/SVM_DESIGN.md).
#/
#include "VmxAsmAbi.h"
#include "SvmBuildFlags.h"

#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_SYSV
#  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
#  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
#/

#if SSE42HV_SVM_LAUNCH

.text

# ASM_PFX macro (matches EDK II convention for toolchain-agnostic symbol naming).
#ifndef ASM_PFX
#define ASM_PFX(x) _##x
#endif

# -----------------------------------------------------------------------------
# VOID AsmSvmVmrun(UINT64 VmcbPhys)
#   RAX must hold the 4 KiB-aligned physical address of the VMCB.
#   Returns after the first #VMEXIT; the exit record is in the VMCB control
#   area (EXITCODE at 0x070).
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmrun)
ASM_PFX(AsmSvmVmrun):
    movq    %rdi, %rax
    vmrun
    ret

# -----------------------------------------------------------------------------
# VOID AsmSvmVmmcall(VOID)
#   Guest-side hypercall instruction.  Executing it in root mode is a #UD, so
#   the first real use is from a guest context, not from the host.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmmcall)
ASM_PFX(AsmSvmVmmcall):
    vmmcall
    ret

# -----------------------------------------------------------------------------
# VOID AsmSvmVmload(UINT64 VmcbPhys)
#   Load the guest subset of the VMCB save area (FS/GS/KernelGS base, ...)
#   into the CPU.  RAX holds the VMCB physical address.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmload)
ASM_PFX(AsmSvmVmload):
    movq    %rdi, %rax
    vmload
    ret

# -----------------------------------------------------------------------------
# VOID AsmSvmVmsave(UINT64 VmcbPhys)
#   Save the guest subset into the VMCB save area.  RAX holds the VMCB
#   physical address.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmsave)
ASM_PFX(AsmSvmVmsave):
    movq    %rdi, %rax
    vmsave
    ret

# -----------------------------------------------------------------------------
# VOID AsmSvmStgi(VOID) / VOID AsmSvmClgi(VOID)
#   Set/clear the global interrupt flag (GIF).  #VMEXIT sets GIF=1; the root
#   uses CLGI around windows where a physical interrupt must not be taken in
#   the host.  STGI is the matching re-arm.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmStgi)
ASM_PFX(AsmSvmStgi):
    stgi
    ret

ASM_GLOBAL ASM_PFX(AsmSvmClgi)
ASM_PFX(AsmSvmClgi):
    clgi
    ret

#endif // SSE42HV_SVM_LAUNCH
#endif // SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_SYSV
