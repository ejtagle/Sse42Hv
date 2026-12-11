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

.halt:
    hlt
    jmp     .halt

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
