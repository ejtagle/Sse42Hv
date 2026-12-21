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
; THREE CYCLES.  The blob re-requests S3 from itself, so one arm run proves
; the guest can suspend and resume repeatedly.  The launcher puts a parameter
; block on the page after the blob (see CiLauncher.c, CiS3Test):
;
;   page+0x1F0  UINT32  magic slot the blob writes ('S3GN' = 0x334E4753)
;   page+0x1F4  UINT16  wake counter (launcher initialises it to 0)
;   page+0x1F8  UINT16  PM1a_CNT port (launcher writes the FADT's Pm1a)
;   page+0x1FC  UINT16  cycle limit   (launcher initialises it to 3)
;
; Every wake prints the per-wake markers above + CRLF, then increments the
; counter at page+0x1F4:
;   * counter < limit: writes SLP_TYP=S3|SLP_EN (0x2401) to the PM1a_CNT port
;     at page+0x1F8 with `out dx, ax` and suspends again.  The blob is a
;     normal VT-x guest here, so the OUT is an I/O exit the S3 handler traps;
;     if it returns, the sleep write was dropped, so the blob prints '!' +
;     CRLF and halts.
;   * counter >= limit (the 3rd wake): prints the literal 'S3-CYCLES-DONE' +
;     CRLF and halts.
;
; COM1 therefore carries the R/V/M line three times, then the final marker:
;   RV346573534476483200006578M334E4753\r\n   (wake 1, re-requests S3)
;   RV346573534476483200006578M334E4753\r\n   (wake 2, re-requests S3)
;   RV346573534476483200006578M334E4753\r\n   (wake 3)
;   S3-CYCLES-DONE\r\n
;
; Position independent: copied to a reserved page below 1 MiB.  The stack and
; the page-relative data addresses (the magic slot and the parameter block)
; are derived from the current EIP, because DS/ES/SS are flat (base 0) and an
; absolute low-memory address would NOT be the page the launcher published.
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

    ; EBX := our own page base, derived from EIP (no absolute address).
    ; Everything below that touches the page (magic slot, parameter block,
    ; final marker string) is addressed through EBX.
    call    .here
.here:
    pop     ebx
    and     ebx, 0xFFFFF000
    lea     esp, [ebx+0x0F00]       ; stack at page + 0x0F00

    mov     al, 'R'
    call    putc

    push    ebx                     ; CPUID clobbers EBX; keep the page base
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
    pop     ebx

    lea     edi, [ebx+0x1F0]        ; page + 0x1F0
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

    ; ---- cycle accounting (EBX = page base because DS/ES/SS are flat) ------
    mov     ax, [ebx+0x1F4]         ; wake counter (launcher writes 0)
    inc     ax
    mov     [ebx+0x1F4], ax
    cmp     ax, [ebx+0x1FC]         ; cycle limit (launcher writes 3)
    jae     .cycles_done            ; the 3rd wake: print the final marker

    ; Another S3: write SLP_TYP=S3|SLP_EN to the FADT's PM1a_CNT port.
    mov     dx, [ebx+0x1F8]         ; PM1a_CNT port (launcher writes it)
    mov     ax, 0x2401              ; SLP_TYP=1 (S3) | SLP_EN
    out     dx, ax
    ; A real S3 reset never returns here.  If the OUT returns, the sleep write
    ; was dropped: make that visible and stop so a missing suspend is diagnosed.
    mov     al, '!'
    call    putc
    mov     al, 0x0D
    call    putc
    mov     al, 0x0A
    call    putc
    jmp     .halt

.cycles_done:
    lea     esi, [ebx+DoneMsg]      ; flat DS: page + DoneMsg
.next_char:
    lodsb
    test    al, al
    jz      .done_crlf
    call    putc
    jmp     .next_char
.done_crlf:
    mov     al, 0x0D
    call    putc
    mov     al, 0x0A
    call    putc

.halt:
    hlt
    jmp     .halt

DoneMsg:
    db      'S3-CYCLES-DONE', 0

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
