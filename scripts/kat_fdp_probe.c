// Native determinism / canonicality probe for KAT row XSAVE_LEGACY_FDP.
//
// Replays the host-visible part of the row (XRSTOR64 + FXSAVE64, which is what
// the emulated instruction leaves behind) so the 64-bit FIP/FDP question can be
// answered by silicon instead of by Bochs:
//
//   * the published step (5) vector: non-canonical FIP/FDP, then FXSAVE64;
//   * the fixed vector: two different dirty live images, the same canonical
//     area, FXSAVE64 after each, requiring the same values both times.
//
// Build and run on a CPU with XSAVE/OSXSAVE (Windows or Linux):
//   clang -O1 -o kat_fdp_probe kat_fdp_probe.c && ./kat_fdp_probe
//
// Expected on Intel: the old vector MISMATCHes (FIP keeps only its low 48
// bits), the fixed vector MATCHes from both dirty states.  See
// docs/V60_KAT_XSAVE_LEGACY_FDP.md.
/*
 * Determinism / canonicality probe for the KAT row XSAVE_LEGACY_FDP.
 *
 * This is the native part of the published KAT vector, replayed as a ring-3
 * program on the host CPU:
 *   (A) the OLD step (5) vector: XRSTOR64 with non-canonical FIP/FDP, then
 *       FXSAVE64 (what the KAT reads back);
 *   (B) the NEW step (5) vector: install dirty live image A, XRSTOR64 a
 *       canonical area, FXSAVE64; then the same from dirty live image B.
 *
 * Build: clang -O1 -o fdp_probe.exe fdp_probe.c
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static unsigned char area[576] __attribute__((aligned(64)));
static unsigned char fx[512]   __attribute__((aligned(64)));
static unsigned char saved[512] __attribute__((aligned(64)));
static unsigned char pre[512]  __attribute__((aligned(64)));

static inline void fxsave64(void *p)  { __asm__ __volatile__("fxsave64 (%0)"  :: "r"(p) : "memory"); }
static inline void fxrstor64(void *p) { __asm__ __volatile__("fxrstor64 (%0)" :: "r"(p) : "memory"); }
static inline void xrstor64(void *p, uint32_t lo, uint32_t hi) {
  __asm__ __volatile__("xrstor64 (%0)" :: "r"(p), "a"(lo), "d"(hi) : "memory");
}

static uint64_t rd64(const unsigned char *p, int off) { uint64_t v; memcpy(&v, p + off, 8); return v; }
static uint32_t rd32(const unsigned char *p, int off) { uint32_t v; memcpy(&v, p + off, 4); return v; }
static void wr64(unsigned char *p, int off, uint64_t v) { memcpy(p + off, &v, 8); }
static void wr32(unsigned char *p, int off, uint32_t v) { memcpy(p + off, &v, 4); }

static void install(uint64_t fip, uint64_t fdp) {
  memset(fx, 0, sizeof(fx));
  *(uint16_t *)(fx + 0x00) = 0x037F;      /* FCW */
  wr32(fx, 0x18, 0x1F80);                 /* MXCSR */
  wr64(fx, 0x08, fip);
  wr64(fx, 0x10, fdp);
  fxrstor64(fx);
}

static int check(const char *tag, uint64_t want_fip, uint64_t want_fdp) {
  uint64_t fip, fdp;
  fxsave64(fx);
  fip = rd64(fx, 0x08);
  fdp = rd64(fx, 0x10);
  printf("%-34s fip=0x%016llx fdp=0x%016llx  %s\n", tag,
         (unsigned long long)fip, (unsigned long long)fdp,
         (fip == want_fip && fdp == want_fdp) ? "MATCH" : "MISMATCH");
  return fip == want_fip && fdp == want_fdp;
}

int main(void) {
  int ok_old, ok_a, ok_b;

  fxsave64(saved);

  /* (A) the published vector, step (5): non-canonical addresses. */
  memset(area, 0, sizeof(area));
  wr64(area, 0x200, 1);
  *(uint16_t *)(area + 0x00) = 0x037F;
  wr64(area, 0x08, 0x1122334455667788ULL);
  wr64(area, 0x10, 0x99AABBCCDDEEFF00ULL);
  wr32(area, 0x18, 0x1F80);
  xrstor64(area, 1, 0);
  ok_old = check("OLD vector (non-canonical)",
                 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);

  /* (B) the fixed vector, pass 0: dirty live image A. */
  install(0x000000002DEADBEEULL, 0x000000002CAFEBABULL);
  fxsave64(pre);
  printf("pass 0 dirty precondition       fip=0x%016llx fdp=0x%016llx\n",
         (unsigned long long)rd64(pre, 0x08),
         (unsigned long long)rd64(pre, 0x10));
  memset(area, 0, sizeof(area));
  wr64(area, 0x200, 1);
  *(uint16_t *)(area + 0x00) = 0x037F;
  wr64(area, 0x08, 0x0000000112345678ULL);
  wr64(area, 0x10, 0x0000000155667788ULL);
  wr32(area, 0x18, 0x1F80);
  xrstor64(area, 1, 0);
  ok_a = check("NEW vector, pass 0 (dirty A)",
               0x0000000112345678ULL, 0x0000000155667788ULL);

  /* (C) the fixed vector, pass 1: a DIFFERENT dirty live image B. */
  install(0x000000003EEDFACEULL, 0x00000000300DBAADULL);
  fxsave64(pre);
  printf("pass 1 dirty precondition       fip=0x%016llx fdp=0x%016llx\n",
         (unsigned long long)rd64(pre, 0x08),
         (unsigned long long)rd64(pre, 0x10));
  memset(area, 0, sizeof(area));
  wr64(area, 0x200, 1);
  *(uint16_t *)(area + 0x00) = 0x037F;
  wr64(area, 0x08, 0x0000000112345678ULL);
  wr64(area, 0x10, 0x0000000155667788ULL);
  wr32(area, 0x18, 0x1F80);
  xrstor64(area, 1, 0);
  ok_b = check("NEW vector, pass 1 (dirty B)",
               0x0000000112345678ULL, 0x0000000155667788ULL);

  fxrstor64(saved);
  printf("RESULT: old vector %s, new vector pass0 %s, pass1 %s, "
         "same-result=%s\n",
         ok_old ? "PASS" : "FAIL", ok_a ? "PASS" : "FAIL",
         ok_b ? "PASS" : "FAIL", (ok_a && ok_b) ? "YES" : "NO");
  return (!ok_old && ok_a && ok_b) ? 0 : 1;
}
