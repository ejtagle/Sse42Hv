; SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
; Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
;
; 32-bit protected-mode entry for the "unmodified VtxReadRom" CI payload
; (hw/bochs/vtx_probe_adapter.c, linked from hw/bochs/spi_probe.py).  The boot
; sector jumps to 0x10000, which is the start of this stub.
;
; Build: nasm -f elf32 hw/bochs/vtx_probe_start32.asm -o vtx_start32.o

        BITS 32
        section .text
        global _start
        extern vtx_probe_main

_start:
        call    vtx_probe_main
.hang:
        cli
        hlt
        jmp     .hang
