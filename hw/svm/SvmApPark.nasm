; ---------------------------------------------------------------------------
; SvmApPark.nasm - the low-memory AP park/start stub (Phase A + ICR capture).
;
; This file is NOT assembled by the EDK II build.  It is the source of truth
; for hw/svm/SvmApParkBlob.h, which carries the assembled bytes plus the byte
; offsets of every field the C side patches at run time:
;
;   hw/svm/gen_ap_park_blob.py --nasm <nasm.exe> \
;       --source hw/svm/SvmApPark.nasm --out hw/svm/SvmApParkBlob.h
;
; Why a stub at all: an AP that a SIPI starts begins in real mode at
;   16 * vector : 0, which is below 1 MiB, while the driver is a 64-bit
;   image above it.  This stub is copied to one reserved page below 1 MiB; it
;   switches the AP to 32-bit protected mode (VMRUN requires protected mode),
;   programs EFER.SVME and VM_HSAVE_PA, VMRUNs the AP's per-CPU VMCB, and then
;   never returns to firmware.
;
; Two VMRUNs happen here and that is deliberate:
;   * the first has VMMCALL intercepted, and the guest's `vmmcall` is the
;     "this CPU really entered guest mode" signal.  #VMEXIT(VMMCALL) leaves
;     GIF=0, which is safe: an INIT that arrives in this window is held.
;   * the host then clears the VMMCALL intercept (bit 33) and sets the guest
;     RIP past the vmmcall; the second VMRUN runs the guest's `hlt` with the
;     HLT intercept CLEAR, so the AP parks halted inside its VMCB.  The INIT
;     intercept stays armed.  From here a physical INIT - the OS's, not a
;     synthetic one - is #VMEXIT(INIT) and this stub runs again.
;
; PHASE B (the ICR capture): after #VMEXIT(INIT) the stub publishes InitSeen,
;   disposes of nothing yet (the INIT stays pending with GIF=0) and waits,
;   bounded, for the sender CPU's VMM to publish the SIPI vector VV it read
;   from the sender's ICR.  When VV arrives it:
;     * sets VM_CR.R_INIT (bit 1) so the pending INIT becomes a guest #SX
;       (vector 30) instead of a reset;
;     * clears the INIT intercept (bit 3) and arms HLT (bit 24) so the started
;       guest's halt comes back as #VMEXIT(HLT) evidence;
;     * writes the real-mode IVT gate IVT[30] in the status page as
;       VV:0000, so the #SX handler *is* the SIPI vector (CS=VV<<8, IP=0),
;       exactly where a real SIPI would have started the AP;
;     * points VMCB CS.Base/CS.Selector/RIP at VV<<12 / VV<<8 / 0, sets the
;       VMCB IDTR at the status page (limit 0x3FF) and VMRUNs.
;   The started guest executes whatever the OS wrote at VV<<12.  A timeout
;   publishes StartTimeout and halts in host mode, leaving the pending INIT
;   held: no VV, no start, and the AP stays parked (fail-closed).
;
; After the started guest's HLT the stub records exit code/RAX/RIP/CS.base and
; halts.  It contains no STGI and never returns, so the pending INIT is never
; taken accidentally: taking it would clear EFER and reset the core.
; ---------------------------------------------------------------------------

BITS 16
ORG 0

start:
    cli
    mov ax, 0x0000
tramp_seg_imm: equ $ - 2
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x0800
    lgdt [0x358]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    db 0x66, 0xEA                   ; jmp far 0x08:<32-bit offset>
pm_far_off:
    dd 0
    dw 0x08

times 0x100 - ($ - $$) db 0x90

BITS 32
pm_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov esp, 0x00000800
pm_esp_imm: equ $ - 4

    ; The APIC ID the SIPI targeted.  After INIT, CPUID.1H:EBX[31:24] still
    ; reports the initial xAPIC ID on every part this backend targets.
    mov eax, 1
    cpuid
    mov edi, ebx
    shr edi, 24

    mov esi, 0x00000360
table_base_imm: equ $ - 4
    mov ecx, 16
table_count_imm: equ $ - 4
.scan:
    cmp edi, [esi]
    je .found
    add esi, 16
    loop .scan
    mov al, '?'
    jmp .emit_halt
.found:
    mov ebx, [esi + 4]              ; VMCB physical address
    mov edx, [esi + 8]              ; HSAVE physical address
    mov ebp, [esi + 12]             ; SVM_AP_PARK_STATUS physical address
    mov [ebp + 24], edi             ; record the APIC ID

    ; EFER.SVME = 1
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x1000
    wrmsr

    ; VM_HSAVE_PA = HSAVE physical address (below 4 GiB).  RDMSR above
    ; clobbered EDX, so reload it from the table entry.
    mov edx, [esi + 8]
    mov eax, edx
    xor edx, edx
    mov ecx, 0xC0010117
    wrmsr

    ; First entry: the VMMCALL intercept is the in-guest handshake.
    mov eax, ebx
    vmrun

    ; #VMEXIT(VMMCALL 0x081): EAX is the host RAX VMRUN saved, i.e. VmcbPa.
    push eax
    mov al, 'H'
    mov dx, 0x2F8
    out dx, al
    pop eax
    mov dword [ebp + 0], 1          ; Entered
    mov dword [ebp + 20], 1         ; VmrunCount
    mov ecx, [eax + 0x70]           ; VMCB Control.ExitCode
    cmp ecx, 0x081
    jne .bad

    ; Clear Intercept[33] (VMMCALL).  Bit 33 is bit 1 of the upper dword at
    ; VMCB offset 0x010.  The INIT bit (bit 3 of the lower dword at 0x00C) is
    ; deliberately left set.
    and dword [eax + 0x10], 0xFFFFFFFD

    ; Resume the guest just past the 3-byte `vmmcall`, at its `hlt`.
    mov dword [eax + 0x578], 3      ; VMCB Save.Rip (low dword)
    mov dword [eax + 0x57C], 0      ; VMCB Save.Rip (high dword)

    mov dword [ebp + 4], 1          ; Parked (second VMRUN about to run)
    mov al, 'P'
    mov dx, 0x2F8
    out dx, al
    mov eax, ebx
    vmrun

    ; ------------------------------------------------------------------
    ; #VMEXIT(INIT 0x063).  GIF is now 0 and the INIT is still pending.
    ; Publish the report the sender CPU's VMM arms the capture on, then
    ; wait for VV.  There is no STGI after this point, on purpose.
    ; EAX is the VMCB physical address (host RAX restored by #VMEXIT); the
    ; status page is a fixed page of the same per-CPU block (VMCB + 0x8000),
    ; so EBP is recovered rather than trusted across the guest.
    ; ------------------------------------------------------------------
    mov ebp, eax
    add ebp, 0x8000
    mov ecx, [eax + 0x70]
    mov [ebp + 8], ecx              ; ExitCode
    mov dword [ebp + 12], 1         ; InitSeen
    mov ecx, 0xC0000080             ; EFER as restored from the HSAVE page
    rdmsr
    and eax, 0x1000
    mov [ebp + 16], eax             ; EferSvme
    mov al, 'I'
    mov dx, 0x2F8
    out dx, al

    ; ------------------------------------------------------------------
    ; THE NMI DOORBELL (Phase B follow-up).
    ;
    ; The sender's VMCB control area is latched at its VMRUN, so nothing this
    ; AP writes into it can arm the ICR capture: the sender needs an exit.
    ; The one signal this CPU can send that is neither maskable by the
    ; sender's RFLAGS.IF nor part of the timer stream is an NMI.  The flag is
    ; written (with a fence) BEFORE the ICR store, so the sender's host can
    ; tell this doorbell from a real NMI; it clears the flag when it handles
    ; the exit.  The ICR MMIO store is a plain write: it works from host mode
    ; with GIF=0 and RFLAGS.IF=0, because GIF gates taking events, not sending
    ; them.
    ; ------------------------------------------------------------------
    mov eax, [ebp + 0x6C]           ; DoorbellEnable (sender's host gate up)
    test eax, eax
    jz .no_doorbell
    ; The AP's own xAPIC must be able to send.  The firmware enabled it, but
    ; this path must not depend on firmware state surviving the INIT/park.
    mov dword [0xFEE000F0], 0x000001FF   ; SVR: enabled, spurious vector 0xFF
    mov dword [0xFEE00080], 0            ; TPR 0
    mov eax, [ebp + 0x54]           ; DoorbellSeq
    inc eax
    mov [ebp + 0x54], eax           ; the flag is set BEFORE the ring
    mfence
    mov edi, [ebp + 0x50]           ; BspApicId (8-bit xAPIC destination)
    shl edi, 24
    mov [0xFEE00310], edi           ; ICR hi
    mov dword [0xFEE00300], 0x00000400   ; ICR lo: delivery mode 100b = NMI
.no_doorbell:

    ;
    ; Wait for the sender's VMM to publish VV.  The loop is host-mode code
    ; (no VMCB active), bounded so a miss can never leave a half-started AP:
    ; the timeout path halts with the INIT still pending and VV unpublished.
    ;
    mov ecx, 0x20000000
.wait_vv:
    cmp dword [ebp + 0x30], 0       ; VvValid
    jne .start
    pause
    dec ecx
    jnz .wait_vv
    mov dword [ebp + 0x48], 1       ; StartTimeout
    mov al, 'T'
    jmp .emit_halt

.start:
    ;
    ; VV: bits 7:0 of the sender's ICR, masked to 19:0 / 31:24 and range
    ; checked by the C side.  VV=0 is refused there; VV is 1..255 here.
    ;
    mov eax, [ebp + 0x2C]           ; VV

    ; IVT[30] in the status page = VV:0000 (offset 16 bits, segment 16 bits).
    mov edx, eax
    shl edx, 8                      ; segment = VV << 8
    shl edx, 16
    mov [ebp + 0x78], edx

    ; VM_CR.R_INIT = 1: pending INIT -> guest #SX (vector 30), not a reset.
    push eax
    mov ecx, 0xC0010114
    rdmsr
    or eax, 2
    wrmsr
    pop eax

    ; INIT intercept off (bit 3), HLT intercept on (bit 24).
    and dword [ebx + 0x00C], 0xFFFFFFF7
    or  dword [ebx + 0x00C], 0x01000000

    ; CS.Base = VV << 12, CS.Selector = VV << 8, RIP = 0.
    mov edx, eax
    shl edx, 12
    mov [ebx + 0x418], edx          ; CS.Base low dword
    mov dword [ebx + 0x41C], 0      ; CS.Base high dword
    mov edx, eax
    shl edx, 8
    mov [ebx + 0x410], dx           ; CS.Selector
    mov dword [ebx + 0x578], 0      ; Save.Rip
    mov dword [ebx + 0x57C], 0

    ; Real-mode IDT: the status page, limit 0x3FF.  #SX reads IVT[30].
    mov [ebx + 0x488], ebp          ; IDTR.Base
    mov dword [ebx + 0x48C], 0
    mov word  [ebx + 0x484], 0x3FF ; IDTR.Limit

    mov dword [ebp + 0x34], 1       ; Starting
    mov al, 'S'
    mov dx, 0x2F8
    out dx, al
    mov eax, ebx
    vmrun

    ; ------------------------------------------------------------------
    ; Back from the started guest: record the #VMEXIT (the test guest's HLT;
    ; a real trampoline's intercepts reach the same record).  EAX is the VMCB
    ; physical address again; EBX/EBP may have been clobbered by the guest,
    ; so the status pointer is re-derived from the per-CPU block layout.
    ; ------------------------------------------------------------------
    mov ebp, eax
    add ebp, 0x8000
    mov ecx, [eax + 0x70]
    mov [ebp + 0x38], ecx           ; StartExitCode
    mov ecx, [eax + 0x5F8]          ; Save.Rax of the guest at the exit
    mov [ebp + 0x3C], ecx
    mov ecx, [eax + 0x578]          ; Save.Rip
    mov [ebp + 0x40], ecx
    mov ecx, [eax + 0x418]          ; CS.Base (VV << 12)
    mov [ebp + 0x44], ecx
    mov dword [ebp + 0x34], 2       ; Started (with a recorded exit)
    mov al, 'X'
    jmp .emit_halt

.bad:
    mov [ebp + 8], ecx
    mov al, 'E'

.emit_halt:
    mov dx, 0x2F8                   ; COM2: a fixed one-byte marker per AP
    out dx, al

.halt:
    cli
    hlt
    jmp .halt

times 0x340 - ($ - $$) db 0x90
gdt:
    dq 0
    dq 0x00CF9A000000FFFF           ; 0x08: flat 32-bit code
    dq 0x00CF92000000FFFF           ; 0x10: flat 32-bit data
gdtdesc:
    dw 23
gdtdesc_base:
    dd 0

times 0x360 - ($ - $$) db 0
table:
    times 16 * 16 db 0

; ---------------------------------------------------------------------------
; The SIPI canary: a second below-1-MiB page.  A SIPI sent to this vector must
; be dropped (the AP is not in architectural INIT state, it is halted inside a
; VMCB), so this counter must stay zero.  If it ever increments, the AP left
; the hypervisor and ran native code at a SIPI vector.
; ---------------------------------------------------------------------------
BITS 16
canary_start:
    cli
    mov ax, 0x0000
canary_seg_imm: equ $ - 2
    mov ds, ax
    inc word [0x0100]
    hlt
    jmp $
times 0x100 - ($ - canary_start) db 0
canary_counter:
    times 0x1000 - ($ - canary_start) db 0
