; ===========================================================================
; CiS3Resume32.nasm - the CI launcher's S3 "OS resume path", 32-bit form.
;
; The ACPI FACS offers two waking-vector forms: FIRMWARE_WAKING_VECTOR is a
; real-mode entry, X_FIRMWARE_WAKING_VECTOR is a linear address the firmware
; enters in 32-bit protected mode with paging disabled.  OVMF's S3 resume
; (UefiCpuPkg S3Resume2Pei, S3ResumeBootOs) takes the 32-bit form when
; X_FIRMWARE_WAKING_VECTOR is non-zero: it calls AsmDisablePaging64(0x10,
; FIRMWARE_WAKING_VECTOR, ...), i.e. CS=0x10 and EIP = that 32-bit vector.
;
; The PI-boot-script rig needs THIS form: OVMF chooses the transfer mode from
; the FACS fields, and a 16-bit blob entered at CS=0x10 with paging off is not
; the mode the firmware promised.  So this is the same proof object as
; CiS3Resume.nasm (entered at the launcher's own stashed vector, under the
; hypervisor) expressed in the mode OVMF enters.
;
; Markers, on COM1:
;   'R'                    entered at the vector the launcher published
;   'V'<vendor 3x hex>     CPUID.40000000H - the hypervisor's own leaf, so the
;                          guest is inside VMX non-root again
;   'M'<magic 8x hex>      a store through DS proves the flat data segment works
;
; Position independent: copied to a reserved page below 1 MiB.  The stack is
; derived from the current EIP, so it cannot collide with the firmware's.
;
; Regenerate: python gen_ci_s3_blob.py  (assembles this and CiS3Resume.nasm)
; ===========================================================================

BITS 32

start:
    cli
    cld
    mov     ax, 0x18                ; flat data selector (OVMF's 64-bit GDT)
    mov     ds, ax
    mov     es, ax
    mov     ss, ax

    ; ESP := our own page + 0x0F00, derived from EIP (no absolute address).
    call    .here
.here:
    pop     eax
    and     eax, 0xFFFFF000
    add     eax, 0x0F00
    mov     esp, eax

    mov     al, 'R'
    call    putc

    mov     eax, 0x40000000         ; the hypervisor vendor leaf
    cpuid
    mov     al, 'V'
    call    putc
    mov     eax, ebx
    call    puthex
    mov     eax, ecx
    call    puthex
    mov     eax, edx
    call    puthex

    mov     edi, 0x01F0             ; page + 0x1F0
    mov     eax, 0x334E4753         ; 'S','3','G','N'
    mov     [edi], eax
    mov     al, 'M'
    call    putc
    mov     eax, [edi]
    call    puthex

    mov     al, 0x0D
    call    putc
    mov     al, 0x0A
    call    putc

.halt:
    hlt
    jmp     .halt

; ---------------------------------------------------------------------------
; putc: AL -> COM1, polling LSR.THRE.  Bounded so a missing UART cannot hang.
; ---------------------------------------------------------------------------
putc:
    push    eax
    push    ecx
    push    edx
    mov     ah, al
    mov     dx, 0x3FD
    mov     ecx, 0xFFFF
.wait:
    in      al, dx
    test    al, 0x20
    jnz     .ready
    loop    .wait
.ready:
    mov     dx, 0x3F8
    mov     al, ah
    out     dx, al
    pop     edx
    pop     ecx
    pop     eax
    ret

; ---------------------------------------------------------------------------
; puthex: EAX -> 8 hex digits on COM1.
; ---------------------------------------------------------------------------
puthex:
    push    eax
    push    ecx
    push    edx
    mov     edx, eax
    mov     ecx, 8
.digit:
    rol     edx, 4
    mov     eax, edx
    and     eax, 0x0F
    cmp     al, 10
    jb      .num
    add     al, 'A' - 10
    jmp     .emit
.num:
    add     al, '0'
.emit:
    call    putc
    dec     ecx
    jnz     .digit
    pop     edx
    pop     ecx
    pop     eax
    ret

times 0x1F0 - ($ - $$) db 0        ; the magic slot the blob writes
