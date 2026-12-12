// SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
// SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
/*
 * Native oracle for the Sse42Hv KAT form-coverage vectors.
 *
 * Executes every form on the host CPU (Intel i7-4790, Haswell: SSE4.1/4.2,
 * POPCNT, AES-NI, PCLMULQDQ, MOVBE, RDRAND, XSAVE; RDSEED is NOT present on
 * Haswell, so RDSEED width semantics come from the SDM and this probe prints
 * SKIP).
 *
 * The values printed here are what the in-tree KATs embed as expected values.
 * Nothing here reads the emulator.
 *
 * Build: clang -O1 -o kat_form_probe kat_form_probe.c
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <cpuid.h>
#include <emmintrin.h>

static uint8_t g_buf[64] __attribute__((aligned(16)));

static void hex16(const char *name, const uint8_t *v)
{
    int i;
    printf("%-26s", name);
    for (i = 0; i < 16; i++) printf("%02X", v[i]);
    printf("\n");
}
static void hex64(const char *name, uint64_t v)
{
    printf("%-26s0x%016llX\n", name, (unsigned long long)v);
}
static void hex32(const char *name, uint64_t v)
{
    printf("%-26s0x%08llX\n", name, (unsigned long long)(v & 0xFFFFFFFFu));
}

/* ---------------- MOVBE ---------------- */
static uint64_t movbe_load64(const void *p)
{
    uint64_t v;
    __asm__ __volatile__("movbeq (%1), %0" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static uint32_t movbe_load32(const void *p)
{
    uint32_t v;
    __asm__ __volatile__("movbel (%1), %0" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static uint16_t movbe_load16(const void *p)
{
    uint16_t v;
    __asm__ __volatile__("movbew (%1), %w0" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static void movbe_store64(void *p, uint64_t v)
{
    __asm__ __volatile__("movbeq %1, (%0)" : : "r"(p), "r"(v) : "memory");
}
static void movbe_store32(void *p, uint32_t v)
{
    __asm__ __volatile__("movbel %1, (%0)" : : "r"(p), "r"(v) : "memory");
}
static void movbe_store16(void *p, uint16_t v)
{
    __asm__ __volatile__("movbew %w1, (%0)" : : "r"(p), "r"(v) : "memory");
}

/* ---------------- CRC32C ---------------- */
static uint64_t crc32_q(uint64_t c, const void *p)
{
    __asm__ __volatile__("crc32q (%1), %0" : "+r"(c) : "r"(p) : "memory");
    return c;
}
static uint32_t crc32_l(uint32_t c, const void *p)
{
    __asm__ __volatile__("crc32l (%1), %0" : "+r"(c) : "r"(p) : "memory");
    return c;
}
static uint32_t crc32_w(uint32_t c, const void *p)
{
    __asm__ __volatile__("crc32w (%1), %0" : "+r"(c) : "r"(p) : "memory");
    return c;
}
static uint32_t crc32_b32(uint32_t c, const void *p)
{
    __asm__ __volatile__("crc32b (%1), %0" : "+r"(c) : "r"(p) : "memory");
    return c;
}
static uint64_t crc32_b64(uint64_t c, const void *p)
{
    __asm__ __volatile__("crc32b (%1), %0" : "+r"(c) : "r"(p) : "memory");
    return c;
}

/* ---------------- AES / PCLMUL ---------------- */
typedef uint8_t v16[16] __attribute__((aligned(16)));

static void aesenc_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aesenc (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void aesenclast_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aesenclast (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void aesdec_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aesdec (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void aesdeclast_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aesdeclast (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void aesimc_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aesimc (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void aeskeygen_mem(v16 a, const void *b)
{
    __asm__ __volatile__("aeskeygenassist $0x01, (%1), %0"
                         : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void pclmul_mem(v16 a, const void *b, int imm)
{
    switch (imm) {
    case 0x00:
        __asm__ __volatile__("pclmulqdq $0x00, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
        break;
    case 0x01:
        __asm__ __volatile__("pclmulqdq $0x01, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
        break;
    default:
        __asm__ __volatile__("pclmulqdq $0x11, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
        break;
    }
}

/* ---------------- SSE4.1/4.2 memory forms ---------------- */
static void pcmpgtq_mem(v16 a, const void *b)
{
    __asm__ __volatile__("pcmpgtq (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static uint64_t ptest_mem(const v16 a, const void *b)
{
    uint64_t f;
    __asm__ __volatile__("ptest (%2), %1\n\tpushfq\n\tpopq %0"
                         : "=r"(f) : "x"(*(const __m128i *)a), "r"(b) : "cc", "memory");
    return f;
}
static void pmulld_mem(v16 a, const void *b)
{
    __asm__ __volatile__("pmulld (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void pblendw_mem(v16 a, const void *b)
{
    __asm__ __volatile__("pblendw $0x55, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void pinsrq_mem1(v16 a, const void *b)
{
    __asm__ __volatile__("pinsrq $1, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void pinsrd_mem1(v16 a, const void *b)
{
    __asm__ __volatile__("pinsrd $1, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static void pextrq_mem1(void *p, const v16 a)
{
    __asm__ __volatile__("pextrq $1, %1, (%0)" : : "r"(p), "x"(*(const __m128i *)a) : "memory");
}
static void pextrd_mem2(void *p, const v16 a)
{
    __asm__ __volatile__("pextrd $2, %1, (%0)" : : "r"(p), "x"(*(const __m128i *)a) : "memory");
}
static void pcmpistrm_mem(v16 a, const void *b)
{
    __asm__ __volatile__("pcmpistrm $0x20, (%1), %0" : "+x"(*(__m128i *)a) : "r"(b) : "memory");
}
static uint32_t pcmpestri_mem(v16 a, const void *b, uint32_t la, uint32_t lb)
{
    uint32_t idx;
    __asm__ __volatile__("pcmpestri $0x00, (%[mem]), %[x]"
                         : "=c"(idx), [x] "+x"(*(__m128i *)a)
                         : [mem] "r"(b), "a"(la), "d"(lb)
                         : "memory");
    return idx;
}

/* ---------------- RDRAND / RDSEED ---------------- */
static uint64_t rdrand16_beh(void)
{
    uint64_t v = ~0ULL;
    __asm__ __volatile__("rdrandw %%ax" : "+a"(v));
    return v;
}
static uint64_t rdrand64_beh(uint32_t *cf)
{
    uint64_t v = 0;
    uint8_t ok;
    __asm__ __volatile__("rdrandq %0\n\tsetc %1" : "=r"(v), "=qm"(ok) : : "cc");
    *cf = ok;
    return v;
}
static uint64_t rdseed16_beh(void)
{
    uint64_t v = ~0ULL;
    __asm__ __volatile__("rdseedw %%ax" : "+a"(v));
    return v;
}
static uint64_t rdseed64_beh(uint32_t *cf)
{
    uint64_t v = 0;
    uint8_t ok;
    __asm__ __volatile__("rdseedq %0\n\tsetc %1" : "=r"(v), "=qm"(ok) : : "cc");
    *cf = ok;
    return v;
}

int main(void)
{
    unsigned a, b, c, d, a7 = 0, b7 = 0, c7 = 0, d7 = 0;
    int have_rdseed;
    int i;

    __cpuid(1, a, b, c, d);
    __cpuid_count(7, 0, a7, b7, c7, d7);
    have_rdseed = (b7 >> 18) & 1;
    printf("# host CPUID.1:ECX=0x%08x CPUID.7.0:EBX=0x%08x RDSEED=%d\n", c, b7, have_rdseed);

    /* MOVBE: memory operand 0x11 22 33 44 55 66 77 88 */
    memset(g_buf, 0, sizeof(g_buf));
    for (i = 0; i < 8; i++) g_buf[i] = (uint8_t)(0x11 * (i + 1));
    hex64("MOVBE_LOAD16", movbe_load16(g_buf));
    hex64("MOVBE_LOAD32", movbe_load32(g_buf));
    hex64("MOVBE_LOAD64", movbe_load64(g_buf));
    memset(g_buf, 0, 8); movbe_store16(g_buf, 0x1234);
    hex64("MOVBE_STORE16", *(uint16_t *)g_buf);
    memset(g_buf, 0, 8); movbe_store32(g_buf, 0x12345678);
    hex64("MOVBE_STORE32", *(uint32_t *)g_buf);
    memset(g_buf, 0, 8); movbe_store64(g_buf, 0x1122334455667788ULL);
    hex64("MOVBE_STORE64", *(uint64_t *)g_buf);

    /* CRC32C: init 0xFFFFFFFF. */
    hex32("CRC32_B32_A", crc32_b32(0xFFFFFFFFu, "A"));
    hex32("CRC32_W_1234", crc32_w(0xFFFFFFFFu, "\x34\x12"));
    hex32("CRC32_L_12345678", crc32_l(0xFFFFFFFFu, "\x78\x56\x34\x12"));
    hex64("CRC32_Q_1122334455667788",
          crc32_q(0xFFFFFFFFULL, "\x88\x77\x66\x55\x44\x33\x22\x11"));
    hex64("CRC32_B64_A", crc32_b64(0xFFFFFFFFULL, "A"));
    {
        uint8_t in = 0x41;
        uint64_t cr = 0xFFFFFFFFULL;
        __asm__ __volatile__("crc32b %1, %0" : "+r"(cr) : "q"(in) : "cc");
        hex64("CRC32_B64_REG_A", cr);
    }
    {
        uint64_t in = 0x1122334455667788ULL, cr = 0xFFFFFFFFULL;
        __asm__ __volatile__("crc32q %1, %0" : "+r"(cr) : "r"(in) : "cc");
        hex64("CRC32_Q_REG", cr);
    }
    {
        uint32_t in = 0x12345678u, cr = 0xFFFFFFFFu;
        __asm__ __volatile__("crc32l %1, %0" : "+r"(cr) : "r"(in) : "cc");
        hex32("CRC32_L_REG", cr);
    }

    /* AES-NI, memory round key 0x10..0x1F, state 0..15 (the in-tree vector). */
    {
        v16 st, rk;
        for (i = 0; i < 16; i++) { st[i] = (uint8_t)i; rk[i] = (uint8_t)(0x10 + i); }
        memcpy(g_buf, rk, 16);
        aesenc_mem(st, g_buf);       hex16("AESENC_MEM", st);
        for (i = 0; i < 16; i++) st[i] = (uint8_t)i;
        aesenclast_mem(st, g_buf);   hex16("AESENCLAST_MEM", st);
        for (i = 0; i < 16; i++) st[i] = (uint8_t)i;
        aesdec_mem(st, g_buf);       hex16("AESDEC_MEM", st);
        for (i = 0; i < 16; i++) st[i] = (uint8_t)i;
        aesdeclast_mem(st, g_buf);   hex16("AESDECLAST_MEM", st);
        for (i = 0; i < 16; i++) st[i] = (uint8_t)i;
        aesimc_mem(st, g_buf);       hex16("AESIMC_MEM", st);
    }
    {
        v16 st;
        uint8_t in[16] = {0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0,
                          0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0};
        memset(st, 0xFF, 16);
        memcpy(g_buf, in, 16);
        aeskeygen_mem(st, g_buf); hex16("AESKEYGEN_MEM", st);
    }
    {
        v16 st;
        memset(st, 0xFF, 16);
        memset(g_buf, 0xFF, 16);
        pclmul_mem(st, g_buf, 0x00); hex16("PCLMUL_MEM_CARRY", st);
        memset(st, 0xFF, 16);
        pclmul_mem(st, g_buf, 0x11); hex16("PCLMUL_MEM_HIHI", st);
    }
    {
        v16 st;
        uint8_t aa[16] = {0xF0,0xDE,0xBC,0x9A,0x78,0x56,0x34,0x12,
                          0x21,0x43,0x65,0x87,0xA9,0xCB,0xED,0x0F};
        uint8_t bb[16] = {0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
                          0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x22};
        memcpy(st, aa, 16);
        memcpy(g_buf, bb, 16);
        pclmul_mem(st, g_buf, 0x01); hex16("PCLMUL_MEM_LANE01", st);
    }

    /* SSE4.2/4.1 memory forms. */
    {
        v16 st;
        uint8_t A[16] = {0,0,0,0,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F};
        uint8_t B[16] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0,0,0,0,0,0,0,0};
        memcpy(st, A, 16); memcpy(g_buf, B, 16);
        pcmpgtq_mem(st, g_buf); hex16("PCMPGTQ_MEM", st);
    }
    {
        v16 A, B;
        memset(A, 0xFF, 16);
        memset(B, 0, 16); B[0] = 0xFF;
        hex64("PTEST_MEM_FLAGS", ptest_mem(A, B));
    }
    {
        v16 st;
        uint8_t A[16] = {10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0};
        uint8_t B[16] = {1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0};
        memcpy(st, A, 16); memcpy(g_buf, B, 16);
        pmulld_mem(st, g_buf); hex16("PMULLD_MEM", st);
    }
    {
        v16 st;
        memset(st, 0xAA, 16);
        memset(g_buf, 0xBB, 16);
        pblendw_mem(st, g_buf); hex16("PBLENDW_MEM", st);
    }
    {
        v16 st;
        memset(st, 0, 16);
        g_buf[0] = 0xEF; g_buf[1] = 0xBE; g_buf[2] = 0xAD; g_buf[3] = 0xDE;
        pinsrd_mem1(st, g_buf); hex16("PINSRD_MEM", st);
    }
    {
        v16 st;
        uint8_t A[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
                         0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00};
        memset(st, 0, 16);
        g_buf[0] = 0x88; g_buf[1] = 0x77; g_buf[2] = 0x66; g_buf[3] = 0x55;
        g_buf[4] = 0x44; g_buf[5] = 0x33; g_buf[6] = 0x22; g_buf[7] = 0x11;
        pinsrq_mem1(st, g_buf); hex16("PINSRQ_MEM", st);
        pextrd_mem2(g_buf, A); hex32("PEXTRD_MEM", *(uint32_t *)g_buf);
        memset(g_buf, 0, 16);
        pextrq_mem1(g_buf, A); hex64("PEXTRQ_MEM", *(uint64_t *)g_buf);
    }
    {
        v16 st;
        uint8_t A[16] = {'a','b','c',0};
        uint8_t B[16] = {'a','x','c',0};
        memcpy(st, A, 16); memcpy(g_buf, B, 16);
        pcmpistrm_mem(st, g_buf); hex16("PCMPISTRM_MEM", st);
    }
    {
        v16 st;
        uint8_t A[16] = {'h','e','l','l','o',0};
        uint8_t B[16] = {'w','o','r','l','d',0};
        memcpy(st, A, 16); memcpy(g_buf, B, 16);
        hex32("PCMPESTRI_MEM", pcmpestri_mem(st, g_buf, 5, 5));
    }

    /* RDRAND / RDSEED architectural width behaviour. */
    {
        hex64("RDRAND16_AFTER_FFFF", rdrand16_beh());
        for (i = 0; i < 4; i++) {
            uint32_t cf = 0;
            uint64_t x = rdrand64_beh(&cf);
            printf("%-26s0x%016llX cf=%u\n", "RDRAND64", (unsigned long long)x, cf);
        }
        if (have_rdseed) {
            hex64("RDSEED16_AFTER_FFFF", rdseed16_beh());
            for (i = 0; i < 4; i++) {
                uint32_t cf = 0;
                uint64_t x = rdseed64_beh(&cf);
                printf("%-26s0x%016llX cf=%u\n", "RDSEED64", (unsigned long long)x, cf);
            }
        } else {
            printf("%-26sSKIP (no RDSEED on this CPU)\n", "RDSEED");
        }
    }
    return 0;
}
