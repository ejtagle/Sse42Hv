; ---------------------------------------------------------------------------
; SvmApPark.nasm - the low-memory AP park/start stub.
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
; THE 64-BIT HANDOFF (the OS-facing AP)
; =====================================
; After #VMEXIT(INIT) this stub publishes the exit facts and then hands the CPU
; to the VMM's own 64-bit host loop in the driver image (SvmApGuestRun): it
; installs the identity CR3, enables PAE + LME + paging, loads the 64-bit GDT
; and far-jumps to the offset the parameter table names.  That is the one
; structural difference from VT-x: a VMCS names HOST_RIP/HOST_RSP, so on VT-x
; the VMM's exit trampoline is re-entered by the CPU itself; SVM restores
; whatever context executed VMRUN, so the AP must *construct* the VMM host
; context before the guest loop starts.
;
; Once in the 64-bit loop the AP is a normal vCPU: the parameter table's
; start state is built by C, the guest runs at the OS's SIPI vector in 16-bit
; real mode, every intercept is dispatched by the same SvmExitDispatch() the
; BSP uses, and a later INIT re-parks the AP (the C loop rebuilds the park
; VMCB).  This page is then only a stack frame and a trampoline: the state
; machine lives in C, where the BSP's does.
;
; LAYOUT (one 4 KiB page; every offset is pinned by the generated header)
;   0x000  real-mode entry
;   0x100  32-bit protected-mode entry
;   0x300  64-bit entry (the mode switch's landing pad)
;   0x400  GDT: null, 32-bit code, 32-bit data, 64-bit code, 64-bit data
;   0x428  GDTR pseudo-descriptor (6 bytes)
;   0x440  parameter table: 16 entries x 32 bytes (see SVM_AP_PARK_ENTRY)
;   0x640..0x800  the stub's stack (grows down from 0x800)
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
    lgdt [0x428]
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

    mov esi, 0x00000440
table_base_imm: equ $ - 4
    mov ecx, 16
table_count_imm: equ $ - 4
.scan:
    cmp edi, [esi]
    je .found
    add esi, 32
    loop .scan
    mov al, '?'
    jmp park_emit_halt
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
    jne park_bad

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
    ; Publish the report the sender CPU's VMM arms its VV resolution on, then
    ; hand this CPU to the VMM's 64-bit host loop.  There is no STGI after
    ; this point, on purpose: taking the pending INIT would reset the core.
    ; EAX is the VMCB physical address (host RAX restored by #VMEXIT).
    ; ESI still points at this AP's parameter entry: the parked guest only
    ; executed `vmmcall` and `hlt`, and VMRUN/#VMEXIT save/restore GPRs only
    ; through the host HSAVE page, so the stub's own registers survive.
    ; ------------------------------------------------------------------
    mov ebp, [esi + 12]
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
    ; THE 64-BIT HANDOFF.  From here this page is the VMM's host trampoline.
    ;   [esi+16] identity PML4 physical address (0..4 GiB, 2 MiB pages)
    ;   [esi+20] this CPU's host stack top (16-byte aligned, below 4 GiB)
    ;   [esi+24] the 64-bit entry point in the driver's relocated copy
    ;   [esi+28] this entry's own physical address (the C loop's argument)
    ; ------------------------------------------------------------------
    mov eax, [esi + 16]
    mov cr3, eax                    ; paging is still off: this only loads CR3
    mov eax, cr4
    ;
    ; PAE to enter long mode, plus OSFXSR|OSXMMEXCPT: the 64-bit host code this
    ; CPU is about to run (the driver's own AsmSvmRunLoop spill/restore) uses
    ; SSE moves, and a CR4 without OSFXSR turns the first `movdqu` into a fault
    ; in host mode - measured as [CPU1] "exception(): 3rd (13) exception with
    ; no resolution" at the XMM restore, which resets the whole machine.
    ;
    or eax, 0x00000620              ; CR4.PAE | OSFXSR | OSXMMEXCPT
    mov cr4, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x100                   ; EFER.LME
    wrmsr
    mov eax, cr0
    or eax, 0x80000001              ; CR0.PG | CR0.PE
    mov cr0, eax
    db 0xEA                         ; jmp far 0x18:<32-bit offset>
run_far_off:
    dd 0
    dw 0x18

park_bad:
    mov [ebp + 8], ecx
    mov al, 'E'

park_emit_halt:
    mov dx, 0x2F8                   ; COM2: a fixed one-byte marker per AP
    out dx, al

park_halt:
    cli
    hlt
    jmp park_halt

times 0x300 - ($ - $$) db 0x90

BITS 64
host64_entry:
    ;
    ; RSP still points at the stub's 32-bit stack.  Switch to the per-CPU host
    ; stack the parameter table names before any C frame is built, so the C
    ; loop's frames never live on a stack the guest could reuse.
    ; ESI holds the parameter entry's physical address (zero-extended).
    ;
    mov ecx, esi
    mov esp, [rcx + 20]             ; 32-bit load: zero-extends into RSP
    mov eax, [rcx + 24]             ; the C entry (< 4 GiB, zero-extended)
    mov ecx, [rcx + 28]             ; argument: this entry's physical address
    call rax                        ; SvmApGuestRun(EntryPa) - never returns
    cli
host_halt:
    hlt
    jmp host_halt

times 0x400 - ($ - $$) db 0x90

; ---------------------------------------------------------------------------
; GDT.  0x400..0x428: five descriptors; the 32-bit stage uses 0x08/0x10 and the
; long-mode stage uses 0x18/0x20.  The GDTR pseudo-descriptor at 0x428 is read
; by the real-mode `lgdt [0x428]` (DS = this page's segment), so the base is
; patched to this page.
; ---------------------------------------------------------------------------
gdt:
    dq 0
    dq 0x00CF9A000000FFFF           ; 0x08: flat 32-bit code
    dq 0x00CF92000000FFFF           ; 0x10: flat 32-bit data
    dq 0x00AF9A000000FFFF           ; 0x18: 64-bit code (L=1)
    dq 0x00CF92000000FFFF           ; 0x20: flat 64-bit data
gdtdesc:
    dw 39                           ; limit: 5 descriptors - 1
gdtdesc_base:
    dd 0

times 0x440 - ($ - $$) db 0

; ---------------------------------------------------------------------------
; One entry per AP.  The stub has no C compiler to generate this layout, so
; every offset is written out and the C side pins the same numbers with
; STATIC_ASSERTs (SVM_AP_PARK_ENTRY).
;   +0  ApicId        +4  VmcbPa        +8  HsavePa     +12 StatusPa
;   +16 IdentityCr3   +20 HostStackTop  +24 RunEntry32  +28 EntryPa
; ---------------------------------------------------------------------------
table:
    times 16 * 32 db 0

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
