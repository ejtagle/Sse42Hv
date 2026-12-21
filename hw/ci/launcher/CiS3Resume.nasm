; ===========================================================================
; CiS3Resume.nasm - the CI launcher's S3 "OS resume path".
;
; This is NOT product code.  It is the real-mode blob the launcher publishes in
; the FACS as its OWN firmware waking vector before it requests S3.  A real OS
; does exactly this: Linux and Windows put a real-mode wakeup trampoline below
; 1 MiB, write its address into the FACS and then write SLP_TYP=S3.
;
; The driver's S3 hook reads that vector, stashes it and overwrites the FACS
; with its own stub.  After the package reset the stub rebuilds the hypervisor
; and VMRUNs the guest AT THIS BLOB - i.e. at the launcher's own stashed
; vector.  So the markers below prove, on one COM1 stream:
;   'R'                    the guest was entered at its own vector, post-reset
;   CPUID.40000000H vendor the guest is running under the hypervisor again
;                          (that leaf exists only when the VMM is active)
;   'M'<magic>             a value stored through DS:CS proves real-mode data
;                          addressing works on the page we published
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
;     at page+0x1F8 with `out dx, ax` and suspends again.  A VM86 OUT is
;     emulated by the hypervisor; if it returns, the sleep write was dropped,
;     so the blob prints '!' + CRLF and halts.
;   * counter >= limit (the 3rd wake): prints the literal 'S3-CYCLES-DONE' +
;     CRLF and halts.
;
; COM1 therefore carries the R/V/M line three times, then the final marker:
;   RV346573534476483200006578M334E4753\r\n   (wake 1, re-requests S3)
;   RV346573534476483200006578M334E4753\r\n   (wake 2, re-requests S3)
;   RV346573534476483200006578M334E4753\r\n   (wake 3)
;   S3-CYCLES-DONE\r\n
;
; Position independent: assembled at org 0, copied to a reserved page below
; 1 MiB, and every data reference is CS-relative (DS = CS, SI = offset).
;
; Regenerate:  nasm -f bin -o CiS3Resume.bin CiS3Resume.nasm  (NASM 3.02)
;              python gen_ci_s3_blob.py   (writes CiS3Blob.h)
; ===========================================================================

BITS 16
ORG 0

start:
    cli
    cld
    mov     ax, cs
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     sp, 0x0600

    mov     al, 'R'                 ; entered at the stashed vector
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

    mov     di, 0x01F0              ; DS:DI = page + 0x1F0 (CS-relative)
    mov     eax, 0x334E4753         ; 'S','3','G','N'
    mov     [di], eax
    mov     al, 'M'
    call    putc
    mov     eax, [di]
    call    puthex

    mov     al, 0x0D
    call    putc
    mov     al, 0x0A
    call    putc

    ; ---- cycle accounting: page-relative because DS = CS = page base -------
    mov     ax, [0x1F4]             ; wake counter (launcher writes 0)
    inc     ax
    mov     [0x1F4], ax
    cmp     ax, [0x1FC]             ; cycle limit (launcher writes 3)
    jae     .cycles_done            ; the 3rd wake: print the final marker

    ; Another S3: write SLP_TYP=S3|SLP_EN to the FADT's PM1a_CNT port.
    mov     dx, [0x1F8]             ; PM1a_CNT port (launcher writes it)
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
    mov     si, DoneMsg             ; DS:SI = page + DoneMsg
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
    push    ax
    push    cx
    push    dx
    mov     ah, al
    mov     dx, 0x3FD
    mov     cx, 0xFFFF
.wait:
    in      al, dx
    test    al, 0x20
    jnz     .ready
    dec     cx
    jnz     .wait
.ready:
    mov     dx, 0x3F8
    mov     al, ah
    out     dx, al
    pop     dx
    pop     cx
    pop     ax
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
