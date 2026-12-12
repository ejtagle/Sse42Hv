// SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
// SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
/*
 * Native oracle for the V62 KAT residuals (address-size 67, per-opcode high
 * registers, RDRAND/RDSEED destination registers).
 *
 * Runs the *same* encodings the in-tree vectors carry on real Intel i7-4790
 * (Haswell) silicon and prints the architectural result.  Nothing here reads
 * the emulator.
 *
 * What this probe cannot run, and why:
 *   * MOVBE in a 16-bit code segment - Windows x64 has no way to enter a
 *     16-bit CS from user mode.  The operand-size rule is pinned by the SDM
 *     (Vol. 1 3.6, 66/67 prefix behaviour) and the encoding by an independent
 *     16-bit disassembler (nasm's ndisasm -b 16); the byte-swap itself is
 *     measured here in 64-bit mode.
 *   * RDSEED - Haswell (CPUID.07H:EBX[18]=0) does not implement it; the probe
 *     reports the CPUID bit and that the encoding raises #UD.  Its semantics
 *     are pinned by SDM Vol. 2B plus a second implementation (QEMU's
 *     target/i386/tcg/misc_helper.c helper_rdseed), see the V62 report.
 *
 * Build: clang -O1 -o kat_residual_probe kat_residual_probe.c
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <cpuid.h>

static uint8_t  g_buf[4096] __attribute__((aligned(64)));
static void    *g_low;                 /* address that fits in 32 bits */
static volatile DWORD g_code;

static void hex16(const char *name, const uint8_t *v)
{
    int i;
    printf("%-30s", name);
    for (i = 0; i < 16; i++) printf("%02X", v[i]);
    printf("\n");
}

/* ------------------------------------------------------------------ */
/* Fault capture: run raw bytes under SEH and report the exception.    */
/* ------------------------------------------------------------------ */
static void run_raw(const char *name, const unsigned char *code, size_t n)
{
    void *p = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE,
                           PAGE_EXECUTE_READWRITE);
    if (!p) { printf("%-30s VirtualAlloc failed\n", name); return; }
    memcpy(p, code, n);
    __asm__ __volatile__("mov %0, %%rbx" : : "r"(g_buf) : "rbx", "memory");
    __asm__ __volatile__("mov %0, %%r11" : : "r"(g_buf) : "r11", "memory");
    __asm__ __volatile__("mov %0, %%eax" : : "r"((uint32_t)(uintptr_t)g_low)
                         : "eax", "memory");
    g_code = 0;
    __try {
        ((void (*)(void))p)();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_code = GetExceptionCode();
    }
    printf("%-30s exception=%s (0x%08lX)\n", name,
           g_code == 0 ? "none" :
           g_code == 0xC000001D ? "#UD" :
           g_code == 0xC0000096 ? "#GP" :
           g_code == 0xC0000005 ? "#PF" : "other",
           (unsigned long)g_code);
    VirtualFree(p, 0, MEM_RELEASE);
}

/* ------------------------------------------------------------------ */
/* 67 address-size forms: [eax] with a 32-bit address.                 */
/* The macro emits the exact byte sequence and returns EAX.            */
/* ------------------------------------------------------------------ */
/* Destination CX/ECX/RCX, address EAX: no overlap, so both halves of the
 * encoding are observable independently. */
#define ADDR32_MOVBE_LOAD16(addr) ({ uint32_t v = 0xA5A5A5A5;          \
    __asm__ __volatile__("movl %1, %%eax\n\t"                            \
        ".byte 0x67,0x66,0x0f,0x38,0xf0,0x08\n\t"                        \
        "movl %%ecx, %0" : "=r"(v) : "r"((uint32_t)(addr)) : "eax","ecx","memory"); v; })
#define ADDR32_MOVBE_LOAD32(addr) ({ uint32_t v = 0;                     \
    __asm__ __volatile__("movl %1, %%eax\n\t"                            \
        ".byte 0x67,0x0f,0x38,0xf0,0x08\n\t"                             \
        "movl %%ecx, %0" : "=r"(v) : "r"((uint32_t)(addr)) : "eax","ecx","memory"); v; })
#define ADDR32_MOVBE_LOAD64(addr) ({ uint64_t v = 0;                     \
    __asm__ __volatile__("movl %1, %%eax\n\t"                            \
        ".byte 0x67,0x48,0x0f,0x38,0xf0,0x08\n\t"                        \
        "movq %%rcx, %0" : "=r"(v) : "r"((uint32_t)(addr)) : "eax","ecx","memory"); v; })
/* The source register must not overlap the address register: with a 32-bit
 * address in EAX, an AX source would be the low half of the address itself.
 * Use CX/ECX as the source and EAX as the address. */
#define ADDR32_MOVBE_STORE16(addr, val) ({                               \
    __asm__ __volatile__("movl %1, %%ecx\n\t"                            \
        "movl %0, %%eax\n\t"                                             \
        ".byte 0x67,0x66,0x0f,0x38,0xf1,0x08"                           \
        : : "r"((uint32_t)(addr)), "r"((uint32_t)(val)) : "eax","ecx","memory"); })
#define ADDR32_MOVBE_STORE64(addr, val) ({                               \
    __asm__ __volatile__("movq %1, %%rcx\n\t"                            \
        "movl %0, %%eax\n\t"                                             \
        ".byte 0x67,0x48,0x0f,0x38,0xf1,0x08"                           \
        : : "r"((uint32_t)(addr)), "r"((uint64_t)(val)) : "eax","ecx","memory"); })

static uint32_t addr32_crc32_b(uint32_t addr)
{
    uint32_t c = 0xFFFFFFFFu;
    __asm__ __volatile__("movl %1, %%eax\n\t"
        ".byte 0x67,0xf2,0x0f,0x38,0xf0,0x00\n\t"
        "movl %%eax, %0" : "=r"(c) : "r"(addr) : "eax","memory");
    return c;
}
static uint64_t addr32_crc32_q(uint32_t addr)
{
    uint64_t c = 0xFFFFFFFFull;
    __asm__ __volatile__("movl %1, %%eax\n\t"
        ".byte 0x67,0xf2,0x48,0x0f,0x38,0xf1,0x00\n\t"
        "movq %%rax, %0" : "=r"(c) : "r"(addr) : "eax","memory");
    return c;
}

/* ------------------------------------------------------------------ */
/* High-register forms.                                                */
/* ------------------------------------------------------------------ */
static uint32_t movbe_load32_r8(const void *p)
{
    uint32_t v;
    __asm__ __volatile__("mov %1, %%rbx\n\t"
        ".byte 0x44,0x0f,0x38,0xf0,0x03\n\t"          /* movbe r8d, [rbx] */
        "movl %%r8d, %0" : "=r"(v) : "r"(p) : "rbx","r8","memory");
    return v;
}
static void movbe_store32_r9(void *p, uint32_t v)
{
    __asm__ __volatile__("mov %0, %%rbx\n\t"
        "mov %1, %%r9d\n\t"
        ".byte 0x44,0x0f,0x38,0xf1,0x0b"             /* movbe [rbx], r9d */
        : : "r"(p), "r"(v) : "rbx","r9","memory");
}
static uint32_t movbe_load32_r11base(const void *p)
{
    uint32_t v;
    __asm__ __volatile__("mov %1, %%r11\n\t"
        ".byte 0x41,0x0f,0x38,0xf0,0x03\n\t"          /* movbe eax, [r11] */
        "movl %%eax, %0" : "=r"(v) : "r"(p) : "r11","eax","memory");
    return v;
}
static uint32_t crc32_r8(const void *p)
{
    uint32_t c;
    __asm__ __volatile__("mov %1, %%rbx\n\t"
        "movl %2, %%r8d\n\t"
        ".byte 0xf2,0x44,0x0f,0x38,0xf1,0x03\n\t"     /* crc32 r8d, [rbx] */
        "movl %%r8d, %0" : "=r"(c) : "r"(p), "r"(0xFFFFFFFFu) : "rbx","r8","memory");
    return c;
}
static uint32_t crc32_r11base(const void *p)
{
    uint32_t c;
    __asm__ __volatile__("mov %1, %%r11\n\t"
        "movl %2, %%eax\n\t"
        ".byte 0xf2,0x41,0x0f,0x38,0xf1,0x03\n\t"     /* crc32 eax, [r11] */
        "movl %%eax, %0" : "=r"(c) : "r"(p), "r"(0xFFFFFFFFu) : "r11","eax","memory");
    return c;
}

