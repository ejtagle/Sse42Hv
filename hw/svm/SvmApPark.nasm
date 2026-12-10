; ---------------------------------------------------------------------------
; SvmApPark.nasm - the low-memory AP park stub (Phase A).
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
;     intercept stays armed.
;
; After #VMEXIT(INIT) this stub reads EFER (which the HSAVE reload restored
; with SVME=1), records it, and halts.  It contains no STGI and never returns,
; so the pending INIT is never taken: taking it would clear EFER and reset the
; core to the reset vector.  That is the single most dangerous detail of the
; AP park path.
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
    lgdt [0x318]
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

    mov esi, 0x00000320
table_base_imm: equ $ - 4
    mov ecx, 16
table_count_imm: equ $ - 4
.scan:
    cmp edi, [esi]
    je .found
    add esi, 16
    loop .scan
    mov al, '?'
    jmp .emit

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

    ; #VMEXIT(INIT 0x063).  GIF is now 0 and the INIT is still pending.
    ; There is no STGI after this point, on purpose.
    mov ecx, [eax + 0x70]
    mov [ebp + 8], ecx              ; ExitCode
    mov dword [ebp + 12], 1         ; InitSeen
    mov ecx, 0xC0000080             ; EFER as restored from the HSAVE page
    rdmsr
    and eax, 0x1000
    mov [ebp + 16], eax             ; EferSvme
    mov al, 'I'
    jmp .emit

.bad:
    mov [ebp + 8], ecx
    mov al, 'E'

.emit:
    mov dx, 0x2F8                   ; COM2: a fixed one-byte marker per AP
    out dx, al

.halt:
    cli
    hlt
    jmp .halt

times 0x300 - ($ - $$) db 0
gdt:
    dq 0
    dq 0x00CF9A000000FFFF           ; 0x08: flat 32-bit code
    dq 0x00CF92000000FFFF           ; 0x10: flat 32-bit data
gdtdesc:
    dw 23
gdtdesc_base:
    dd 0

times 0x320 - ($ - $$) db 0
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
