/* SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0 */
/* Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com> */
/*
 * Linker script for the CI-only "unmodified VtxReadRom" payload
 * (hw/bochs/vtx_probe_adapter.c + hw/bios/vtx_rom_read.c), loaded at 0x10000
 * by hw/bochs/vtx_probe_boot.asm.  Written as a script (rather than -Ttext)
 * so GNU ld and ld.lld agree on the image base.
 */

OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)

SECTIONS
{
  . = 0x10000;

  .text : {
    *(.text.start)
    *(.text*)
  }

  .rodata : {
    *(.rodata*)
  }

  .data : {
    *(.data*)
  }

  .bss : {
    *(.bss*)
    *(COMMON)
  }

  /DISCARD/ : {
    *(.comment)
    *(.note*)
    *(.eh_frame*)
  }
}
