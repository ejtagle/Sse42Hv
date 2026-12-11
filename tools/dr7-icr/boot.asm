; boot.asm -- floppy boot sector: load stage 2 (16 sectors, 8 KiB) at 0x8000
; and jump to it.  Stage 2 is icrtest2.asm (ICR read-back probes).
; Prints '1' (loaded) or 'F' (INT 13h failed) on COM1 for bring-up.
BITS 16
ORG 0x7C00

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    call serinit

    ; reset the floppy controller
    mov ah, 0
    mov dl, 0
    int 0x13

    ; read 16 sectors, starting at CHS (cyl 0, head 0, sector 2), to 0x8000
    mov ax, 0x0000
    mov es, ax
    mov bx, 0x8000
    mov ah, 0x02
    mov al, 16
    mov ch, 0
    mov cl, 2
    mov dh, 0
    mov dl, 0
    int 0x13
    jc fail

    mov al, '1'
    call put1
    mov ecx, 200000
.d1:
    dec ecx
    jnz .d1
    jmp 0x0000:0x8000

fail:
    mov al, 'F'
    call put1
    cli
    hlt

serinit:
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al
    mov dx, 0x3F8
    mov al, 1
    out dx, al
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 3
    out dx, al
    mov dx, 0x3FA
    mov al, 0xC7
    out dx, al
    mov dx, 0x3FC
    mov al, 3
    out dx, al
    ret

put1:
    push dx
    push cx
    mov ah, al
    mov dx, 0x3FD
    mov cx, 100000
.w:
    in al, dx
    test al, 0x20
    jnz .ok
    dec cx
    jnz .w
.ok:
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop cx
    pop dx
    ret

times 510 - ($ - $$) db 0
dw 0xAA55
