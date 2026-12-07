#------------------------------------------------------------------------------
#  BootProtocolAsm.S
#
#  Helpers for the x86 boot protocol path.
#
#  VOID EFIAPI AsmJumpKernel64 (UINT32 EntryPoint, UINT32 BootParams,
#                               UINT32 StackTop);
#      rcx = kernel 64-bit entry point (physical, < 4 GB)
#      rdx = physical address of boot_params (goes to %rsi)
#      r8  = stack top (physical)
#
#  Why the 64-bit entry and not the 32-bit one: without Unrestricted Guest
#  (which Penryn lacks) a VMX guest must keep CR0.PG set - IA32_VMX_CR0_FIXED0
#  has PG in it, so a guest that clears paging is an invalid guest state and VM
#  entry fails.  The 32-bit boot protocol requires exactly that state, so it
#  cannot be used under this hypervisor.  The 64-bit entry point (xloadflags
#  XLF_KERNEL_64) runs with paging enabled, which is legal here, and the
#  firmware's identity map already covers the kernel.
#
#  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
#  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#------------------------------------------------------------------------------
#
#  CALLING CONVENTION: AsmJumpKernel64 is declared EFIAPI in SelfTest.c.
#  EDK II defines EFIAPI as __attribute__((ms_abi)) for GCC and clang and
#  the default convention for MSVC, so the arguments arrive in the Microsoft
#  x64 registers on every supported toolchain:
#
#      argument     EFIAPI (this file)   System V default (NOT used here)
#      ----------   ------------------   -------------------------------
#      arg 1        %rcx                 %rdi
#      arg 2        %rdx                 %rsi
#      arg 3        %r8                  %rdx
#
#  Do not "port" these registers to %rdi/%rsi/%rdx: the EFIAPI annotation,
#  not the compiler default, decides the convention.  If the prototype ever
#  loses EFIAPI this file becomes wrong on GCC/clang (SysV).
#
#include "VmxAsmAbi.h"

#if !SSE42HV_ASM_EFIAPI_IS_MS
#error "BootProtocolAsm.S assumes EDK II EFIAPI is the Microsoft x64 convention, which is false for this toolchain."
#endif

    .text
    .code64

// null, 64-bit code (L=1), data
    .align 16
gKernGdt:
    .quad 0x0000000000000000            // 0x00 null
    .quad 0x00AF9A000000FFFF            // 0x08 code64: L=1, D=0
    .quad 0x00CF92000000FFFF            // 0x10 data

//
// LGDT in 64-bit mode reads a TEN-byte pseudo-descriptor.
//
    .align 16
gKernGdtDesc:
    .word 0x17                          // limit: 24 bytes - 1
    .quad gKernGdt

    .align 16
ASM_GLOBAL ASM_PFX(AsmJumpKernel64)
ASM_PFX(AsmJumpKernel64):
    cli
    lgdt    gKernGdtDesc(%rip)

    # Reload the data segments from our own GDT; CS stays as-is (64-bit).
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs

    movl    %ecx, %eax                  # entry point
    movl    %edx, %esi                  # boot_params -> %rsi
    movl    %r8d, %esp                  # 32-bit store zero-extends into %rsp

    # Boot protocol: no interrupts, direction flag clear, other GPRs zero.
    xorl    %ebp, %ebp
    xorl    %edi, %edi
    xorl    %ebx, %ebx
    xorl    %edx, %edx
    cld

    jmp     *%rax

// GDT and descriptor as defined above.
