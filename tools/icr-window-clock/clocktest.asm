; clocktest.asm -- does the OS's post-SIPI delay loop provide an interceptable
; clock for the ICR capture, on a K8 SVM guest?
;
; The BSP runs *as a guest* under its own VMCB (32-bit protected mode, PG=0),
; with PAUSE (vector 3 bit 23) or RDTSC (bit 14) plus HLT intercepted.  The
; guest writes a STARTUP (vector 9) to its local APIC ICR, then runs the
; Linux delay_tsc shape (rdtsc; compare; pause; loop) for WINDOW_TICKS TSC
; ticks, then writes a *different* ICR value (fixed IPI 0x45) and HLTs.
;
; On each clock exit the host reads 0xFEE00300.  The first exit after the
; STARTUP store captures icr=0x609 -> vv=9; the later ICR write proves the
; capture happened before it.
;
; Defines (nasm -D):
;   CLOCK_RDTSC      intercept RDTSC instead of PAUSE
;   MEASURE          keep the intercept armed for the whole window and count
;                    every clock exit (otherwise disarm after the capture)
;   WINDOW_TICKS     TSC ticks of the emulated post-SIPI wait (default 200000)
;
; Output is Bochs port 0xE9; quit is port 0x8900.
BITS 16
ORG 0x8000

%define VMCB        0x1000
%define HSAVE       0x2000
%define FLAGS       0x5000
%define ICR_READ    0x5000
%define VV_STORE    0x5004
%define CAPTURED    0x5008
%define EXIT_COUNT  0x500C
%define LATENCY     0x5010
%define TSC_PRE     0x5014
%define ICR_LATE    0x5018
%define GUEST       0x9000
%define GDT         0x6E00
%define APIC        0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310

%ifndef WINDOW_TICKS
%define WINDOW_TICKS 200000
%endif

%ifdef CLOCK_RDTSC
%define CLOCK_BIT   0x00004000          ; vector 3, bit 14: intercept RDTSC
%define CLOCK_MASK  0xFFFFBFFF
%define MODE_TEXT   'R'
%else
%define CLOCK_BIT   0x00800000          ; vector 3, bit 23: intercept PAUSE
%define CLOCK_MASK  0xFF7FFFFF
%define MODE_TEXT   'P'
%endif

%define INT_BITS    (CLOCK_BIT | 0x01000000)   ; clock + HLT

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; clear shared flags
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x40
    rep stosb

    ; copy the guest delay code to 0x10000
    mov si, guest_start
    mov di, GUEST
    mov cx, guest_end - guest_start
    cld
    rep movsb

    lgdt [gdtr]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:pm_start

BITS 32
pm_start:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    ; fault IDT: print vector/EIP and stop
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

    mov esi, msg_banner
    call puts

    ; ------------------------------------------------------------------
    ; VMCB: 32-bit protected-mode guest, flat, CR0=0x11 (PE=1, PG=0).
    ; ------------------------------------------------------------------
    mov edi, VMCB
    xor eax, eax
    mov ecx, 0x400
    rep stosd

    mov dword [VMCB + 0x000], 0     ; CR read/write intercepts
    mov dword [VMCB + 0x004], 0     ; DR read/write intercepts
    mov dword [VMCB + 0x008], 0     ; exception intercepts
    mov dword [VMCB + 0x00C], INT_BITS
    mov dword [VMCB + 0x010], 1     ; VMRUN intercept (inert; Bochs check)
    mov dword [VMCB + 0x014], 0
    mov dword [VMCB + 0x040], 0     ; IOPM base
    mov dword [VMCB + 0x044], 0
    mov dword [VMCB + 0x048], 0     ; MSRPM base
    mov dword [VMCB + 0x04C], 0
    mov dword [VMCB + 0x058], 1     ; ASID != 0
    mov dword [VMCB + 0x070], 0xFFFFFFFF
    mov dword [VMCB + 0x074], 0xFFFFFFFF

    ; data segments: ES 400, SS 420, DS 430, FS 440, GS 450
    mov word [VMCB + 0x400], 0x10
    mov word [VMCB + 0x402], 0x0C93
    mov dword [VMCB + 0x404], 0xFFFFFFFF
    mov dword [VMCB + 0x408], 0
    mov dword [VMCB + 0x40C], 0
    mov word [VMCB + 0x420], 0x10
    mov word [VMCB + 0x422], 0x0C93
    mov dword [VMCB + 0x424], 0xFFFFFFFF
    mov dword [VMCB + 0x428], 0
    mov dword [VMCB + 0x42C], 0
    mov word [VMCB + 0x430], 0x10
    mov word [VMCB + 0x432], 0x0C93
    mov dword [VMCB + 0x434], 0xFFFFFFFF
    mov dword [VMCB + 0x438], 0
    mov dword [VMCB + 0x43C], 0
    mov word [VMCB + 0x440], 0x10
    mov word [VMCB + 0x442], 0x0C93
    mov dword [VMCB + 0x444], 0xFFFFFFFF
    mov dword [VMCB + 0x448], 0
    mov dword [VMCB + 0x44C], 0
    mov word [VMCB + 0x450], 0x10
    mov word [VMCB + 0x452], 0x0C93
    mov dword [VMCB + 0x454], 0xFFFFFFFF
    mov dword [VMCB + 0x458], 0
    mov dword [VMCB + 0x45C], 0

    ; CS: 32-bit protected, flat
    mov word [VMCB + 0x410], 0x08
    mov word [VMCB + 0x412], 0x0C9B
    mov dword [VMCB + 0x414], 0xFFFFFFFF
    mov dword [VMCB + 0x418], 0
    mov dword [VMCB + 0x41C], 0

    ; GDTR = host GDT, IDTR = 0x3000
    mov eax, gdt_start
    mov dword [VMCB + 0x468], eax
    mov dword [VMCB + 0x46C], 0
    mov word  [VMCB + 0x464], gdt_end - gdt_start - 1
    mov dword [VMCB + 0x488], 0x3000
    mov dword [VMCB + 0x48C], 0
    mov word  [VMCB + 0x484], 0x7FF

    ; TR: busy 32-bit TSS
    mov word [VMCB + 0x490], 0
    mov word [VMCB + 0x492], 0x008B
    mov dword [VMCB + 0x494], 0x67
    mov dword [VMCB + 0x498], 0
    mov dword [VMCB + 0x49C], 0

    mov byte  [VMCB + 0x4CB], 0     ; CPL 0
    mov dword [VMCB + 0x4D0], 0x1000; EFER.SVME
    mov dword [VMCB + 0x4D4], 0
    mov dword [VMCB + 0x548], 0     ; CR4
    mov dword [VMCB + 0x54C], 0
    mov dword [VMCB + 0x550], 0     ; CR3
    mov dword [VMCB + 0x554], 0
    mov dword [VMCB + 0x558], 0x11  ; CR0: PE=1, ET=1, PG=0
    mov dword [VMCB + 0x55C], 0
    mov dword [VMCB + 0x570], 0x2   ; RFLAGS (IF=0)
    mov dword [VMCB + 0x574], 0
    mov dword [VMCB + 0x578], GUEST ; RIP
    mov dword [VMCB + 0x57C], 0
    mov dword [VMCB + 0x5D8], 0x9F000
    mov dword [VMCB + 0x5DC], 0

    ; print configuration
    mov al, MODE_TEXT
    call putc
    mov al, ' '
    call putc
    mov eax, WINDOW_TICKS
    call puthex32
    call crlf

    ; EFER.SVME = 1, VM_HSAVE_PA = HSAVE
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, HSAVE
    xor edx, edx
    wrmsr

    mov al, 'V'
    call putc
    mov eax, VMCB
    vmrun
    mov al, 'R'
    call putc

; ---------------------------------------------------------------------------
; host exit handler (CPU0)
; ---------------------------------------------------------------------------
host_exit:
    mov eax, [VMCB + 0x070]
    cmp eax, 0x077
    je .clock
    cmp eax, 0x06E
    je .rdtsc
    cmp eax, 0x078
    je .hlt
    ; unexpected exit: print and stop
    mov esi, msg_unexp
    call puts
    mov eax, [VMCB + 0x070]
    call puthex32
    call crlf
    jmp host_done

.clock:
    call capture
    ; Bochs reports RIP at the intercepting instruction; skip it if it is
    ; still an 0F 90-style PAUSE (F3 90).
    mov eax, [VMCB + 0x578]
    cmp byte [eax], 0x90
    jne .pause_skipped
    cmp byte [eax-1], 0xF3
    jne .pause_skipped
    add dword [VMCB + 0x578], 2
.pause_skipped:
    inc dword [EXIT_COUNT]
    call maybe_disarm
    mov eax, VMCB
    vmrun

.rdtsc:
    call capture
    ; emulate RDTSC: VMCB.RAX/RDX = virtual TSC, then skip 0F 31
    rdtsc
    mov [VMCB + 0x5F8], eax
    mov [VMCB + 0x5FC], edx
    mov eax, [VMCB + 0x578]
    cmp byte [eax], 0x0F
    jne .rdtsc_skipped
    cmp byte [eax+1], 0x31
    jne .rdtsc_skipped
    add dword [VMCB + 0x578], 2
.rdtsc_skipped:
    inc dword [EXIT_COUNT]
    call maybe_disarm
    mov eax, VMCB
    vmrun

.hlt:
    ; read the ICR once more after the later fixed-IPI write
    mov eax, [APIC + ICR_LO]
    mov [ICR_LATE], eax
    jmp host_done

; capture: read this CPU's ICR and, on STARTUP (mode 110b), take VV
capture:
    push eax
    push edx
    mov eax, [APIC + ICR_LO]
    mov [ICR_READ], eax
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne .no
    and eax, 0xFF
    mov [VV_STORE], eax
    cmp dword [CAPTURED], 0
    jne .no
    mov dword [CAPTURED], 1
    ; latency from just before the STARTUP store to this handler
    rdtsc
    sub eax, [TSC_PRE]
    mov [LATENCY], eax
.no:
    pop edx
    pop eax
    ret

maybe_disarm:
%ifndef MEASURE
    cmp dword [CAPTURED], 1
    jne .ret
    and dword [VMCB + 0x00C], CLOCK_MASK
.ret:
%endif
    ret

host_done:
    mov esi, msg_results
    call puts
    mov esi, msg_icr
    call puts
    mov eax, [ICR_READ]
    call puthex32
    mov esi, msg_vv
    call puts
    mov eax, [VV_STORE]
    call puthex32
    call crlf
    mov esi, msg_exits
    call puts
    mov eax, [EXIT_COUNT]
    call puthex32
    mov esi, msg_lat
    call puts
    mov eax, [LATENCY]
    call puthex32
    call crlf
    mov esi, msg_late
    call puts
    mov eax, [ICR_LATE]
    call puthex32
    call crlf

    cmp dword [CAPTURED], 1
    jne .fail
    cmp dword [VV_STORE], 9
    jne .fail
    cmp dword [EXIT_COUNT], 1
    jb .fail
    cmp dword [ICR_LATE], 0x45
    jne .fail
    mov esi, msg_pass
    call puts
    jmp .quit
.fail:
    mov esi, msg_fail
    call puts
.quit:
    mov esi, msg_end
    call puts
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; output
; ---------------------------------------------------------------------------
putc:
    push edx
    mov dx, 0xE9
    out dx, al
    pop edx
    ret

puts:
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

puthex32:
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

exc_handler:
    mov ebp, esp
    mov esi, msg_exc
    call puts
    mov eax, [ebp+4]
    call puthex32
    mov esi, msg_err
    call puts
    mov eax, [ebp]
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

; ---------------------------------------------------------------------------
; host data
gdtr:
    dw gdt_end - gdt_start - 1
    dd gdt_start
gdt_start:
    dq 0
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
gdt_end:

idtr:         dw 0x7FF
              dd 0x3000
msg_exc:      db 'EXC eip=0x', 0
msg_err:      db ' err=0x', 0
msg_banner:   db 'CLOCK TEST start', 13, 10, 0
msg_unexp:    db 'unexpected exit=0x', 0
msg_results:  db 'results:', 13, 10, 0
msg_icr:      db '  icr_capture=0x', 0
msg_vv:       db '  vv=0x', 0
msg_exits:    db '  exits=0x', 0
msg_lat:      db '  latency_ticks=0x', 0
msg_late:     db '  icr_at_hlt=0x', 0
msg_pass:     db 'PASS', 13, 10, 0
msg_fail:     db 'FAIL', 13, 10, 0
msg_end:      db 'CLOCK TEST end', 13, 10, 0

; ---------------------------------------------------------------------------
; guest code, copied to 0x10000 and executed with flat 32-bit segments
BITS 32
guest_start:
    mov al, 'G'
    mov dx, 0xE9
    out dx, al
    rdtsc
    mov [TSC_PRE], eax

    ; STARTUP vector 9 to APIC id 1 (dest high dword = 0x01000000)
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x00000609
    mov al, 'S'
    mov dx, 0xE9
    out dx, al

    ; the OS's post-SIPI wait: Linux delay_tsc shape
    mov ecx, WINDOW_TICKS
    call delay_tsc
    mov al, 'D'
    mov dx, 0xE9
    out dx, al

    ; a later ICR write proves the capture happened before it
    mov dword [APIC + ICR_HI], 0
    mov dword [APIC + ICR_LO], 0x00000045

    hlt
    jmp $

; delay_tsc: ecx = cycles
delay_tsc:
    push ebx
    rdtsc
    mov ebx, eax
.loop:
    rdtsc
    sub eax, ebx
    cmp eax, ecx
    jae .done
    pause
    jmp .loop
.done:
    pop ebx
    ret
guest_end:



