// ---------------------------------------------------------------------------
// PCMPxSTRx differential test and KAT generator.
//
// The reference is Bochs's implementation of the same instructions
// (bochs/cpu/sse_string.cc: compare_strings / find_eos / find_eos32 /
// override_if_data_invalid / aggregate, plus the output and flag rules of the
// four instruction forms), transcribed verbatim below.
//
// The code under test is the hypervisor's real aggregation model, included
// through ../hw/emu/EmulatorPcmpxstr.h - the same source the driver compiles.  Nothing
// is re-implemented here, so a divergence is a divergence in the shipped code.
//
// Usage:
//   pcmpxstr_diff                 compare the models over the vector set
//   pcmpxstr_diff --emit-kat F    write a KAT table header for hw/emu/EmulatorKAT.c
//   pcmpxstr_diff --emit-kat F --neg
//                                 ... including the negative-length (R5) rows
//
// Build (any C++17 compiler):
//   clang++ -O2 -std=c++17 -o pcmpxstr_diff pcmpxstr_diff.cc
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>

// ---------------------------------------------------------------------------
// The little environment ../hw/emu/EmulatorPcmpxstr.h expects (the driver gets these
// from EDK2's Base.h).
// ---------------------------------------------------------------------------
typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef uintptr_t UINTN;
typedef int       BOOLEAN;
#define TRUE  1
#define FALSE 0
#define STATIC static
#define IN
#define OUT
#define CONST const
#define BIT0  0x01u
#define BIT1  0x02u

#include "../hw/emu/EmulatorPcmpxstr.h"

// ===========================================================================
// ORACLE - Bochs cpu/sse_string.cc.
// ===========================================================================
struct Op {
  UINT8 b[16];
  UINT8 xmmubyte(unsigned i) const { return b[i]; }
  UINT16 xmm16u(unsigned i) const { return (UINT16)(b[2 * i] | (b[2 * i + 1] << 8)); }
  INT16 xmmsbyte(unsigned i) const { return (INT16)(INT8)b[i]; }
  INT16 xmm16s(unsigned i) const { return (INT16)xmm16u(i); }
};

static void oracle_compare_strings(UINT8 BoolRes[16][16], const Op &op1, const Op &op2, UINT8 imm)
{
  unsigned i, j;
  unsigned aggregation_operation = (imm >> 2) & 3;

  if (aggregation_operation == 1) { /* 'ranges' comparison */
    switch (imm & 3) {
    case 0: /* unsigned bytes compare */
      for (j = 0; j < 16; j++) for (i = 0; i < 16; i += 2) {
        BoolRes[j][i]   = (op1.xmmubyte(i)   <= op2.xmmubyte(j));
        BoolRes[j][i+1] = (op1.xmmubyte(i+1) >= op2.xmmubyte(j));
      }
      break;
    case 1: /* unsigned words compare */
      for (i = 0; i < 8; i++) for (j = 0; j < 8; j++)
        BoolRes[j][i] = (i & 1) ? (op1.xmm16u(i) >= op2.xmm16u(j))
                                : (op1.xmm16u(i) <= op2.xmm16u(j));
      break;
    case 2: /*   signed bytes compare */
      for (j = 0; j < 16; j++) for (i = 0; i < 16; i += 2) {
        BoolRes[j][i]   = (op1.xmmsbyte(i)   <= op2.xmmsbyte(j));
        BoolRes[j][i+1] = (op1.xmmsbyte(i+1) >= op2.xmmsbyte(j));
      }
      break;
    case 3: /*   signed words compare */
      for (i = 0; i < 8; i++) for (j = 0; j < 8; j++)
        BoolRes[j][i] = (i & 1) ? (op1.xmm16s(i) >= op2.xmm16s(j))
                                : (op1.xmm16s(i) <= op2.xmm16s(j));
      break;
    }
  } else { /* 'equal' comparison: equality does not depend on signedness */
    switch (imm & 3) {
    case 0: case 2:
      for (j = 0; j < 16; j++) for (i = 0; i < 16; i++)
        BoolRes[j][i] = (op1.xmmubyte(i) == op2.xmmubyte(j));
      break;
    case 1: case 3:
      for (i = 0; i < 8; i++) for (j = 0; j < 8; j++)
        BoolRes[j][i] = (op1.xmm16u(i) == op2.xmm16u(j));
      break;
    }
  }
}

static unsigned oracle_find_eos32(INT32 reg32, UINT8 imm)
{
  if (imm & 0x1) { if (reg32 > 8  || reg32 < -8)  return 8;  else return abs(reg32); }
  else           { if (reg32 > 16 || reg32 < -16) return 16; else return abs(reg32); }
}

static unsigned oracle_find_eos(const Op &op, UINT8 imm)
{
  unsigned i = 0;
  if (imm & 0x1) { for (i = 0; i < 8;  i++) if (op.xmm16u(i)  == 0) break; }
  else           { for (i = 0; i < 16; i++) if (op.xmmubyte(i) == 0) break; }
  return i;
}

static bool oracle_override(bool val, bool i_valid, bool j_valid, UINT8 imm)
{
  switch ((imm >> 2) & 3) {
  case 0: case 1:
    if (!i_valid || !j_valid) return 0;
    break;
  case 2:
    if (!i_valid) { if (!j_valid) return 1; else return 0; }
    else          { if (!j_valid) return 0; }
    break;
  case 3:
    if (!i_valid) return 1;
    else if (!j_valid) return 0;
    break;
  }
  return val;
}

static UINT16 oracle_aggregate(UINT8 BoolRes[16][16], unsigned len1, unsigned len2, UINT8 imm)
{
  unsigned aggregation_operation = (imm >> 2) & 3;
  unsigned num_elements = (imm & 0x1) ? 8 : 16;
  unsigned polarity = (imm >> 4) & 3;
  unsigned i, j, k;
  UINT16 result = 0;

  switch (aggregation_operation) {
  case 0:
    for (j = 0; j < num_elements; j++) {
      bool res = false;
      for (i = 0; i < num_elements; i++)
        if (oracle_override(BoolRes[j][i], (i < len1), (j < len2), imm)) { res = true; break; }
      if (res) result |= (1 << j);
    }
    break;
  case 1:
    for (j = 0; j < num_elements; j++) {
      bool res = false;
      for (i = 0; i < num_elements; i += 2)
        if (oracle_override(BoolRes[j][i],     (i     < len1), (j < len2), imm) &&
            oracle_override(BoolRes[j][i + 1], (i + 1 < len1), (j < len2), imm)) { res = true; break; }
      if (res) result |= (1 << j);
    }
    break;
  case 2:
    for (j = 0; j < num_elements; j++)
      if (oracle_override(BoolRes[j][j], (j < len1), (j < len2), imm)) result |= (1 << j);
    break;
  case 3:
    for (j = 0; j < num_elements; j++) {
      bool res = true;
      for (i = 0, k = j; (i < num_elements - j) && (k < num_elements); i++, k++)
        if (!oracle_override(BoolRes[k][i], (i < len1), (k < len2), imm)) { res = false; break; }
      if (res) result |= (1 << j);
    }
    break;
  }
  switch (polarity) {
  case 0: case 2: break;
  case 1: result ^= (num_elements == 8) ? 0xFF : 0xFFFF; break;
  case 3: for (j = 0; j < num_elements; j++) if (j < len2) result ^= (1 << j); break;
  }
  return result;
}

// Everything an instruction of this family architecturally writes.
struct Result {
  UINT16 res2;
  int    index;      // ECX for *I, -1 for *M
  UINT8  xmm0[16];
  bool   cf, zf, sf, of;
  bool operator==(const Result &o) const {
    return res2 == o.res2 && index == o.index && memcmp(xmm0, o.xmm0, 16) == 0 &&
           cf == o.cf && zf == o.zf && sf == o.sf && of == o.of;
  }
};

static Result finish(bool isM, UINT16 res2, unsigned num_elements, unsigned len1, unsigned len2, UINT8 imm)
{
  Result r;
  memset(&r, 0, sizeof(r));
  r.res2 = res2;
  if (isM) {
    if (imm & 0x40) {
      if (num_elements == 8) {
        for (unsigned i = 0; i < 8; i++) { UINT16 v = (res2 & (1u << i)) ? 0xFFFF : 0; r.xmm0[2*i] = v & 0xFF; r.xmm0[2*i+1] = v >> 8; }
      } else {
        for (unsigned i = 0; i < 16; i++) r.xmm0[i] = (res2 & (1u << i)) ? 0xFF : 0x00;
      }
    } else {
      r.xmm0[0] = res2 & 0xFF;
      r.xmm0[1] = (res2 >> 8) & 0xFF;
    }
    r.index = -1;
  } else {
    int index;
    if (imm & 0x40) {
      for (index = (int)num_elements - 1; index >= 0; index--) if (res2 & (1u << index)) break;
      if (index < 0) index = (int)num_elements;
    } else {
      for (index = 0; index < (int)num_elements; index++) if (res2 & (1u << index)) break;
    }
    r.index = index;
  }
  r.cf = (res2 != 0);
  r.sf = (len1 < num_elements);
  r.zf = (len2 < num_elements);
  r.of = (res2 & 1) != 0;
  return r;
}

static Result run_oracle(bool isM, bool explicit_form, const Op &A, const Op &B, UINT8 imm, INT32 eax, INT32 edx)
{
  UINT8 BoolRes[16][16];
  oracle_compare_strings(BoolRes, A, B, imm);
  unsigned num_elements = (imm & 0x1) ? 8 : 16;
  unsigned len1, len2;
  if (explicit_form) { len1 = oracle_find_eos32(eax, imm); len2 = oracle_find_eos32(edx, imm); }
  else               { len1 = oracle_find_eos(A, imm);       len2 = oracle_find_eos(B, imm); }
  return finish(isM, oracle_aggregate(BoolRes, len1, len2, imm), num_elements, len1, len2, imm);
}

// ===========================================================================
// The code under test: the driver's own model (hw/emu/EmulatorPcmpxstr.h).
// ===========================================================================
static Result run_hv(bool isM, bool explicit_form, const Op &A, const Op &B, UINT8 imm, INT32 eax, INT32 edx)
{
  unsigned num_elements = PcmpxstrNumElements (imm);
  UINTN    len1, len2;

  if (explicit_form) {
    len1 = PcmpxstrExplicitLength (eax, imm);
    len2 = PcmpxstrExplicitLength (edx, imm);
  } else {
    len1 = PcmpxstrImplicitLength (A.b, imm);
    len2 = PcmpxstrImplicitLength (B.b, imm);
  }
  return finish(isM, PcmpxstrAggregate (A.b, B.b, imm, len1, len2), num_elements, len1, len2, imm);
}

// ===========================================================================
// Vector generation.
// ===========================================================================
static UINT32 g_state;
static UINT32 rnd(void) { g_state = g_state * 1103515245u + 12345u; return g_state >> 8; }

static void gen_operand(Op *o, unsigned salt)
{
  static const UINT8 alpha[] = { 0, 1, 2, 3, 0x7F, 0x80, 0xFE, 0xFF, 'a', 'b', 'c', 0x10, 0x20 };
  for (unsigned i = 0; i < 16; i++) {
    UINT32 v = rnd() ^ (salt * 2654435761u) ^ (i * 40503u);
    if ((v & 3) != 0) o->b[i] = alpha[(v >> 2) % sizeof(alpha)];
    else              o->b[i] = (UINT8)(v >> 8);
  }
  // A third of the operands look like NUL-terminated strings, which is what
  // makes the implicit-length paths (and R3/R4) reachable.
  if ((salt & 3) == 0) {
    unsigned n = rnd() % 16;
    for (unsigned i = n; i < 16; i++) o->b[i] = 0;
  }
}

static const INT32 g_lens[] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 32, -1, -2, -16 };

// ---------------------------------------------------------------------------
// KAT table emission.
// ---------------------------------------------------------------------------
static void emit_vector(FILE *f, unsigned form, UINT8 imm, int lenA, int lenB, const Op &A, const Op &B,
                        unsigned mode16 = 0)
{
  bool isM  = (form & 1) != 0;
  bool expl = (form & 2) != 0;
  Result r  = run_oracle(isM, expl, A, B, imm, lenA, lenB);
  unsigned flags = (r.cf ? 1u : 0u) | (r.zf ? 2u : 0u) | (r.sf ? 4u : 0u) | (r.of ? 8u : 0u);

  fprintf (f, "  { %u, %u, 0x%02x, %d, %d, 0x%04x, %u, 0x%02x,\n    {",
           form, mode16, imm, expl ? lenA : 0, expl ? lenB : 0, r.res2,
           (unsigned)(r.index < 0 ? 0 : r.index), flags);
  for (int i = 0; i < 16; i++) fprintf (f, "%s0x%02x", i ? "," : "", A.b[i]);
  fprintf (f, " },\n    {");
  for (int i = 0; i < 16; i++) fprintf (f, "%s0x%02x", i ? "," : "", B.b[i]);
  fprintf (f, " },\n    {");
  for (int i = 0; i < 16; i++) fprintf (f, "%s0x%02x", i ? "," : "", r.xmm0[i]);
  fprintf (f, " } },\n");
}

static int emit_kat(const char *path, bool neg_len)
{
  FILE *f = fopen (path, "wb");
  if (!f) { fprintf (stderr, "cannot write %s\n", path); return 1; }

  fprintf (f,
    "/** @file\n"
    "  PCMPxSTRx known-answer vectors.\n"
    "\n"
    "  GENERATED FILE - do not edit.  Emitted by scripts/pcmpxstr_diff.cc from the\n"
    "  Bochs oracle (bochs/cpu/sse_string.cc); every expected value below is what\n"
    "  that independent model computes for the same operands, imm8 and explicit\n"
    "  lengths.  The in-guest KAT runs these through the real emulator, so the\n"
    "  emulator is compared against a second implementation rather than against\n"
    "  hand-written expectations.\n"
    "\n"
    "  Rows: form (bit0 *M, bit1 explicit length), Mode16 (1 = run with the\n"
    "  16-bit decoder), imm8, EAX, EDX, IntRes2, ECX (*I forms),\n"
    "  CF|ZF<<1|SF<<2|OF<<3, A[16], B[16], XMM0 (*M forms).\n"
    "**/\n"
    "#ifndef EMULATOR_KAT_PCMPXSTR_H_\n"
    "#define EMULATOR_KAT_PCMPXSTR_H_\n\n"
    "typedef struct {\n"
    "  UINT8   Form;\n"
    "  UINT8   Mode16;\n"
    "  UINT8   Imm;\n"
    "  INT32   LenA;\n"
    "  INT32   LenB;\n"
    "  UINT16  Res2;\n"
    "  UINT8   Index;\n"
    "  UINT8   Flags;\n"
    "  UINT8   A[16];\n"
    "  UINT8   B[16];\n"
    "  UINT8   Xmm0[16];\n"
    "} PCM_PXSTR_KAT_VECTOR;\n\n");

  unsigned count = 4 * 256 + 6 + (neg_len ? 2 : 0) + 8 + 9;
  fprintf (f, "#define PCMPXSTR_KAT_COUNT  %u\n\n", count);
  fprintf (f, "STATIC CONST PCM_PXSTR_KAT_VECTOR  mPcmpxstrKat[PCMPXSTR_KAT_COUNT] = {\n");

  UINT32 saved = g_state;
  g_state = 0xC0FFEE42;
  for (unsigned form = 0; form < 4; form++) {
    for (unsigned imm = 0; imm < 256; imm++) {
      for (unsigned pair = 0; pair < 1; pair++) {
        Op A, B;
        static const int lens[] = { 0, 1, 2, 3, 4, 6, 8, 9, 12, 15, 16, 17 };
        int la = lens[(imm + pair) % 12];
        int lb = lens[(imm * 3 + pair * 5) % 12];
        gen_operand(&A, 0x1000 + imm * 8 + pair);
        gen_operand(&B, 0x2000 + imm * 8 + pair * 3);
        emit_vector(f, form, (UINT8)imm, la, lb, A, B);
      }
    }
  }
  g_state = saved;

  Op A, B;
  // R1: equal each, both strings equal and short.  Every bit whose A *and* B
  // element is past the end is set, so the MSB index is 15, not 2.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 'a'; A.b[1] = 'b'; A.b[2] = 'c';
  B.b[0] = 'a'; B.b[1] = 'b'; B.b[2] = 'c';
  emit_vector(f, 0, 0x4A, 0, 0, A, B);
  emit_vector(f, 1, 0x4A, 0, 0, A, B);
  // R2: word mode with negative polarity flips only the eight word lanes.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 0x41; A.b[2] = 0x42;
  B.b[0] = 0x41; B.b[2] = 0x43;
  emit_vector(f, 1, 0x15, 0, 0, A, B);
  emit_vector(f, 1, 0x35, 0, 0, A, B);
  // R3: equal ordered with an empty A sets every bit.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  B.b[0] = 'x'; B.b[1] = 'y'; B.b[2] = 'a'; B.b[3] = 'b';
  emit_vector(f, 1, 0x0C, 0, 0, A, B);
  //
  // R3b (v33 audit adjudication): explicit-length EQUAL_ORDERED with LenA = 0.
  // The audit claimed "returns all-ones; hardware returns 0 for all j".  The
  // all-ones result is what real hardware does: measured on an Intel Core
  // i7-4790 (Haswell, SSE4.2 present) with `_mm_cmpestri/`_mm_cmpestrm`,
  // LenA=0 / LenB=8 / imm8=0x0C gives index 0 and IntRes2 = 0xFFFF; polarity
  // 0x1C gives 0x0000, 0x2C gives 0xFFFF, 0x3C gives 0xFF00; word form
  // imm8=0x0D gives 0x00FF and 0x1D gives 0x0000.  These rows pin all four
  // polarities in both element sizes against the oracle so the claim cannot be
  // "fixed" into a regression later.
  //
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  for (int i = 0; i < 8; i++) B.b[i] = (UINT8)('A' + i);
  emit_vector(f, 2, 0x0C, 0, 8, A, B);    // ESTRI positive
  emit_vector(f, 3, 0x0C, 0, 8, A, B);    // ESTRM positive
  emit_vector(f, 2, 0x1C, 0, 8, A, B);    // negative
  emit_vector(f, 2, 0x2C, 0, 8, A, B);    // masked positive
  emit_vector(f, 2, 0x3C, 0, 8, A, B);    // masked negative
  // Word form: B = { 0x100, 0x101, ... }, LenA = 0.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  for (int i = 0; i < 8; i++) {
    B.b[2 * i]     = (UINT8)(0x00 + i);
    B.b[2 * i + 1] = 0x01;
  }
  emit_vector(f, 2, 0x0D, 0, 8, A, B);
  emit_vector(f, 2, 0x1D, 0, 8, A, B);
  emit_vector(f, 2, 0x2D, 0, 8, A, B);
  emit_vector(f, 2, 0x3D, 0, 8, A, B);
  // R4: equal ordered where the pattern runs off the end of B.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 'a'; A.b[1] = 'b'; A.b[2] = 'z'; A.b[3] = 'z';
  for (int i = 0; i < 14; i++) B.b[i] = 'x';
  B.b[14] = 'a'; B.b[15] = 'b';
  emit_vector(f, 1, 0x0C, 0, 0, A, B);
  if (neg_len) {
    // R5: EAX = EDX = -1 is length 1, not 16.  Equal each then sets bits 1..15
    // (both elements invalid), so the MSB index is 15 and SF/ZF are set.
    memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
    A.b[0] = 'a'; A.b[1] = 'a'; B.b[0] = 'a'; B.b[1] = 'a';
    emit_vector(f, 2, 0x48, -1, -1, A, B);
    emit_vector(f, 2, 0x48, -16, 17, A, B);
  }
  //
  // R6-R12: 16-bit-mode vectors (NV1).  In a 16-bit code segment the lengths
  // still come from the full EAX/EDX - Intel's pseudocode, and Bochs's
  // sse_string.cc, read EAX/EDX in every non-64-bit mode - and the index is
  // written to the full ECX.  The old code read AX/DX, so a length whose upper
  // half is non-zero (or whose low word looks negative) silently changed the
  // result.  The KAT runs these rows with EmulatorSetDecodeMode16(TRUE) and
  // checks the whole RCX, so both halves of the defect have a regression test.
  //
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  // R6: EAX=0x00010005 clamps to 16; AX would say 5.  A[6]='a' and B[1]='a':
  // the fixed emulation finds the match at index 1; the old one scans only
  // A[0..4], finds nothing (index 16, CF=0, SF=1).
  for (int i = 0; i < 16; i++) A.b[i] = 'x';
  A.b[6] = 'a';
  B.b[0] = 'q'; B.b[1] = 'a'; B.b[2] = 0;
  emit_vector(f, 2, 0x00, 0x00010005, 3, A, B, 1);   // ESTRI: index to ECX
  emit_vector(f, 3, 0x40, 0x00010005, 3, A, B, 1);   // ESTRM: mask to XMM0
  // R7: EAX=0x0001FFFF is +131071 -> 16; AX=0xFFFF would be -1 -> length 1.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 'x'; A.b[1] = 'a';
  B.b[0] = 'a';
  emit_vector(f, 2, 0x00, 0x0001FFFF, 1, A, B, 1);
  // R8: the B length carries the high half (EDX=0x00010005 -> 16 vs AX 5).
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 'a'; B.b[5] = 'a';
  emit_vector(f, 2, 0x00, 1, 0x00010005, A, B, 1);
  // R9: word form (imm8[0]=1): EAX=0x00010005 -> 16 words vs 5.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[12] = 'a'; B.b[0] = 'a';
  emit_vector(f, 2, 0x01, 0x00010005, 2, A, B, 1);
  // R10: negative full-32 length: -2 means 2 elements; the upper half must not
  // turn it into a huge positive count, and the stacked flags must match.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 'a'; A.b[1] = 'b'; B.b[0] = 'a';
  emit_vector(f, 2, 0x40, (int)0xFFFFFFFEu, 1, A, B, 1);
  // R11: no match at all: the index is still written as a full ECX (the KAT
  // checks that the upper 32 bits of the guest's RCX are zeroed).
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  emit_vector(f, 2, 0x41, 0, 0, A, B, 1);
  // R12: expanded word mask with both lengths carrying the high half.
  memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
  A.b[0] = 0x41; A.b[2] = 0x42; B.b[0] = 0x41; B.b[2] = 0x43;
  emit_vector(f, 3, 0x51, 0x00010005, 0x00010005, A, B, 1);
  fprintf(f, "};\n\n#endif\n");
  fclose(f);
  printf("wrote %s: %u vectors\n", path, count);
  return 0;
}

// ---------------------------------------------------------------------------
// The differential run: 4 forms x 256 imm8 x 16 operand/length pairs.
// ---------------------------------------------------------------------------
static int run_diff(void)
{
  unsigned total = 0, diff = 0;
  unsigned cat[16] = { 0 };
  Result first_oracle, first_hv;
  bool have_first = false;

  g_state = 0x5EED1234;
  for (unsigned form = 0; form < 4; form++) {
    bool isM = (form & 1) != 0;
    bool expl = (form & 2) != 0;
    for (unsigned imm = 0; imm < 256; imm++) {
      for (unsigned pair = 0; pair < 16; pair++) {
        Op A, B;
        gen_operand(&A, imm * 16 + pair);
        gen_operand(&B, imm * 16 + pair + 7);
        INT32 eax = g_lens[(pair + imm) & 15];
        INT32 edx = g_lens[(pair * 3 + imm) & 15];
        Result o = run_oracle(isM, expl, A, B, (UINT8)imm, eax, edx);
        Result h = run_hv(isM, expl, A, B, (UINT8)imm, eax, edx);
        total++;
        if (!(o == h)) {
          diff++;
          cat[((imm >> 2) & 3) * 4 + ((imm >> 4) & 3)]++;
          if (!have_first) { first_oracle = o; first_hv = h; have_first = true; }
        }
      }
    }
  }

  static const char *names[4] = { "equal-any", "ranges", "equal-each", "equal-ordered" };
  printf("vectors: %u\n", total);
  printf("divergent: %u (%.1f%%)\n", diff, 100.0 * diff / total);
  for (unsigned op = 0; op < 4; op++) {
    printf("  %-14s pos=%u neg=%u maskpos=%u maskneg=%u\n", names[op],
           cat[op * 4 + 0], cat[op * 4 + 1], cat[op * 4 + 2], cat[op * 4 + 3]);
  }
  if (diff) {
    printf("first: oracle res2=0x%04x idx=%d cf=%d zf=%d sf=%d of=%d | hv res2=0x%04x idx=%d cf=%d zf=%d sf=%d of=%d\n",
           first_oracle.res2, first_oracle.index, first_oracle.cf, first_oracle.zf,
           first_oracle.sf, first_oracle.of,
           first_hv.res2, first_hv.index, first_hv.cf, first_hv.zf, first_hv.sf, first_hv.of);
  }
  printf("RESULT: %s\n", diff == 0 ? "PASS - the driver model matches the Bochs oracle"
                                  : "FAIL - the driver model diverges from the oracle");
  return diff == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// The 16-bit-mode differential (NV1).  The driver model is exercised through
// an explicit 16-bit segment: the old defect read AX/DX, while the hardware
// (and Bochs) read EAX/EDX in every non-64-bit mode.  Both models are run
// against the oracle so the report shows the defect and its absence.
// ---------------------------------------------------------------------------
static Result run_hv_old_mode16(bool isM, const Op &A, const Op &B, UINT8 imm, INT32 eax, INT32 edx)
{
  unsigned num_elements = PcmpxstrNumElements (imm);
  UINTN    len1 = PcmpxstrExplicitLength ((INT32)(INT16)(eax & 0xFFFF), imm);
  UINTN    len2 = PcmpxstrExplicitLength ((INT32)(INT16)(edx & 0xFFFF), imm);
  return finish(isM, PcmpxstrAggregate (A.b, B.b, imm, len1, len2), num_elements, len1, len2, imm);
}

static const INT32 g_lens16[] = {
  0, 1, 5, 16, 17, 0x00010005, 0x00010010, 0x0001FFFF,
  0x00008000, -1, -2, -16, -17, 0x7FFFFFFF
};

static int run_diff_mode16(void)
{
  unsigned total = 0, diff_old = 0, diff_fixed = 0;

  g_state = 0x16B17E5u;
  for (unsigned form = 2; form < 4; form++) {
    bool isM = (form & 1) != 0;
    bool expl = true;                     // forms 2/3 are the explicit-length ones
    for (unsigned imm = 0; imm < 256; imm++) {
      for (unsigned pair = 0; pair < 16; pair++) {
        Op A, B;
        gen_operand(&A, imm * 16 + pair + 0x3000);
        gen_operand(&B, imm * 16 + pair + 0x4000);
        INT32 eax = g_lens16[(pair + imm) % (sizeof(g_lens16) / sizeof(g_lens16[0]))];
        INT32 edx = g_lens16[(pair * 5 + imm) % (sizeof(g_lens16) / sizeof(g_lens16[0]))];
        Result o  = run_oracle(isM, expl, A, B, (UINT8)imm, eax, edx);
        Result hf = run_hv(isM, expl, A, B, (UINT8)imm, eax, edx);
        Result ho = run_hv_old_mode16(isM, A, B, (UINT8)imm, eax, edx);
        total++;
        if (!(o == ho)) diff_old++;
        if (!(o == hf)) diff_fixed++;
      }
    }
  }

  printf("mode16 vectors: %u (explicit forms, lengths with high-half values)\n", total);
  printf("mode16 divergent with the old AX/DX read: %u\n", diff_old);
  printf("mode16 divergent after the NV1 fix (EAX/EDX): %u\n", diff_fixed);
  return diff_fixed == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
  if (argc > 2 && strcmp(argv[1], "--emit-kat") == 0) {
    return emit_kat(argv[2], argc > 3 && strcmp(argv[3], "--neg") == 0);
  }
  int rc = run_diff();
  int rc16 = run_diff_mode16();
  return (rc == 0 && rc16 == 0) ? 0 : 1;
}