static void aesenc_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x38,0xdc,0xc1\n\t"     /* aesenc xmm8, xmm1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static void aesenc_rexb(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm1\n\t"
        "movdqu (%1), %%xmm9\n\t"
        ".byte 0x66,0x41,0x0f,0x38,0xdc,0xc9\n\t"     /* aesenc xmm1, xmm9 */
        "movdqu %%xmm1, (%0)"
        : : "r"(a), "r"(b) : "xmm1","xmm9","memory");
}
static void pclmul_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x3a,0x44,0xc1,0x00\n\t" /* pclmulqdq xmm8, xmm1, 0 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static void pcmpeqq_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x38,0x29,0xc1\n\t"     /* pcmpeqq xmm8, xmm1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static void pcmpeqq_rexb(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm1\n\t"
        "movdqu (%1), %%xmm9\n\t"
        ".byte 0x66,0x41,0x0f,0x38,0x29,0xc9\n\t"     /* pcmpeqq xmm1, xmm9 */
        "movdqu %%xmm1, (%0)"
        : : "r"(a), "r"(b) : "xmm1","xmm9","memory");
}
static void pcmpgtq_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x38,0x37,0xc1\n\t"     /* pcmpgtq xmm8, xmm1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static void pmulld_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x38,0x40,0xc1\n\t"     /* pmulld xmm8, xmm1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static void pblendw_rexr(uint8_t *a, const uint8_t *b)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "movdqu (%1), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x3a,0x0e,0xc1,0x55\n\t" /* pblendw xmm8, xmm1, 0x55 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(b) : "xmm8","xmm1","memory");
}
static uint64_t ptest_rexr_flags(uint8_t *a, const uint8_t *b)
{
    uint64_t f;
    __asm__ __volatile__("movdqu (%1), %%xmm8\n\t"
        "movdqu (%2), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x38,0x17,0xc1\n\t"     /* ptest xmm8, xmm1 */
        "pushfq\n\tpopq %0"
        : "=r"(f) : "r"(a), "r"(b) : "xmm8","xmm1","cc","memory");
    return f & 0x8D5;
}
static void pinsrd_rexr(uint8_t *a, uint32_t v)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "mov %1, %%eax\n\t"
        ".byte 0x66,0x44,0x0f,0x3a,0x22,0xc0,0x01\n\t" /* pinsrd xmm8, eax, 1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(v) : "xmm8","eax","memory");
}
static void pinsrq_rexr(uint8_t *a, uint64_t v)
{
    __asm__ __volatile__("movdqu (%0), %%xmm8\n\t"
        "mov %1, %%rax\n\t"
        ".byte 0x66,0x4c,0x0f,0x3a,0x22,0xc0,0x01\n\t" /* pinsrq xmm8, rax, 1 */
        "movdqu %%xmm8, (%0)"
        : : "r"(a), "r"(v) : "xmm8","rax","memory");
}
static uint32_t pextrd_rexr(const uint8_t *a)
{
    uint32_t v;
    __asm__ __volatile__("movdqu (%1), %%xmm8\n\t"
        ".byte 0x66,0x44,0x0f,0x3a,0x16,0xc0,0x02\n\t" /* pextrd eax, xmm8, 2 */
        "movl %%eax, %0" : "=r"(v) : "r"(a) : "xmm8","eax","memory");
    return v;
}
static uint64_t pextrq_rexr(const uint8_t *a)
{
    uint64_t v;
    __asm__ __volatile__("movdqu (%1), %%xmm8\n\t"
        ".byte 0x66,0x4c,0x0f,0x3a,0x16,0xc0,0x01\n\t" /* pextrq rax, xmm8, 1 */
        "movq %%rax, %0" : "=r"(v) : "r"(a) : "xmm8","rax","memory");
    return v;
}
static uint32_t pcmpistri_rexr(const uint8_t *a, const uint8_t *b)
{
    uint32_t idx;
    __asm__ __volatile__("movdqu (%1), %%xmm8\n\t"
        "movdqu (%2), %%xmm1\n\t"
        ".byte 0x66,0x44,0x0f,0x3a,0x63,0xc1,0x00\n\t" /* pcmpistri xmm8, xmm1, 0 */
        "movl %%ecx, %0" : "=r"(idx) : "r"(a), "r"(b) : "xmm8","xmm1","ecx","memory");
    return idx;
}
static void rdrand_r8d(uint32_t *v, uint32_t *cf)
{
    uint8_t ok = 0;
    __asm__ __volatile__(".byte 0x41,0x0f,0xc7,0xf0\n\t"   /* rdrand r8d */
        "movl %%r8d, %0\n\tsetc %b1" : "=r"(*v), "=qm"(ok) : : "r8","cc");
    *cf = ok;
}
static uint32_t rdseed_r8d_cf(void)
{
    uint8_t ok = 0;
    __asm__ __volatile__(".byte 0x41,0x0f,0xc7,0xf8\n\t"   /* rdseed r8d */
        "setc %b0" : "=qm"(ok) : : "r8","cc");
    return ok;
}

