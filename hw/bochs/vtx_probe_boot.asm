; SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
; Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
;
; CI-only boot sector for the "unmodified VtxReadRom against the emulated ICH7
; SPI controller" arm (hw/bochs/README.md, patch 0009).  It loads the 32-bit
; payload (the real hw/bios/vtx_rom_read.c plus a tiny platform adapter) from
; the next 64 floppy sectors to 0x10000, enters 32-bit protected mode with flat
; segments and jumps to it.  Nothing here touches the flash.
;
; Build (see hw/bochs/spi_probe.py):
;   nasm -f bin hw/bochs/vtx_probe_boot.asm -o vtx_boot.bin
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

        ; Load 64 sectors (32 KiB) to 0x10000, one BIOS sector at a time so
        ; the CHS walk is explicit: cylinder 0, head 0/1, sectors 2..18.
        mov     ax, 0x1000
        mov     es, ax
        xor     bx, bx          ; ES:BX = 1000:0000 = 0x10000
        mov     dl, 0           ; floppy 0
        xor     ch, ch
        xor     dh, dh
        mov     cl, 2
        mov     si, 64
.read:
        mov     ax, 0x0201      ; AH=02 read one sector
        int     0x13
        jc      fail
        add     bx, 512
        inc     cl
        cmp     cl, 19
        jb      .next
        mov     cl, 1
        inc     dh
        cmp     dh, 2
        jb      .next
        xor     dh, dh
        inc     ch
.next:
        dec     si
        jnz     .read

        ; A20 and 32-bit protected mode with flat segments.  Interrupts stay
        ; disabled from here on: the payload has no IDT (a timer IRQ would
        ; triple-fault) and needs none - it only polls port 0x3F8 and MMIO.
        cli
        in      al, 0x92
        or      al, 2
        out     0x92, al
        lgdt    [gdt_desc]
        mov     eax, cr0
        or      al, 1
        mov     cr0, eax
        jmp     0x08:pm32

fail:
        cli
        hlt
        jmp     fail

        BITS 32
pm32:
        mov     ax, 0x10
        mov     ds, ax
        mov     es, ax
        mov     fs, ax
        mov     gs, ax
        mov     ss, ax
        mov     esp, 0x00090000
        jmp     0x00010000

        align   8
gdt:
        dq      0
        ; 0x08: 32-bit code, base 0, limit 4 GiB, present, ring 0, exec/read
        dq      0x00cf9a000000ffff
        ; 0x10: 32-bit data, base 0, limit 4 GiB, present, ring 0, rw
        dq      0x00cf92000000ffff
gdt_end:
gdt_desc:
        dw      gdt_end - gdt - 1
        dd      gdt

        times 510-($-$$) db 0
        dw      0xAA55
