; doorbell.asm -- the ICR-capture doorbell: the AP's INIT #VMEXIT sends a
; fixed-delivery IPI to the BSP; the BSP's VMCB has the INTR intercept
; (vector 3 bit 0 -> #VMEXIT 0x60) armed at launch.  The BSP host takes the
; IPI in the host (STGI + STI + host IDT + EOI) so the guest never sees it,
; arms PAUSE+RDTSC in its own VMCB, VMRUNs back, and the first PAUSE after
; the STARTUP store is #VMEXIT 0x77: the host reads the ICR, takes VV and
; the AP launches at VV<<12.
;
; Two CPUs:
;   CPU0 = BSP, the "OS" sender.  Native setup starts CPU1, then VMRUNs
;          VMCB0 (32-bit PE=1, HLT + INTR intercepts).  Guest: INIT the AP,
;          STI, spin until the doorbell armed us, write STARTUP 0x609,
;          delay_tsc (RDTSC+PAUSE), later ICR write, HLT.
;   CPU1 = AP.  SIPI 0x07 into a stub that VMRUNs VMCB1 (real mode, INIT+HLT
;          intercepts).  On INIT: report, send the doorbell IPI to APIC 0,
;          wait for VV, R_INIT, CS.Base=VV<<12, VMRUN; guest does
;          mov ax,0xBEEF; hlt -> #VMEXIT 0x78.
;
; Build-time controls:
;   -DNO_INTR      VMCB0 without the INTR intercept (guest gets the IPI)
;   -DNO_SWALLOW   host does not take the IPI in the host (guest gets it)
;   -DILLEGAL_VEC  AP sends vector 0x0F (LAPIC must drop it)
;   -DSTRAY        AP sends vector 0x41 then 0x40 (bell rings for the stray)
;   -DNMI_DOORBELL AP sends an NMI (delivery mode 4) instead of fixed 0x40
;
; Output: Bochs port 0xE9.  Quit: port 0x8900.
BITS 16
ORG 0x8000

%define VMCB0       0x1000
%define HSAVE0      0x2000
%define HOSTIDT     0x3000
%define GUESTIDT    0x3400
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
%define DB_TAKEN    0x6030
%define DB_FLAG     0x6034
%define EXIT_DB     0x6038
%define EXIT_PAUSE  0x603C
%define EXIT_COUNT  0x6040
%define GUEST_SPUR  0x6044
%define IPI_SENT    0x6048
%define EXIT_FIRST  0x604C
%define EXIT_UNEXP  0x6050
%define AP_READY    0x6054
%define EXIT_RDTSC  0x6058

%define SXSTUB      0x9800
%define STUB        0x7000
%define APGUEST     0x9000
%define OSGUEST     0xA000
%define APIC        0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310
%define EOI         0xB0
%define VV          9

; doorbell vector (>= 16, else the LAPIC drops it)
%define DB_VEC      0x40
%ifdef STRAY
%define STRAY_VEC   0x41
%endif

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; mask the 8259s: only our IPI may arrive when the host briefly sets IF
    mov al, 0xFF
    out 0x21, al
    out 0xA1, al

    ; copy the AP stub, AP guest loop and OS guest code
    mov si, stub_start
    mov di, STUB
    mov cx, stub_end - stub_start
    cld
    rep movsb
    ; os_guest/ap_guest are stored at 0x8Fxx-0x90xx in the loaded stage 2,
    ; i.e. the destination (0xA000 / 0x9000) can overlap the source.  Stage
    ; each block through a scratch page first, then copy it down; no
    ; direction can corrupt the source.
    mov si, os_guest
    mov di, 0x6200
    mov cx, os_guest_end - os_guest
    cld
    rep movsb
    mov si, 0x6200
    mov di, OSGUEST
    mov cx, os_guest_end - os_guest
    rep movsb
    mov si, ap_guest
    mov di, 0x6500
    mov cx, ap_guest_end - ap_guest
    rep movsb
    mov si, 0x6500
    mov di, APGUEST
    mov cx, ap_guest_end - ap_guest
    rep movsb

    ; clear flags
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x60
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

    ; ------------------------------------------------------------------
    ; host IDT at HOSTIDT: every vector -> exc_handler, 0x40 -> doorbell
    ; ------------------------------------------------------------------
    mov edi, HOSTIDT
    xor eax, eax
    mov ecx, 0x800
    rep stosd
    mov ecx, 256
    mov ebx, HOSTIDT
.hidt:
    mov eax, exc_handler
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
    add ebx, 8
    dec ecx
    jnz .hidt
    mov ebx, HOSTIDT + DB_VEC*8
    mov eax, doorbell_handler
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
%ifdef NMI_DOORBELL
    mov ebx, HOSTIDT + 2*8
    mov eax, nmi_handler
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
%endif

    ; ------------------------------------------------------------------
    ; guest IDT at GUESTIDT: every vector -> exc_handler, 0x40 -> spur
    ; ------------------------------------------------------------------
    mov edi, GUESTIDT
    xor eax, eax
    mov ecx, 0x800
    rep stosd
    mov ecx, 256
    mov ebx, GUESTIDT
.gidt:
    mov eax, exc_handler
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
    add ebx, 8
    dec ecx
    jnz .gidt
    mov ebx, GUESTIDT + DB_VEC*8
    mov eax, guest_spurious
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00

    lidt [idtr_host]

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
    ; VMCB0: the BSP as a 32-bit protected guest.
    ; Intercepts: HLT (bit 24) + INTR (bit 0) at launch.  PAUSE (23) and
    ; RDTSC (14) are armed by the doorbell host handler.
    ; ------------------------------------------------------------------
    mov edi, VMCB0
    xor eax, eax
    mov ecx, 0x400
    rep stosd

%ifdef NO_INTR
    mov dword [VMCB0 + 0x00C], 0x01000000
%else
%ifdef AP_ARMS
    ; the AP will write this bit from its INIT exit handler: prove that a
    ; write to another CPU's VMCB does not affect the VMRUN already running
    mov dword [VMCB0 + 0x00C], 0x01000000
%else
%ifdef NMI_DOORBELL
    mov dword [VMCB0 + 0x00C], 0x01000002      ; HLT + NMI intercept
%else
    mov dword [VMCB0 + 0x00C], 0x01000001      ; HLT + INTR intercept
%endif
%endif
%endif
    mov dword [VMCB0 + 0x008], 0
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
    mov dword [VMCB0 + 0x488], GUESTIDT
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
%ifdef NO_STI
    mov dword [VMCB0 + 0x570], 0x2       ; IF=0: the maskable doorbell is held
%else
    mov dword [VMCB0 + 0x570], 0x202      ; IF=1: the doorbell must be takeable
%endif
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

    ; keep the local APIC quiet apart from our IPI
    mov dword [APIC + 0x370], 0x10000     ; LVT error masked
    mov dword [APIC + 0x350], 0x10000     ; LINT0 masked
    mov dword [APIC + 0x360], 0x10000     ; LINT1 masked
    mov dword [APIC + 0x380], 0x10000     ; timer masked
    mov dword [APIC + 0x080], 0           ; TPR 0
    mov dword [APIC + 0x0F0], 0x1FF       ; SVR: enabled, spurious 0xFF

    ; ------------------------------------------------------------------
    ; Start CPU1: INIT, deassert, SIPI 0x07 -> stub -> VMCB1 guest.
    ; ------------------------------------------------------------------
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 20000
.wait1:
    dec ecx
    jnz .wait1
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 20000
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

    mov al, 'V'
    call putc
    mov eax, VMCB0
    vmrun
    jmp host_bsp

noap_done:
    mov esi, msg_fail
    call puts
    call results
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; CPU0 host
; ---------------------------------------------------------------------------
host_bsp:
    mov eax, [VMCB0 + 0x070]
    mov [EXIT_FIRST], eax
    inc dword [EXIT_COUNT]
    cmp eax, 0x060
    je host_doorbell
%ifdef NMI_DOORBELL
    cmp eax, 0x061
    je host_doorbell
%endif
    cmp eax, 0x078
    je host_timeout
    mov [EXIT_UNEXP], eax
    jmp host_unexpected

host_doorbell:
    mov [EXIT_DB], eax
    mov al, 'B'
    call putc
    mov esi, msg_db
    call puts

    ; arm the clock in OUR VMCB: PAUSE (bit 23) + RDTSC (bit 14)
%ifdef PAUSE_ONLY
    or dword [VMCB0 + 0x00C], 0x00800000
%else
    or dword [VMCB0 + 0x00C], 0x00804000
%endif
    ; and stop intercepting the doorbell: this IPI is consumed below
%ifdef NMI_DOORBELL
    and dword [VMCB0 + 0x00C], 0xFFFFFFFD
%else
    and dword [VMCB0 + 0x00C], 0xFFFFFFFE
%endif

%ifdef NO_SWALLOW
    ; negative control: resume with the IPI still pending and INTR off
    mov dword [DB_FLAG], 1
    mov al, 'N'
    call putc
    mov eax, VMCB0
    vmrun
    jmp host_after_db
%else
    ; take the interrupt in the host: STGI + STI, host IDT[0x40] -> handler
    stgi
    sti
    nop
    cli
    cmp dword [DB_TAKEN], 1
    je .took
    mov esi, msg_noswallow
    call puts
    jmp host_fail
.took:
    mov al, 'T'
    call putc
    mov esi, msg_taken
    call puts
    mov dword [DB_FLAG], 1
    mov eax, VMCB0
    vmrun
    jmp host_after_db
%endif

host_after_db:
%ifdef NO_SWALLOW
    ; the guest should have taken the pending IPI and quit; if we are here
    ; the IPI was somehow lost
    mov esi, msg_noswallow
    call puts
    jmp host_fail
%else
    mov eax, [VMCB0 + 0x070]
    inc dword [EXIT_COUNT]
    cmp eax, 0x06E
    je host_rdtsc
    cmp eax, 0x077
    jne .bad
    mov [EXIT_PAUSE], eax
    mov al, 'P'
    call putc
    mov esi, msg_pause
    call puts

    ; read the sender's ICR: STARTUP vector must still be there
    mov eax, [APIC + ICR_LO]
    mov [ICR_CAPTURE], eax
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne host_fail
    and eax, 0xFF
    mov [VV_STORE], eax
    mov [VV_FLAG], eax

    mov eax, [VMCB0 + 0x578]
    mov [EXIT_RIP], eax

    ; capture taken: disarm the clock
    and dword [VMCB0 + 0x00C], 0xFF7FBFFF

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
    mov ecx, 0x00100000
.wait_done:
    cmp dword [DONE_FLAG], 1
    je .done
    dec ecx
    jnz .wait_done
    mov esi, msg_nodone
    call puts
    jmp .done
.done:
    call results
    mov esi, msg_end
    call puts
    call bochs_quit
    cli
    hlt
.bad:
    mov [EXIT_UNEXP], eax
    jmp host_unexpected
%endif

; The delay_tsc loop does RDTSC before PAUSE, so with both armed the first
; clock exit is 0x6E.  Keep it in the record, disarm only RDTSC, and let the
; next exit be the PAUSE the proposal is about.
host_rdtsc:
    mov [EXIT_RDTSC], eax
    mov al, 'R'
    call putc
    mov esi, msg_rdtsc
    call puts
    and dword [VMCB0 + 0x00C], 0xFFFFBFFF
    mov eax, VMCB0
    vmrun
    jmp host_after_db

host_timeout:
    mov esi, msg_timeout
    call puts
    call results
    call bochs_quit
    cli
    hlt

host_unexpected:
    mov esi, msg_unexp
    call puts
    mov eax, [EXIT_UNEXP]
    call puthex32
    call crlf
host_fail:
    mov esi, msg_fail
    call puts
    call results
    call bochs_quit
    cli
    hlt

results:
    mov esi, msg_exit1
    call puts
    mov eax, [EXIT1]
    call puthex32
    mov esi, msg_exitdb
    call puts
    mov eax, [EXIT_DB]
    call puthex32
    mov esi, msg_exitpause
    call puts
    mov eax, [EXIT_PAUSE]
    call puthex32
    mov esi, msg_exitr
    call puts
    mov eax, [EXIT_RDTSC]
    call puthex32
    mov esi, msg_exit2
    call puts
    mov eax, [EXIT2]
    call puthex32
    call crlf
    mov esi, msg_taken2
    call puts
    mov eax, [DB_TAKEN]
    call puthex32
    mov esi, msg_ipisent
    call puts
    mov eax, [IPI_SENT]
    call puthex32
    mov esi, msg_exitcount
    call puts
    mov eax, [EXIT_COUNT]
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
%ifndef NO_INTR
%ifndef NO_SWALLOW
%ifndef STRAY
%ifdef NMI_DOORBELL
    cmp dword [EXIT_DB], 0x061
%else
    cmp dword [EXIT_DB], 0x060
%endif
    jne .bad
    cmp dword [EXIT_PAUSE], 0x077
    jne .bad
    cmp dword [DB_TAKEN], 1
    jne .bad
%endif
%endif
%endif
    mov esi, msg_pass
    call puts
    ret
.bad:
    mov esi, msg_failrun
    call puts
    ret

; ---------------------------------------------------------------------------
; host interrupt handler for the doorbell: take it, EOI, IRET
; ---------------------------------------------------------------------------
doorbell_handler:
    pushad
    inc dword [DB_TAKEN]
    mov al, 'D'
    mov dx, 0xE9
    out dx, al
    mov dword [APIC + EOI], 0
    popad
    iretd

%ifdef NMI_DOORBELL
nmi_handler:
    pushad
    inc dword [DB_TAKEN]
    mov al, 'N'
    mov dx, 0xE9
    out dx, al
    popad
    iretd
%endif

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

idtr_host:    dw 0x7FF
              dd HOSTIDT
msg_banner:   db 'ICR-DOORBELL start', 13, 10, 0
msg_apup:     db 'ap in guest', 13, 10, 0
msg_noap:     db 'ap never entered the guest', 13, 10, 0
msg_db:       db '  doorbell exit 0x60', 13, 10, 0
msg_taken:    db '  host took the IPI (host IDT, EOI)', 13, 10, 0
msg_noswallow: db '  FAIL: host did not swallow the IPI', 13, 10, 0
msg_pause:    db '  armed PAUSE+RDTSC; pause exit 0x77', 13, 10, 0
msg_rdtsc:    db '  rdtsc exit 0x6e first; RDTSC disarmed', 13, 10, 0
msg_cap:      db '  icr_capture=0x', 0
msg_vv:       db '  vv=0x', 0
msg_rip:      db '  exit_rip=0x', 0
msg_exit1:    db '  ap_init_exit=0x', 0
msg_exitdb:   db '  bsp_doorbell_exit=0x', 0
msg_exitpause: db '  bsp_pause_exit=0x', 0
msg_exitr:    db '  bsp_rdtsc_exit=0x', 0
msg_exit2:    db '  ap_hlt_exit=0x', 0
msg_taken2:   db '  doorbell_taken=0x', 0
msg_ipisent:  db '  ipi_sent=0x', 0
msg_exitcount: db '  exits=0x', 0
msg_rax:      db '  rax=0x', 0
msg_rip2:     db '  rip=0x', 0
msg_csbase:   db '  csbase=0x', 0
msg_icr:      db '  icr=0x', 0
msg_nodone:   db 'no AP done flag', 13, 10, 0
msg_timeout:  db 'FAIL - no doorbell (guest timed out)', 13, 10, 0
msg_unexp:    db 'FAIL - unexpected exit 0x', 0
msg_pass:     db 'PASS - doorbell exit, ICR captured, AP launched at VV<<12', 13, 10, 0
msg_fail:     db 'FAIL - doorbell chain', 13, 10, 0
msg_failrun:  db 'FAIL - chain verdict', 13, 10, 0
msg_exc:      db 'EXC eip=0x', 0
msg_cs:       db ' cs=0x', 0
msg_efl:      db ' efl=0x', 0
msg_end:      db 'ICR-DOORBELL end', 13, 10, 0

; ---------------------------------------------------------------------------
; CPU0 guest: "the OS" sender.  Copied to 0xA000, flat 32-bit.
BITS 32
os_guest:
    ; INIT assert/deassert to APIC id 1
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 20000
.init_d1:
    dec ecx
    jnz .init_d1
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 20000
.init_d2:
    dec ecx
    jnz .init_d2

    ; the doorbell is a maskable interrupt: be interruptible while waiting
%ifndef NO_STI
    sti
%endif
    mov ecx, 0x00020000
.spin:
    cmp dword [DB_FLAG], 1
    je .armed
    dec ecx
    jnz .spin
    mov al, 'T'
    mov dx, 0xE9
    out dx, al
    hlt
    jmp $
.armed:
    cli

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

; guest IDT vector 0x40: the IPI reached the guest (the bug we must not ship)
guest_spurious:
    pushad
    mov dword [GUEST_SPUR], 1
    mov al, 'S'
    mov dx, 0xE9
    out dx, al
    mov al, 'P'
    out dx, al
    mov al, 'U'
    out dx, al
    mov al, 'R'
    out dx, al
    mov al, 13
    out dx, al
    mov al, 10
    out dx, al
    ; quit Bochs (port 0x8900, "Shutdown")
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
    popad
    hlt
    jmp $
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
    cmp eax, 0x63
    jne stub_bad
    mov dword [INIT_FLAG], 1

    ; the proposed cross-CPU arming: write the BSP's VMCB control word from
    ; the AP's INIT exit handler, then ring the doorbell
%ifdef AP_ARMS
    or dword [VMCB0 + 0x00C], 1
%endif

    ; the doorbell: fixed-delivery IPI to APIC id 0 (the BSP)
    mov dword [APIC + ICR_HI], 0x00000000
%ifdef NMI_DOORBELL
    mov dword [APIC + ICR_LO], 0x00000400      ; NMI delivery, vector ignored
%else
%ifdef ILLEGAL_VEC
    mov dword [APIC + ICR_LO], 0x00000000 | 0x0F   ; illegal vector < 16
%else
%ifdef STRAY
    mov dword [APIC + ICR_LO], 0x00000000 | STRAY_VEC
    mov ecx, 2000
.stray_d:
    dec ecx
    jnz .stray_d
    mov dword [APIC + ICR_LO], 0x00000000 | DB_VEC
%else
    mov dword [APIC + ICR_LO], 0x00000000 | DB_VEC
%endif
%endif
%endif
    mov dword [IPI_SENT], 1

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

stub_bad:
    mov [EXIT2], eax
    mov dword [DONE_FLAG], 1
    cli
    hlt
stub_end:


