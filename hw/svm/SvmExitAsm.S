#/// @file
#  SVM (AMD-V) exit trampoline: the GPR/XMM spill-restore around VMRUN.
#
#  WHY THIS FILE EXISTS
#  ====================
#  VMX saves and restores the guest's whole GPR file around a VM exit.  SVM does
#  not: VMRUN loads RAX, RSP and RIP from the VMCB save area and #VMEXIT saves
#  those three back, but RBX, RCX, RDX, RSI, RDI, RBP, R8-R15 and all sixteen
#  XMM registers are simply the live registers.  So the exit path has to move
#  them itself, in both directions, and get it exactly right: one guest register
#  restored from the wrong slot is silent corruption of the interrupted code.
#
#  THE SHAPE (ported from VmxExitAsm.S, with the VMCB replacing the VMCS)
#  =====================================================================
#
#      mov VmcbPhysical, %rax
#      vmrun                       <-- host state goes to the HSAVE page here
#   AsmSvmVmrunReturnPc:           <-- #VMEXIT lands here (HSAVE.RIP)
#      spill 14 GPRs  -> GuestState (GUEST_CPU_STATE)
#      spill 16 XMM   -> GuestState
#      RGPR: RAX/RSP/RIP/RFLAGS <- VMCB save area (0x5F8/0x5D8/0x578/0x570)
#      call SvmExitDispatch(VmcbVirtual, GuestState, CpuIndex)
#/      returns 0 -> restore the GPR/XMM file from GuestState and VMRUN again
#/      otherwise -> return (the guest halted, or the exit could not run)
#
#  The dispatcher writes the (possibly emulator-updated) RAX/RSP/RIP/RFLAGS back
#  into the VMCB, which is where VMRUN reads them from - that is how an emulated
#  POPCNT's result reaches the guest.
#
#  ABI: every C function this file calls is EFIAPI, which EDK II defines as the
#  Microsoft x64 convention on GCC and clang alike (first argument in RCX).  The
#  assertion below fails at assembly time on a toolchain where that is not true,
#  exactly like VmxExitAsm.S.  This file therefore needs no per-ABI twin.
#
#  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
#  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
#/
#include "VmxAsmAbi.h"
#include "SvmBuildFlags.h"

#if !SSE42HV_ASM_EFIAPI_IS_MS
#error "SvmExitAsm.S assumes EDK II EFIAPI is the Microsoft x64 convention, which is false for this toolchain."
#endif

#if SSE42HV_SVM_LAUNCH

.text

# ASM_PFX macro (matches EDK II convention for toolchain-agnostic symbol naming).
#ifndef ASM_PFX
#define ASM_PFX(x) _##x
#endif

# -----------------------------------------------------------------------------
# GUEST_CPU_STATE offsets (Emulator.h).  A mismatch here is a guest/host
# register swap, so every field is listed rather than computed:
#
#    0: R15      8: R14     16: R13    24: R12
#   32: R11     40: R10     48: R9     56: R8
#   64: Rdi     72: Rsi     80: Rbp    88: Rbx
#   96: Rdx    104: Rcx    112: Rax
#  120: OrigRsp  128: OrigRip  136: OrigRflags
#  144: Xmm[16][16]  (256 bytes; the structure is 0x190 bytes)
# -----------------------------------------------------------------------------
.set G_R15,        0
.set G_R14,        8
.set G_R13,       16
.set G_R12,       24
.set G_R11,       32
.set G_R10,       40
.set G_R9,        48
.set G_R8,        56
.set G_RDI,       64
.set G_RSI,       72
.set G_RBP,       80
.set G_RBX,       88
.set G_RDX,       96
.set G_RCX,      104
.set G_RAX,      112
.set G_ORIG_RSP, 120
.set G_ORIG_RIP, 128
.set G_ORIG_RFLAGS, 136
.set G_XMM0,     144

# VMCB save-area offsets (APM Vol. 2 Appendix B; pinned by Svm.h's asserts).
.set VMCB_RFLAGS, 0x570
.set VMCB_RIP,    0x578
.set VMCB_RSP,    0x5D8
.set VMCB_RAX,    0x5F8

# -----------------------------------------------------------------------------
# UINTN AsmSvmRunLoop(UINT64 VmcbPhysical, VOID *VmcbVirtual,
#                     VOID *GuestState, UINTN CpuIndex)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmRunLoop)
ASM_PFX(AsmSvmRunLoop):
    #
    # Save the host's callee-saved registers: at #VMEXIT every one of them holds
    # the GUEST's value, so without this the C caller would return with guest
    # registers.  RSP does not change for the rest of the function, which is
    # what makes the frame addressable after an exit (the CPU restores exactly
    # this RSP from the HSAVE page) and makes the frame layout below valid.
    #
    push   %rbx
    push   %rbp
    push   %rsi
    push   %rdi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    sub    $0x40, %rsp
    mov    %rcx, 0x00(%rsp)        # VmcbPhysical (VMRUN's RAX operand)
    mov    %rdx, 0x08(%rsp)        # VmcbVirtual (host VA, 1:1 mapped)
    mov    %r8,  0x10(%rsp)        # GuestState (&gGuest[CpuIndex])
    mov    %r9,  0x18(%rsp)        # CpuIndex
    #
    # Record the host RSP at the VMRUN instruction.  VM_HSAVE_PA.RSP must equal
    # it, which is one of the three checks the driver's evidence compares - it
    # is the CPU-vs-driver proof that the page the CPU wrote is the page the
    # driver programmed.  RSP is constant from here to the `vmrun`.
    #
    lea    ASM_PFX(gSvmVmrunRsp)(%rip), %rax
    mov    %rsp, (%rax,%r9,8)

    jmp    .Lenter

# -----------------------------------------------------------------------------
# The resume path: load the guest's GPR/XMM file from GuestState, then VMRUN.
# The guest's RAX/RSP/RIP/RFLAGS come from the VMCB save area, not from these
# registers (RAX at the `vmrun` is the VMCB physical address).
# -----------------------------------------------------------------------------
.Lenter:
    mov    0x10(%rsp), %r11        # GuestState
    movdqu G_XMM0 + 0*16(%r11), %xmm0
    movdqu G_XMM0 + 1*16(%r11), %xmm1
    movdqu G_XMM0 + 2*16(%r11), %xmm2
    movdqu G_XMM0 + 3*16(%r11), %xmm3
    movdqu G_XMM0 + 4*16(%r11), %xmm4
    movdqu G_XMM0 + 5*16(%r11), %xmm5
    movdqu G_XMM0 + 6*16(%r11), %xmm6
    movdqu G_XMM0 + 7*16(%r11), %xmm7
    movdqu G_XMM0 + 8*16(%r11), %xmm8
    movdqu G_XMM0 + 9*16(%r11), %xmm9
    movdqu G_XMM0 + 10*16(%r11), %xmm10
    movdqu G_XMM0 + 11*16(%r11), %xmm11
    movdqu G_XMM0 + 12*16(%r11), %xmm12
    movdqu G_XMM0 + 13*16(%r11), %xmm13
    movdqu G_XMM0 + 14*16(%r11), %xmm14
    movdqu G_XMM0 + 15*16(%r11), %xmm15

    mov    G_RBX(%r11), %rbx
    mov    G_RCX(%r11), %rcx
    mov    G_RDX(%r11), %rdx
    mov    G_RSI(%r11), %rsi
    mov    G_RDI(%r11), %rdi
    mov    G_RBP(%r11), %rbp
    mov    G_R8(%r11),  %r8
    mov    G_R9(%r11),  %r9
    mov    G_R10(%r11), %r10
    mov    G_R12(%r11), %r12
    mov    G_R13(%r11), %r13
    mov    G_R14(%r11), %r14
    mov    G_R15(%r11), %r15
    mov    G_R11(%r11), %r11       # last: R11 is the pointer until here
    mov    0x00(%rsp), %rax        # VMRUN takes the VMCB physical address in RAX
    vmrun

# -----------------------------------------------------------------------------
# #VMEXIT lands here.  HSAVE.RIP is the address of this instruction, so the
# label is exported: the driver compares the page's RIP field against it.
# RSP is the frame again; the other GPRs hold the guest's values.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmrunReturnPc)
ASM_PFX(AsmSvmVmrunReturnPc):
    mov    %r11, 0x20(%rsp)        # guest R11 (R11 becomes our scratch pointer)
    mov    0x10(%rsp), %r11        # GuestState

    mov    %rbx, G_RBX(%r11)
    mov    %rcx, G_RCX(%r11)
    mov    %rdx, G_RDX(%r11)
    mov    %rsi, G_RSI(%r11)
    mov    %rdi, G_RDI(%r11)
    mov    %rbp, G_RBP(%r11)
    mov    %r8,  G_R8(%r11)
    mov    %r9,  G_R9(%r11)
    mov    %r10, G_R10(%r11)
    mov    %r12, G_R12(%r11)
    mov    %r13, G_R13(%r11)
    mov    %r14, G_R14(%r11)
    mov    %r15, G_R15(%r11)
    mov    0x20(%rsp), %rax
    mov    %rax, G_R11(%r11)

    #
    # The three registers the CPU saved for us.  RAX at this point is the HOST
    # RAX (the VMCB physical address VMRUN was given), not the guest's.
    #
    mov    0x08(%rsp), %rcx        # VmcbVirtual
    mov    VMCB_RAX(%rcx), %rax
    mov    %rax, G_RAX(%r11)
    mov    VMCB_RSP(%rcx), %rax
    mov    %rax, G_ORIG_RSP(%r11)
    mov    VMCB_RIP(%rcx), %rax
    mov    %rax, G_ORIG_RIP(%r11)
    mov    VMCB_RFLAGS(%rcx), %rax
    mov    %rax, G_ORIG_RFLAGS(%r11)

    movdqu %xmm0,  G_XMM0 + 0*16(%r11)
    movdqu %xmm1,  G_XMM0 + 1*16(%r11)
    movdqu %xmm2,  G_XMM0 + 2*16(%r11)
    movdqu %xmm3,  G_XMM0 + 3*16(%r11)
    movdqu %xmm4,  G_XMM0 + 4*16(%r11)
    movdqu %xmm5,  G_XMM0 + 5*16(%r11)
    movdqu %xmm6,  G_XMM0 + 6*16(%r11)
    movdqu %xmm7,  G_XMM0 + 7*16(%r11)
    movdqu %xmm8,  G_XMM0 + 8*16(%r11)
    movdqu %xmm9,  G_XMM0 + 9*16(%r11)
    movdqu %xmm10, G_XMM0 + 10*16(%r11)
    movdqu %xmm11, G_XMM0 + 11*16(%r11)
    movdqu %xmm12, G_XMM0 + 12*16(%r11)
    movdqu %xmm13, G_XMM0 + 13*16(%r11)
    movdqu %xmm14, G_XMM0 + 14*16(%r11)
    movdqu %xmm15, G_XMM0 + 15*16(%r11)

    #
    # SvmExitDispatch(VmcbVirtual, GuestState, CpuIndex) - EFIAPI: RCX, RDX, R8.
    # 0x28 of stack: the 32-byte Microsoft x64 home area plus the 8 bytes that
    # take RSP from 8-mod-16 to the 16-byte alignment a call site needs.
    #
    mov    0x08(%rsp), %rcx
    mov    0x10(%rsp), %rdx
    mov    0x18(%rsp), %r8
    sub    $0x28, %rsp
    call   ASM_PFX(SvmExitDispatch)
    add    $0x28, %rsp
    test   %eax, %eax
    jnz    .Lstop
    jmp    .Lenter

.Lstop:
    #
    # The dispatcher's return value stays in RAX: the C caller reads it.  The
    # host registers it saved in the prologue are put back here, because at this
    # point they hold the guest's values.
    #
    add    $0x40, %rsp
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rdi
    pop    %rsi
    pop    %rbp
    pop    %rbx
    ret

#endif // SSE42HV_SVM_LAUNCH
