; SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
; Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
;
; CI-only boot sector for the ICH7 SPI flash readback arm
; (hw/bochs/README.md, "the SPI flash controller").  It only loads the real
; payload (hw/bochs/spi_probe.asm) from the next eight floppy sectors to
; 0x8000 and jumps to it.  Nothing in this file touches the flash.
;
; Build (see hw/bochs/spi_probe.py):
;   nasm -f bin hw/bochs/spi_probe_boot.asm -o spi_boot.bin
; The result must be exactly 512 bytes.

        BITS 16
        ORG 0x7C00

start:
        cli
        xor     ax, ax
        mov     ds, ax
        mov     es, ax
        mov     ss, ax
        mov     sp, 0x7C00
        sti
        cld

        mov     dl, 0           ; floppy 0, as the BIOS booted it
        xor     ch, ch          ; cylinder 0
        xor     dh, dh          ; head 0
        mov     cl, 2           ; first sector after this boot sector
        mov     bx, 0x8000      ; ES:BX = 0000:8000
        mov     ax, 0x0208      ; AH=02 read sectors, AL=8
        int     0x13
        jc      .fail
        jmp     0x0000:0x8000

.fail:
        cli
        hlt
        jmp     .fail

        times 510-($-$$) db 0
        dw      0xAA55
