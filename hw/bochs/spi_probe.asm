; SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
; Copyright (c) 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
;
; CI-only payload for the ICH7 SPI flash readback arm.
;
; It performs the same register dance the firmware's rung 1 performs
; (docs/ROM_SELF_ANALYSIS.md section 2.3): read RCBA from PCI 0:1f.0 offset
; 0xf0, then drive SPIS/SPIC/SPIA/SPID at RCBA + 0x3020 to read the whole
; flash.  It leaves the dump at DUMP_ADDR, where the host's BX_MEMDUMP
; (hw/bochs patch 0003) captures it.  The host compares the dump's SHA-256
; with the romimage file's SHA-256: byte equality is the proof that the
; emulated controller returned the real image, not a stub.
;
; The payload also exercises the read-only guarantee in the emulator:
;   * a PAGE PROGRAM (0x02) opcode must end in FCERR and must not be executed;
;   * an address at the end of the flash must end in FCERR;
;   * RCBA must be relocatable, and the new window must decode.
;
; Loaded at 0x8000 by hw/bochs/spi_probe_boot.asm.  Build:
;   nasm -f bin -DROM_SIZE=<bytes> -DDUMP_ADDR=0x50000 \
;        hw/bochs/spi_probe.asm -o spi_payload.bin

        BITS 16
        ORG 0x8000

%ifndef ROM_SIZE
%define ROM_SIZE 131072
%endif
%ifndef DUMP_ADDR
%define DUMP_ADDR 0x00050000
%endif

%define CHUNK           64
%define SPIBAR_OFF      0x3020

; SPIS: clear both status encodings (write-1-to-clear):
;   CDS 0x0004 | CDS_ALT 0x0002 | FCERR 0x0008 | FCERR_ALT 0x0020
%define SPIS_CLEAR      0x002e
; FCERR at bit 3 (ICH7) and bit 5 (the harness brief's alias)
%define SPIS_FCERR      0x0028
; SPIC: DS(0x4000) | DBC=63(0x3f00) | opcode index 2(0x0020) | SCGO(0x0002)
%define SPIC_READ64     0x7f22

start:
        cli
        xor     ax, ax
        mov     ds, ax
        mov     es, ax
        mov     ss, ax
        mov     sp, 0x7c00
        sti
        cld

        ; The SPI window is at 0xfed1f020 and the dump at 0x50000: both are
        ; outside a real-mode segment's 64 KiB limit.  Enter "unreal mode"
        ; (flat 4 GiB data selectors cached, then PE cleared) so the same
        ; 16-bit code can use 32-bit offsets.  No BIOS call is made afterwards,
        ; so interrupts are left disabled.
        call    enter_unreal
        cli

        call    serial_init
        mov     si, msg_begin
        call    puts

        ; ---- RCBA from PCI 0:1f.0 config dword 0xf0 ----------------------
        mov     eax, 0x80000000 | (0x1f << 11) | 0xf0
        mov     dx, 0xcf8
        out     dx, eax
        mov     dx, 0xcfc
        in      eax, dx
        mov     [rcba], eax
        and     eax, 0xffffc000
        add     eax, SPIBAR_OFF
        mov     [spibar], eax
        mov     ebx, eax

        mov     si, msg_rcba
        call    puts
        mov     eax, [rcba]
        call    put_hex32
        mov     si, msg_spibar
        call    puts
        mov     eax, [spibar]
        call    put_hex32
        call    crlf

        ; A reader may rely on the reset opcode menu; program it explicitly
        ; here so this arm tests the controller rather than the reset values.
        ; Index 2 = 0x03 (READ with address), OPTYPE entry 2 = 2.
        mov     dword [ebx+0x58], 0x05030201
        mov     dword [ebx+0x5c], 0x0bd89f20
        mov     word  [ebx+0x56], 0xb32d
        mov     word  [ebx+0x54], 0x0000

        ; ---- read the whole flash into DUMP_ADDR -------------------------
        mov     dword [src_off], 0
        mov     dword [dst_ptr], DUMP_ADDR
.read_loop:
        call    spi_read_chunk
        jc      .fail_read
        mov     eax, [src_off]
        add     eax, CHUNK
        mov     [src_off], eax
        cmp     eax, ROM_SIZE
        jb      .read_loop
        mov     si, msg_read
        call    puts

        ; ---- RCBA must be relocatable, and the new window must decode ----
        call    test_reloc
        jc      .fail_reloc
        mov     si, msg_reloc
        call    puts

        ; ---- a program opcode must be refused, never executed ------------
        call    test_write_opcode
        jc      .fail_write
        mov     si, msg_write
        call    puts

        ; ---- an address outside the flash must be refused ----------------
        call    test_range
        jc      .fail_range
        mov     si, msg_range
        call    puts

        mov     si, msg_done
        call    puts
        jmp     halt

.fail_read:
        mov     si, msg_fail_read
        jmp     fail
.fail_reloc:
        mov     si, msg_fail_reloc
        jmp     fail
.fail_write:
        mov     si, msg_fail_write
        jmp     fail
.fail_range:
        mov     si, msg_fail_range
fail:
        call    puts
        mov     si, msg_spis
        call    puts
        mov     ax, [ebx]
        call    put_hex16
        call    crlf
halt:
        cli
        hlt
        jmp     halt

; ---------------------------------------------------------------------------
; enter_unreal - cache flat 4 GiB data descriptors, then return to real mode.
; The segment registers keep the cached limits, so 32-bit offsets reach the
; SPI window and the dump buffer while the CPU is still in real mode.
; ---------------------------------------------------------------------------
enter_unreal:
        push    eax
        lgdt    [gdt_desc]
        mov     eax, cr0
        or      al, 1
        mov     cr0, eax
        jmp     0x0008:.pm       ; reload CS with a valid 16-bit flat code segment
.pm:
        mov     ax, 0x10
        mov     ds, ax
        mov     es, ax
        mov     fs, ax
        mov     gs, ax
        mov     ss, ax
        mov     eax, cr0
        and     al, 0xfe
        mov     cr0, eax
        jmp     short .rm
.rm:
        pop     eax
        ret

        align   8
gdt:
        dq      0
        ; 0x08: 16-bit code, base 0, limit 4 GiB, present, ring 0, exec/read
        dq      0x008f9a000000ffff
        ; 0x10: 16-bit data, base 0, limit 4 GiB, present, ring 0, rw
        dq      0x008f92000000ffff
gdt_end:
gdt_desc:
        dw      gdt_end - gdt - 1
        dd      gdt

; ---------------------------------------------------------------------------
; spi_start - run one SPI cycle.
;   in : ebx = SPIBAR, [src_off] = flash address, cx = byte count (1..64)
;   out: CF=0 cycle completed without FCERR, CF=1 FCERR or timeout
; ---------------------------------------------------------------------------
spi_start:
        mov     word [ebx+0], SPIS_CLEAR
        mov     eax, [src_off]
        and     eax, 0x00ffffff
        mov     [ebx+4], eax
        movzx   ecx, cx
        dec     ecx
        and     ecx, 0x003f
        shl     ecx, 8
        or      ecx, 0x4022          ; DS | SCGO | opcode index 2
        mov     [ebx+2], cx
        mov     ecx, 0x00080000
.poll:
        mov     ax, [ebx+0]
        test    ax, SPIS_CLEAR
        jnz     .done
        dec     ecx
        jnz     .poll
        stc
        ret
.done:
        test    ax, SPIS_FCERR
        jnz     .err
        clc
        ret
.err:
        stc
        ret

; ---------------------------------------------------------------------------
; spi_read_chunk - run one 64-byte READ and copy SPID to [dst_ptr].
;   in : ebx = SPIBAR, [src_off] = address, [dst_ptr] = destination
;   out: CF=0 copied, CF=1 cycle failed
; ---------------------------------------------------------------------------
spi_read_chunk:
        mov     cx, CHUNK
        call    spi_start
        jc      .out
        mov     esi, ebx
        add     esi, 8
        mov     edi, [dst_ptr]
        mov     ecx, CHUNK / 4
.copy:
        mov     eax, [esi]
        mov     [edi], eax
        add     esi, 4
        add     edi, 4
        dec     ecx
        jnz     .copy
        mov     [dst_ptr], edi
        clc
.out:
        ret

; ---------------------------------------------------------------------------
; test_reloc - move RCBA to 0xfebf0000, prove the new window decodes, restore.
;   out: CF=0 pass, CF=1 fail
; ---------------------------------------------------------------------------
test_reloc:
        mov     dword [newrcba], 0xfebf0000
        mov     eax, 0x80000000 | (0x1f << 11) | 0xf0
        mov     dx, 0xcf8
        out     dx, eax
        mov     dx, 0xcfc
        mov     eax, [newrcba]
        out     dx, eax
        ; read it back
        mov     dx, 0xcf8
        mov     eax, 0x80000000 | (0x1f << 11) | 0xf0
        out     dx, eax
        mov     dx, 0xcfc
        in      eax, dx
        and     eax, 0xffffc000
        cmp     eax, [newrcba]
        jne     .bad
        ; the relocated window must decode: write and read SPIA there
        mov     ebx, [newrcba]
        add     ebx, SPIBAR_OFF
        mov     dword [ebx+4], 0x00123456
        mov     eax, [ebx+4]
        and     eax, 0x00ffffff
        cmp     eax, 0x00123456
        jne     .bad
        ; an unimplemented byte in the window reads 0 when the window is
        ; decoded (0xff is Bochs' "no handler" value)
        mov     al, [ebx+0x48]
        test    al, al
        jnz     .bad
        clc
        jmp     .restore
.bad:
        stc
.restore:
        pushf
        mov     dx, 0xcf8
        mov     eax, 0x80000000 | (0x1f << 11) | 0xf0
        out     dx, eax
        mov     dx, 0xcfc
        mov     eax, [rcba]
        out     dx, eax
        mov     ebx, [spibar]
        popf
        ret

; ---------------------------------------------------------------------------
; test_write_opcode - a PAGE PROGRAM (0x02) cycle must end in FCERR.
;   out: CF=0 rejected with FCERR (pass), CF=1 anything else (fail)
; ---------------------------------------------------------------------------
test_write_opcode:
        mov     byte [ebx+0x5a], 0x02   ; OPMENU[2] = PAGE PROGRAM
        mov     dword [src_off], 0
        mov     cx, 1
        call    spi_start
        mov     byte [ebx+0x5a], 0x03   ; restore READ before judging
        jnc     .bad
        mov     ax, [ebx+0]
        test    ax, SPIS_FCERR
        jz      .bad
        clc
        ret
.bad:
        stc
        ret

; ---------------------------------------------------------------------------
; test_range - reading at ROM_SIZE (one byte past the flash) must end in FCERR.
;   out: CF=0 rejected with FCERR (pass), CF=1 anything else (fail)
; ---------------------------------------------------------------------------
test_range:
        mov     dword [src_off], ROM_SIZE
        mov     cx, 1
        call    spi_start
        jnc     .bad
        mov     ax, [ebx+0]
        test    ax, SPIS_FCERR
        jz      .bad
        clc
        ret
.bad:
        stc
        ret

; ---------------------------------------------------------------------------
; serial console (16550 at 0x3f8), 115200 8N1
; ---------------------------------------------------------------------------
serial_init:
        mov     dx, 0x3f9
        xor     al, al
        out     dx, al              ; IER = 0
        mov     dx, 0x3fb
        mov     al, 0x80
        out     dx, al              ; LCR: DLAB
        mov     dx, 0x3f8
        mov     al, 1
        out     dx, al              ; divisor = 1 (115200)
        mov     dx, 0x3f9
        xor     al, al
        out     dx, al
        mov     dx, 0x3fb
        mov     al, 0x03
        out     dx, al              ; 8N1
        mov     dx, 0x3fa
        mov     al, 0xc7
        out     dx, al              ; FIFO enable + clear
        mov     dx, 0x3fc
        mov     al, 0x03
        out     dx, al              ; DTR | RTS
        ret

putc:
        push    ax
        push    dx
        mov     ah, al
        mov     dx, 0x3fd
.wait:
        in      al, dx
        test    al, 0x20
        jz      .wait
        mov     dx, 0x3f8
        mov     al, ah
        out     dx, al
        pop     dx
        pop     ax
        ret

puts:
        push    ax
        push    si
.next:
        lodsb
        test    al, al
        jz      .done
        call    putc
        jmp     .next
.done:
        pop     si
        pop     ax
        ret

put_hex32:
        mov     cx, 8
        jmp     put_hex_n

put_hex16:
        movzx   eax, ax
        mov     cx, 4
put_hex_n:
        rol     eax, 4
        push    eax
        and     al, 0x0f
        add     al, '0'
        cmp     al, '9'
        jbe     .emit
        add     al, 'a' - '9' - 1
.emit:
        call    putc
        pop     eax
        dec     cx
        jnz     put_hex_n
        ret

crlf:
        mov     al, 13
        call    putc
        mov     al, 10
        call    putc
        ret

put_space:
        mov     al, ' '
        call    putc
        ret

; ---------------------------------------------------------------------------
; data
; ---------------------------------------------------------------------------
rcba     dd 0
spibar   dd 0
newrcba  dd 0
src_off  dd 0
dst_ptr  dd 0

msg_begin      db 'SPI-PROBE: begin', 13, 10, 0
msg_rcba       db 'SPI-PROBE: rcba=', 0
msg_spibar     db ' spibar=', 0
msg_read       db 'SPI-PROBE: read done', 13, 10, 0
msg_reloc      db 'SPI-PROBE: reloc ok', 13, 10, 0
msg_write      db 'SPI-PROBE: write opcode rejected', 13, 10, 0
msg_range      db 'SPI-PROBE: range rejected', 13, 10, 0
msg_done       db 'SPI-PROBE: dump done', 13, 10, 0
msg_fail_read  db 'SPI-PROBE: FAIL read', 13, 10, 0
msg_fail_reloc db 'SPI-PROBE: FAIL reloc', 13, 10, 0
msg_fail_write db 'SPI-PROBE: FAIL write opcode accepted', 13, 10, 0
msg_fail_range db 'SPI-PROBE: FAIL out-of-range read accepted', 13, 10, 0
msg_spis       db 'SPI-PROBE: spis=', 0
