; nmi.asm -- the NMI doorbell: the parked AP's INIT #VMEXIT sends an NMI
; (delivery mode 100b) to the BSP through its own xAPIC; the BSP's VMCB has the
; NMI intercept (intercept vector 3, bit 1 -> #VMEXIT 0x61) armed at launch.
;
; The point of this test (as opposed to tools/icr-doorbell/doorbell.asm):
;   1. the doorbell is an NMI, so the sender's RFLAGS.IF=0 cannot block it;
;   2. the #VMEXIT(0x61) is classified as ours vs a REAL NMI with a flag the
;      AP sets BEFORE it rings and the BSP clears when it handles the exit;
;   3. a real NMI is forwarded to the guest through VMCB.EVENTINJ type 2 (NMI)
;      after the intercepted one has been taken in the host, so the guest's
;      NMI handler runs exactly once;
;   4. the handler arms PAUSE+RDTSC, VMRUNs back, the first RDTSC exit reads
;      the sender's ICR, and the parked AP starts at VV<<12.
;
; Topology (2 CPUs):
;   CPU0 = BSP / "the OS".  Native setup starts CPU1, then VMRUNs VMCB0
;          (32-bit PE=1, HLT + NMI intercepts, RFLAGS.IF=0).  Guest: INIT the
;          AP, wait for the doorbell, write STARTUP 0x0100068F, delay_tsc
;          (RDTSC+PAUSE) and HLT.
;   CPU1 = AP.  SIPI 0x07 into a stub that VMRUNs VMCB1 (real mode, INIT+HLT).
;          On #VMEXIT(INIT 0x63): publish, set the doorbell flag, send an NMI
;          to APIC 0 through its own LAPIC ICR, wait for the BSP's ack, send
;          one REAL NMI (no flag), wait for VV, set R_INIT, CS.Base=VV<<12,
;          VMRUN.  The started guest writes the marker and HLTs.
;
; Build-time controls (negative / differential evidence):
;   -DNO_REAL_NMI     the AP sends no second (real) NMI
;   -DNO_FORWARD      the host takes the real NMI but does not inject it
;   -DDIRECT_FORWARD  the host injects the real NMI without taking the pending
;                     physical one and clears the intercept -> double delivery
;   -DREAL_FIRST      the AP sends the real NMI before setting its own flag
;   -DCOALESCE        the AP sends both NMIs back to back (one pending latch)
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
%define DB_FLAG     0x6008
%define DB_ACK      0x600C
%define VV_FLAG     0x6010
%define AP_IVT      0x5800
%define DONE_FLAG   0x6014
%define EXIT1       0x6018
%define EXIT2       0x601C
%define RAX2        0x6020
%define RIP2        0x6024
%define CSBASE2     0x6028
%define ICR_CAPTURE 0x602C
%define VV_STORE    0x6030
%define EXIT_RIP    0x6034
%define HOST_TAKES  0x6038
%define TAKES_BEFORE 0x603C
%define GUEST_NMI   0x6040
%define REAL_FWD    0x6044
%define EXIT_DB1    0x6048
%define EXIT_DB2    0x604C
%define NMI_EXITS   0x6050
%define REAL_SENT   0x6054
%define IPI_SENT    0x6058
%define EXIT_CAP    0x605C
%define EXIT_COUNT  0x6060
%define AP_MARKER   0x8F800

%define STUB        0x7000
%define APGUEST     0x9000
%define OSGUEST     0xA000
%define SXSTUB      0x9800
%define APPAYLOAD   0x8F000
%define APIC        0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310
%define VV          0x8F

; ---------------------------------------------------------------------------
; 16-bit setup.
; ---------------------------------------------------------------------------
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; mask the 8259s: only our NMI may reach the host when it sets GIF
    mov al, 0xFF
    out 0x21, al
    out 0xA1, al

    ; AP stub -> 0x7000
    mov si, stub_start
    mov di, STUB
    mov cx, stub_end - stub_start
    cld
    rep movsb
    ; os_guest and ap_guest sources may overlap their destinations; stage
    ; each through a scratch page before copying it down.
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

    ; the started AP's payload at VV<<12 = 0x8F000:
    ;   mov ax,0x8F00; mov ds,ax; mov byte [0x800],0xA5; mov ax,0xBEEF; hlt
    mov ax, 0x8F00
    mov es, ax
    mov dword [es:0x0000], 0x8E8F00B8      ; B8 00 8F 8E
    mov dword [es:0x0004], 0x0006C6D8      ; D8 C6 06 00
    mov dword [es:0x0008], 0xEFB8A508      ; 08 A5 B8 EF
    mov word  [es:0x000C], 0xF4BE          ; BE F4
    mov byte  [es:0x0800], 0
    xor ax, ax
    mov es, ax

    ; clear the flags page
    mov di, FLAGS
    xor eax, eax
    mov cx, 0x80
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

    ; ---- host IDT: every vector -> exc_handler, vector 2 -> nmi_host -----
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
    mov ebx, HOSTIDT + 2*8
    mov eax, nmi_host
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00

    ; ---- guest IDT: every vector -> guest_exc, vector 2 -> guest_nmi ----
    mov edi, GUESTIDT
    xor eax, eax
    mov ecx, 0x800
    rep stosd
    mov ecx, 256
    mov ebx, GUESTIDT
.gidt:
    mov eax, guest_exc
    mov [ebx], ax
    shr eax, 16
    mov [ebx+6], ax
    mov word [ebx+2], 0x08
    mov word [ebx+4], 0x8E00
    add ebx, 8
    dec ecx
    jnz .gidt
    mov ebx, GUESTIDT + 2*8
    mov eax, guest_nmi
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
    mov dword [VMCB1 + 0x070], 0xFFFFFFFF
    mov dword [VMCB1 + 0x074], 0xFFFFFFFF
    mov dword [VMCB1 + 0x058], 1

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
    mov dword [VMCB1 + 0x488], AP_IVT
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
    ; VMCB0: the BSP as a 32-bit protected guest.  Intercepts at launch:
    ; HLT (bit 24) + NMI (bit 1) = 0x01000002.  RFLAGS.IF = 0 on purpose:
    ; an NMI is not gated by IF.  PAUSE (bit 23) + RDTSC (bit 14) are armed
    ; by the host when the doorbell arrives and disarmed at the capture.
    ; ------------------------------------------------------------------
    mov edi, VMCB0
    xor eax, eax
    mov ecx, 0x400
    rep stosd

    mov dword [VMCB0 + 0x008], 0
    mov dword [VMCB0 + 0x00C], 0x01000002
    mov dword [VMCB0 + 0x010], 1
    mov dword [VMCB0 + 0x014], 0
    mov dword [VMCB0 + 0x040], 0
    mov dword [VMCB0 + 0x044], 0
    mov dword [VMCB0 + 0x048], 0
    mov dword [VMCB0 + 0x04C], 0
    mov dword [VMCB0 + 0x058], 2
    mov dword [VMCB0 + 0x070], 0xFFFFFFFF
    mov dword [VMCB0 + 0x074], 0xFFFFFFFF
    mov dword [VMCB0 + 0x0A8], 0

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
    mov dword [VMCB0 + 0x570], 0x2          ; IF=0
    mov dword [VMCB0 + 0x574], 0
    mov dword [VMCB0 + 0x578], OSGUEST
    mov dword [VMCB0 + 0x57C], 0
    mov dword [VMCB0 + 0x5D8], 0x9F000
    mov dword [VMCB0 + 0x5DC], 0

    ; The AP's real-mode IVT: IVT[30] = VV:0000, so the pending INIT delivered
    ; as #SX after VM_CR.R_INIT enters the started guest at physical VV<<12.
    mov edi, AP_IVT
    xor eax, eax
    mov ecx, 0x100
    rep stosd
    mov word [AP_IVT + 30*4], 0
    mov word [AP_IVT + 30*4 + 2], VV << 8

    ; CPU1 stub GDT at 0x6E00 and GDTR at 0x6DF0
    mov dword [0x6E00], 0
    mov dword [0x6E04], 0
    mov dword [0x6E08], 0x0000FFFF
    mov dword [0x6E0C], 0x00CF9A00
    mov dword [0x6E10], 0x0000FFFF
    mov dword [0x6E14], 0x00CF9200
    mov word  [0x6DF0], 23
    mov dword [0x6DF2], 0x6E00

    ; keep the local APIC quiet apart from our NMIs
    mov dword [APIC + 0x370], 0x10000     ; LVT error masked
    mov dword [APIC + 0x350], 0x10000     ; LINT0 masked
    mov dword [APIC + 0x360], 0x10000     ; LINT1 masked
    mov dword [APIC + 0x380], 0x10000     ; timer masked
    mov dword [APIC + 0x080], 0           ; TPR 0
    mov dword [APIC + 0x0F0], 0x1FF       ; SVR enabled, spurious 0xFF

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
    ; Enter the sender guest.  EFER.SVME + VM_HSAVE_PA for CPU0.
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
    jmp host_next

noap_done:
    mov esi, msg_fail
    call puts
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; CPU0 host, one #VMEXIT.
; ---------------------------------------------------------------------------
host_next:
    inc dword [EXIT_COUNT]
    mov dword [VMCB0 + 0x0A8], 0     ; EVENTINJ is consumed by the VMRUN above
    mov eax, [VMCB0 + 0x070]
    cmp eax, 0x061
    je host_nmi
    cmp eax, 0x06E
    je host_clock
    cmp eax, 0x077
    je host_clock
    cmp eax, 0x078
    je host_hlt
    mov [EXIT_CAP], eax
    mov esi, msg_unexp
    call puts
    mov eax, [VMCB0 + 0x070]
    call puthex32
    call crlf
    jmp host_fail

; ---------------------------------------------------------------------------
; #VMEXIT(0x61): take the pending NMI(s) in the host, classify ours vs real,
; arm the clock for ours, forward real NMIs through EVENTINJ.
; ---------------------------------------------------------------------------
host_nmi:
    inc dword [NMI_EXITS]
    mov eax, [NMI_EXITS]
    cmp eax, 1
    jne .second
    mov dword [EXIT_DB1], 0x061
    jmp .taken
.second:
    mov dword [EXIT_DB2], 0x061

.taken:
%ifdef DIRECT_FORWARD
    ; negative control: do NOT take the pending physical NMI, inject one and
    ; clear the intercept -> the guest receives the physical NMI AND the
    ; injected one: double delivery.
    mov dword [VMCB0 + 0x00C], 0x01000000     ; HLT only, NMI intercept off
    mov dword [VMCB0 + 0x0A8], 0x80000200
    mov al, 'D'
    call putc
    mov eax, VMCB0
    vmrun
    jmp host_next
%else
    call host_take_nmi
    mov [TAKES_BEFORE], eax                  ; delta for this exit (the handler
                                             ; already incremented HOST_TAKES)
    mov al, 'T'
    call putc
    mov eax, [TAKES_BEFORE]
    call puthex32

    mov eax, [DB_FLAG]
    cmp eax, [DB_ACK]
    jne .ours

; ---- real NMI --------------------------------------------------------
    mov esi, msg_real
    call puts
    mov eax, [TAKES_BEFORE]
    cmp eax, 0
    je .real_noinject
%ifdef NO_FORWARD
    mov esi, msg_nofwd
    call puts
    jmp .resume
%else
    mov dword [VMCB0 + 0x0A8], 0x80000200    ; VALID | TYPE_NMI
    mov [REAL_FWD], eax
    mov al, 'F'
    call putc
%endif
.real_noinject:
    jmp .resume

; ---- the AP's doorbell ----------------------------------------------
.ours:
    inc dword [DB_ACK]                       ; "the BSP clears the flag"
    ; arm PAUSE (bit 23) + RDTSC (bit 14); the NMI intercept stays armed so
    ; real NMIs in the window are still forwarded through the host.
    or dword [VMCB0 + 0x00C], 0x00804000
    mov al, 'A'
    call putc
    mov esi, msg_armed
    call puts
%ifndef NO_REAL_NMI
    ; take-all policy: if more than the doorbell NMI was pending, the extra
    ; ones are real and are forwarded.
    mov eax, [TAKES_BEFORE]
    cmp eax, 1
    jbe .resume
    dec eax
    mov [REAL_FWD], eax
    mov dword [VMCB0 + 0x0A8], 0x80000200
    mov al, 'F'
    call putc
%endif

.resume:
    mov eax, VMCB0
    vmrun
    jmp host_next
%endif

; ---------------------------------------------------------------------------
; #VMEXIT(PAUSE 0x77 / RDTSC 0x6E) while the clock is armed: the sender's ICR
; is the sample.  Publish VV, disarm the clock AND the NMI intercept (the
; launch-to-doorbell window is closed), and let the AP start.
; ---------------------------------------------------------------------------
host_clock:
    mov [EXIT_CAP], eax
    mov al, 'C'
    call putc
    mov esi, msg_clock
    call puts

    mov eax, [APIC + ICR_LO]
    mov [ICR_CAPTURE], eax
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne .bad
    and eax, 0xFF
    mov [VV_STORE], eax
    mov [VV_FLAG], eax

    mov eax, [VMCB0 + 0x578]
    mov [EXIT_RIP], eax

    ; disarm PAUSE + RDTSC + NMI: the window is closed
    mov dword [VMCB0 + 0x00C], 0x01000000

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

    ; wait for the AP's started guest to run and HLT
    mov ecx, 0x04000000
.wait_done:
    cmp dword [DONE_FLAG], 1
    je .done
    dec ecx
    jnz .wait_done
    mov esi, msg_nodone
    call puts
.done:
    call results
    call bochs_quit
    cli
    hlt
.bad:
    mov esi, msg_badcapture
    call puts
    jmp host_fail

; ---------------------------------------------------------------------------
; The BSP guest HLTed before the doorbell/capture: failure.
; ---------------------------------------------------------------------------
host_hlt:
    mov esi, msg_timeout
    call puts
    call results
%ifdef DIRECT_FORWARD
    ; Control: the point is the double delivery, not the chain.  The guest
    ; received the pending physical NMI and the injected one.
    cmp dword [GUEST_NMI], 2
    jne .control_bad
    mov esi, msg_control_pass
    call puts
    jmp .control_done
.control_bad:
    mov esi, msg_control_bad
    call puts
.control_done:
%endif
    call bochs_quit
    cli
    hlt

host_fail:
    mov esi, msg_fail
    call puts
    call bochs_quit
    cli
    hlt

; ---------------------------------------------------------------------------
; Take every pending NMI in the host.  GIF=0 on #VMEXIT; STGI releases the
; latched NMI to the host IDT[2] gate, CLGI re-masks before the dispatcher
; continues.  IF is forced to 0 so only the NMI can be delivered.
; Returns the number of host NMI handler entries in EAX.
; ---------------------------------------------------------------------------
host_take_nmi:
    mov eax, [HOST_TAKES]
    mov [TAKES_BEFORE], eax
    pushfd
    cli
    stgi
    nop
    clgi
    popfd
    mov eax, [HOST_TAKES]
    sub eax, [TAKES_BEFORE]
    ret

; ---------------------------------------------------------------------------
; Results and verdict.
; ---------------------------------------------------------------------------
results:
    mov esi, msg_exit1
    call puts
    mov eax, [EXIT1]
    call puthex32
    mov esi, msg_exitdb1
    call puts
    mov eax, [EXIT_DB1]
    call puthex32
    mov esi, msg_exitdb2
    call puts
    mov eax, [EXIT_DB2]
    call puthex32
    mov esi, msg_exitcap
    call puts
    mov eax, [EXIT_CAP]
    call puthex32
    mov esi, msg_exit2
    call puts
    mov eax, [EXIT2]
    call puthex32
    call crlf
    mov esi, msg_nmitakes
    call puts
    mov eax, [HOST_TAKES]
    call puthex32
    mov esi, msg_guestnmi
    call puts
    mov eax, [GUEST_NMI]
    call puthex32
    mov esi, msg_realfwd
    call puts
    mov eax, [REAL_FWD]
    call puthex32
    mov esi, msg_nmiexits
    call puts
    mov eax, [NMI_EXITS]
    call puthex32
    mov esi, msg_exitcount
    call puts
    mov eax, [EXIT_COUNT]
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
    mov esi, msg_csbase
    call puts
    mov eax, [CSBASE2]
    call puthex32
    mov esi, msg_rax
    call puts
    mov eax, [RAX2]
    call puthex32
    mov esi, msg_rip
    call puts
    mov eax, [RIP2]
    call puthex32
    call crlf
    mov esi, msg_marker
    call puts
    mov eax, [AP_MARKER]
    call puthex32
    call crlf

    ; ---- verdict ----
    cmp dword [EXIT1], 0x063
    jne .bad
    cmp dword [EXIT_DB1], 0x061
    jne .bad
    cmp dword [VV_STORE], VV
    jne .bad
    cmp dword [ICR_CAPTURE], 0x0100068F
    jne .bad
    cmp dword [EXIT2], 0x078
    jne .bad
    cmp dword [RAX2], 0xBEEF
    jne .bad
    cmp dword [CSBASE2], VV << 12
    jne .bad
    cmp dword [AP_MARKER], 0xA5
    jne .bad
%ifndef NO_REAL_NMI
%ifndef NO_FORWARD
%ifndef DIRECT_FORWARD
%ifdef REAL_FIRST
    ; the genuine NMI that raced ahead of the doorbell must still be forwarded
    ; exactly once, whichever 0x61 exit carried it
    cmp dword [GUEST_NMI], 1
    jne .bad
    cmp dword [REAL_FWD], 1
    jne .bad
%else
%ifdef COALESCE
    ; the chain must pass; whether the coalesced real NMI reached the guest is
    ; the race measurement printed below, not a chain failure
%else
    cmp dword [EXIT_DB2], 0x061
    jne .bad
    cmp dword [GUEST_NMI], 1
    jne .bad
    cmp dword [REAL_FWD], 1
    jne .bad
%endif
%endif
%endif
%endif
%endif
    mov esi, msg_pass
    call puts
%ifdef COALESCE
    mov esi, msg_race
    call puts
    mov eax, [GUEST_NMI]
    call puthex32
    mov esi, msg_race_takes
    call puts
    mov eax, [HOST_TAKES]
    call puthex32
    call crlf
%endif
    ret
.bad:
    mov esi, msg_failrun
    call puts
    ret

; ---------------------------------------------------------------------------
; Output helpers (port 0xE9).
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

exc_handler:
    push ebp
    mov ebp, esp
    mov esi, msg_exc
    call puts
    mov eax, [ebp+4]        ; EIP
    call puthex32
    mov esi, msg_cs
    call puts
    mov eax, [ebp+8]        ; CS
    call puthex32
    call crlf
    cli
    hlt
    jmp $

; ---------------------------------------------------------------------------
; host data
; ---------------------------------------------------------------------------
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
msg_banner:   db 'NMI-DOORBELL start', 13, 10, 0
msg_apup:     db 'ap in guest', 13, 10, 0
msg_noap:     db 'FAIL - ap never entered the guest', 13, 10, 0
msg_armed:    db ' armed PAUSE+RDTSC', 13, 10, 0
msg_real:     db ' real NMI', 13, 10, 0
msg_nofwd:    db ' (not forwarded: control)', 13, 10, 0
msg_clock:    db ' clock exit, ICR sampled', 13, 10, 0
msg_cap:      db '  icr=0x', 0
msg_vv:       db '  vv=0x', 0
msg_rip:      db '  rip=0x', 0
msg_exit1:    db '  ap_init_exit=0x', 0
msg_exitdb1:  db '  bsp_nmi_exit1=0x', 0
msg_exitdb2:  db '  bsp_nmi_exit2=0x', 0
msg_exitcap:  db '  bsp_capture_exit=0x', 0
msg_exit2:    db '  ap_hlt_exit=0x', 0
msg_nmitakes: db '  host_nmi_takes=0x', 0
msg_guestnmi: db '  guest_nmi_count=0x', 0
msg_realfwd:  db '  real_forwarded=0x', 0
msg_nmiexits: db '  nmi_exits=0x', 0
msg_exitcount: db '  exits=0x', 0
msg_csbase:   db '  csbase=0x', 0
msg_rax:      db '  rax=0x', 0
msg_icr:      db '  icr=0x', 0
msg_marker:   db '  ap_marker=0x', 0
msg_nodone:   db 'FAIL - AP did not finish', 13, 10, 0
msg_badcapture: db 'FAIL - the capture exit did not hold a STARTUP', 13, 10, 0
msg_timeout:  db 'FAIL - no doorbell (guest HLTed first)', 13, 10, 0
msg_unexp:    db 'FAIL - unexpected exit 0x', 0
msg_pass:     db 'PASS - NMI doorbell chain: ICR captured, AP at VV<<12', 13, 10, 0
msg_race:     db 'RACE-RESULT guest_nmi_count=0x', 0
msg_race_takes: db ' host_nmi_takes=0x', 0
msg_control_pass: db 'CONTROL PASS - double delivery demonstrated (guest_nmi_count=2)', 13, 10, 0
msg_control_bad: db 'CONTROL FAIL - expected guest_nmi_count=2', 13, 10, 0
msg_fail:     db 'FAIL - NMI doorbell chain', 13, 10, 0
msg_failrun:  db 'FAIL - verdict', 13, 10, 0
msg_exc:      db 'EXC eip=0x', 0
msg_cs:       db ' cs=0x', 0
msg_end:      db 'NMI-DOORBELL end', 13, 10, 0

; ---------------------------------------------------------------------------
; CPU0 guest: "the OS" sender.  Copied to 0xA000, flat 32-bit, IF=0.
; ---------------------------------------------------------------------------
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

    ; wait for the AP to announce + ring.  The AP sets DB_FLAG before the
    ; NMI; this guest may see it before the host has handled the exit, which
    ; is fine: the pre-STARTUP delay below gives the host time to arm first.
    mov ecx, 0x00200000
.spin:
    cmp dword [DB_FLAG], 1
    je .armed
    pause
    dec ecx
    jnz .spin
    mov al, 'T'
    mov dx, 0xE9
    out dx, al
    hlt
    jmp $
.armed:
    ; a stall long enough for the host to arm and for the REAL NMI to be
    ; forwarded BEFORE the STARTUP sample (so the EVENTINJ path is exercised).
    ; Deliberately NOT `pause`: PAUSE is armed by now and would be the capture
    ; exit before STARTUP exists.
    mov ecx, 0x00200000
.pre:
    dec ecx
    jnz .pre

    ; STARTUP vector VV=0x8F to APIC id 1
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0100068F

    ; the post-SIPI wait: Linux delay_tsc shape (RDTSC; cmp; PAUSE; jmp)
    mov ecx, 5000000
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

; guest NMI handler: the forwarded real NMI lands here exactly once
guest_nmi:
    pushad
    inc dword [GUEST_NMI]
    mov al, 'N'
    mov dx, 0xE9
    out dx, al
    popad
    iretd

guest_exc:
    pushad
    mov al, 'E'
    mov dx, 0xE9
    out dx, al
    popad
    cli
    hlt
    jmp $
os_guest_end:

; ---------------------------------------------------------------------------
; AP guest: real mode at 0x9000; the INIT lands as #VMEXIT(0x63).
; ---------------------------------------------------------------------------
BITS 16
ap_guest:
    mov dword [AP_IN_GUEST], 1
.g:
    jmp .g
ap_guest_end:

; ---------------------------------------------------------------------------
; CPU1 stub, copied to 0x7000 and entered by SIPI vector 0x07.
; ---------------------------------------------------------------------------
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

%ifdef REAL_FIRST
    ; a genuine NMI before the doorbell: no flag is set yet
    mov dword [APIC + ICR_HI], 0
    mov dword [APIC + ICR_LO], 0x00000400
    mov ecx, 200000
.d_real_first:
    dec ecx
    jnz .d_real_first
%endif

    ; ---- the doorbell: flag FIRST, then the NMI through our own LAPIC ----
    mov dword [DB_FLAG], 1
    mfence
    mov dword [APIC + ICR_HI], 0
    mov dword [APIC + ICR_LO], 0x00000400     ; delivery mode 100b = NMI
    mov dword [IPI_SENT], 1

%ifdef COALESCE
    ; both NMIs back to back: if the first is still latched, the second
    ; coalesces with it (Bochs has a one-bit pending event, like the K8 latch)
    mov dword [APIC + ICR_HI], 0
    mov dword [APIC + ICR_LO], 0x00000400
    mov dword [REAL_SENT], 1
    jmp .wait_vv
%endif

    ; wait for the BSP to handle our exit, then send one REAL NMI while the
    ; BSP is still inside the launch-to-capture window
    mov ecx, 0x08000000
.wait_ack:
    cmp dword [DB_ACK], 1
    je .acked
    pause
    dec ecx
    jnz .wait_ack
    jmp .no_ack
.acked:
%ifndef NO_REAL_NMI
%ifndef REAL_FIRST
    mov dword [APIC + ICR_HI], 0
    mov dword [APIC + ICR_LO], 0x00000400
    mov dword [REAL_SENT], 1
%endif
%endif
.no_ack:

.wait_vv:
    cmp dword [VV_FLAG], 0
    je .wait_vv

    ; R_INIT=1: the pending INIT becomes #SX instead of a reset
    mov ecx, 0xC0010114
    rdmsr
    or eax, 2
    wrmsr

    ; INIT intercept off, HLT intercept on
    and dword [VMCB1 + 0x00C], 0xFFFFFFF7
    or  dword [VMCB1 + 0x00C], 0x01000000

    mov eax, [VV_FLAG]
    shl eax, 12
    mov [VMCB1 + 0x418], eax
    mov dword [VMCB1 + 0x41C], 0
    mov eax, [VV_FLAG]
    shl eax, 8
    mov [VMCB1 + 0x410], ax
    mov dword [VMCB1 + 0x578], 0
    mov dword [VMCB1 + 0x57C], 0

    mov al, 'S'
    mov dx, 0x2F8
    out dx, al
    mov eax, VMCB1
    vmrun

    ; back from the started guest (HLT 0x78): record and stop
    mov ebp, eax
    add ebp, 0x8000
    mov ecx, [eax + 0x70]
    mov [EXIT2], ecx
    mov ecx, [eax + 0x5F8]
    mov [RAX2], ecx
    mov ecx, [eax + 0x578]
    mov [RIP2], ecx
    mov ecx, [eax + 0x418]
    mov [CSBASE2], ecx
    mov dword [DONE_FLAG], 1
    mov al, 'X'
    mov dx, 0x2F8
    out dx, al
    cli
    hlt

stub_bad:
    mov [EXIT1], eax
    mov al, 'E'
    mov dx, 0x2F8
    out dx, al
    cli
    hlt
stub_end:

; ---------------------------------------------------------------------------
; Host NMI gate (the host IDT vector 2 handler) and the guest NMI handler.
; ---------------------------------------------------------------------------
BITS 32
nmi_host:
    push eax
    inc dword [HOST_TAKES]
    mov al, 'h'
    mov dx, 0xE9
    out dx, al
    pop eax
    iretd
