#/// @file
#  SVM (AMD-V) exit trampoline: the GPR/XMM spill-restore around VMRUN, and the
#  capture-and-launch entry the deferred launch uses.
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
#  TWO ENTRY POINTS, ONE EXIT PATH
#  ==============================
#  AsmSvmRunLoop() launches a guest whose state was built by the test code: it
#  loads the GPR/XMM file from GuestState and VMRUNs.
#
#  AsmSvmLaunchGuest() is the deferred launch (SvmHost.c).  Its guest is the
#  context that CALLED it - the firmware and the payload that reached
#  ExitBootServices - so it must NOT load registers from GuestState: it captures
#  the caller's RIP/RSP/RFLAGS, switches RSP to the per-CPU HOST stack,
#  has SvmLaunchGuestPrepare() fill the VMCB from the LIVE CPU state, restores
#  the caller's non-volatile registers and VMRUNs.  The guest's first
#  instruction is then the instruction after the `call`, in guest mode, with the
#  caller's register file - exactly what the VT-x AsmVmxLaunchTrampoline does
#  with a VMCS.
#
#  WHY THE STACK SWITCH IS PART OF THE TRAMPOLINE
#  ==============================================
#  VT-x saves and restores HOST_RSP from the VMCS, so the VMM names its host
#  stack in a field.  SVM has no such field: VMRUN saves the *current* RSP to
#  VM_HSAVE_PA and #VMEXIT restores exactly that RSP.  A resume frame left on
#  the caller's stack is therefore under the guest's stack - the guest's RSP is
#  the caller's - and the guest's own calls overwrite it before the first exit.
#  This trampoline arranges the host stack BEFORE `vmrun`: it switches to the
#  dedicated per-CPU stack, builds the frame there, and every #VMEXIT returns to
#  that frame.  The guest's RSP is still captured from the caller and is never
#  changed by the switch.
#
#  FRAME ALIGNMENT
#  ===============
#  HostStackTop is 16-byte aligned (page-aligned block + 0x8000 - 0x100; pinned
#  by SvmVcpuPrepare).  The 0x88-byte prologue leaves RSP at 8 mod 16, the ABI's
#  function-entry alignment, so a `sub` of 8 mod 16 before each `call` puts the
#  call site at 0 mod 16 and the callee at 8 mod 16.  The same sub/add brackets
#  every call, and the two entry frames (run loop and launch) end at the same
#  8-mod-16 alignment so the shared .Lspill block's `sub $0x28` is correct for
#  both.
#
#  Both entry points keep their four argument slots at the same frame offsets
#  (0x00 VmcbPhysical, 0x08 VmcbVirtual, 0x10 GuestState, 0x18 CpuIndex) and a
#  stop-kind slot at 0x20, so ONE spill/dispatch block serves both and each has
#  its own unwind (the frames differ in size).  The first #VMEXIT of a launch
#  lands at AsmSvmLaunchReturnPc; every later one lands at AsmSvmVmrunReturnPc,
#  because the resume path VMRUNs from the loop's own instruction.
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

# Shared frame slots (both entry points).
.set F_VMCB_PA,    0x00
.set F_VMCB_VA,    0x08
.set F_GUEST_STATE, 0x10
.set F_CPU_INDEX,  0x18
.set F_STOP_KIND,  0x20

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
    mov    %rcx, F_VMCB_PA(%rsp)     # VmcbPhysical (VMRUN's RAX operand)
    mov    %rdx, F_VMCB_VA(%rsp)     # VmcbVirtual (host VA, 1:1 mapped)
    mov    %r8,  F_GUEST_STATE(%rsp) # GuestState (&gGuest[CpuIndex])
    mov    %r9,  F_CPU_INDEX(%rsp)   # CpuIndex
    movq   $0,   F_STOP_KIND(%rsp)   # 0 = a test guest (loop unwind)

    #
    # Record the host RSP at the VMRUN instruction.  VM_HSAVE_PA.RSP must equal
    # it, which is one of the three checks the driver's evidence compares - it
    # is the CPU-vs-driver proof that the page the CPU wrote is the page the
    # driver programmed.  RSP is constant from here to the `vmrun`.
    #
    lea    ASM_PFX(gSvmVmrunRsp)(%rip), %rax
    mov    %r9, %rcx
    mov    %rsp, (%rax,%rcx,8)

    jmp    .Lenter

# -----------------------------------------------------------------------------
# The resume path: load the guest's GPR/XMM file from GuestState, then VMRUN.
# The guest's RAX/RSP/RIP/RFLAGS come from the VMCB save area, not from these
# registers (RAX at the `vmrun` is the VMCB physical address).
# -----------------------------------------------------------------------------
.Lenter:
    mov    F_GUEST_STATE(%rsp), %r11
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
    mov    F_VMCB_PA(%rsp), %rax   # VMRUN takes the VMCB physical address in RAX
    vmrun

# -----------------------------------------------------------------------------
# #VMEXIT from the loop's VMRUN lands here.  HSAVE.RIP is the address of this
# instruction, so the label is exported: the driver compares the page's RIP
# field against it.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmVmrunReturnPc)
ASM_PFX(AsmSvmVmrunReturnPc):
    jmp    .Lspill

# -----------------------------------------------------------------------------
# UINTN AsmSvmLaunchGuest(UINT64 VmcbPhysical, VOID *VmcbVirtual,
#                         VOID *GuestState, UINTN CpuIndex, UINTN HostStackTop)
#
# Frame (RSP-relative on the HOST stack; 0x88 bytes, no return address):
#   0x00 VmcbPhysical   0x08 VmcbVirtual   0x10 GuestState   0x18 CpuIndex
#   0x20 stop kind (=1) 0x28 scratch (the shared spill block's guest R11 slot)
#   0x30 captured RFLAGS  0x38 captured RSP  0x40 captured RIP
#   0x48 saved R15  0x50 R14  0x58 R13  0x60 R12
#   0x68 saved RDI  0x70 RSI  0x78 RBX  0x80 RBP
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmLaunchGuest)
ASM_PFX(AsmSvmLaunchGuest):
    #
    # Capture the caller's context BEFORE touching any register the guest will
    # continue with: [RSP] is the return address - the guest's first
    # instruction - and RSP+8 is the stack the continuation expects.  Only
    # volatile registers are used, so the caller's callee-saved file is still
    # intact when it is pushed to the host stack below.
    #
    mov    (%rsp), %rax            # captured RIP
    lea    0x8(%rsp), %r10         # captured RSP
    pushfq
    pop    %r11                    # captured RFLAGS

    #
    # Switch to this CPU's dedicated host stack BEFORE the frame is built.  The
    # fifth argument is at [RSP+0x28] in the Microsoft x64 convention (32-byte
    # shadow space, then one 8-byte argument).  The load reads the OLD RSP's
    # memory and writes RSP, and x86 evaluates the effective address before the
    # destination register is written.
    #
    mov    0x28(%rsp), %rsp        # RSP = HostStackTop (16-byte aligned)

    push   %rbp
    push   %rbx
    push   %rsi
    push   %rdi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    push   %rax                    # 0x40 captured RIP
    push   %r10                    # 0x38 captured RSP
    push   %r11                    # 0x30 captured RFLAGS
    sub    $0x30, %rsp
    mov    %rcx, F_VMCB_PA(%rsp)
    mov    %rdx, F_VMCB_VA(%rsp)
    mov    %r8,  F_GUEST_STATE(%rsp)
    mov    %r9,  F_CPU_INDEX(%rsp)
    movq   $1,   F_STOP_KIND(%rsp) # 1 = a launch guest (launch unwind)

    #
    # Record the host RSP at the VMRUN instruction (same evidence as the loop's).
    # With this frame that is the dedicated host stack, which is exactly the
    # value SVM_HSAVE.RSP must hold.
    #
    lea    ASM_PFX(gSvmVmrunRsp)(%rip), %rax
    mov    %r9, %rcx
    mov    %rsp, (%rax,%rcx,8)

    #
    # SvmLaunchGuestPrepare(VmcbPhysical, VmcbVirtual, GuestState, CpuIndex,
    #                       GuestRip, GuestRsp, GuestRflags)
    # MS x64: RCX, RDX, R8, R9 then three stack arguments; the caller reserves
    # 32 bytes of home space.  Frame RSP is 8 mod 16, so subtract 0x48 (8 mod
    # 16) to put the call site at 0 mod 16: the callee enters at 8 mod 16, the
    # ABI's requirement on both sides.
    #
    sub    $0x48, %rsp
    mov    0x48+F_VMCB_PA(%rsp),     %rcx
    mov    0x48+F_VMCB_VA(%rsp),     %rdx
    mov    0x48+F_GUEST_STATE(%rsp), %r8
    mov    0x48+F_CPU_INDEX(%rsp),   %r9
    mov    0x48+0x40(%rsp), %rax           # captured RIP
    mov    %rax, 0x20(%rsp)
    mov    0x48+0x38(%rsp), %rax           # captured RSP
    mov    %rax, 0x28(%rsp)
    mov    0x48+0x30(%rsp), %rax           # captured RFLAGS
    mov    %rax, 0x30(%rsp)
    call   ASM_PFX(SvmLaunchGuestPrepare)
    add    $0x48, %rsp
    test   %eax, %eax
    jnz    .Llaunch_return

    #
    # Restore the caller's non-volatile registers (the C call preserved them by
    # ABI, and this frame saved them at entry), then VMRUN with RSP still on the
    # host stack.  The guest continues at the captured RIP with the captured RSP
    # and this register file: the launch is a capture of the caller, not a
    # synthetic context.
    #
    mov    0x48(%rsp), %r15
    mov    0x50(%rsp), %r14
    mov    0x58(%rsp), %r13
    mov    0x60(%rsp), %r12
    mov    0x68(%rsp), %rdi
    mov    0x70(%rsp), %rsi
    mov    0x78(%rsp), %rbx
    mov    0x80(%rsp), %rbp
    mov    F_VMCB_PA(%rsp), %rax
    vmrun

# -----------------------------------------------------------------------------
# The launch guest's FIRST #VMEXIT lands here (HSAVE.RIP); later ones land at
# AsmSvmVmrunReturnPc, because the resume path VMRUNs from the loop's own
# instruction.  Both spill into the shared block below.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmLaunchReturnPc)
ASM_PFX(AsmSvmLaunchReturnPc):
    jmp    .Lspill

# -----------------------------------------------------------------------------
# The shared spill/dispatch block.  Reached with RSP on one of the two frames
# (whose first four slots are identical) and every GPR holding the GUEST's
# value.
# -----------------------------------------------------------------------------
.Lspill:
    mov    %r11, 0x28(%rsp)        # guest R11 (R11 becomes our scratch pointer)
    mov    F_GUEST_STATE(%rsp), %r11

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
    mov    0x28(%rsp), %rax
    mov    %rax, G_R11(%r11)

    #
    # The three registers the CPU saved for us.  RAX at this point is the HOST
    # RAX (the VMCB physical address VMRUN was given), not the guest's.
    #
    mov    F_VMCB_VA(%rsp), %rcx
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
    mov    F_VMCB_VA(%rsp), %rcx
    mov    F_GUEST_STATE(%rsp), %rdx
    mov    F_CPU_INDEX(%rsp), %r8
    sub    $0x28, %rsp
    call   ASM_PFX(SvmExitDispatch)
    add    $0x28, %rsp
    test   %eax, %eax
    jz     .Lenter
    cmpq   $1, F_STOP_KIND(%rsp)
    je     .Llaunch_return

    #
    # The test-guest unwind.  The dispatcher's return value stays in RAX: the C
    # caller reads it.  The host registers saved in the prologue are put back
    # here, because at this point they hold the guest's values.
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

# -----------------------------------------------------------------------------
# The launch unwind.
#
# There are two cases, and conflating them was the round-5 defect:
#
#   * the guest NEVER RAN (SvmLaunchGuestPrepare failed, or the VMRUN itself
#     was refused): mSvmLaunchStopped is 0, the caller's frame is untouched,
#     and returning to it with the exact state a normal `ret` would produce is
#     correct.  The guest may still have overwritten the original return-address
#     slot below its RSP in the refused-VMRUN case, so the slot is rewritten
#     from the frame before `ret`.
#
#   * the guest RAN and then stopped (the dispatcher returned nonzero):
#     mSvmLaunchStopped is 1, and every byte below the caller's RSP belongs to
#     the guest - an OS reuses it.  Returning there would read a clobbered
#     frame (measured: SavedEfer 0xD01 -> 0x0) and then execute the relocated
#     copy with the guest's CR3 installed (#GP, silent reset).  RSP is still on
#     the VMM-owned host stack here, so the stop is refused there instead:
#     SvmHostStopRefuse() reads only VMM-owned state and does not return.
#
# RAX (the status) is preserved across the decision in the frame's stop-kind
# slot; it is no longer needed once the launch has run.
# -----------------------------------------------------------------------------
.Llaunch_return:
    mov    %eax, %eax               # zero-extend the status in RAX
    mov    %rax, F_STOP_KIND(%rsp)  # keep the status for the refusal
    lea    ASM_PFX(mSvmLaunchStopped)(%rip), %rax
    cmpl   $0, (%rax)
    jne    .Llaunch_refuse
    mov    F_STOP_KIND(%rsp), %rax
    mov    0x48(%rsp), %r15
    mov    0x50(%rsp), %r14
    mov    0x58(%rsp), %r13
    mov    0x60(%rsp), %r12
    mov    0x68(%rsp), %rdi
    mov    0x70(%rsp), %rsi
    mov    0x78(%rsp), %rbx
    mov    0x80(%rsp), %rbp
    mov    0x38(%rsp), %r10         # caller RSP (the guest's RSP)
    mov    0x40(%rsp), %r11         # caller RIP (the guest's first instruction)
    mov    %r10, %rsp               # back to the caller's stack
    sub    $8, %rsp
    mov    %r11, (%rsp)             # restore the return address slot
    ret                             # RAX = status, RSP = caller RSP

.Llaunch_refuse:
    #
    # The guest ran.  Stay on the host stack: 0x28 keeps the Microsoft x64
    # 32-byte home area and puts the call site at 16-byte alignment (the frame
    # base is 8 mod 16).  SvmHostStopRefuse never returns.
    #
    mov    F_STOP_KIND(%rsp), %rcx
    sub    $0x28, %rsp
    call   ASM_PFX(SvmHostStopRefuse)
1:
    cli
    hlt
    jmp    1b

# -----------------------------------------------------------------------------
# The NMI doorbell's host gate (IDT vector 2, 64-bit interrupt gate).
#
# #VMEXIT leaves the intercepted NMI latched.  The exit path masks IF, sets GIF
# (STGI), and the CPU delivers that NMI here: count the entry and IRET.  The
# count is what tells the C side whether the host really consumed a physical
# NMI before it injects the guest's copy through EVENTINJ type 2.
#
# Every other vector in the host IDT copy points at the unexpected-event halt:
# the gate is only open for the NMI handoff, and a host exception must stop the
# machine rather than run a firmware handler with a half-switched context.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSvmHostNmiGate)
ASM_PFX(AsmSvmHostNmiGate):
    push   %rax
    lea    ASM_PFX(mSvmHostNmiTakes)(%rip), %rax
    incq   (%rax)
    pop    %rax
    iretq

ASM_GLOBAL ASM_PFX(AsmSvmHostUnexpectedGate)
ASM_PFX(AsmSvmHostUnexpectedGate):
    cli
1:
    hlt
    jmp    1b

#endif // SSE42HV_SVM_LAUNCH