int main(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0, a7 = 0, b7 = 0, c7 = 0, d7 = 0;
    int i;

    __cpuid(1, a, b, c, d);
    __cpuid_count(7, 0, a7, b7, c7, d7);
    printf("# host CPUID.1:ECX=0x%08x CPUID.7.0:EBX=0x%08x RDSEED=%d\n",
           c, b7, (b7 >> 18) & 1);

    g_low = VirtualAlloc((void *)0x10000000, 0x10000,
                         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_low) g_low = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE,
                                     PAGE_READWRITE);
    printf("# 32-bit address buffer: %p\n", g_low);
    memset(g_low, 0, 0x10000);

    /* ---------------- address-size 67 ---------------- */
    printf("\n# 67 address-size forms ([eax], 32-bit address)\n");
    {
        uint8_t *p = (uint8_t *)g_low;
        p[0] = 0x11; p[1] = 0x22; p[2] = 0x33; p[3] = 0x44;
        p[4] = 0x55; p[5] = 0x66; p[6] = 0x77; p[7] = 0x88;
        printf("%-30s0x%08X\n", "MOVBE_LOAD16 [eax]", ADDR32_MOVBE_LOAD16(g_low));
        printf("%-30s0x%08X\n", "MOVBE_LOAD32 [eax]", ADDR32_MOVBE_LOAD32(g_low));
        printf("%-30s0x%016llX\n", "MOVBE_LOAD64 [eax]",
               (unsigned long long)ADDR32_MOVBE_LOAD64(g_low));
        memset(g_low, 0, 16);
        ADDR32_MOVBE_STORE16(g_low, 0x1234);
        printf("%-30s0x%04X\n", "MOVBE_STORE16 [eax]", *(uint16_t *)g_low);
        memset(g_low, 0, 16);
        ADDR32_MOVBE_STORE64(g_low, 0x1122334455667788ull);
        printf("%-30s0x%016llX\n", "MOVBE_STORE64 [eax]",
               (unsigned long long)*(uint64_t *)g_low);
        memset(g_low, 0, 16); ((uint8_t *)g_low)[0] = 0x41;
        printf("%-30s0x%08X\n", "CRC32_R32_BYTE [eax]", addr32_crc32_b((uint32_t)(uintptr_t)g_low));
        memset(g_low, 0, 16);
        *(uint64_t *)g_low = 0x1122334455667788ull;
        printf("%-30s0x%016llX\n", "CRC32_R64_QWORD [eax]",
               (unsigned long long)addr32_crc32_q((uint32_t)(uintptr_t)g_low));

        {
            uint8_t st[16], rk[16];
            for (i = 0; i < 16; i++) { st[i] = (uint8_t)i; rk[i] = (uint8_t)(0x10 + i); }
            memset(g_low, 0, 16); memcpy(g_low, rk, 16);
            memcpy(st, "\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f", 16);
            __asm__ __volatile__("movdqu (%0), %%xmm0\n\t"
                "movl %1, %%eax\n\t"
                ".byte 0x67,0x66,0x0f,0x38,0xdc,0x00\n\t"  /* aesenc xmm0,[eax] */
                "movdqu %%xmm0, (%0)"
                : : "r"(st), "r"((uint32_t)(uintptr_t)g_low) : "eax","xmm0","memory");
            hex16("AESENC_MEM [eax]", st);
        }
        {
            uint8_t st[16], rk[16];
            memset(st, 0xFF, 16); memset(rk, 0xFF, 16);
            memset(g_low, 0, 16); memcpy(g_low, rk, 16);
            __asm__ __volatile__("movdqu (%0), %%xmm0\n\t"
                "movl %1, %%eax\n\t"
                ".byte 0x67,0x66,0x0f,0x3a,0x44,0x00,0x00\n\t" /* pclmulqdq xmm0,[eax],0 */
                "movdqu %%xmm0, (%0)"
                : : "r"(st), "r"((uint32_t)(uintptr_t)g_low) : "eax","xmm0","memory");
            hex16("PCLMUL_MEM [eax]", st);
        }
        {
            uint8_t st[16] = {0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F};
            uint8_t bb[16] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0};
            memset(g_low, 0, 16); memcpy(g_low, bb, 16);
            __asm__ __volatile__("movdqu (%0), %%xmm0\n\t"
                "movl %1, %%eax\n\t"
                ".byte 0x67,0x66,0x0f,0x38,0x37,0x00\n\t"  /* pcmpgtq xmm0,[eax] */
                "movdqu %%xmm0, (%0)"
                : : "r"(st), "r"((uint32_t)(uintptr_t)g_low) : "eax","xmm0","memory");
            hex16("PCMPGTQ_MEM [eax]", st);
        }
        {
            uint8_t st[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
            memset(g_low, 0, 16); *(uint64_t *)g_low = 0x1122334455667788ull;
            __asm__ __volatile__("movdqu (%0), %%xmm0\n\t"
                "movl %1, %%eax\n\t"
                ".byte 0x67,0x66,0x48,0x0f,0x3a,0x22,0x00,0x01\n\t" /* pinsrq xmm0,[eax],1 */
                "movdqu %%xmm0, (%0)"
                : : "r"(st), "r"((uint32_t)(uintptr_t)g_low) : "eax","xmm0","memory");
            hex16("PINSRQ_MEM [eax]", st);
        }
        {
            uint8_t st[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
                              0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00};
            memset(g_low, 0, 16);
            __asm__ __volatile__("movdqu (%0), %%xmm0\n\t"
                "movl %1, %%eax\n\t"
                ".byte 0x67,0x66,0x48,0x0f,0x3a,0x16,0x00,0x01\n\t" /* pextrq [eax],xmm0,1 */
                "movdqu %%xmm0, (%0)"
                : : "r"(st), "r"((uint32_t)(uintptr_t)g_low) : "eax","xmm0","memory");
            printf("%-30s0x%016llX\n", "PEXTRQ_MEM [eax]",
                   (unsigned long long)*(uint64_t *)g_low);
        }
        {
            uint8_t A[16] = {'h','e','l','l','o',0};
            uint8_t B[16] = {'w','o','r','l','d',0};
            uint32_t idx;
            memset(g_low, 0, 16); memcpy(g_low, B, 16);
            __asm__ __volatile__("movdqu (%1), %%xmm0\n\t"
                "movl %2, %%eax\n\t"
                ".byte 0x67,0x66,0x0f,0x3a,0x63,0x00,0x00\n\t" /* pcmpistri xmm0,[eax],0 */
                "movl %%ecx, %0" : "=r"(idx) : "r"(A), "r"((uint32_t)(uintptr_t)g_low)
                : "eax","xmm0","ecx","memory");
            printf("%-30s%d\n", "PCMPISTRI_MEM [eax]", idx);
        }
    }

    /* ---------------- high registers ---------------- */
    printf("\n# REX.R/REX.B high-register forms\n");
    {
        uint8_t *p = g_buf;
        p[0] = 0x11; p[1] = 0x22; p[2] = 0x33; p[3] = 0x44;
        printf("%-30s0x%08X\n", "MOVBE_LOAD32 r8,[rbx]", movbe_load32_r8(p));
        memset(p, 0, 8); movbe_store32_r9(p, 0x12345678);
        printf("%-30s0x%08X\n", "MOVBE_STORE32 [rbx],r9", *(uint32_t *)p);
        printf("%-30s0x%08X\n", "MOVBE_LOAD32 eax,[r11]", movbe_load32_r11base(p));
        memset(p, 0, 8); *(uint32_t *)p = 0x11223344;
        printf("%-30s0x%08X\n", "CRC32_DWORD r8,[rbx]", crc32_r8(p));
        printf("%-30s0x%08X\n", "CRC32_DWORD eax,[r11]", crc32_r11base(p));

        {
            uint8_t st[16], rk[16];
            for (i = 0; i < 16; i++) { st[i] = (uint8_t)i; rk[i] = (uint8_t)(0x10 + i); }
            aesenc_rexr(st, rk); hex16("AESENC xmm8,xmm1", st);
            for (i = 0; i < 16; i++) st[i] = (uint8_t)i;
            aesenc_rexb(st, rk); hex16("AESENC xmm1,xmm9", st);
        }
        {
            uint8_t st[16], rk[16];
            memset(st, 0xFF, 16); memset(rk, 0xFF, 16);
            pclmul_rexr(st, rk); hex16("PCLMUL xmm8,xmm1,0", st);
        }
        {
            uint8_t A[16] = {0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,0,0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99};
            uint8_t B[16] = {0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88};
            pcmpeqq_rexr(A, B); hex16("PCMPEQQ xmm8,xmm1", A);
            pcmpeqq_rexb(A, B); hex16("PCMPEQQ xmm1,xmm9", A);
        }
        {
            uint8_t A[16] = {0,0,0,0,0,0,0,0,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F};
            uint8_t B[16] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0};
            pcmpgtq_rexr(A, B); hex16("PCMPGTQ xmm8,xmm1", A);
        }
        {
            /* The high-register block's shared A/B operands: lane0 equal,
             * lane1 A negative and greater than B.  This is the vector the
             * first draft of HIGH_PCMPGTQ_REXR used; it pins what the same
             * bytes really are, so an expected "all ones" is wrong here. */
            uint8_t A[16] = {0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                             0x00,0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99};
            uint8_t B[16] = {0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                             0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88};
            pcmpgtq_rexr(A, B); hex16("PCMPGTQ xmm8,xmm1 (shared A/B)", A);
        }
        {
            uint8_t A[16] = {10,0,0,0,20,0,0,0,30,0,0,0,40,0,0,0};
            uint8_t B[16] = {1,0,0,0,2,0,0,0,3,0,0,0,4,0,0,0};
            pmulld_rexr(A, B); hex16("PMULLD xmm8,xmm1", A);
        }
        {
            uint8_t A[16], B[16];
            memset(A, 0xAA, 16); memset(B, 0xBB, 16);
            pblendw_rexr(A, B); hex16("PBLENDW xmm8,xmm1,55", A);
        }
        {
            uint8_t A[16], B[16];
            memset(A, 0xFF, 16); memset(B, 0, 16); B[0] = 0xFF;
            printf("%-30s0x%llX\n", "PTEST xmm8,xmm1 flags",
                   (unsigned long long)ptest_rexr_flags(A, B));
        }
        {
            uint8_t A[16];
            memset(A, 0, 16);
            pinsrd_rexr(A, 0xDEADBEEF); hex16("PINSRD xmm8,eax,1", A);
            memset(A, 0, 16);
            pinsrq_rexr(A, 0x1122334455667788ull); hex16("PINSRQ xmm8,rax,1", A);
        }
        {
            uint8_t A[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
                             0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00};
            printf("%-30s0x%08X\n", "PEXTRD eax,xmm8,2", pextrd_rexr(A));
            printf("%-30s0x%016llX\n", "PEXTRQ rax,xmm8,1",
                   (unsigned long long)pextrq_rexr(A));
        }
        {
            uint8_t A[16] = {'h','e','l','l','o',0};
            uint8_t B[16] = {'w','o','r','l','d',0};
            printf("%-30s%d\n", "PCMPISTRI xmm8,xmm1,0", pcmpistri_rexr(A, B));
        }
        {
            uint32_t rv = 0, rcf = 0;
            rdrand_r8d(&rv, &rcf);
            printf("%-30s0x%08X cf=%u\n", "RDRAND r8d", rv, rcf);
        }
        if ((b7 >> 18) & 1)
            printf("%-30sCF=%u\n", "RDSEED r8d", rdseed_r8d_cf());
        else
            printf("%-30sSKIP (Haswell has no RDSEED)\n", "RDSEED r8d");
    }

    /* RDSEED fault class when the CPU does not implement it. */
    {
        static const unsigned char rdseed_eax[] = {0x0F,0xC7,0xF8,0xC3};
        static const unsigned char rdseed_mem[] = {0x0F,0xC7,0x3B,0xC3};
        run_raw("RDSEED eax (no CPUID bit)", rdseed_eax, sizeof(rdseed_eax));
        run_raw("RDSEED [rbx] (Mod!=3)", rdseed_mem, sizeof(rdseed_mem));
    }
    return 0;
}
