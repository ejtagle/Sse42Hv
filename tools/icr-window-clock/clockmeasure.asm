; clockmeasure.asm -- count how many clock intercepts the OS post-SIPI wait
; produces in a WINDOW of TSC ticks, with PAUSE (0x77) or RDTSC (0x6E)
; intercepted in the sender's VMCB.  NOARM builds the control (HLT only).
;
; Guest: STARTUP 0x609 -> delay_tsc(WINDOW) -> later ICR 0x45 -> HLT.
; Host: each clock exit reads the ICR, counts, advances RIP, VMRUNs back.
; At HLT it prints exits/capture/late and verifies VV=9.
BITS 16
ORG 0x8000

%define VMCB        0x1000
%define HSAVE       0x2000
%define FLAGS       0x5000
%define ICR_READ    0x5000
%define VV          0x5004
%define EXIT_RIP    0x5008
%define EXITS       0x500C
%define CAPTURED    0x5010
%define ICR_LATE    0x5014
%define TSC_PRE     0x5018
%define GUEST       0x9000
%define APIC        0xFEE00000

%ifndef WINDOW
%define WINDOW 200000
%endif

%ifdef CLOCK_RDTSC
%define CLOCK_BIT 0x00004000
%else
%define CLOCK_BIT 0x00800000
%endif

%ifdef NOARM
%define INT_BITS 0x01000000
%else
%define INT_BITS (CLOCK_BIT | 0x01000000)
%endif

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x20
    rep stosb
    mov si, guest_start
    mov di, GUEST
    mov cx, guest_end - guest_start
    cld
    rep movsb
    lgdt [gdtr]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:pm

BITS 32
pm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    mov edi, 0x3000
    xor eax, eax
    mov ecx, 0x800
    rep stosd
    mov ecx, 256
    mov ebx, 0x3000
.idt:
    mov eax, exc_handler
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
    add ebx, 8
    dec ecx
    jnz .idt
    lidt [idtr]

    mov edi, VMCB
    xor eax, eax
    mov ecx, 0x400
    rep stosd
    mov dword [VMCB + 0x008], 0
    mov dword [VMCB + 0x00C], INT_BITS
    mov dword [VMCB + 0x010], 1
    mov dword [VMCB + 0x014], 0
    mov dword [VMCB + 0x040], 0
    mov dword [VMCB + 0x048], 0
    mov dword [VMCB + 0x058], 1
    mov dword [VMCB + 0x070], 0xFFFFFFFF

    mov word [VMCB + 0x400], 0x10
    mov word [VMCB + 0x402], 0x0C93
    mov dword [VMCB + 0x404], 0xFFFFFFFF
    mov dword [VMCB + 0x408], 0
    mov word [VMCB + 0x420], 0x10
    mov word [VMCB + 0x422], 0x0C93
    mov dword [VMCB + 0x424], 0xFFFFFFFF
    mov dword [VMCB + 0x428], 0
    mov word [VMCB + 0x430], 0x10
    mov word [VMCB + 0x432], 0x0C93
    mov dword [VMCB + 0x434], 0xFFFFFFFF
    mov dword [VMCB + 0x438], 0
    mov word [VMCB + 0x440], 0x10
    mov word [VMCB + 0x442], 0x0C93
    mov dword [VMCB + 0x444], 0xFFFFFFFF
    mov dword [VMCB + 0x448], 0
    mov word [VMCB + 0x450], 0x10
    mov word [VMCB + 0x452], 0x0C93
    mov dword [VMCB + 0x454], 0xFFFFFFFF
    mov dword [VMCB + 0x458], 0

    mov word [VMCB + 0x410], 0x08
    mov word [VMCB + 0x412], 0x0C9B
    mov dword [VMCB + 0x414], 0xFFFFFFFF
    mov dword [VMCB + 0x418], 0

    mov eax, gdt_start
    mov dword [VMCB + 0x468], eax
    mov word  [VMCB + 0x464], gdt_end - gdt_start - 1
    mov dword [VMCB + 0x488], 0x3000
    mov word  [VMCB + 0x484], 0x7FF

    mov word [VMCB + 0x490], 0
    mov word [VMCB + 0x492], 0x008B
    mov dword [VMCB + 0x494], 0x67

    mov byte [VMCB + 0x4CB], 0
    mov dword [VMCB + 0x4D0], 0x1000
    mov dword [VMCB + 0x558], 0x11
    mov dword [VMCB + 0x570], 0x2
    mov dword [VMCB + 0x578], GUEST
    mov dword [VMCB + 0x5D8], 0x9F000

    mov al, 'V'
    call putc
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, HSAVE
    xor edx, edx
    wrmsr
    mov eax, VMCB
    vmrun
    jmp host

host:
    mov eax, [VMCB + 0x070]
    cmp eax, 0x077
    je .pause
    cmp eax, 0x06E
    je .rdtsc
    cmp eax, 0x078
    je .hlt
    jmp .fail

.pause:
    call capture
    mov eax, [VMCB + 0x578]
    cmp byte [eax], 0x90
    jne .p_skip
    cmp byte [eax-1], 0xF3
    jne .p_skip
    add dword [VMCB + 0x578], 2
.p_skip:
    inc dword [EXITS]
%ifdef EXITCOST
    mov ecx, 100000
.p_dly:
    dec ecx
    jnz .p_dly
%endif
    mov eax, VMCB
    vmrun
    jmp host

.rdtsc:
    call capture
    rdtsc
    mov [VMCB + 0x5F8], eax
    mov [VMCB + 0x5FC], edx
    mov eax, [VMCB + 0x578]
    cmp byte [eax], 0x0F
    jne .r_skip
    cmp byte [eax+1], 0x31
    jne .r_skip
    add dword [VMCB + 0x578], 2
.r_skip:
    inc dword [EXITS]
%ifdef EXITCOST
    mov ecx, 100000
.r_dly:
    dec ecx
    jnz .r_dly
%endif
    mov eax, VMCB
    vmrun
    jmp host

.hlt:
    mov eax, [APIC + 0x300]
    mov [ICR_LATE], eax

    mov al, 'M'
    call putc
    mov esi, msg_mark
    call puts
    mov eax, [0x5028]
    call puthex32
    mov esi, msg_rdbk
    call puts
    mov eax, [0x502C]
    call puthex32
    mov esi, msg_hrip
    call puts
    mov eax, [VMCB + 0x578]
    call puthex32
    mov esi, msg_loops
    call puts
    mov eax, [0x5030]
    call puthex32
    call crlf
    mov esi, msg_win
    call puts
    mov eax, WINDOW
    call puthex32
    mov esi, msg_exits
    call puts
    mov eax, [EXITS]
    call puthex32
    mov esi, msg_icr
    call puts
    mov eax, [ICR_READ]
    call puthex32
    mov esi, msg_vv
    call puts
    mov eax, [VV]
    call puthex32
    mov esi, msg_late
    call puts
    mov eax, [ICR_LATE]
    call puthex32
    mov esi, msg_rip
    call puts
    mov eax, [EXIT_RIP]
    call puthex32
    call crlf

%ifdef NOARM
    ; control: no clock intercept, so no clock exit is expected
    cmp dword [EXITS], 0
    jne .fail
    mov esi, msg_control
    call puts
    jmp .done
%else
    cmp dword [CAPTURED], 1
    jne .fail
    cmp dword [VV], 9
    jne .fail
    cmp dword [EXITS], 1
    jb .fail
    cmp dword [ICR_LATE], 0x45
    jne .fail
    mov esi, msg_pass
    call puts
    jmp .done
%endif
.fail:
    mov esi, msg_fail
    call puts
.done:
    mov esi, msg_end
    call puts
    call bochs_quit
    cli
    hlt

capture:
    push eax
    push edx
    mov eax, [APIC + 0x300]
    mov [ICR_READ], eax
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne .no
    cmp dword [CAPTURED], 0
    jne .no
    and eax, 0xFF
    mov [VV], eax
    mov dword [CAPTURED], 1
    mov eax, [VMCB + 0x578]
    mov [EXIT_RIP], eax
.no:
    pop edx
    pop eax
    ret

putc:
    push edx
    mov dx, 0xE9
    out dx, al
    pop edx
    ret
puts:
    push eax
    push esi
.l:
    lodsb
    test al, al
    jz .d
    call putc
    jmp .l
.d:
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
puthex32:
    push eax
    push ecx
    mov ecx, 8
.l:
    rol eax, 4
    push eax
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .o
    add al, 7
.o:
    call putc
    pop eax
    dec ecx
    jnz .l
    pop ecx
    pop eax
    ret
exc_handler:
    mov ebp, esp
    mov esi, msg_exc
    call puts
    mov eax, [ebp]
    call puthex32
    mov esi, msg_cs
    call puts
    mov eax, [ebp+4]
    call puthex32
    call crlf
    cli
    hlt
bochs_quit:
    push eax
    push edx
    mov dx, 0x8900
    mov al, 'S'
    out dx, al
    mov al, 'h'
    out dx, al
    mov al, 'u'
    out dx, al
    mov al, 't'
    out dx, al
    mov al, 'd'
    out dx, al
    mov al, 'o'
    out dx, al
    mov al, 'w'
    out dx, al
    mov al, 'n'
    out dx, al
    pop edx
    pop eax
    ret

gdtr: dw gdt_end - gdt_start - 1
      dd gdt_start
gdt_start:
    dq 0
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
gdt_end:
idtr: dw 0x7FF
      dd 0x3000
msg_win:   db ' win=0x', 0
msg_mark:  db ' mark=0x', 0
msg_rdbk:  db ' rdbk=0x', 0
msg_hrip:  db ' hrip=0x', 0
msg_loops: db ' loops=0x', 0
msg_exits: db ' exits=0x', 0
msg_icr:   db ' icr=0x', 0
msg_vv:    db ' vv=0x', 0
msg_late:  db ' late=0x', 0
msg_rip:   db ' rip=0x', 0
msg_pass:  db 'PASS', 13, 10, 0
msg_fail:  db 'FAIL', 13, 10, 0
msg_control: db 'CONTROL-PASS', 13, 10, 0
msg_exc:   db 'EXC eip=0x', 0
msg_cs:    db ' cs=0x', 0
msg_end:   db 'CLOCK-MEASURE end', 13, 10, 0

BITS 32
guest_start:
    mov dword [APIC + 0x310], 0x01000000
    mov dword [APIC + 0x300], 0x00000609
    mov dword [0x5024], WINDOW
    call delay_tsc
    mov dword [0x5028], 0xDEAD
    mov dword [APIC + 0x300], 0x00000045
    mov eax, [APIC + 0x300]
    mov [0x502C], eax
    hlt
    jmp $
delay_tsc:
    rdtsc
    mov [0x5020], eax
.l:
    rdtsc
    sub eax, [0x5020]
    cmp eax, [0x5024]
    jae .d
    inc dword [0x5030]
    pause
    jmp .l
.d:
    ret
guest_end:


