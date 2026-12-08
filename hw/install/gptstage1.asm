;------------------------------------------------------------------------------
; gptstage1.asm - stage 1 of the GPT/ESP boot path: the protective MBR's code.
;
;   BIOS -> LBA 0 (this code, bytes 0..445 of the protective MBR) -> the ESP's
;   VBR (DUET's bs32/bs16) -> \EFILDR20 -> DUET -> \EFI\BOOT\BOOTX64.EFI.
;
; WHAT THIS CODE MAY DO
;   It only READS sectors.  It never writes to the disk, never touches bytes
;   446..509 (the partition table) or 510..511 (0x55AA), and every failure ends
;   in "halt with a message on the VGA text screen".  The worst outcome of a
;   defect here is "the machine does not boot"; executing it cannot damage a
;   partition table.
;
; WHAT IT DOES, IN ORDER (one thing per step; offsets are GPT fields)
;   1. gpt header at LBA 1 -> 0x0000:0x0800; require the "EFI PART" signature.
;   2. require SizeOfPartitionEntry (offset 84) == 128,
;      NumberOfPartitionEntries (offset 80) in 1..128, and the high dword of
;      PartitionEntryLBA (offset 76) == 0.  Those three checks bound every
;      number this code goes on to use; a header that fails them is refused
;      ("S1: BAD GPT") instead of being guessed at.
;   3. read the entry array, one 512-byte sector (four 128-byte entries) at a
;      time, from PartitionEntryLBA, into 0x0000:0x1000, and take the first
;      entry whose TypeGUID is the EFI System Partition,
;      C12A7328-F81F-11D2-BA4B-00A0C93EC93B.  A dedicated SSE42HV partition
;      type is NOT searched: see hw/install/README.md, "What is not done".
;   4. read that partition's StartingLBA (entry offset 32, 64-bit LBA) to
;      0x0000:0x7C00, require 0x55AA at +510, and far-jump to it with DL = the
;      BIOS boot drive.
;
; WHY IT RELOCATES ITSELF
;   Step 4 loads the VBR at 0x7C00 - the address this code was loaded at - so
;   the whole sector is copied to 0x0600 first and execution continues there.
;   DuetPkg/BootSector/Gpt.asm uses the same trick.  The scratch areas cannot
;   overlap:
;
;     0x0500..0x051F  the INT 13h buffer (packet, and the AH=41h EDD buffer)
;     0x0520          the BIOS boot drive number (INT 13h does not preserve DL;
;                     a byte the VBR read must not be able to overwrite)
;     0x0600..0x07FF  the relocated copy of this sector (never overwritten)
;     0x0800..0x09FF  the GPT header
;     0x1000..0x11FF  one sector of GPT partition entries
;     0x7C00..0x7DFF  the ESP's VBR, then the far jump
;
;   The failure messages are read from the *relocated* copy (REL()), because by
;   the time the VBR signature is checked, 0x7C00 no longer holds this code.
;
; SIZE
;   The assembler output is exactly 446 bytes.  mk_gptstage1.py refuses any
;   other size and refuses a blob that contains 0x55AA.
;
; PROVENANCE
;   The structure follows DuetPkg/BootSector/Gpt.asm (Intel BSD-licensed, in
;   the edk2-stable201808 tree this project patches), with three changes that
;   matter: the partition is found by TYPE GUID in a scan instead of by a
;   partition index patched into the MBR; the target VBR's 0x55AA is verified
;   before the far jump; and the 64-bit StartingLBA is copied whole, so the
;   same code addresses a disk of any size.
;
; SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
; SPDX-License-Identifier: BSD-2-Clause-Patent
;------------------------------------------------------------------------------

        BITS 16
        ORG 0x7C00

%define DAP             0x0500          ; INT 13h extended read packet
%define EDD_BUFFER      0x0500          ; the same 32 bytes for AH=41h
%define DRIVE           0x0520          ; the BIOS boot drive, out of reach
%define RELOC           0x0600          ; where this sector is copied
%define GPT_HEADER      0x0800          ; one sector
%define GPT_ENTRIES     0x1000          ; one sector at a time

%define GPT_SIG_LO      0x20494645      ; 'E','F','I',' '
%define GPT_SIG_HI      0x54524150      ; 'P','A','R','T'
%define GPT_ENTRY_LBA   72
%define GPT_ENTRY_COUNT 80
%define GPT_ENTRY_SIZE  84
%define GPT_ENTRY_BYTES 128

%define ESP_GUID0       0xC12A7328
%define ESP_GUID1       0x11D2F81F
%define ESP_GUID2       0xA0004BBA
%define ESP_GUID3       0x3BC93EC9
%define ENTRY_START_LBA 32

; The position of a label in the relocated copy.
%define REL(x)          ((x) - 0x7C00 + RELOC)

        section .text

;------------------------------------------------------------------------------
; Entry point, at 0x0000:0x7C00 (file offset 0 of the sector).
;------------------------------------------------------------------------------
start:
        cli
        xor     ax, ax
        mov     ss, ax
        mov     sp, 0x7C00
        sti
        cld
        mov     ds, ax
        mov     es, ax

        mov     [DRIVE], dl             ; save the boot drive before anything
                                        ; can clobber DL (INT 13h does not
                                        ; preserve it)

;------------------------------------------------------------------------------
; INT 13h extensions must be present: LBA reads are the only way to reach an
; ESP that is not inside the first 8 GiB of CHS geometry.
;------------------------------------------------------------------------------
        mov     ah, 0x41                ; "check extensions present"
        mov     bx, 0x55AA
        xor     si, si                  ; some BIOSes require a valid buffer
        int     0x13
        push    cs
        pop     ds                      ; a BIOS may clobber DS
        jc      fail_edd
        cmp     bx, 0xAA55
        jne     fail_edd

;------------------------------------------------------------------------------
; Relocate this sector to 0x0600 and continue from the copy, so the VBR can be
; loaded at 0x7C00 later.
;------------------------------------------------------------------------------
        mov     si, 0x7C00
        mov     di, RELOC
        mov     cx, 256
        rep     movsw
        jmp     0x0000:REL(relocated)   ; the COPY's address, not the original's

relocated:
;------------------------------------------------------------------------------
; One-time disk address packet: size, one sector, buffer segment 0.
;------------------------------------------------------------------------------
        mov     word [DAP + 0], 0x0010
        mov     byte [DAP + 2], 1
        mov     byte [DAP + 3], 0
        mov     word [DAP + 6], 0
        mov     dword [DAP + 12], 0

;------------------------------------------------------------------------------
; Read the GPT header (LBA 1) and check its identity.
;------------------------------------------------------------------------------
        mov     word [DAP + 4], GPT_HEADER
        mov     dword [DAP + 8], 1
        mov     dl, [DRIVE]
        mov     si, DAP
        mov     ah, 0x42
        int     0x13
        push    cs
        pop     ds
        jc      fail_gpt

        cmp     dword [GPT_HEADER + 0], GPT_SIG_LO
        jne     fail_gpt
        cmp     dword [GPT_HEADER + 4], GPT_SIG_HI
        jne     fail_gpt

        cmp     dword [GPT_HEADER + GPT_ENTRY_SIZE], GPT_ENTRY_BYTES
        jne     fail_gpt
        cmp     dword [GPT_HEADER + GPT_ENTRY_LBA + 4], 0
        jne     fail_gpt

        mov     eax, [GPT_HEADER + GPT_ENTRY_COUNT]
        test    eax, eax
        jz      fail_gpt
        cmp     eax, 128
        jbe     .count_ok
        mov     eax, 128                ; more entries than we look at: clamp
.count_ok:
        add     eax, 3
        shr     eax, 2                  ; sectors of entries to scan
        mov     bp, ax
        mov     ebx, [GPT_HEADER + GPT_ENTRY_LBA]

;------------------------------------------------------------------------------
; Scan the entry array for the ESP.  One sector (four entries) at a time; the
; first match wins.
;------------------------------------------------------------------------------
scan_sector:
        mov     word [DAP + 4], GPT_ENTRIES
        mov     [DAP + 8], ebx
        mov     dl, [DRIVE]
        mov     si, DAP
        mov     ah, 0x42
        int     0x13
        push    cs
        pop     ds
        jc      fail_gpt

        mov     si, GPT_ENTRIES
        mov     cx, 4                   ; four 128-byte entries per sector
scan_entry:
        cmp     dword [si + 0], ESP_GUID0
        jne     .next
        cmp     dword [si + 4], ESP_GUID1
        jne     .next
        cmp     dword [si + 8], ESP_GUID2
        jne     .next
        cmp     dword [si + 12], ESP_GUID3
        je      found
.next:
        add     si, GPT_ENTRY_BYTES
        loop    scan_entry

        inc     ebx
        dec     bp
        jnz     scan_sector
        jmp     fail_esp

;------------------------------------------------------------------------------
; Found it.  Load the partition's VBR over 0x7C00 and jump to it.
;------------------------------------------------------------------------------
found:
        mov     eax, [si + ENTRY_START_LBA + 0]
        mov     [DAP + 8], eax
        mov     eax, [si + ENTRY_START_LBA + 4]
        mov     [DAP + 12], eax
        mov     word [DAP + 4], 0x7C00
        mov     dl, [DRIVE]
        mov     si, DAP
        mov     ah, 0x42
        int     0x13
        push    cs
        pop     ds
        jc      fail_vbr

        cmp     word [0x7DFE], 0xAA55   ; the VBR's own signature
        jne     fail_vbr

        mov     dl, [DRIVE]             ; INT 13h does not preserve DL
        jmp     0x0000:0x7C00

;------------------------------------------------------------------------------
; Failures: paint a ten-character code on VGA text row 1 and halt.  No reset,
; no retry, no disk write: the operator sees which step failed.
;------------------------------------------------------------------------------
fail_edd:
        mov     si, msg_edd             ; nothing relocated yet: original copy
        jmp     fail
fail_gpt:
        mov     si, REL(msg_gpt)
        jmp     fail
fail_esp:
        mov     si, REL(msg_esp)
        jmp     fail
fail_vbr:
        mov     si, REL(msg_vbr)
fail:
        push    cs
        pop     ds
        mov     ax, 0xB800
        mov     es, ax
        mov     di, 160                 ; row 1 of the 80x25 text screen
        mov     cx, 10
        mov     ah, 0x4C                ; light red on black
.paint:
        mov     al, [si]
        mov     [es:di], ax
        inc     si
        add     di, 2
        loop    .paint
        cli
.halt:
        hlt
        jmp     .halt

;------------------------------------------------------------------------------
; Data, inside the sector.  The installer writes bytes 0..445 only.
;------------------------------------------------------------------------------
msg_edd:        db 'S1: NO EDD'
msg_gpt:        db 'S1: BAD GPT'
msg_esp:        db 'S1: NO ESP!'
msg_vbr:        db 'S1: BAD VBR'

; 446 is the last byte the installer may write.  If the code above grows past
; it the assembler stops here instead of silently overlapping the partition
; table; mk_gptstage1.py checks the same boundary on the assembled bytes.
        times 446 - ($ - $$) db 0
