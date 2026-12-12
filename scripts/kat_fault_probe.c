// SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
// SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
/*
 * HW fault-class oracle: what does real silicon do for the *unassigned*
 * encodings of instructions the emulator implements only with memory or only
 * with register operands?
 *
 *   XSAVE/XSAVEOPT/XRSTOR with Mod=3   (memory-only opcode)
 *   MOVBE with Mod=3                   (memory-only opcode)
 *   RDRAND/RDSEED with Mod!=3          (register-only opcode)
 *
 * Windows delivers #UD as EXCEPTION_ILLEGAL_INSTRUCTION (0xC000001D) and a
 * privilege #GP as EXCEPTION_PRIV_INSTRUCTION (0xC0000096).  The valid forms
 * run first as controls.  Nothing here reads the emulator.
 *
 * Build: clang -O1 -o kat_fault_probe.exe kat_fault_probe.c
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static uint8_t g_area[2048] __attribute__((aligned(64)));
static volatile DWORD g_code;

static void run(const char *name, const unsigned char *code, size_t n)
{
    void *p = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE,
                           PAGE_EXECUTE_READWRITE);
    if (!p) {
        printf("%-28s VirtualAlloc failed\n", name);
        return;
    }
    memcpy(p, code, n);
    __asm__ __volatile__("mov %0, %%rbx" : : "r"(g_area) : "rbx", "memory");
    g_code = 0;
    __try {
        ((void (*)(void))p)();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_code = GetExceptionCode();
    }
    printf("%-28s exception=%s (0x%08lX)\n", name,
           g_code == 0 ? "none" :
           g_code == 0xC000001D ? "#UD EXCEPTION_ILLEGAL_INSTRUCTION" :
           g_code == 0xC0000096 ? "#GP EXCEPTION_PRIV_INSTRUCTION" :
           g_code == 0xC0000005 ? "#PF EXCEPTION_ACCESS_VIOLATION" : "other",
           (unsigned long)g_code);
    VirtualFree(p, 0, MEM_RELEASE);
}

int main(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    __asm__ __volatile__("cpuid" : "+a"(a), "+b"(b), "+c"(c), "+d"(d));
    printf("# host CPUID.1:ECX=0x%08x (XSAVE=%u OSXSAVE=%u)\n",
           c, (c >> 26) & 1, (c >> 27) & 1);

    /* Controls: the architecturally valid forms must not fault. */
    static const unsigned char ok_xsave[]  = {0xB8,0x03,0,0,0,0x31,0xD2,0x0F,0xAE,0x23,0xC3};
    static const unsigned char ok_xrstor[] = {0x31,0xC0,0x31,0xD2,0x0F,0xAE,0x2B,0xC3};
    static const unsigned char ok_movbe[]  = {0x0F,0x38,0xF0,0x03,0xC3};
    static const unsigned char ok_rdrand[] = {0x0F,0xC7,0xF0,0xC3};
    static const unsigned char ok_rdseed[] = {0x0F,0xC7,0xF8,0xC3};

    /* Mod=3 forms of the memory-only opcodes. */
    static const unsigned char xsave_eax[]   = {0x0F,0xAE,0xE0,0xC3};
    static const unsigned char xsaveopt_eax[]= {0x0F,0xAE,0xF0,0xC3};
    static const unsigned char xrstor_eax[]  = {0x0F,0xAE,0xE8,0xC3};
    static const unsigned char movbe_rr[]    = {0x0F,0x38,0xF0,0xC3,0xC3};
    /* Mod!=3 forms of the register-only opcodes. */
    static const unsigned char rdrand_mem[]  = {0x0F,0xC7,0x33,0xC3};
    static const unsigned char rdseed_mem[]  = {0x0F,0xC7,0x3B,0xC3};

    run("CONTROL xsave [rbx]", ok_xsave, sizeof(ok_xsave));
    run("CONTROL xrstor [rbx]", ok_xrstor, sizeof(ok_xrstor));
    run("CONTROL movbe eax,[rbx]", ok_movbe, sizeof(ok_movbe));
    run("CONTROL rdrand eax", ok_rdrand, sizeof(ok_rdrand));
    run("CONTROL rdseed eax", ok_rdseed, sizeof(ok_rdseed));

    run("xsave eax (Mod=3)", xsave_eax, sizeof(xsave_eax));
    run("xsaveopt eax (Mod=3)", xsaveopt_eax, sizeof(xsaveopt_eax));
    run("xrstor eax (Mod=3)", xrstor_eax, sizeof(xrstor_eax));
    run("movbe eax,ebx (Mod=3)", movbe_rr, sizeof(movbe_rr));
    run("rdrand [rbx] (Mod!=3)", rdrand_mem, sizeof(rdrand_mem));
    run("rdseed [rbx] (Mod!=3)", rdseed_mem, sizeof(rdseed_mem));
    return 0;
}
