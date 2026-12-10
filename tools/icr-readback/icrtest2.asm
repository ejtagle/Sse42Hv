; icrtest2.asm -- stage 2: ICR read-back / IPI mode / race-window probe.
; Loaded at physical 0x8000 by boot.asm, runs 32-bit flat protected mode.

BITS 16
ORG 0x8000

    mov al, 'S'
    mov dx, 0x3F8
    out dx, al

%define APIC_BASE   0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310
%define MARKER      0x6000
%define TRAMP_BASE  0x7000
%define TRAMP_VEC   0x07

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; copy the 16-bit SIPI trampoline down to 0x7000
    mov si, tramp_start
    mov di, TRAMP_BASE
    mov cx, tramp_end - tramp_start
    cld
    rep movsb

    ; clear the AP marker and the AP's observed CS
    mov word [MARKER], 0
    mov word [MARKER+2], 0
    mov dword [MARKER+4], 0
    mov dword [MARKER+8], 0

    lgdt [gdtr]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:pm_start

BITS 32
pm_start:
    mov al, 'X'
    mov dx, 0x3F8
    out dx, al
    mov ecx, 100000
.xd:
    dec ecx
    jnz .xd
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    call serial_init
    mov al, 'Q'
    mov dx, 0x3F8
    out dx, al
    mov ecx, 200000
.qd:
    dec ecx
    jnz .qd

    mov esi, msg_banner
    call puts

    ; --- APIC id / version -------------------------------------------------
    mov esi, msg_apic
    call puts
    mov eax, [APIC_BASE + 0x20]         ; LAPIC ID, bits 31:24
    shr eax, 24
    call puthex8
    mov esi, msg_ver
    call puts
    mov eax, [APIC_BASE + 0x30]
    call puthex32
    call crlf

    ; --- initial ICR -------------------------------------------------------
    mov esi, msg_icr0
    call puts
    mov eax, [APIC_BASE + ICR_LO]
    call puthex32
    mov esi, msg_hi
    call puts
    mov eax, [APIC_BASE + ICR_HI]
    call puthex32
    call crlf

    ; --- delivery-mode / vector read-back matrix ---------------------------
    mov edi, pat_table
pat_loop:
    mov eax, [edi]
    cmp eax, 0xFFFFFFFF
    je pat_done
    mov ebx, [edi+4]                    ; ICR high (destination field)

    ; write high first (as every OS does), then low (which sends the IPI)
    mov [APIC_BASE + ICR_HI], ebx
    mov [APIC_BASE + ICR_LO], eax
    mov edx, [APIC_BASE + ICR_LO]       ; read back low
    mov ecx, [APIC_BASE + ICR_HI]       ; read back high

    mov esi, msg_pat
    call puts
    mov eax, [edi]
    call puthex32
    mov esi, msg_rd
    call puts
    mov eax, edx
    call puthex32
    mov esi, msg_hi
    call puts
    mov eax, ecx
    call puthex32
    call crlf

    add edi, 8
    jmp pat_loop
pat_done:

    ; --- persistence: a STARTUP that is never overwritten ------------------
    mov dword [APIC_BASE + ICR_HI], 0
    mov dword [APIC_BASE + ICR_LO], 0x00000645   ; STARTUP, vector 0x45, dest 0
    rdtsc
    mov [tsc0], eax
    mov ecx, 5000000                    ; ~10 ms at 1 tick/instruction
pd_loop:
    dec ecx
    jnz pd_loop
    rdtsc
    sub eax, [tsc0]
    mov [tsc1], eax
    mov edx, [APIC_BASE + ICR_LO]

    mov esi, msg_persist
    call puts
    mov eax, edx
    call puthex32
    mov esi, msg_ticks
    call puts
    mov eax, [tsc1]
    call puthex32
    call crlf

    ; read twice: does a read consume the value?
    mov eax, [APIC_BASE + ICR_LO]
    mov ebx, [APIC_BASE + ICR_LO]
    mov esi, msg_twice
    call puts
    call puthex32
    mov esi, msg_sp
    call puts
    mov eax, ebx
    call puthex32
    call crlf

    ; --- ICR read cost in Bochs ticks (1 tick = 1 retired instruction) -----
    ; 10000 reads of the ICR vs 10000 reads of a RAM dword, same loop shape.
    rdtsc
    mov [tsc0], eax
    mov ecx, 10000
    xor ebx, ebx
cost_icr:
    add ebx, [APIC_BASE + ICR_LO]
    dec ecx
    jnz cost_icr
    rdtsc
    sub eax, [tsc0]
    mov [tsc1], eax

    rdtsc
    mov [tsc0], eax
    mov ecx, 10000
    xor edx, edx
cost_ram:
    add edx, [ram_word]
    dec ecx
    jnz cost_ram
    rdtsc
    sub eax, [tsc0]
    mov [tsc2], eax

    mov esi, msg_cost
    call puts
    mov eax, [tsc1]
    call puthex32
    mov esi, msg_ram
    call puts
    mov eax, [tsc2]
    call puthex32
    call crlf

    ; --- two-CPU: start CPU1 with a SIPI, keep reading the sender's ICR ----
    ; INIT to APIC id 1 (assert then deassert), then STARTUP vector 0x07.
    mov dword [APIC_BASE + ICR_HI], 0x01000000
    mov dword [APIC_BASE + ICR_LO], 0x0000C500   ; INIT, level, assert
    mov esi, msg_init
    call puts
    mov eax, [APIC_BASE + ICR_LO]
    call puthex32
    call crlf
    mov ecx, 100000
init_delay:
    dec ecx
    jnz init_delay
    mov dword [APIC_BASE + ICR_LO], 0x00008500   ; INIT, level, deassert
    mov ecx, 100000
init_delay2:
    dec ecx
    jnz init_delay2

    rdtsc
    mov [tsc0], eax
    mov dword [APIC_BASE + ICR_LO], 0x00000600 | TRAMP_VEC   ; STARTUP 0x07

    ; dump the trampoline bytes we copied to 0x7000
    mov esi, msg_tramp
    call puts
    mov eax, [0x7000]
    call puthex32
    mov eax, [0x7004]
    call puthex32
    call crlf

    ; wait (bounded) for CPU1 to store its marker
    mov ecx, 20000000
wait_ap:
    cmp word [MARKER], 0x1234
    je ap_up
    dec ecx
    jnz wait_ap
ap_up:
    rdtsc
    sub eax, [tsc0]
    mov [tsc1], eax
    mov edx, [APIC_BASE + ICR_LO]       ; still the STARTUP?

    mov esi, msg_ap
    call puts
    movzx eax, word [MARKER]
    call puthex16
    mov esi, msg_cs
    call puts
    movzx eax, word [MARKER+2]
    call puthex16
    mov esi, msg_icr
    call puts
    mov eax, edx
    call puthex32
    mov esi, msg_apicr
    call puts
    mov eax, [MARKER+4]
    call puthex32
    mov esi, msg_apid
    call puts
    mov eax, [MARKER+8]
    call puthex32
    mov esi, msg_ticks
    call puts
    mov eax, [tsc1]
    call puthex32
    call crlf

    ; 10 ms later, still the STARTUP?
    mov ecx, 5000000
hold_loop:
    dec ecx
    jnz hold_loop
    mov esi, msg_hold
    call puts
    mov eax, [APIC_BASE + ICR_LO]
    call puthex32
    call crlf

    ; the sender now reuses its ICR for a different IPI: the window ends here
    mov dword [APIC_BASE + ICR_HI], 0x0F000000
    mov dword [APIC_BASE + ICR_LO], 0x00000045   ; fixed, vector 0x45, dest 15
    mov esi, msg_over
    call puts
    mov eax, [APIC_BASE + ICR_LO]
    call puthex32
    call crlf

    ; --- window sweep: STARTUP, wait N, read, overwrite, read --------------
    mov esi, wait_table
sweep:
    mov eax, [esi]                      ; N iterations (2 instructions each)
    cmp eax, 0xFFFFFFFF
    je sweep_done
    mov [sweep_n], eax
    push esi
    mov dword [APIC_BASE + ICR_HI], 0x0F000000
    mov dword [APIC_BASE + ICR_LO], 0x00000645   ; STARTUP 0x45, dest 15
    mov ecx, [sweep_n]
    test ecx, ecx
    jz sweep_nowait
sw_delay:
    dec ecx
    jnz sw_delay
sweep_nowait:
    mov edx, [APIC_BASE + ICR_LO]       ; read just before the overwrite
    mov [sweep_pre], edx
    mov dword [APIC_BASE + ICR_LO], 0x00000045   ; overwrite: fixed 0x45
    mov ebx, [APIC_BASE + ICR_LO]
    mov [sweep_post], ebx

    mov esi, msg_sweep
    call puts
    mov eax, [sweep_n]
    call puthex32
    mov esi, msg_pre
    call puts
    mov eax, [sweep_pre]
    call puthex32
    mov esi, msg_post
    call puts
    mov eax, [sweep_post]
    call puthex32
    call crlf
    pop esi
    add esi, 4
    jmp sweep
sweep_done:

    ; --- done --------------------------------------------------------------
    mov esi, msg_done
    call puts
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; serial
serial_init:
    mov al, 'W'
    mov dx, 0x3F8
    out dx, al
    mov ecx, 100000
.wd:
    dec ecx
    jnz .wd
    push eax
    push edx
    mov dx, 0x3F9
    xor al, al
    out dx, al                          ; IER = 0
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al                          ; LCR: DLAB
    mov dx, 0x3F8
    mov al, 1
    out dx, al                          ; divisor low = 1 (115200)
    mov dx, 0x3F9
    xor al, al
    out dx, al                          ; divisor high = 0
    mov dx, 0x3FB
    mov al, 0x03
    out dx, al                          ; 8N1
    mov dx, 0x3FA
    mov al, 0xC7
    out dx, al                          ; FIFO enable + clear
    mov dx, 0x3FC
    mov al, 0x03
    out dx, al                          ; DTR/RTS
    pop edx
    pop eax
    ret

putc:
    push eax
    push edx
    mov dx, 0xE9
    out dx, al
    pop edx
    pop eax
    ret

puts:                                   ; esi = NUL-terminated string
    push eax
    push esi
.loop:
    lodsb
    test al, al
    jz .done
    call putc
    jmp .loop
.done:
    pop esi
    pop eax
    ret

crlf:
    push eax
    mov al, 13
    call putc
    mov al, 10
    call putc
    pop eax
    ret

puthex32:                               ; eax
    push eax
    push ecx
    mov ecx, 8
.loop:
    rol eax, 4
    push eax
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .out
    add al, 7
.out:
    call putc
    pop eax
    dec ecx
    jnz .loop
    pop ecx
    pop eax
    ret

puthex16:                               ; ax
    push eax
    push ecx
    movzx eax, ax
    rol eax, 16                         ; move the 16-bit value into the top
    mov ecx, 4
.loop:
    rol eax, 4
    push eax
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .out
    add al, 7
.out:
    call putc
    pop eax
    dec ecx
    jnz .loop
    pop ecx
    pop eax
    ret

puthex8:                                ; al
    push eax
    push ecx
    and eax, 0xFF
    mov ecx, 2
.loop:
    push eax
    shr eax, 4
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .out
    add al, 7
.out:
    call putc
    pop eax
    shl eax, 4
    dec ecx
    jnz .loop
    pop ecx
    pop eax
    ret

bochs_quit:
    push eax
    push edx
    mov dx, 0x8900
%macro QCH 1
    mov al, %1
    out dx, al
%endmacro
    QCH 'S'
    QCH 'h'
    QCH 'u'
    QCH 't'
    QCH 'd'
    QCH 'o'
    QCH 'w'
    QCH 'n'
    pop edx
    pop eax
    ret

; ---------------------------------------------------------------------------
; data
gdtr:
    dw gdt_end - gdt_start - 1
    dd gdt_start
gdt_start:
    dq 0
    ; 32-bit code, base 0, limit 4 GiB
    dq 0x00CF9A000000FFFF
    ; 32-bit data, base 0, limit 4 GiB
    dq 0x00CF92000000FFFF
gdt_end:

tsc0:      dd 0
tsc1:      dd 0
tsc2:      dd 0
sweep_n:   dd 0
sweep_pre: dd 0
sweep_post: dd 0
ram_word:  dd 0x11223344

msg_banner:  db 'ICRTEST start', 13, 10, 0
msg_apic:    db 'apic id=0x', 0
msg_ver:     db ' version=0x', 0
msg_icr0:    db 'icr reset: lo=0x', 0
msg_hi:      db ' hi=0x', 0
msg_pat:     db 'pat wr=0x', 0
msg_rd:      db ' rd=0x', 0
msg_persist: db 'persist rd=0x', 0
msg_ticks:   db ' ticks=0x', 0
msg_twice:   db 'read twice: 0x', 0
msg_sp:      db ' 0x', 0
msg_cost:    db 'cost 10000 icr reads ticks=0x', 0
msg_ram:     db ' 10000 ram reads ticks=0x', 0
msg_tramp:   db 'tramp@7000=', 0
msg_init:    db 'icr after INIT=0x', 0
msg_apicr:   db ' ap own icr=0x', 0
msg_apid:    db ' ap id=0x', 0
msg_ap:      db 'ap cpu1 marker=0x', 0
msg_cs:      db ' cs=0x', 0
msg_icr:     db ' icr=0x', 0
msg_hold:    db 'hold read=0x', 0
msg_over:    db 'overwrite read=0x', 0
msg_sweep:   db 'sweep N=0x', 0
msg_pre:     db ' pre=0x', 0
msg_post:    db ' post=0x', 0
msg_done:    db 'ICRTEST done', 13, 10, 0

; lo, hi pairs; 0xFFFFFFFF terminator
pat_table:
    dd 0x00000045, 0x0F000000      ; fixed, vector 0x45
    dd 0x00000145, 0x0F000000      ; lowest priority, vector 0x45
    dd 0x00000200, 0x0F000000      ; SMI
    dd 0x00000300, 0x0F000000      ; reserved delivery mode 3
    dd 0x00000445, 0x0F000000      ; NMI (vector ignored)
    dd 0x00000500, 0x0F000000      ; INIT
    dd 0x00000645, 0x0F000000      ; STARTUP, vector 0x45
    dd 0x00000745, 0x0F000000      ; reserved delivery mode 7
    dd 0x00040045, 0x00000000      ; fixed, self shorthand (held in IRR, IF=0)
    dd 0x00040645, 0x00000000      ; STARTUP + self shorthand (Bochs rejects; no IPI)
    dd 0xFFF32645, 0x0F000000      ; reserved bits 31:20,17:16,13 + STARTUP 0x45
    dd 0xFFFFFFFF

; delay (iterations of dec/jnz = 2 instructions each)
wait_table:
    dd 0
    dd 100
    dd 1000
    dd 10000
    dd 100000
    dd 0xFFFFFFFF

; 16-bit real-mode trampoline: SIPI vector 0x07 starts it at 0x7000:0000
BITS 16
tramp_start:
    cli
    mov al, 'T'
    mov dx, 0xE9
    out dx, al
    xor ax, ax
    mov ds, ax
    ; enter flat protected mode so the per-CPU LAPIC page is reachable
    lgdt [gdtr]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:(tramp_pm32 - tramp_start + TRAMP_BASE)

BITS 32
tramp_pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov eax, [APIC_BASE + ICR_LO]
    mov [MARKER+4], eax
    mov eax, [APIC_BASE + 0x20]
    shr eax, 24
    mov [MARKER+8], eax
    mov word [MARKER], 0x1234
    mov word [MARKER+2], 0x7000
    hlt
tramp_end:

