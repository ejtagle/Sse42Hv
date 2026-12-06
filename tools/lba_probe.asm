[bits 16]
org 0x7C00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    call uart_init
    mov al, 'V'          ; VBR executed
    call putc
    mov si, dap
    mov ah, 0x42
    mov dl, 0x80
    int 0x13
    jc failed
    mov al, 'R'          ; read ok
    call putc
    mov al, [0x8000]
    call puthex
    mov al, 13
    call putc
    mov al, 10
    call putc
    jmp hang
failed:
    mov al, 'F'
    call putc
    mov al, 13
    call putc
    mov al, 10
    call putc
hang:
    jmp hang
uart_init:
    mov dx, 0x3F9
    xor al, al
    out dx, al           ; IER = 0
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al           ; DLAB
    mov dx, 0x3F8
    mov al, 1
    out dx, al           ; DLL = 1
    mov dx, 0x3F9
    xor al, al
    out dx, al           ; DLM = 0
    mov dx, 0x3FB
    mov al, 3
    out dx, al           ; 8N1
    mov dx, 0x3FA
    mov al, 0xC7
    out dx, al           ; FIFO
    mov dx, 0x3FC
    mov al, 0x0B
    out dx, al           ; DTR|RTS|OUT2
    ret
putc:
    push ax
    push dx
    mov ah, al
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop dx
    pop ax
    ret
puthex:
    mov ah, al
    shr al, 4
    call nib
    mov al, ah
    and al, 0x0F
    call nib
    ret
nib:
    cmp al, 10
    jb .num
    add al, 'A'-10
    jmp .out
.num:
    add al, '0'
.out:
    call putc
    ret
dap:
    db 0x10, 0
    dw 1
    dw 0x0000
    dw 0x0800
    dq 32
times 510-($-$$) db 0
dw 0xAA55
