#/// @file
#  VMX instruction intrinsics, GNU as (AT&T syntax) - Microsoft x64 variant.
#  Wraps VMXON, VMXOFF, VMREAD, VMWRITE, VMLAUNCH, VMRESUME, VMCLEAR,
#  VMPTRLD, VMPTRST in C-callable functions that return the standard
#  VM instruction error code (CF/ZF semantics mapped to a 32-bit int).
#/
#
# CALLING CONVENTION - READ THIS BEFORE CHANGING A REGISTER.
#
#   argument     MS x64 (this file)   System V (VmxAsm_sysv.S)
#   ----------   ------------------   ------------------------
#   arg 1        %rcx                %rdi
#   arg 2        %rdx                %rsi
#   arg 3        %r8                 %rdx
#   arg 4        %r9                 %rcx
#   return       %rax                %rax
#   callee-save  %rbx,%rbp,%rsi,%rdi,%r12-%r15
#                                     %rbx,%rbp,%r12-%r15
#
# This file is compiled only when VmxAsmAbi.h selects the Microsoft x64 ABI.
# The selection is a preprocessor decision made from the toolchain in
# VmxAsmAbi.h - NOT from this file's name and NOT from a macro list here.
# The twin file, VmxAsm_sysv.S, is the other branch; both are listed in the
# INF and exactly one emits symbols.
#
#include "VmxAsmAbi.h"

#if SSE42HV_ASM_ABI == SSE42HV_ASM_ABI_MS
#  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
#  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
#/

.text

# ASM_PFX macro (matches EDK II convention for toolchain-agnostic symbol naming).
#ifndef ASM_PFX
#define ASM_PFX(x) _##x
#endif

# -----------------------------------------------------------------------------
# UINT32 AsmVmxon(UINT64 RegionPhys)
#   rdi = physical address of the 4 KiB-aligned VMXON region.
#   Returns the VMX instruction error code in eax:
#       0  -> success
#       1  -> VMfailInvalid (CF=1, VMX not enabled)
#       2  -> VMfailValid (ZF=1, see VM_INSTRUCTION_ERROR)
#       3  -> RFLAGS.CF and RFLAGS.ZF both 0 (should not happen)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmxon)
ASM_PFX(AsmVmxon):
    #
    # vmxon/vmptrld/vmclear all take a 64-bit memory operand (the SDM
    # requires m64, not a register).  The caller passes the phys address
    # in %rcx (MS x64 arg 1), so we spill it to the stack and use (%rsp).
    #
    # CRITICAL: capture RFLAGS with pushfq IMMEDIATELY after the VMX
    # instruction, BEFORE the pop %rcx.  The pop modifies RFLAGS.ZF (and
    # could modify CF on a fault), so testing jc/jz after the pop reads
    # the POP's flags, not VMXON's.  This bug previously caused every
    # VMXON call to spuriously return err=3 ("both flags clear") even
    # when VMXON actually succeeded.
    #
    push    %rcx
    vmxon   (%rsp)
    pushfq                          # capture VMXON's RFLAGS
    pop     %rdx                    # rdx = saved RFLAGS (CF/ZF from VMXON)
    pop     %rcx                    # restore caller's rcx
    test    $0x1, %dl               # CF?
    jnz     .Lvmxon_cf
    test    $0x40, %dl              # ZF?
    jnz     .Lvmxon_zf
    xorl    %eax, %eax              # both clear -> success
    ret
.Lvmxon_cf:
    movl    $1, %eax
    ret
.Lvmxon_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmxoff(VOID)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmxoff)
ASM_PFX(AsmVmxoff):
    vmxoff
    pushfq
    pop     %rdx
    test    $0x1, %dl
    jnz     .Lvmxoff_cf
    test    $0x40, %dl
    jnz     .Lvmxoff_zf
    xorl    %eax, %eax
    ret
.Lvmxoff_cf:
    movl    $1, %eax
    ret
.Lvmxoff_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmptrld(UINT64 VmcsPhys)
#   rdi = physical address of the VMCS.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmptrld)
ASM_PFX(AsmVmptrld):
    push    %rcx
    vmptrld (%rsp)
    pushfq
    pop     %rdx
    pop     %rcx
    test    $0x1, %dl
    jnz     .Lptrld_cf
    test    $0x40, %dl
    jnz     .Lptrld_zf
    xorl    %eax, %eax
    ret
.Lptrld_cf:
    movl    $1, %eax
    ret
.Lptrld_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmclear(UINT64 VmcsPhys)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmclear)
ASM_PFX(AsmVmclear):
    push    %rcx
    vmclear (%rsp)
    pushfq
    pop     %rdx
    pop     %rcx
    test    $0x1, %dl
    jnz     .Lclear_cf
    test    $0x40, %dl
    jnz     .Lclear_zf
    xorl    %eax, %eax
    ret
.Lclear_cf:
    movl    $1, %eax
    ret
.Lclear_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmptrst(UINT64 *VmcsPhysPtr)
#   rdi = pointer to a UINT64 that receives the current-VMCS pointer.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmptrst)
ASM_PFX(AsmVmptrst):
    vmptrst (%rcx)
    pushfq
    pop     %rdx
    test    $0x1, %dl
    jnz     .Lptrst_cf
    test    $0x40, %dl
    jnz     .Lptrst_zf
    xorl    %eax, %eax
    ret
.Lptrst_cf:
    movl    $1, %eax
    ret
.Lptrst_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmread(UINT64 Field, UINT64 *Value)
#   MS x64 ABI: rcx = field encoding, rdx = pointer to a UINT64.
#   On success writes the field value to *rdx and returns 0.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmread)
ASM_PFX(AsmVmread):
    mov     %rcx, %rax             # rax = field
    vmread  %rax, %rcx             # rcx = value (rcx is free now)
    pushfq
    pop     %r8
    test    $0x1, %r8b
    jnz     .Lread_cf
    test    $0x40, %r8b
    jnz     .Lread_zf
    mov     %rcx, (%rdx)
    xorl    %eax, %eax
    ret
.Lread_cf:
    movl    $1, %eax
    ret
.Lread_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmwrite(UINT64 Field, UINT64 Value)
#   MS x64 ABI: rcx = field encoding, rdx = value.
#
# CRITICAL: VMWRITE operand order.  Per the Intel SDM:
#   Intel syntax:  VMWRITE r64_field, r64_value
#   AT&T  syntax:  vmwrite %value, %field    (operands reversed)
# In AT&T, the FIRST operand is the value source (ModR/M reg field),
# and the SECOND operand is the field-encoding source (ModR/M rm field).
#
# We previously had `vmwrite %rax, %rsi` which (in AT&T) writes the
# value of %rax into the field whose encoding is in %rsi -- i.e. the
# operands were SWAPPED, causing every VMWRITE to use the value as the
# field encoding and the field encoding as the value.  Bochs rejected
# every such write with insnerr=12 (UNSUPPORTED_VMCS_COMPONENT_ACCESS)
# because the value (e.g. 0x1f9dc000 for an identity PML4) was never
# a valid VMCS field encoding.  This silently broke the exception
# bitmap, control fields, and guest-state writes -- VMRESUME happened
# to succeed anyway because Bochs's defaults (0 in the bitmap => no
# exceptions trapped, 0 in control fields => conservative controls)
# happened to be runnable, but no #UD ever caused a VM-exit.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmwrite)
ASM_PFX(AsmVmwrite):
    mov     %rcx, %rax             # rax = field encoding
    vmwrite %rdx, %rax             # AT&T: value=%rdx -> field=%rax
    pushfq
    pop     %r8
    test    $0x1, %r8b
    jnz     .Lwrite_cf
    test    $0x40, %r8b
    jnz     .Lwrite_zf
    xorl    %eax, %eax
    ret
.Lwrite_cf:
    movl    $1, %eax
    ret
.Lwrite_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmlaunch(VOID)
# UINT32 AsmVmresume(VOID)
#   These never return successfully.  If they do, the CPU set CF or ZF
#   to indicate the launch/resume failed.
#
# CRITICAL: zero RAX before the VMLAUNCH/VMRESUME.  On a successful
# launch the CPU transfers control to the guest RIP WITHOUT executing
# any of the failure-path instructions below - so whatever is in RAX
# at the moment of VMLAUNCH is what the guest sees as its initial RAX.
# The trampoline's caller (DxeMain.c) treats RAX as the EFI_STATUS
# returned from AsmVmxLaunchTrampoline: 0 means EFI_SUCCESS, nonzero
# means error.  Without the explicit `xor %eax,%eax`, the guest would
# inherit whatever leftover value the C code left in RAX (a captured
# RIP, a stack pointer, etc.), and DxeMain would misinterpret it as
# an error code and unwind into the failure path.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmlaunch)
ASM_PFX(AsmVmlaunch):
    xorl    %eax, %eax            # EFI_SUCCESS -> RAX, in case VMLAUNCH succeeds
    vmlaunch
    pushfq
    pop     %rdx
    test    $0x1, %dl
    jnz     .Llaunch_cf
    test    $0x40, %dl
    jnz     .Llaunch_zf
    movl    $3, %eax
    ret
.Llaunch_cf:
    movl    $1, %eax
    ret
.Llaunch_zf:
    movl    $2, %eax
    ret

ASM_GLOBAL ASM_PFX(AsmVmresume)
ASM_PFX(AsmVmresume):
    xorl    %eax, %eax            # EFI_SUCCESS -> RAX, in case VMRESUME succeeds
    vmresume
    pushfq
    pop     %rdx
    test    $0x1, %dl
    jnz     .Lresume_cf
    test    $0x40, %dl
    jnz     .Lresume_zf
    movl    $3, %eax
    ret
.Lresume_cf:
    movl    $1, %eax
    ret
.Lresume_zf:
    movl    $2, %eax
    ret

# -----------------------------------------------------------------------------
# EFI_STATUS AsmVmxLaunchTrampoline(UINTN CpuIndex)
#
#   v0.23.0 design - the trampoline owns VMLAUNCH.
#
#   Capture the caller's RIP / RSP / RFLAGS AND the caller's callee-saved
#   registers (RBP/RBX/R12/R13/R14/R15), pass the captured state to
#   VmxLaunchGuestForCpu(CpuIndex, GuestRip, GuestRsp, GuestRflags) which
#   loads the VMCS guest-state area, then - on success - restore the
#   caller's callee-saved registers and execute `vmlaunch` directly.
#   On a successful VMLAUNCH, control transfers into VMX non-root mode at
#   the captured RIP - i.e. the instruction after the
#   `call AsmVmxLaunchTrampoline` in the caller - with all callee-saved
#   registers holding the caller's original values.  This function
#   returns only if the launch fails.
#
#   The capture has to be in asm because there is no portable C way to
#   read the return address and the caller's stack pointer without
#   the compiler inserting its own prologue first.
#
#   C ABI (MS x64 - this file): CpuIndex   passed in %rcx (arg 1)
#                               GuestRip   passed in %rdx (arg 2)
#                               GuestRsp   passed in %r8  (arg 3)
#                               GuestRflags passed in %r9 (arg 4)
#   C ABI (SysV - VmxAsm_sysv.S): CpuIndex %rdi, GuestRip %rsi,
#                                 GuestRsp %rdx, GuestRflags %rcx.
#   Returns EFI_STATUS in %rax (only on the failure path).
#
# WHY THE TRAMPOLINE OWNS VMLAUNCH (v0.23.0 redesign):
# In v0.22.x, VmxLaunchGuestForCpu issued AsmVmlaunch from C.  GCC's
# prologue for that function pushed the caller's callee-saved registers
# (RBP/RBX/R12/R13/R14/R15) and reused them as scratch - both for the
# captured RIP/RSP/RFLAGS (spilled into callee-saved registers across
# DEBUG calls) and for cached DebugPrintEnabled / DebugVPrint addresses.
# On VMLAUNCH-success the function never returns, so GCC's epilogue
# (which would `pop` the original caller values back) never runs - the
# guest inherited VmxLaunchGuestForCpu's scratch values, not DxeMain's.
# DxeMain's post-launch code then `call *r12` (GCC's DEBUG macro
# expansion) with R12 = a stale scratch value and crashed.
#
# The v0.23.0 fix moves VMLAUNCH into the trampoline.  The trampoline
# saves the caller's callee-saved registers at entry (before any C code
# runs), calls VmxLaunchGuestForCpu (which only sets up the VMCS and
# returns), then restores the caller's callee-saved registers from its
# own saved copies and executes `vmlaunch` directly.  Because the
# restore happens in asm AFTER the C function returns, the guest sees
# the exact callee-saved register values DxeMain had at the call to
# AsmVmxLaunchTrampoline - as if the trampoline had been a normal
# function that preserved them per SysV ABI.
#
# Stack frame after the prologue (low -> high):
#   [RSP+0x00]  saved captured RFLAGS  (r11, pushed last)
#   [RSP+0x08]  saved captured RSP     (r10)
#   [RSP+0x10]  saved captured RIP     (rax)
#   [RSP+0x18]  saved R15 (caller's value)
#   [RSP+0x20]  saved R14 (caller's value)
#   [RSP+0x28]  saved R13 (caller's value)
#   [RSP+0x30]  saved R12 (caller's value)
#   [RSP+0x38]  saved RBX (caller's value)
#   [RSP+0x40]  saved RBP (caller's value)
#   [RSP+0x48]  return address (caller RIP)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmxLaunchTrampoline)
ASM_PFX(AsmVmxLaunchTrampoline):
    mov    (%rsp), %rax            # RAX = caller's RIP (return address)
    lea    0x8(%rsp), %r10         # R10 = caller's RSP after return
    pushfq
    pop    %r11                    # R11 = current RFLAGS

    #
    # Prologue: save ALL callee-saved registers + the captured values.
    # At entry RSP%16 == 8 (caller's CALL pushed the 8-byte return
    # address).  We push 9 qwords (72 bytes); RSP%16 = (8-72) mod 16
    # = 0 after these pushes - the correct pre-`call` alignment, since
    # the `call` pushes 8 more bytes leaving RSP%16 == 8 at the callee
    # entry (SysV ABI requirement; GCC's `movaps`-based prologues
    # fault otherwise).  No alignment-slack slot is needed.
    #
    # Pushes execute high-address -> low-address; the LAST push lands
    # at the lowest address [RSP+0].  Final stack layout (low -> high):
    #   [RSP+0x00]  saved captured RFLAGS  (r11, pushed last)
    #   [RSP+0x08]  saved captured RSP     (r10)
    #   [RSP+0x10]  saved captured RIP     (rax)
    #   [RSP+0x18]  saved R15 (caller's value)
    #   [RSP+0x20]  saved R14 (caller's value)
    #   [RSP+0x28]  saved R13 (caller's value)
    #   [RSP+0x30]  saved R12 (caller's value)
    #   [RSP+0x38]  saved RBX (caller's value)
    #   [RSP+0x40]  saved RBP (caller's value)
    #   [RSP+0x48]  return address (caller RIP)
    #
    push   %rbp                    # [RSP+0x40] save caller's RBP
    push   %rbx                    # [RSP+0x38] save caller's RBX
    push   %r12                    # [RSP+0x30] save caller's R12
    push   %r13                    # [RSP+0x28] save caller's R13
    push   %r14                    # [RSP+0x20] save caller's R14
    push   %r15                    # [RSP+0x18] save caller's R15
    push   %rax                    # [RSP+0x10] captured RIP
    push   %r10                    # [RSP+0x08] captured RSP
    push   %r11                    # [RSP+0x00] captured RFLAGS

    #
    # Load the MS x64 ABI argument registers for the call to
    # VmxLaunchGuestForCpu(CpuIndex, GuestRip, GuestRsp, GuestRflags):
    #   rcx = CpuIndex, rdx = GuestRip, r8 = GuestRsp, r9 = GuestRflags
    # CpuIndex arrives in rcx; the prologue does not touch rcx, but the
    # assignments below do, so stash it in r15 (the caller's r15 is already
    # saved on the stack).
    #
    mov    %rcx, %r15              # r15 = CpuIndex
    mov    0x10(%rsp), %rdx        # rdx = captured RIP
    mov    0x08(%rsp), %r8         # r8  = captured RSP
    mov    0x00(%rsp), %r9         # r9  = captured RFLAGS
    mov    %r15, %rcx              # rcx = CpuIndex

    #
    # v56 (audit L-1): the Microsoft x64 ABI requires the CALLER to reserve a
    # 32-byte home area at [RSP+0]..[RSP+0x1F] before `call`; the callee is
    # allowed to spill its four register arguments there.  Without it, a
    # callee that spilled r9 (GuestRflags) to [rsp+0x20] would overwrite the
    # saved R15 at [RSP+0x18] and VMLAUNCH would enter the guest with a
    # corrupted callee-saved register.  RSP%16 == 0 here, and the sub keeps it
    # 16-byte aligned, so the `call` still leaves RSP%16 == 8 at callee entry.
    # The captured-value loads above are all relative to the pre-sub RSP; the
    # `add` after the call restores it on both return paths.
    #
    sub    $0x20, %rsp             # MS x64 home area for VmxLaunchGuestForCpu
    #
    # Call VmxLaunchGuestForCpu(CpuIndex, GuestRip, GuestRsp, GuestRflags).
    # v0.23.0: this function ONLY sets up the VMCS guest-state area and
    # returns EFI_STATUS - it does NOT issue VMLAUNCH.  We do that
    # ourselves below, AFTER restoring the caller's callee-saved
    # registers, so the guest sees the caller's values.
    #
    call   ASM_PFX(VmxLaunchGuestForCpu)
    add    $0x20, %rsp             # drop the home area
    # RAX = EFI_STATUS.  If it's an error, restore callee-saved + return.
    # If it's EFI_SUCCESS (0), fall through to the vmlaunch path.
    test   %rax, %rax
    jnz    .Ltramp_fail

    #
    # SUCCESS path: restore the caller's callee-saved registers from
    # our saved copies, then execute `vmlaunch` directly.  VMLAUNCH
    # transfers control to the guest at the captured RIP with the
    # callee-saved registers we just restored.  On success VMLAUNCH
    # never returns; the guest's first instruction is the caller's
    # instruction after `call AsmVmxLaunchTrampoline`.
    #
    # We must zero EAX before VMLAUNCH so the guest sees RAX = 0
    # (= EFI_SUCCESS) - DxeMain's post-launch code treats RAX as the
    # return value of AsmVmxLaunchTrampoline.
    #
    # We discard the captured RFLAGS/RSP/RIP slots on the stack (they
    # were only needed for the call to VmxLaunchGuestForCpu) by
    # popping past them, then restore R15/R14/R13/R12/RBX/RBP.
    #
    add    $0x18, %rsp            # discard captured RFLAGS/RSP/RIP (3 slots)
    pop    %r15                    # restore caller's R15
    pop    %r14                    # restore caller's R14
    pop    %r13                    # restore caller's R13
    pop    %r12                    # restore caller's R12
    pop    %rbx                    # restore caller's RBX
    pop    %rbp                    # restore caller's RBP
    # RSP now points at the return address (caller's RIP).
    xor    %eax, %eax              # RAX = EFI_SUCCESS (guest's view)
    vmlaunch
    #
    # VMLAUNCH-failure fall-through (VMfailInvalid / VMfailValid).
    # The callee-saved registers were already restored above, so they
    # are intact.  We can't easily read VM_INSTRUCTION_ERROR from asm
    # (would need a VMCS read call), so return EFI_DEVICE_ERROR.  The
    # caller's C code logs the failure.
    #
    mov    $0x8000000000000007, %rax   # EFI_DEVICE_ERROR
    ret

.Ltramp_fail:
    #
    # FAILURE path: VmxLaunchGuestForCpu returned a non-zero EFI_STATUS.
    # Restore the caller's callee-saved registers and return the status.
    # Preserve RAX (the status) in R11 (caller-saved) across the pops.
    #
    mov    %rax, %r11              # save EFI_STATUS in r11
    add    $0x18, %rsp            # discard captured RFLAGS/RSP/RIP
    pop    %r15
    pop    %r14
    pop    %r13
    pop    %r12
    pop    %rbx
    pop    %rbp
    mov    %r11, %rax              # restore EFI_STATUS into RAX
    ret

# -----------------------------------------------------------------------------
# UINT32 AsmVmfunc(UINT32 EptpIndex)
#   Only present if VMFUNC is enabled.  We emit it for completeness.
#
#   v52 (audit L-7): this is the MS x64 file, so the first argument is in
#   %ecx, not %edi (that is the SysV register, and the two files are otherwise
#   identical).  There is no caller today; using the wrong register would make
#   a future one execute VMFUNC with a garbage EPTP index.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmVmfunc)
ASM_PFX(AsmVmfunc):
    movl    %ecx, %eax
    vmfunc
    xorl    %eax, %eax
    ret

# -----------------------------------------------------------------------------
# VOID AsmGetRflags(VOID)
#   Helper used during VMX enable/disable to capture / restore RFLAGS.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmGetRflags)
ASM_PFX(AsmGetRflags):
    pushfq
    pop     %rax
    ret

# -----------------------------------------------------------------------------
# VOID AsmSetRflags(UINTN Rflags)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(AsmSetRflags)
ASM_PFX(AsmSetRflags):
    push    %rcx                    # MS x64 ABI: Rflags arrives in rcx
    popfq
    ret

#
# AsmReadCr0 / AsmReadCr4 / AsmWriteCr0 / AsmWriteCr4 are provided by
# MdePkg's BaseLib (GccInlinePriv.c inlines them).  We previously
# defined them here too, which caused a "multiple definition" link
#

#
# Valid only for ELF targets; the COFF/PE assembler rejects it.
#
#if defined(__ELF__)
.section .note.GNU-stack,"",@progbits
#endif

#endif  // ABI guard
