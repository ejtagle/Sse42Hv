; apcache.asm -- AP trampoline address: discovery by low-memory inspection vs
; a per-boot VV cache.  Standalone Bochs/SVM rig, 3 CPUs (BSP + AP1 + AP2).
;
; Phase 0 (host, before the OS guest): low-memory scan unit test.  A page
; shaped exactly like the Windows HAL low stub (ntoskrnl
; HalpInterruptBuildStartupStub: entry jmp, self physical address at +0x78,
; block pointers at +0x60/+0x66, selectors at +0x64/+0x6a) is planted at
; 0x9E000, a decoy at 0x9D000, and the scanner's zero/one/two/one behaviour is
; printed.  The rule is: exactly one structural match, else refuse.
;
; Phase 1 (cache): CPU0 runs "the OS" as an SVM guest (VMCB0).  CPU1/CPU2 are
; parked APs in their own VMCBs (INIT + HLT intercepted).  The guest writes
; INIT to AP1, waits for AP1's #VMEXIT(INIT), writes the STARTUP (vector
; 0x8F), then HLTs.  The BSP host takes #VMEXIT(HLT 0x78), reads the ICR
; (0x68F), captures VV = 0x8F, publishes it, and resumes the guest.  AP1's
; stub, on the captured VV, sets R_INIT, clears the INIT intercept, and
; VMRUNs; the pending INIT becomes #SX, the #SX gate jumps to VV<<12, the
; trampoline writes 0xA5 and HLTs.  The guest then repeats the sequence for
; AP2; the second BSP HLT exit publishes the *cached* VV and deliberately
; does NOT read the ICR.  Both APs start at VV<<12; capture count stays 1.
;
; This proves the cache design's exit sequence and that one lucky exit covers
; the machine (the OS sends two SIPIs per AP; Linux num_starts=2, Windows
; INIT+deassert+two STARTUPs).
;
; Output: Bochs port 0xE9.  Quit: port 0x8900.
BITS 16
ORG 0x8000

%define VMCB0       0x1000
%define HSAVE0      0x2000
%define VMCB1       0x10000
%define HSAVE1      0x11000
%define VMCB2       0x12000
%define HSAVE2      0x13000
%define STUB1       0x7000
%define STUB2       0xB000
%define SX_HANDLER  0x7600
%define SX_SEG      0x7620          ; word: #SX handler's target segment
%define GDTR_STUB   0x7DF0
%define GDT_STUB    0x7E00

%define F_INIT1     0x7400
%define F_DONE1     0x7404
%define F_EX1_1     0x7408
%define F_EX2_1     0x740C
%define F_INIT2     0x7410
%define F_DONE2     0x7414
%define F_EX1_2     0x7418
%define F_EX2_2     0x741C
%define F_VV1       0x7420
%define F_VV2       0x7424
%define F_CACHE     0x7428
%define F_CACHEV    0x742C
%define F_ICR_READS 0x7430
%define F_CAPTURES  0x7434
%define F_SCAN_CNT  0x7438
%define F_SCAN_PA   0x743C
%define F_ICR1      0x7440
%define F_ICR2      0x7444
%define F_MARKER    0x7448
%define F_APMARK    0x744C
%define F_READY1    0x7450
%define F_READY2    0x7454
%define F_HLT_STATE 0x7458
%define F_SEQ0      0x7460          ; AP1 INIT exit
%define F_SEQ1      0x7464          ; BSP HLT #1 (capture)
%define F_SEQ2      0x7468          ; AP1 HLT
%define F_SEQ3      0x746C          ; AP2 INIT exit
%define F_SEQ4      0x7470          ; BSP HLT #2 (cache)
%define F_SEQ5      0x7474          ; AP2 HLT
%define F_SEQ6      0x7478          ; BSP HLT #3 (final)

%define AP1_SPIN    0x8D000
%define AP2_SPIN    0x8E000
%define TRAMP       0x8F000
%define APMARK      0x8F800
%define OSGUEST     0xA000
%define SCANPAGE    0x9E000
%define DECOYPAGE   0x9D000
%define PGDIR       0x20000
%define PT_APIC     0x22000
%define PT_ALIAS    0x23000
%define APIC        0xFEE00000
%define ICR_LO      0x300
%define ICR_HI      0x310
%define VV          0x8F

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; copy the AP stubs (they run at 0x7000 / 0x7200)
    mov si, stub1_start
    mov di, STUB1
    mov cx, stub1_end - stub1_start
    cld
    rep movsb
    mov si, stub2_start
    mov di, STUB2
    mov cx, stub2_end - stub2_start
    rep movsb
    ; AP parked guests (above 64 KiB: copy through ES)
    mov si, ap1_spin
    mov ax, AP1_SPIN >> 4
    mov es, ax
    xor di, di
    mov cx, ap1_spin_end - ap1_spin
    rep movsb
    mov si, ap2_spin
    mov ax, AP2_SPIN >> 4
    mov es, ax
    xor di, di
    mov cx, ap2_spin_end - ap2_spin
    rep movsb
    ; the OS guest
    xor ax, ax
    mov es, ax
    mov si, os_guest
    mov di, OSGUEST
    mov cx, os_guest_end - os_guest
    rep movsb
    ; the shared real-mode trampoline at VV<<12
    mov si, tramp_code
    mov ax, TRAMP >> 4
    mov es, ax
    xor di, di
    mov cx, tramp_code_end - tramp_code
    rep movsb
    xor ax, ax
    mov es, ax
    ; the #SX real-mode handler and its target segment
    mov si, sx_handler
    mov di, SX_HANDLER
    mov cx, sx_handler_end - sx_handler
    rep movsb
    mov word [SX_SEG], VV << 8

    ; clear the flag block
    mov di, 0x7400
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

    ; stub GDT at 0x7E00 (APs use it after the SIPI)
    mov dword [GDT_STUB + 0x00], 0
    mov dword [GDT_STUB + 0x04], 0
    mov dword [GDT_STUB + 0x08], 0x0000FFFF
    mov dword [GDT_STUB + 0x0C], 0x00CF9A00
    mov dword [GDT_STUB + 0x10], 0x0000FFFF
    mov dword [GDT_STUB + 0x14], 0x00CF9200
    mov word  [GDTR_STUB], 23
    mov dword [GDTR_STUB + 2], GDT_STUB

    mov esi, msg_banner
    call puts

    ; ---------------- low-memory scan unit test ----------------
    call scan_low
    mov esi, msg_scan_none
    call puts
    call print_scan

    mov edi, SCANPAGE
    call plant_win_stub
    call scan_low
    mov esi, msg_scan_one
    call puts
    call print_scan

    mov edi, DECOYPAGE
    call plant_win_stub
    call scan_low
    mov esi, msg_scan_two
    call puts
    call print_scan

    mov dword [DECOYPAGE + 0x78], 0   ; break the decoy's self pointer
    call scan_low
    mov esi, msg_scan_clear
    call puts
    call print_scan

    ; ---------------- VMCB1: AP1 parked, INIT+HLT intercepted -------------
    call build_ap_vmcb1
    call build_ap_vmcb2

    ; ---------------- VMCB0: the BSP as a paged 32-bit guest --------------
    mov edi, VMCB0
    xor eax, eax
    mov ecx, 0x400
    rep stosd

    mov dword [VMCB0 + 0x008], 0            ; no exception intercepts
    mov dword [VMCB0 + 0x00C], 0x01000000   ; HLT only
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
    mov dword [VMCB0 + 0x488], 0x3400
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
    mov dword [VMCB0 + 0x560], 0x00000400   ; DR7: bit 10 only
    mov dword [VMCB0 + 0x564], 0
    mov dword [VMCB0 + 0x568], 0xFFFF0FF0
    mov dword [VMCB0 + 0x56C], 0
    mov dword [VMCB0 + 0x570], 0x2
    mov dword [VMCB0 + 0x574], 0
    mov dword [VMCB0 + 0x578], OSGUEST
    mov dword [VMCB0 + 0x57C], 0
    mov dword [VMCB0 + 0x5D8], 0x9F000
    mov dword [VMCB0 + 0x5DC], 0

    ; page tables: 0-4 MiB identity (PSE), 0-4 GiB identity for the LAPIC via
    ; the 0xFEC00000-0xFEFFFFFF 4 MiB page.
    mov edi, PGDIR
    xor eax, eax
    mov ecx, 0x1000 / 4
    rep stosd
    mov dword [PGDIR + 0x000 * 4], 0x00000083   ; 0-4 MiB identity, PS=1
    mov dword [PGDIR + 0x3FB * 4], 0xFEC00083   ; 0xFEC00000-0xFEFFFFFF


    ; host/guest IDT at 0x3000: every vector to exc_handler in the flat
    ; 32-bit code segment, so a guest fault prints instead of triple-faulting.
    mov edi, 0x3400
    xor eax, eax
    mov ecx, 0x200
    rep stosd
    mov ecx, 256
    mov ebx, 0x3400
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
    ; real-mode #SX gate: IVT[30] -> 0x0760:0x0000 (physical 0x7600)
    mov word [0x78], 0x0000
    mov word [0x7A], 0x0760

    ; ---------------- start CPU1 and CPU2 into their parked guests --------
    ; AP1: INIT, deassert, SIPI 0x07
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 200000
.wait_a1:
    dec ecx
    jnz .wait_a1
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 200000
.wait_a1b:
    dec ecx
    jnz .wait_a1b
    mov dword [APIC + ICR_LO], 0x00000607

    ; wait until AP1 is spinning inside its VMCB before touching the ICR
    ; again (an ICR write while the previous IPI is in flight can be lost)
    mov ecx, 20000000
.wait_r1:
    cmp dword [F_READY1], 1
    je .ap1_up
    dec ecx
    jnz .wait_r1
    mov esi, msg_noap
    call puts
    jmp fail
.ap1_up:
    ; AP2: INIT, deassert, SIPI 0x0B -> 0xB000
    mov dword [APIC + ICR_HI], 0x02000000
    mov dword [APIC + ICR_LO], 0x0000C500
    mov ecx, 200000
.wait_a2:
    dec ecx
    jnz .wait_a2
    mov dword [APIC + ICR_LO], 0x00008500
    mov ecx, 200000
.wait_a2b:
    dec ecx
    jnz .wait_a2b
    mov dword [APIC + ICR_LO], 0x0000060B

    ; wait until AP2 is spinning inside its VMCB
    mov ecx, 20000000
.wait_ready:
    cmp dword [F_READY2], 1
    je .ready
    dec ecx
    jnz .wait_ready
    mov esi, msg_noap
    call puts
    jmp fail
.ready:
    mov esi, msg_aps_ready
    call puts

    ; ---------------- enter the OS guest on the BSP ----------------------
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, HSAVE0
    xor edx, edx
    wrmsr

    mov esi, msg_enter
    call puts
    mov eax, VMCB0
    vmrun
    jmp host0

; ---------------------------------------------------------------------------
; BSP host: every exit of the OS guest lands here.
; ---------------------------------------------------------------------------
host0:
    mov eax, [VMCB0 + 0x070]
    mov esi, msg_exit
    call puts
    call puthex32
    mov eax, [VMCB0 + 0x070]
    mov eax, [VMCB0 + 0x070]
    cmp eax, 0x078
    jne fail

    mov eax, [F_HLT_STATE]
    cmp eax, 0
    je .hlt1
    cmp eax, 1
    je .hlt2
    jmp .hlt3

.hlt1:
    ; only a HLT that follows an AP's INIT is a candidate: the ICR still
    ; holds the OS's STARTUP
    cmp dword [F_INIT1], 1
    jne fail
    mov dword [F_SEQ1], 0x078
    mov dword [F_HLT_STATE], 1
    mov eax, [APIC + ICR_LO]
    mov [F_ICR1], eax
    inc dword [F_ICR_READS]
    mov esi, msg_cap
    call puts
    call puthex32
    ; must be a STARTUP (delivery mode 6) with our vector
    mov edx, eax
    shr edx, 8
    and edx, 7
    cmp edx, 6
    jne fail
    and eax, 0xFF
    cmp eax, VV
    jne fail
    mov [F_CACHE], eax
    mov dword [F_CACHEV], 1
    inc dword [F_CAPTURES]
    mov [F_VV1], eax
    call crlf
    inc dword [VMCB0 + 0x578]      ; RIP is at the HLT; step past it
    mov eax, VMCB0
    vmrun
    jmp host0

.hlt2:
    ; the OS finished AP2's INIT+STARTUP and HLTed.  Use the cache; do NOT
    ; read the ICR (no second capture).
    mov dword [F_SEQ4], 0x078
    mov dword [F_HLT_STATE], 2
    cmp dword [F_CACHEV], 1
    jne fail
    mov eax, [F_CACHE]
    mov [F_VV2], eax
    mov esi, msg_cache
    call puts
    call puthex32
    call crlf
    inc dword [VMCB0 + 0x578]      ; RIP is at the HLT; step past it
    mov eax, VMCB0
    vmrun
    jmp host0

.hlt3:
    ; the guest wrote its final marker and HLTed again
    mov dword [F_SEQ6], 0x078
    call results
    mov esi, msg_end
    call puts
    jmp quit

fail:
    mov esi, msg_fail
    call puts
    mov esi, msg_diag2
    call puts
    mov eax, [F_INIT1]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_EX1_1]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [0xA000]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [0xA004]
    call puthex32
    call crlf
    jmp quit

; ---------------------------------------------------------------------------
; results / verdict
; ---------------------------------------------------------------------------
results:
    mov esi, msg_seq
    call puts
    mov eax, [F_SEQ0]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ1]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ2]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ3]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ4]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ5]
    call puthex32
    mov al, ','
    call putc
    mov eax, [F_SEQ6]
    call puthex32
    call crlf

    mov esi, msg_icr1
    call puts
    mov eax, [F_ICR1]
    call puthex32
    mov esi, msg_reads
    call puts
    mov eax, [F_ICR_READS]
    call puthex32
    mov esi, msg_caps
    call puts
    mov eax, [F_CAPTURES]
    call puthex32
    call crlf

    mov esi, msg_vv1
    call puts
    mov eax, [F_VV1]
    call puthex32
    mov esi, msg_vv2
    call puts
    mov eax, [F_VV2]
    call puthex32
    mov esi, msg_ex1
    call puts
    mov eax, [F_EX1_1]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_EX2_1]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_EX1_2]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_EX2_2]
    call puthex32
    call crlf

    mov esi, msg_mark
    call puts
    mov eax, [F_MARKER]
    call puthex32
    mov esi, msg_appmark
    call puts
    movzx eax, byte [APMARK]
    call puthex32
    mov esi, msg_done
    call puts
    mov eax, [F_DONE1]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_DONE2]
    call puthex32
    call crlf

    ; verdict
    cmp dword [F_MARKER], 0x5A5A5A5A
    jne .bad
    cmp byte [APMARK], 0xA5
    jne .bad
    cmp dword [F_DONE1], 1
    jne .bad
    cmp dword [F_DONE2], 1
    jne .bad
    cmp dword [F_ICR_READS], 1
    jne .bad
    cmp dword [F_CAPTURES], 1
    jne .bad
    cmp dword [F_VV1], VV
    jne .bad
    cmp dword [F_VV2], VV
    jne .bad
    cmp dword [F_EX1_1], 0x063
    jne .bad
    cmp dword [F_EX2_1], 0x078
    jne .bad
    cmp dword [F_EX1_2], 0x063
    jne .bad
    cmp dword [F_EX2_2], 0x078
    jne .bad
    mov esi, msg_pass
    call puts
    ret
.bad:
    mov esi, msg_failrun
    call puts
    ret

; ---------------------------------------------------------------------------
; low-memory scan: exactly one Windows-shaped HAL low stub below 0xA0000
; ---------------------------------------------------------------------------
scan_low:
    xor ebx, ebx                 ; count
    xor ebp, ebp                 ; first match
    xor edi, edi
.loop:
    cmp edi, 0xA0000
    jae .done
    cmp dword [edi], 0x00064DE9  ; E9 4D 06 00
    jne .next
    cmp byte [edi + 4], 0
    jne .next
    mov eax, edi
    add eax, 0x67C
    cmp [edi + 0x60], eax
    jne .next
    mov eax, edi
    add eax, 0x6DA
    cmp [edi + 0x66], eax
    jne .next
    cmp [edi + 0x78], edi
    jne .next
    cmp dword [edi + 0x7C], 0
    jne .next
    cmp word [edi + 0x64], 0x0030
    jne .next
    cmp word [edi + 0x6A], 0x0010
    jne .next
    cmp dword [edi + 0x74], 0xFFFF8000
    jb .next
    inc ebx
    test ebp, ebp
    jnz .next
    mov ebp, edi
.next:
    add edi, 0x1000
    jmp .loop
.done:
    mov [F_SCAN_CNT], ebx
    mov [F_SCAN_PA], ebp
    ret

plant_win_stub:
    push edi
    xor eax, eax
    mov ecx, 0x400
    rep stosd
    pop edi
    mov byte [edi], 0xE9
    mov dword [edi + 1], 0x0000064D
    mov word [edi + 0x64], 0x0030
    mov word [edi + 0x6A], 0x0010
    mov eax, edi
    add eax, 0x67C
    mov [edi + 0x60], eax
    mov eax, edi
    add eax, 0x6DA
    mov [edi + 0x66], eax
    mov [edi + 0x78], edi
    mov dword [edi + 0x7C], 0
    mov dword [edi + 0x70], 0
    mov dword [edi + 0x74], 0xFFFFF800
    ret

print_scan:
    mov eax, [F_SCAN_CNT]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [F_SCAN_PA]
    call puthex32
    call crlf
    ret

; ---------------------------------------------------------------------------
; VMCB1 / VMCB2: parked APs, real mode, INIT + HLT intercepted
; ---------------------------------------------------------------------------
%macro BUILD_AP_VMCB 4
    ; %1 VMCB, %2 CS.base, %3 CS sel, %4 HSAVE, %5 DONE, %6 EX1, %7 EX2,
    ; %8 INIT flag, %9 VV flag is not here (stub waits on it)
    mov edi, %1
    xor eax, eax
    mov ecx, 0x400
    rep stosd
    mov dword [%1 + 0x008], 0
    mov dword [%1 + 0x00C], 0x01000008
    mov dword [%1 + 0x010], 1
    mov dword [%1 + 0x014], 0
    mov dword [%1 + 0x040], 0
    mov dword [%1 + 0x044], 0
    mov dword [%1 + 0x048], 0
    mov dword [%1 + 0x04C], 0
    mov dword [%1 + 0x058], 1
    mov dword [%1 + 0x070], 0xFFFFFFFF
    mov dword [%1 + 0x074], 0xFFFFFFFF

    mov word [%1 + 0x400], 0
    mov word [%1 + 0x402], 0x0092
    mov dword [%1 + 0x404], 0xFFFF
    mov dword [%1 + 0x408], 0
    mov dword [%1 + 0x40C], 0
    mov word [%1 + 0x420], 0
    mov word [%1 + 0x422], 0x0092
    mov dword [%1 + 0x424], 0xFFFF
    mov dword [%1 + 0x428], 0
    mov dword [%1 + 0x42C], 0
    mov word [%1 + 0x430], 0
    mov word [%1 + 0x432], 0x0092
    mov dword [%1 + 0x434], 0xFFFF
    mov dword [%1 + 0x438], 0
    mov dword [%1 + 0x43C], 0
    mov word [%1 + 0x440], 0
    mov word [%1 + 0x442], 0x0092
    mov dword [%1 + 0x444], 0xFFFF
    mov dword [%1 + 0x448], 0
    mov dword [%1 + 0x44C], 0
    mov word [%1 + 0x450], 0
    mov word [%1 + 0x452], 0x0092
    mov dword [%1 + 0x454], 0xFFFF
    mov dword [%1 + 0x458], 0
    mov dword [%1 + 0x45C], 0

    mov word [%1 + 0x410], %3
    mov word [%1 + 0x412], 0x009A
    mov dword [%1 + 0x414], 0xFFFF
    mov dword [%1 + 0x418], %2
    mov dword [%1 + 0x41C], 0

    mov dword [%1 + 0x460], 0
    mov word  [%1 + 0x464], 0xFFFF
    mov dword [%1 + 0x468], 0
    mov dword [%1 + 0x470], 0
    mov word  [%1 + 0x474], 0
    mov dword [%1 + 0x478], 0
    mov dword [%1 + 0x480], 0
    mov word  [%1 + 0x484], 0x3FF
    mov dword [%1 + 0x488], 0
    mov dword [%1 + 0x48C], 0

    mov word [%1 + 0x490], 0
    mov word [%1 + 0x492], 0x008B
    mov dword [%1 + 0x494], 0x67
    mov dword [%1 + 0x498], 0
    mov dword [%1 + 0x49C], 0

    mov byte  [%1 + 0x4CB], 0
    mov dword [%1 + 0x4D0], 0x1000
    mov dword [%1 + 0x4D4], 0
    mov dword [%1 + 0x548], 0
    mov dword [%1 + 0x54C], 0
    mov dword [%1 + 0x550], 0
    mov dword [%1 + 0x554], 0
    mov dword [%1 + 0x558], 0x10
    mov dword [%1 + 0x55C], 0
    mov dword [%1 + 0x570], 0x2
    mov dword [%1 + 0x574], 0
    mov dword [%1 + 0x578], 0
    mov dword [%1 + 0x57C], 0
    mov dword [%1 + 0x5D8], 0x6800
    mov dword [%1 + 0x5DC], 0
%endmacro

build_ap_vmcb1:
    BUILD_AP_VMCB VMCB1, AP1_SPIN, 0x8D00, HSAVE1
    ret

build_ap_vmcb2:
    BUILD_AP_VMCB VMCB2, AP2_SPIN, 0x8E00, HSAVE2
    ret


; ---------------------------------------------------------------------------
; guest exception handler (32-bit flat, prints and stops the rig)
; ---------------------------------------------------------------------------
exc_handler:
    push ebp
    mov ebp, esp
    mov esi, msg_exc
    call puts
    mov eax, [ebp + 4]
    call puthex32
    mov al, '/'
    call putc
    mov eax, [ebp + 8]
    call puthex32
    mov al, '/'
    call putc
    mov eax, cr2
    call puthex32
    call crlf
    cli
    hlt

; ---------------------------------------------------------------------------
; output helpers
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

quit:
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
    cli
    hlt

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

msg_banner:   db 'AP-TRAMPOLINE-CACHE start', 13, 10, 0
msg_scan_none: db 'scan0=', 0
msg_scan_one:  db 'scan1=', 0
msg_scan_two:  db 'scan2=', 0
msg_scan_clear: db 'scan1b=', 0
msg_aps_ready: db 'APs parked in their VMCBs', 13, 10, 0
msg_noap:      db 'APs did not reach their guests', 13, 10, 0
msg_enter:     db 'entering the OS guest', 13, 10, 0
msg_exit:      db '  exit=0x', 0
msg_h0:        db ' h0 rip/guest/tramp=0x', 0
msg_cap:       db '  capture icr=0x', 0
msg_cache:     db '  cache hit vv=0x', 0
msg_seq:       db '  seq=0x', 0
msg_icr1:      db '  icr1=0x', 0
msg_reads:     db '  icr_reads=0x', 0
msg_caps:      db '  captures=0x', 0
msg_vv1:       db '  vv1=0x', 0
msg_vv2:       db '  vv2=0x', 0
msg_ex1:       db '  ap_exits=0x', 0
msg_mark:      db '  marker=0x', 0
msg_appmark:   db '  appmark=0x', 0
msg_done:      db '  done=0x', 0
msg_pass:      db 'PASS - one ICR capture, AP1 and AP2 at VV<<12, AP2 from cache', 13, 10, 0
msg_fail:      db 'FAIL - unexpected exit', 13, 10, 0
msg_diag2:     db '  init1/ex1/guest=0x', 0
msg_failrun:   db 'FAIL - verdict', 13, 10, 0
msg_end:       db 'AP-TRAMPOLINE-CACHE end', 13, 10, 0
msg_exc:       db 'EXC err/eip/cr2=0x', 0

; ---------------------------------------------------------------------------
; blobs copied to low memory
; ---------------------------------------------------------------------------
BITS 32
os_guest:
    ; AP1: INIT, wait for the parked AP's #VMEXIT(INIT), STARTUP, HLT
    mov dword [APIC + ICR_HI], 0x01000000
    mov dword [APIC + ICR_LO], 0x0000C500
.w1:
    cmp dword [F_INIT1], 1
    jne .w1
    mov dword [APIC + ICR_LO], 0x00000600 | VV
    hlt
    ; resumed after the BSP host's capture
.d1:
    cmp dword [F_DONE1], 1
    jne .d1
    ; AP2: INIT, wait, STARTUP, HLT
    mov dword [APIC + ICR_HI], 0x02000000
    mov dword [APIC + ICR_LO], 0x0000C500
.w2:
    cmp dword [F_INIT2], 1
    jne .w2
    mov dword [APIC + ICR_LO], 0x00000600 | VV
    hlt
    ; resumed after the cache hit
.d2:
    cmp dword [F_DONE2], 1
    jne .d2
    mov dword [F_MARKER], 0x5A5A5A5A
    hlt
    jmp $
os_guest_end:

BITS 16
tramp_code:
    mov ax, TRAMP >> 4
    mov ds, ax
    mov byte [APMARK - TRAMP], 0xA5
    mov ax, 0xBEEF
    hlt
tramp_code_end:

sx_handler:
    xor ax, ax
    mov ds, ax
    mov al, 'X'
    mov dx, 0xE9
    out dx, al
    mov ax, [SX_SEG]
    push ax
    xor ax, ax
    push ax
    retf
sx_handler_end:

ap1_spin:
    mov word [F_READY1], 1
    jmp $
ap1_spin_end:

ap2_spin:
    mov word [F_READY2], 1
    jmp $
ap2_spin_end:

; ---------------------------------------------------------------------------
; AP stubs, copied to 0x7000 and 0xB000 and entered by SIPI 0x07 / 0x0B
; ---------------------------------------------------------------------------
%macro APSTUB 10
    ; %1 base, %2 VMCB, %3 HSAVE, %4 INIT flag, %5 EX1, %6 EX2, %7 DONE,
    ; %8 VV flag, %9 INIT seq slot, %10 HLT seq slot
BITS 16
%%start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7A00
    lgdt [GDTR_STUB]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:(%%pm32 - %%start + %1)
BITS 32
%%pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7A00
    mov ecx, 0xC0000080
    rdmsr
    mov ebx, eax
    or eax, 0x1000
    wrmsr
    mov ecx, 0xC0010117
    mov eax, %3
    xor edx, edx
    wrmsr
    mov eax, %2
    vmrun

%%host_init:
    mov eax, [%2 + 0x070]
    mov [%5], eax
    mov dword [%9], 0x063
    mov dword [%4], 1

%%wait_vv:
    cmp dword [%8], 0
    je %%wait_vv

    ; R_INIT: the pending INIT becomes #SX instead of a reset
    mov ecx, 0xC0010114
    rdmsr
    or eax, 2
    wrmsr
    and byte [%2 + 0x00C], 0xF7

    mov eax, [%8]
    shl eax, 12
    mov [%2 + 0x418], eax
    mov dword [%2 + 0x41C], 0
    mov eax, [%8]
    shl eax, 8
    mov [%2 + 0x410], ax
    mov [SX_SEG], ax
    mov dword [%2 + 0x578], 0
    mov dword [%2 + 0x57C], 0
    mov eax, %2
    vmrun

%%host_after:
    mov eax, [%2 + 0x070]
    mov [%6], eax
    mov dword [%10], 0x078
    mov dword [%7], 1
    cli
    hlt
%endmacro

stub1_start:
    APSTUB STUB1, VMCB1, HSAVE1, F_INIT1, F_EX1_1, F_EX2_1, F_DONE1, F_VV1, F_SEQ0, F_SEQ2
stub1_end:

stub2_start:
    APSTUB STUB2, VMCB2, HSAVE2, F_INIT2, F_EX1_2, F_EX2_2, F_DONE2, F_VV2, F_SEQ3, F_SEQ5
stub2_end:

