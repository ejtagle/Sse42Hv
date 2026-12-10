; svmtest.asm -- minimal end-to-end of the ICR-as-VV chain, in one boot image.
;
;   BSP: build an AP VMCB (real-mode guest at 0x9000, INIT+HLT intercepts),
;        SIPI CPU1 into a 16-bit stub, which enables SVM and VMRUNs that guest.
;        The guest flags "in guest" and spins.
;   BSP: send INIT to APIC id 1 -> #VMEXIT(INIT) on the AP (0x063), pending.
;   BSP: "the OS" sends STARTUP vector VV=9 to APIC id 1 (the APIC drops it:
;        the AP is not in INIT state), then reads its own ICR at 0xFEE00300
;        and recovers VV from bits 7:0.  This is the step under test.
;   AP:  host handler sees VV, sets VM_CR.R_INIT, clears the INIT intercept,
;        points the VMCB CS base at VV<<12, overwrites 0x9000 with the target
;        "mov ax,0xBEEF; hlt", and VMRUNs.  The pending INIT is converted to
;        #SX, whose real-mode IVT gate lands on an iret stub; the iret returns
;        to VV<<12 where the target executes; HLT is intercepted (0x078).
;   BSP: prints exit1, exit2, RAX, RIP, CS base, ICR value and VV.
;
; Output is Bochs port 0xE9 (stdout), so the run needs port_e9_hack: enabled=1.
BITS 16
ORG 0x8000

%define VMCB        0x1000
%define HSAVE       0x2000
%define FLAGS       0x5000
%define AP_IN_GUEST 0x5000
%define INIT_FLAG   0x5004
%define VV_FLAG     0x5008
%define DONE_FLAG   0x500C
%define EXIT1       0x5010
%define EXIT2       0x5014
%define RAX2        0x5018
%define RIP2        0x501C
%define CSBASE2     0x5020
%define ICR_READ    0x5024
%define VV_STORE    0x5028
%define GUEST       0x9000
%define SXSTUB      0x9800
%define STUB        0x7000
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

    ; copy the AP stub to 0x7000 and the parked guest loop to 0x9000
    mov si, stub_start
    mov di, STUB
    mov cx, stub_end - stub_start
    cld
    rep movsb
    mov si, guest_loop
    mov di, GUEST
    mov cx, guest_loop_end - guest_loop
    rep movsb

    ; clear the shared flags
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x20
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

    mov esi, msg_banner
    call puts

    ; diagnostic IDT: any fault prints vector EIP and error code, then halts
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

    ; ------------------------------------------------------------------
    ; 1. Build the AP VMCB: real-mode guest, CS.base=0x9000, INIT+HLT.
    ; ------------------------------------------------------------------
    mov edi, VMCB
    xor eax, eax
    mov ecx, 0x400                 ; 4 KiB of VMCB
    rep stosd

    mov dword [VMCB + 0x008], 0            ; no exception intercepts
    mov dword [VMCB + 0x00C], 0x01000008   ; INIT (bit 3) | HLT (bit 24)
    ; upstream Bochs requires the (architecturally optional) VMRUN-intercept
    ; bit in the *entered* VMCB; the guest never executes VMRUN, so the bit
    ; is inert.  The project's patched tree removes this check.
    mov dword [VMCB + 0x010], 1
    mov dword [VMCB + 0x014], 0
    mov dword [VMCB + 0x040], 0            ; IOPM base 0 (I/O not intercepted)
    mov dword [VMCB + 0x044], 0
    mov dword [VMCB + 0x048], 0            ; MSRPM base 0
    mov dword [VMCB + 0x04C], 0
    mov dword [VMCB + 0x058], 1            ; guest ASID (0 is illegal)
    mov dword [VMCB + 0x070], 0xFFFFFFFF   ; exit code seed (low)
    mov dword [VMCB + 0x074], 0xFFFFFFFF   ; exit code seed (high)

    ; segment records: selector, attrib, limit, base
    ; ES/DS/SS/FS/GS: real-mode data
    mov word [VMCB + 0x400], 0
    mov word [VMCB + 0x402], 0x0092
    mov dword [VMCB + 0x404], 0xFFFF
    mov dword [VMCB + 0x408], 0
    mov dword [VMCB + 0x40C], 0
    mov word [VMCB + 0x420], 0
    mov word [VMCB + 0x422], 0x0092
    mov dword [VMCB + 0x424], 0xFFFF
    mov dword [VMCB + 0x428], 0
    mov dword [VMCB + 0x42C], 0
    mov word [VMCB + 0x430], 0
    mov word [VMCB + 0x432], 0x0092
    mov dword [VMCB + 0x434], 0xFFFF
    mov dword [VMCB + 0x438], 0
    mov dword [VMCB + 0x43C], 0
    mov word [VMCB + 0x440], 0
    mov word [VMCB + 0x442], 0x0092
    mov dword [VMCB + 0x444], 0xFFFF
    mov dword [VMCB + 0x448], 0
    mov dword [VMCB + 0x44C], 0
    mov word [VMCB + 0x450], 0
    mov word [VMCB + 0x452], 0x0092
    mov dword [VMCB + 0x454], 0xFFFF
    mov dword [VMCB + 0x458], 0
    mov dword [VMCB + 0x45C], 0

    ; CS: 16-bit real-mode code at 0x9000
    mov word [VMCB + 0x410], 0x0900
    mov word [VMCB + 0x412], 0x009A
    mov dword [VMCB + 0x414], 0xFFFF
    mov dword [VMCB + 0x418], GUEST
    mov dword [VMCB + 0x41C], 0

    ; GDTR base 0 limit 0xFFFF, IDTR base 0 limit 0x3FF (real-mode IVT)
    ; GDTR/IDTR records: selector +0, attrib +2, limit +4, base +8
    mov dword [VMCB + 0x460], 0
    mov word  [VMCB + 0x464], 0xFFFF
    mov dword [VMCB + 0x468], 0
    mov dword [VMCB + 0x46C], 0
    mov dword [VMCB + 0x480], 0
    mov word  [VMCB + 0x484], 0x3FF
    mov dword [VMCB + 0x488], 0
    mov dword [VMCB + 0x48C], 0

    ; TR: busy 32-bit TSS, P=1 (mirrors the driver's real-mode VMCB)
    mov word [VMCB + 0x490], 0
    mov word [VMCB + 0x492], 0x008B
    mov dword [VMCB + 0x494], 0x67
    mov dword [VMCB + 0x498], 0
    mov dword [VMCB + 0x49C], 0

    mov byte [VMCB + 0x4CB], 0             ; CPL 0
    mov dword [VMCB + 0x4D0], 0x1000       ; EFER.SVME
    mov dword [VMCB + 0x4D4], 0
    mov dword [VMCB + 0x548], 0            ; CR4
    mov dword [VMCB + 0x54C], 0
    mov dword [VMCB + 0x550], 0            ; CR3
    mov dword [VMCB + 0x554], 0
    mov dword [VMCB + 0x558], 0x10         ; CR0: ET, PE=0, PG=0
    mov dword [VMCB + 0x55C], 0
    mov dword [VMCB + 0x570], 0x2          ; RFLAGS
    mov dword [VMCB + 0x574], 0
    mov dword [VMCB + 0x578], 0            ; RIP 0
    mov dword [VMCB + 0x57C], 0
    mov dword [VMCB + 0x5D8], 0x6800       ; RSP (guest stack)
    mov dword [VMCB + 0x5DC], 0

    ; AP-side flat GDT at 0x6E00 and its GDTR at 0x6DF0 (the AP stub loads it)
    mov dword [0x6E00], 0
    mov dword [0x6E04], 0
    mov dword [0x6E08], 0x0000FFFF
    mov dword [0x6E0C], 0x00CF9A00
    mov dword [0x6E10], 0x0000FFFF
    mov dword [0x6E14], 0x00CF9200
    mov word [0x6DF0], 23
    mov dword [0x6DF2], 0x6E00

    ; the #SX gate: IVT[30] = 0x0900:0x0800 -> physical 0x9800
    mov word [0x78], SXSTUB - GUEST
    mov word [0x7A], 0x0900
    mov dword [SXSTUB], 0xE9BA58B0         ; mov al,'X' ; mov dx,0xE9
    mov dword [SXSTUB+4], 0x00EAEE00       ; out dx,al ; jmp 0x0900:0
    mov word  [SXSTUB+8], 0x0000
    mov byte  [SXSTUB+10], 0x09

    ; ------------------------------------------------------------------
    ; 2. Start CPU1: INIT then SIPI 0x07 into the SVM stub.
    ; ------------------------------------------------------------------
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500  ; INIT assert
    mov ecx, 200000
.wait1:
    dec ecx
    jnz .wait1
    mov dword [APIC + ICR_LO], 0x00008500  ; INIT deassert
    mov ecx, 200000
.wait2:
    dec ecx
    jnz .wait2
    mov dword [APIC + ICR_LO], 0x00000600 | 0x07   ; SIPI vector 0x07

    ; wait until the AP's guest loop has announced itself
    mov ecx, 2000000
.wait_ap:
    cmp dword [AP_IN_GUEST], 1
    je .ap_up
    dec ecx
    jnz .wait_ap
    mov esi, msg_noap
    call puts
    mov esi, msg_exit1
    call puts
    mov eax, [EXIT1]
    call puthex32
    mov esi, msg_flag
    call puts
    mov eax, [INIT_FLAG]
    call puthex32
    mov esi, msg_vmexit
    call puts
    mov eax, [VMCB + 0x070]
    call puthex32
    call crlf
    jmp .done
.ap_up:
    mov esi, msg_apup
    call puts

    ; ------------------------------------------------------------------
    ; 3. INIT the parked AP: it must come back as #VMEXIT(INIT) 0x063.
    ; ------------------------------------------------------------------
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 200000
.wait3:
    dec ecx
    jnz .wait3
    mov dword [APIC + ICR_LO], 0x00008500

    mov ecx, 20000000
.wait_init:
    cmp dword [INIT_FLAG], 1
    je .init_seen
    dec ecx
    jnz .wait_init
    mov esi, msg_noinit
    call puts
    jmp .done
.init_seen:
    mov esi, msg_init
    call puts

    ; ------------------------------------------------------------------
    ; 4. "The OS sends the SIPI": STARTUP vector VV to APIC id 1.
    ;    The AP is in host mode (not architectural INIT state), so the
    ;    APIC drops it.  Then the hypervisor reads the SENDER's ICR.
    ; ------------------------------------------------------------------
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x00000600 | VV
    mov eax, [APIC + ICR_LO]
    mov [ICR_READ], eax
    and eax, 0xFF
    mov [VV_STORE], eax
    mov [VV_FLAG], eax

    ; ------------------------------------------------------------------
    ; 5. Wait for the AP to VMRUN at VV<<12 and take the HLT exit.
    ; ------------------------------------------------------------------
    mov ecx, 20000000
.wait_done:
    cmp dword [DONE_FLAG], 1
    je .finished
    dec ecx
    jnz .wait_done
    mov esi, msg_nodone
    call puts
    jmp .done
.finished:
    mov esi, msg_results
    call puts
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
    mov esi, msg_rip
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
    mov eax, [ICR_READ]
    call puthex32
    mov esi, msg_vv
    call puts
    mov eax, [VV_STORE]
    call puthex32
    call crlf

    ; verdict
    cmp dword [EXIT1], 0x063
    jne .fail
    cmp dword [EXIT2], 0x078
    jne .fail
    cmp dword [RAX2], 0xBEEF
    jne .fail
    cmp dword [RIP2], 3
    jne .fail
    cmp dword [CSBASE2], VV << 12
    jne .fail
    cmp dword [VV_STORE], VV
    jne .fail
    mov esi, msg_pass
    call puts
    jmp .done
.fail:
    mov esi, msg_fail
    call puts

.done:
    mov esi, msg_end
    call puts
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; output: Bochs port 0xE9 (stdout)
putc:
    push edx
    mov dx, 0xE9
    out dx, al
    pop edx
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
; data
gdtr:
    dw gdt_end - gdt_start - 1
    dd gdt_start
gdt_start:
    dq 0
    dq 0x00CF9A000000FFFF      ; 32-bit code, flat
    dq 0x00CF92000000FFFF      ; 32-bit data, flat
gdt_end:

idtr:         dw 0x7FF
              dd 0x3000
msg_exc:      db 'EXC eip=0x', 0
msg_err:      db ' err=0x', 0
msg_banner:   db 'SVM ICR-CHAIN start', 13, 10, 0
msg_apup:     db 'ap in guest', 13, 10, 0
msg_noap:     db 'ap never entered the guest', 13, 10, 0
msg_init:     db 'ap reported #VMEXIT(INIT)', 13, 10, 0
msg_noinit:   db 'no INIT exit', 13, 10, 0
msg_flag:     db ' initflag=0x', 0
msg_vmexit:   db ' vmexit=0x', 0
msg_nodone:   db 'no HLT exit', 13, 10, 0
msg_results:  db 'results:', 13, 10, 0
msg_exit1:    db '  exit1=0x', 0
msg_exit2:    db '  exit2=0x', 0
msg_rax:      db '  rax=0x', 0
msg_rip:      db '  rip=0x', 0
msg_csbase:   db '  csbase=0x', 0
msg_icr:      db '  icr=0x', 0
msg_vv:       db '  vv=0x', 0
msg_pass:     db 'PASS', 13, 10, 0
msg_fail:     db 'FAIL', 13, 10, 0
msg_end:      db 'SVM ICR-CHAIN end', 13, 10, 0

; the parked guest: flag "in guest" then spin until the INIT arrives
BITS 16
guest_loop:
    mov dword [AP_IN_GUEST], 1
.g:
    jmp .g
guest_loop_end:

; ---------------------------------------------------------------------------
; The AP stub.  Copied to 0x7000 and entered by SIPI vector 0x07.
; All addresses are below 64 KiB, so real-mode 16-bit offsets reach them.
BITS 16
stub_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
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
    mov esp, 0x7C00

    mov al, 'S'
    mov dx, 0xE9
    out dx, al

    ; EFER.SVME = 1
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr

    ; VM_HSAVE_PA = HSAVE
    mov ecx, 0xC0010117
    mov eax, HSAVE
    xor edx, edx
    wrmsr

    ; VMRUN the parked real-mode guest
    mov eax, VMCB
    vmrun

stub_host1:
    ; first #VMEXIT: INIT (still pending)
    mov al, '1'
    mov dx, 0xE9
    out dx, al
    mov eax, [VMCB + 0x070]
    mov [EXIT1], eax
    mov dword [INIT_FLAG], 1

.wait_vv:
    cmp dword [VV_FLAG], 0
    je .wait_vv

    ; R_INIT = 1 so the pending INIT becomes #SX instead of a reset
    mov ecx, 0xC0010114
    rdmsr
    or eax, 2
    wrmsr

    ; clear the INIT intercept, keep HLT
    and byte [VMCB + 0x00C], 0xF7

    ; guest CS.base = VV<<12, selector = VV<<8, RIP = 0
    mov eax, [VV_FLAG]
    shl eax, 12
    mov [VMCB + 0x418], eax
    mov dword [VMCB + 0x41C], 0
    mov eax, [VV_FLAG]
    shl eax, 8
    mov [VMCB + 0x410], ax
    mov dword [VMCB + 0x578], 0
    mov dword [VMCB + 0x57C], 0

    ; the target the guest must execute at VV<<12: mov ax,0xBEEF ; hlt
    mov dword [GUEST], 0xF4BEEFB8          ; mov ax,0xBEEF ; hlt
    mov dword [GUEST+4], 0

    mov al, '2'
    mov dx, 0xE9
    out dx, al
    mov eax, VMCB
    vmrun

stub_host2:
    mov al, '3'
    mov dx, 0xE9
    out dx, al
    mov eax, [VMCB + 0x070]
    mov [EXIT2], eax
    mov eax, [VMCB + 0x5F8]
    mov [RAX2], eax
    mov eax, [VMCB + 0x578]
    mov [RIP2], eax
    mov eax, [VMCB + 0x418]
    mov [CSBASE2], eax
    mov dword [DONE_FLAG], 1
    cli
    hlt
stub_end:


