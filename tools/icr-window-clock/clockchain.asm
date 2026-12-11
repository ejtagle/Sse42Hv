; clockchain.asm -- the race, closed: a PAUSE (#VMEXIT 0x77) taken by the
; *sender* CPU inside its post-SIPI delay loop is the clock that reads the ICR.
;
; CPU0 (BSP) runs as a 32-bit protected-mode SVM guest (VMCB0, PAUSE+HLT
; intercepted) and plays "the OS": INIT the parked AP, wait for the AP's
; #VMEXIT(INIT), write STARTUP vector 9, then run the Linux delay_tsc shape
; (rdtsc; cmp; pause; jmp).  The first PAUSE after the STARTUP store exits;
; the CPU0 host handler reads its own ICR at 0xFEE00300 and gets 0x609 -> VV=9.
; It publishes VV and stops (no VMRUN back, no guest HLT).
;
; CPU1 is the AP: SIPI 0x07 into a stub that VMRUNs a real-mode VMCB1 with the
; INIT intercept.  On INIT it reports, waits for VV, points VMCB1 CS.Base at
; VV<<12, sets VM_CR.R_INIT, and VMRUNs; the pending INIT becomes #SX, the
; IVT gate lands at VV<<12, and the guest executes "mov ax,0xBEEF; hlt"
; (#VMEXIT 0x78).  CPU1 publishes the result; CPU0 prints and quits.
;
; Output: Bochs port 0xE9.  Quit: port 0x8900.
BITS 16
ORG 0x8000

%define VMCB0       0x1000
%define HSAVE0      0x2000
%define VMCB1       0x4000
%define HSAVE1      0x5000
%define FLAGS       0x6000
%define AP_IN_GUEST 0x6000
%define INIT_FLAG   0x6004
%define VV_FLAG     0x6008
%define DONE_FLAG   0x600C
%define EXIT1       0x6010
%define EXIT2       0x6014
%define RAX2        0x6018
%define RIP2        0x601C
%define CSBASE2     0x6020
%define ICR_CAPTURE 0x6024
%define VV_STORE    0x6028
%define EXIT_RIP    0x602C
%define SXSTUB      0x9800
%define STUB        0x7000
%define APGUEST     0x9000
%define OSGUEST     0xA000
%define APIC        0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310
%define VV          9

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; copy the AP stub, AP guest loop and OS guest code
    mov si, stub_start
    mov di, STUB
    mov cx, stub_end - stub_start
    cld
    rep movsb
    mov si, ap_guest
    mov di, APGUEST
    mov cx, ap_guest_end - ap_guest
    rep movsb
    mov si, os_guest
    mov di, OSGUEST
    mov cx, os_guest_end - os_guest
    rep movsb

    ; clear flags
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x40
    rep stosb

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

    ; host IDT at 0x3000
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
    ; VMCB1: AP, real mode at 0x9000, INIT + HLT intercepted.
    ; ------------------------------------------------------------------
    mov edi, VMCB1
    xor eax, eax
    mov ecx, 0x400
    rep stosd

    mov dword [VMCB1 + 0x008], 0
    mov dword [VMCB1 + 0x00C], 0x01000008
    mov dword [VMCB1 + 0x010], 1
    mov dword [VMCB1 + 0x014], 0
    mov dword [VMCB1 + 0x040], 0
    mov dword [VMCB1 + 0x044], 0
    mov dword [VMCB1 + 0x048], 0
    mov dword [VMCB1 + 0x04C], 0
    mov dword [VMCB1 + 0x058], 1
    mov dword [VMCB1 + 0x070], 0xFFFFFFFF
    mov dword [VMCB1 + 0x074], 0xFFFFFFFF

    mov word [VMCB1 + 0x400], 0
    mov word [VMCB1 + 0x402], 0x0092
    mov dword [VMCB1 + 0x404], 0xFFFF
    mov dword [VMCB1 + 0x408], 0
    mov dword [VMCB1 + 0x40C], 0
    mov word [VMCB1 + 0x420], 0
    mov word [VMCB1 + 0x422], 0x0092
    mov dword [VMCB1 + 0x424], 0xFFFF
    mov dword [VMCB1 + 0x428], 0
    mov dword [VMCB1 + 0x42C], 0
    mov word [VMCB1 + 0x430], 0
    mov word [VMCB1 + 0x432], 0x0092
    mov dword [VMCB1 + 0x434], 0xFFFF
    mov dword [VMCB1 + 0x438], 0
    mov dword [VMCB1 + 0x43C], 0
    mov word [VMCB1 + 0x440], 0
    mov word [VMCB1 + 0x442], 0x0092
    mov dword [VMCB1 + 0x444], 0xFFFF
    mov dword [VMCB1 + 0x448], 0
    mov dword [VMCB1 + 0x44C], 0
    mov word [VMCB1 + 0x450], 0
    mov word [VMCB1 + 0x452], 0x0092
    mov dword [VMCB1 + 0x454], 0xFFFF
    mov dword [VMCB1 + 0x458], 0
    mov dword [VMCB1 + 0x45C], 0

    mov word [VMCB1 + 0x410], 0x0900
    mov word [VMCB1 + 0x412], 0x009A
    mov dword [VMCB1 + 0x414], 0xFFFF
    mov dword [VMCB1 + 0x418], APGUEST
    mov dword [VMCB1 + 0x41C], 0

    mov dword [VMCB1 + 0x460], 0
    mov word  [VMCB1 + 0x464], 0xFFFF
    mov dword [VMCB1 + 0x468], 0
    mov dword [VMCB1 + 0x470], 0
    mov word  [VMCB1 + 0x474], 0
    mov dword [VMCB1 + 0x478], 0
    mov dword [VMCB1 + 0x480], 0
    mov word  [VMCB1 + 0x484], 0x3FF
    mov dword [VMCB1 + 0x488], 0
    mov dword [VMCB1 + 0x48C], 0

    mov word [VMCB1 + 0x490], 0
    mov word [VMCB1 + 0x492], 0x008B
    mov dword [VMCB1 + 0x494], 0x67
    mov dword [VMCB1 + 0x498], 0
    mov dword [VMCB1 + 0x49C], 0

    mov byte  [VMCB1 + 0x4CB], 0
    mov dword [VMCB1 + 0x4D0], 0x1000
    mov dword [VMCB1 + 0x4D4], 0
    mov dword [VMCB1 + 0x548], 0
    mov dword [VMCB1 + 0x54C], 0
    mov dword [VMCB1 + 0x550], 0
    mov dword [VMCB1 + 0x554], 0
    mov dword [VMCB1 + 0x558], 0x10
    mov dword [VMCB1 + 0x55C], 0
    mov dword [VMCB1 + 0x570], 0x2
    mov dword [VMCB1 + 0x574], 0
    mov dword [VMCB1 + 0x578], 0
    mov dword [VMCB1 + 0x57C], 0
    mov dword [VMCB1 + 0x5D8], 0x6800
    mov dword [VMCB1 + 0x5DC], 0

    ; ------------------------------------------------------------------
    ; VMCB0: the BSP as a 32-bit protected guest, PAUSE + HLT intercepted.
    ; ------------------------------------------------------------------
    mov edi, VMCB0
    xor eax, eax
    mov ecx, 0x400
    rep stosd

    mov dword [VMCB0 + 0x008], 0
    mov dword [VMCB0 + 0x00C], 0x01800000
    mov dword [VMCB0 + 0x010], 1
    mov dword [VMCB0 + 0x014], 0
    mov dword [VMCB0 + 0x040], 0
    mov dword [VMCB0 + 0x044], 0
    mov dword [VMCB0 + 0x048], 0
    mov dword [VMCB0 + 0x04C], 0
    mov dword [VMCB0 + 0x058], 2
    mov dword [VMCB0 + 0x070], 0xFFFFFFFF
    mov dword [VMCB0 + 0x074], 0xFFFFFFFF

    mov word [VMCB0 + 0x400], 0x10
    mov word [VMCB0 + 0x402], 0x0C93
    mov dword [VMCB0 + 0x404], 0xFFFFFFFF
    mov dword [VMCB0 + 0x408], 0
    mov dword [VMCB0 + 0x40C], 0
    mov word [VMCB0 + 0x420], 0x10
    mov word [VMCB0 + 0x422], 0x0C93
    mov dword [VMCB0 + 0x424], 0xFFFFFFFF
    mov dword [VMCB0 + 0x428], 0
    mov dword [VMCB0 + 0x42C], 0
    mov word [VMCB0 + 0x430], 0x10
    mov word [VMCB0 + 0x432], 0x0C93
    mov dword [VMCB0 + 0x434], 0xFFFFFFFF
    mov dword [VMCB0 + 0x438], 0
    mov dword [VMCB0 + 0x43C], 0
    mov word [VMCB0 + 0x440], 0x10
    mov word [VMCB0 + 0x442], 0x0C93
    mov dword [VMCB0 + 0x444], 0xFFFFFFFF
    mov dword [VMCB0 + 0x448], 0
    mov dword [VMCB0 + 0x44C], 0
    mov word [VMCB0 + 0x450], 0x10
    mov word [VMCB0 + 0x452], 0x0C93
    mov dword [VMCB0 + 0x454], 0xFFFFFFFF
    mov dword [VMCB0 + 0x458], 0
    mov dword [VMCB0 + 0x45C], 0

    mov word [VMCB0 + 0x410], 0x08
    mov word [VMCB0 + 0x412], 0x0C9B
    mov dword [VMCB0 + 0x414], 0xFFFFFFFF
    mov dword [VMCB0 + 0x418], 0
    mov dword [VMCB0 + 0x41C], 0

    mov eax, gdt_start
    mov dword [VMCB0 + 0x468], eax
    mov dword [VMCB0 + 0x46C], 0
    mov word  [VMCB0 + 0x464], gdt_end - gdt_start - 1
    mov dword [VMCB0 + 0x488], 0x3000
    mov dword [VMCB0 + 0x48C], 0
    mov word  [VMCB0 + 0x484], 0x7FF

    mov word [VMCB0 + 0x490], 0
    mov word [VMCB0 + 0x492], 0x008B
    mov dword [VMCB0 + 0x494], 0x67
    mov dword [VMCB0 + 0x498], 0
    mov dword [VMCB0 + 0x49C], 0

    mov byte  [VMCB0 + 0x4CB], 0
    mov dword [VMCB0 + 0x4D0], 0x1000
    mov dword [VMCB0 + 0x4D4], 0
    mov dword [VMCB0 + 0x548], 0
    mov dword [VMCB0 + 0x54C], 0
    mov dword [VMCB0 + 0x550], 0
    mov dword [VMCB0 + 0x554], 0
    mov dword [VMCB0 + 0x558], 0x11
    mov dword [VMCB0 + 0x55C], 0
    mov dword [VMCB0 + 0x570], 0x2
    mov dword [VMCB0 + 0x574], 0
    mov dword [VMCB0 + 0x578], OSGUEST
    mov dword [VMCB0 + 0x57C], 0
    mov dword [VMCB0 + 0x5D8], 0x9F000
    mov dword [VMCB0 + 0x5DC], 0

    ; #SX gate: IVT[30] = 0x0900:0x0800 -> physical 0x9800
    mov word [0x78], SXSTUB - APGUEST
    mov word [0x7A], 0x0900
    mov dword [SXSTUB], 0xE9BA58B0
    mov dword [SXSTUB+4], 0x00EAEE00
    mov word  [SXSTUB+8], 0x0000
    mov byte  [SXSTUB+10], 0x09

    ; CPU1 stub GDT at 0x6E00 and GDTR at 0x6DF0
    mov dword [0x6E00], 0
    mov dword [0x6E04], 0
    mov dword [0x6E08], 0x0000FFFF
    mov dword [0x6E0C], 0x00CF9A00
    mov dword [0x6E10], 0x0000FFFF
    mov dword [0x6E14], 0x00CF9200
    mov word  [0x6DF0], 23
    mov dword [0x6DF2], 0x6E00

    ; ------------------------------------------------------------------
    ; Start CPU1: INIT, deassert, SIPI 0x07 -> stub -> VMCB1 guest.
    ; ------------------------------------------------------------------
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 200000
.wait1:
    dec ecx
    jnz .wait1
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 200000
.wait2:
    dec ecx
    jnz .wait2
    mov dword [APIC + ICR_LO], 0x00000600 | 0x07

    mov ecx, 20000000
.wait_ap:
    cmp dword [AP_IN_GUEST], 1
    je .ap_up
    dec ecx
    jnz .wait_ap
    mov esi, msg_noap
    call puts
    jmp noap_done
.ap_up:
    mov esi, msg_apup
    call puts

    ; ------------------------------------------------------------------
    ; Enter the sender guest.
    ; ------------------------------------------------------------------
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, HSAVE0
    xor edx, edx
    wrmsr

    ; debug: VMCB0 RIP, CR0, first dword of the copied OS guest, copy length
    mov esi, msg_dbg
    call puts
    mov eax, [VMCB0 + 0x578]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [VMCB0 + 0x558]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [OSGUEST]
    call puthex32
    mov al, '/'
    call putc
    mov eax, os_guest_end - os_guest
    call puthex32
    call crlf

    mov al, 'V'
    call putc
    mov eax, VMCB0
    vmrun
    jmp host0

; ---------------------------------------------------------------------------
; CPU0 host: first exit must be PAUSE taken in the post-SIPI delay loop.
; ---------------------------------------------------------------------------
noap_done:
    mov esi, msg_fail
    call puts
    call bochs_quit
    cli
    hlt

host0:
    mov al, 'H'
    call putc
    mov esi, msg_host
    call puts
    mov eax, [VMCB0 + 0x070]
    mov esi, msg_exit
    call puts
    call puthex32
    call crlf

    cmp eax, 0x077
    jne .fail

    mov eax, [APIC + ICR_LO]
    mov [ICR_CAPTURE], eax
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne .fail
    and eax, 0xFF
    mov [VV_STORE], eax

    mov eax, [VMCB0 + 0x578]
    mov [EXIT_RIP], eax
    mov eax, [VV_STORE]
    mov [VV_FLAG], eax
    mov esi, msg_cap
    call puts
    mov eax, [ICR_CAPTURE]
    call puthex32
    mov esi, msg_vv
    call puts
    mov eax, [VV_STORE]
    call puthex32
    mov esi, msg_rip
    call puts
    mov eax, [EXIT_RIP]
    call puthex32
    call crlf

    ; wait for the AP to run at VV<<12 and take the HLT exit
    mov ecx, 0x08000000
.wait_done:
    cmp dword [DONE_FLAG], 1
    je .done
    dec ecx
    jnz .wait_done
    mov esi, msg_nodone
    call puts
    jmp .done

.fail:
    mov esi, msg_fail
    call puts

.done:
    call results
    mov esi, msg_end
    call puts
    call bochs_quit
    cli
    hlt

results:
    mov esi, msg_exit1
    call puts
    mov eax, [EXIT1]
    call puthex32
    mov esi, msg_exit2
    call puts
    mov eax, [EXIT2]
    call puthex32
    call crlf
    mov esi, msg_rax
    call puts
    mov eax, [RAX2]
    call puthex32
    mov esi, msg_rip2
    call puts
    mov eax, [RIP2]
    call puthex32
    mov esi, msg_csbase
    call puts
    mov eax, [CSBASE2]
    call puthex32
    call crlf
    mov esi, msg_icr
    call puts
    mov eax, [ICR_CAPTURE]
    call puthex32
    mov esi, msg_vv
    call puts
    mov eax, [VV_STORE]
    call puthex32
    call crlf
    ; verdict
    cmp dword [EXIT1], 0x063
    jne .bad
    cmp dword [EXIT2], 0x078
    jne .bad
    cmp dword [RAX2], 0xBEEF
    jne .bad
    cmp dword [RIP2], 3
    jne .bad
    cmp dword [CSBASE2], VV << 12
    jne .bad
    cmp dword [VV_STORE], VV
    jne .bad
    mov esi, msg_pass
    call puts
    ret
.bad:
    mov esi, msg_failrun
    call puts
    ret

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
    mov eax, [ebp]          ; EIP
    call puthex32
    mov esi, msg_cs
    call puts
    mov eax, [ebp+4]        ; CS
    call puthex32
    mov esi, msg_efl
    call puts
    mov eax, [ebp+8]        ; EFLAGS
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
msg_banner:   db 'ICR-CLOCK-CHAIN start', 13, 10, 0
msg_dbg:      db 'dbg rip/cr0/first/len=0x', 0
msg_apup:     db 'ap in guest', 13, 10, 0
msg_noap:     db 'ap never entered the guest', 13, 10, 0
msg_host:     db 'sender host exit', 13, 10, 0
msg_exit:     db '  exit=0x', 0
msg_cap:      db '  icr_capture=0x', 0
msg_vv:       db '  vv=0x', 0
msg_rip:      db '  exit_rip=0x', 0
msg_exit1:    db '  exit1=0x', 0
msg_exit2:    db '  exit2=0x', 0
msg_rax:      db '  rax=0x', 0
msg_rip2:     db '  rip=0x', 0
msg_csbase:   db '  csbase=0x', 0
msg_icr:      db '  icr=0x', 0
msg_nodone:   db 'no AP done flag', 13, 10, 0
msg_pass:     db 'PASS - captured VV and launched at VV<<12', 13, 10, 0
msg_fail:     db 'FAIL - no usable clock exit', 13, 10, 0
msg_failrun:  db 'FAIL - chain verdict', 13, 10, 0
msg_exc:      db 'EXC eip=0x', 0
msg_cs:       db ' cs=0x', 0
msg_efl:      db ' efl=0x', 0
msg_end:      db 'ICR-CLOCK-CHAIN end', 13, 10, 0

; ---------------------------------------------------------------------------
; CPU0 guest: "the OS" sender.  Copied to 0xA000, flat 32-bit.
BITS 32
os_guest:
    ; INIT assert/deassert to APIC id 1
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 200000
.init_d1:
    dec ecx
    jnz .init_d1
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 200000
.init_d2:
    dec ecx
    jnz .init_d2

    ; wait until the AP reports #VMEXIT(INIT); plain load loop, no clock insn
.init_wait:
    cmp dword [INIT_FLAG], 1
    jne .init_wait

    ; STARTUP vector VV=9 to APIC id 1
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x00000609

    ; the post-SIPI wait: Linux delay_tsc shape (rdtsc; cmp; pause; jmp)
    mov ecx, 500000
    call delay_tsc

    ; a later ICR write, if the clock never fired
    mov dword [APIC + ICR_LO], 0x00000045
    hlt
    jmp $

delay_tsc:                     ; ecx = cycles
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
os_guest_end:

; ---------------------------------------------------------------------------
; AP guest (real mode at 0x9000): flag and spin; INIT lands as #VMEXIT.
BITS 16
ap_guest:
    mov dword [AP_IN_GUEST], 1
.g:
    jmp .g
ap_guest_end:

; ---------------------------------------------------------------------------
; CPU1 stub, copied to 0x7000 and entered by SIPI vector 0x07.
BITS 16
stub_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x6C00
    lgdt [0x6DF0]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:(stub_pm32 - stub_start + STUB)

BITS 32
stub_pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x6C00

    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, HSAVE1
    xor edx, edx
    wrmsr

    mov eax, VMCB1
    vmrun

stub_host1:
    mov eax, [VMCB1 + 0x070]
    mov [EXIT1], eax
    mov dword [INIT_FLAG], 1

.wait_vv:
    cmp dword [VV_FLAG], 0
    je .wait_vv

    ; R_INIT=1: pending INIT becomes #SX instead of reset
    mov ecx, 0xC0010114
    rdmsr
    or eax, 2
    wrmsr

    and byte [VMCB1 + 0x00C], 0xF7

    mov eax, [VV_FLAG]
    shl eax, 12
    mov [VMCB1 + 0x418], eax
    mov dword [VMCB1 + 0x41C], 0
    mov eax, [VV_FLAG]
    shl eax, 8
    mov [VMCB1 + 0x410], ax
    mov dword [VMCB1 + 0x578], 0
    mov dword [VMCB1 + 0x57C], 0

    mov dword [APGUEST], 0xF4BEEFB8
    mov dword [APGUEST+4], 0

    mov eax, VMCB1
    vmrun

stub_host2:
    mov eax, [VMCB1 + 0x070]
    mov [EXIT2], eax
    mov eax, [VMCB1 + 0x5F8]
    mov [RAX2], eax
    mov eax, [VMCB1 + 0x578]
    mov [RIP2], eax
    mov eax, [VMCB1 + 0x418]
    mov [CSBASE2], eax
    mov dword [DONE_FLAG], 1
    cli
    hlt
stub_end:

