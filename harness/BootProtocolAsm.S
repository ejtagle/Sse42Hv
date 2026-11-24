#------------------------------------------------------------------------------
#  BootProtocolAsm.S
#
#  64-bit -> 32-bit protected mode transition and jump into a Linux bzImage
#  entry point, per the x86 boot protocol ("The 32-bit Boot Protocol").
#
#  EFIAPI VOID AsmEnterProtModeKernel (UINT32 EntryPoint, UINT32 BootParams,
#                                      UINT32 StackTop);
#     rcx = entry point (physical, < 4 GB)
#     rdx = physical address of boot_params
#     r8  = stack top (physical, < 4 GB)
#
#  Stage markers: one character is written to COM1 after each step, so when this
#  faults the last character in the log names the faulting instruction.
#     A entered        B lgdt done      C far return to 32-bit code done
#     D PG cleared     E LME cleared    F segments loaded     G jumping
#------------------------------------------------------------------------------

    .text
    .code64

# Write a marker byte to COM1 (0x3F8).  Clobbers AX and DX only.
    .macro MARK_64 ch
    pushq   %rax
    pushq   %rdx
    movw    $0x3F8, %dx
    movb    $\ch, %al
    outb    %al, %dx
    popq    %rdx
    popq    %rax
    .endm

    .macro MARK_32 ch
    pushl   %eax
    pushl   %edx
    movw    $0x3F8, %dx
    movb    $\ch, %al
    outb    %al, %dx
    popl    %edx
    popl    %eax
    .endm

// GDT for 32-bit protected mode: null, code32 (flat 4 GB, D=1), data32.
    .align 16
gGdt32:
    .quad 0x0000000000000000            // null
    .quad 0x00CF9A000000FFFF            // code32: base 0, limit 4G, G=1 D=1, type A
    .quad 0x00CF92000000FFFF            // data32: base 0, limit 4G, G=1 D=1, type 2

//
// LGDT in 64-bit mode reads a TEN-byte pseudo-descriptor: 2-byte limit plus an
// 8-byte base.  A 6-byte (32-bit style) descriptor here makes the CPU load
// garbage for the high half of the base, and every later far transfer faults.
//
    .align 16
gGdt32Desc:
    .word 0x17                          // limit: 24 bytes - 1
    .quad gGdt32                        // base, 64-bit form

    .align 16
ASM_GLOBAL ASM_PFX(AsmEnterProtModeKernel)
ASM_PFX(AsmEnterProtModeKernel):
    cli
    MARK_64 'A'

    # Keep the arguments in registers that survive the mode switch.
    movl    %ecx, %eax                  # entry point
    movl    %edx, %esi                  # boot_params -> %esi for the kernel
    movl    %r8d, %esp                  # 32-bit stack top

    lgdt    gGdt32Desc(%rip)
    MARK_64 'B'

    # Enter compatibility mode: far return to CS=0x08 (32-bit code segment).
    pushq   $0x08
    leaq    .Lcompat(%rip), %rcx
    pushq   %rcx
    lretq

    .code32
.Lcompat:
    MARK_32 'C'

    # Leave long mode in the order the SDM requires: EFER.LME may only be
    # modified while paging is disabled, so clear CR0.PG first, LME after.
    movl    %cr0, %ecx
    andl    $0x7FFFFFFF, %ecx           # clear bit 31 (PG)
    movl    %ecx, %cr0
    MARK_32 'D'

    movl    $0xC0000080, %ecx
    rdmsr
    andl    $0xFFFFFEFF, %eax           # clear bit 8 (LME)
    wrmsr
    MARK_32 'E'

    # Flat 32-bit data segments.
    movw    $0x10, %cx
    movw    %cx, %ds
    movw    %cx, %es
    movw    %cx, %ss
    movw    %cx, %fs
    movw    %cx, %gs
    MARK_32 'F'

    # Boot protocol register state: %esi already holds boot_params.
    xorl    %ebp, %ebp
    xorl    %edi, %edi
    xorl    %ebx, %ebx
    xorl    %edx, %edx
    cli
    MARK_32 'G'

    jmp     *%eax

    .code64
