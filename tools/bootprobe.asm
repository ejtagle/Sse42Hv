[bits 16]
; position independent: only port I/O and immediates
start:
    mov dx, 0x3F8
    mov al, 'B'
    out dx, al
    mov al, 'O'
    out dx, al
    mov al, 'O'
    out dx, al
    mov al, 'T'
    out dx, al
    mov al, 13
    out dx, al
    mov al, 10
    out dx, al
hang:
    jmp hang
times 510-($-$$) db 0
dw 0xAA55
