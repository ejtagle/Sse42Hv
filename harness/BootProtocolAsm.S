#------------------------------------------------------------------------------
#  BootProtocolAsm.S
#
#  Helpers for the x86 boot protocol path.
#
#    VOID AsmLoadBootGdt (VOID);
#      Installs a GDT whose selector 0x08 is a flat 32-bit code segment and
#      0x10 a flat 32-bit data segment.  Those are the selectors the mode
#      switch (MdePkg's AsmDisablePaging64) far-transfers into.
#
#  The actual long-mode -> protected-mode transition is NOT hand-rolled here:
#  MdePkg's AsmDisablePaging64 already does it correctly (it copies the
#  transition stub below 4 GB, clears CR0.PG, then EFER.LME, then CR4.PAE, and
#  transfers control with the caller's context registers).  Using it removes a
#  whole class of mistakes from this file.
#------------------------------------------------------------------------------

    .text
    .code64

// null, code32 (flat 4 GB, D=1, L=0), data32 (flat 4 GB, D=1)
    .align 16
gBootGdt:
    .quad 0x0000000000000000            // 0x00 null
    .quad 0x00CF9A000000FFFF            // 0x08 code32
    .quad 0x00CF92000000FFFF            // 0x10 data32

//
// LGDT in 64-bit mode reads a TEN-byte pseudo-descriptor (2-byte limit plus an
// 8-byte base).  A 6-byte, 32-bit style descriptor here makes the CPU load
// garbage for the high half of the base.
//
    .align 16
gBootGdtDesc:
    .word 0x17                          // limit: 24 bytes - 1
    .quad gBootGdt                      // base, 64-bit form

ASM_GLOBAL ASM_PFX(AsmLoadBootGdt)
ASM_PFX(AsmLoadBootGdt):
    cli
    lgdt    gBootGdtDesc(%rip)
    ret
