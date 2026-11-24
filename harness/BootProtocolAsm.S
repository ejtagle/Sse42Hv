#------------------------------------------------------------------------------
#  BootProtocolAsm.S
#
#  64-bit -> 32-bit protected mode transition and jump into a Linux bzImage
#  entry point, per the x86 boot protocol ("The 32-bit Boot Protocol").
#
#  Why this exists: starting a bzImage through its EFI stub lets the firmware
#  decide where the kernel lands, and on this platform the placement does not
#  match the virtual mapping the decompressed kernel builds (measured: the
#  kernel runs at physical 0x224Exxx, jumps to 0xFFFFFFFF8124E5E0 and triple
#  faults).  Entering through the boot protocol puts the load address under our
#  control and removes the EFI stub, SetVirtualAddressMap and the firmware's
#  image placement from the picture entirely.
#
#  EFIAPI VOID AsmEnterProtModeKernel (UINT32 EntryPoint, UINT32 BootParams,
#                                      UINT32 StackTop);
#     rcx = entry point (physical, < 4 GB)
#     rdx = physical address of boot_params
#     r8  = stack top (physical, < 4 GB)
#
#  On entry: long mode, paging on, boot services still valid.
#  On return: never - control passes to the kernel with paging off, flat
#  32-bit protected mode, %esi = boot_params, interrupts disabled.
#------------------------------------------------------------------------------

    .text
    .code64

// GDT for 32-bit protected mode: null, code32 (flat 4 GB, D=1), data32.
    .align 16
gGdt32:
    .quad 0x0000000000000000            // null
    .quad 0x00CF9A000000FFFF            // code32: base 0, limit 4G, G=1 D=1, type A
    .quad 0x00CF92000000FFFF            // data32: base 0, limit 4G, G=1 D=1, type 2

gGdt32Desc:
    .word 0x17                          // limit: 24 bytes - 1
    .long gGdt32                        // base (below 4 GB)

    .align 16
ASM_GLOBAL ASM_PFX(AsmEnterProtModeKernel)
ASM_PFX(AsmEnterProtModeKernel):
    cli

    # Keep the arguments in registers that survive the mode switch.
    movl    %ecx, %eax                  # entry point
    movl    %edx, %esi                  # boot_params -> %esi for the kernel
    movl    %r8d, %esp                  # 32-bit stack top

    # Load the 32-bit GDT (10-byte pseudo-descriptor while still in long mode).
    lgdt    gGdt32Desc(%rip)

    # Enter compatibility mode: far return to CS=0x08 (32-bit code segment).
    pushq   $0x08
    leaq    .Lcompat(%rip), %rcx
    pushq   %rcx
    lretq

    .code32
.Lcompat:
    # Now in 32-bit compatibility mode with paging still on.
    #
    # Leave long mode in the order the SDM requires: EFER.LME can only be
    # modified while paging is disabled, so clear CR0.PG first and LME after.
    movl    %cr0, %ecx
    andl    $0x7FFFFFFF, %ecx           # clear bit 31 (PG)
    movl    %ecx, %cr0

    movl    $0xC0000080, %ecx
    rdmsr
    andl    $0xFFFFFEFF, %eax           # clear bit 8 (LME)
    wrmsr

    # Flat 32-bit data segments.
    movw    $0x10, %cx
    movw    %cx, %ds
    movw    %cx, %es
    movw    %cx, %ss
    movw    %cx, %fs
    movw    %cx, %gs

    # Boot protocol register state: %esi already holds boot_params.
    xorl    %ebp, %ebp
    xorl    %edi, %edi
    xorl    %ebx, %ebx
    xorl    %edx, %edx
    cli

    # Jump to the kernel's 32-bit entry point.
    jmp     *%eax

    .code64
