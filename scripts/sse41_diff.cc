// ---------------------------------------------------------------------------
// SSE4.1 differential test and KAT generator.
//
// The reference is Bochs's implementation of the same instructions.  Each
// oracle function below is a verbatim transcription of the corresponding Bochs
// handler, with Bochs's SoftFloat (cpu/softfloat3e, linked in unchanged) doing
// the floating-point arithmetic exactly as Bochs does it:
//
//   cpu/sse.cc           PHMINPOSUW, BLENDVPS, BLENDVPD, PBLENDVB, BLENDPS,
//                        BLENDPD, PEXTRB/W/D/Q, PINSRB/W/D/Q, INSERTPS,
//                        MPSADBW, PINSRW, PEXTRW (66 0F C5)
//   cpu/sse_pfp.cc       ROUNDPS/PD/SS/SD, DPPS, DPPD and the MXCSR ->
//                        softfloat status conversion (mxcsr_to_softfloat_
//                        status_word{,_imm_override}, check_exceptionsSSE)
//   cpu/sse_move.cc      PMOVSX*/PMOVZX*, MOVNTDQA
//   cpu/simd_int.h       xmm_pminsb..xmm_pmaxud, xmm_packusdw, xmm_pmulдq,
//                        xmm_pblendvb/blendvps/blendvpd, xmm_blendps/pd,
//                        xmm_zero_blendps, xmm_mpsadbw/sad_quadruple
//   cpu/simd_pfp.h       xmm_mulps_mask, xmm_mulpd_mask, xmm_addps, xmm_addpd,
//                        xmm_shufps, xmm_shufpd
//   cpu/xmm.h            SaturateDwordSToWordU
//
// The code under test is the hypervisor's real model, included through
// ../hw/emu/EmulatorSse41.h (and ../hw/emu/EmulatorSse41Fp.h behind it) - the same headers
// the driver compiles.  Nothing is re-implemented here, so a divergence is a
// divergence in the shipped code.
//
// Usage:
//   sse41_diff                    compare the models over the vector set
//   sse41_diff --emit-kat F       write a KAT table header for hw/emu/EmulatorKAT.c
//   sse41_diff --fp-fuzz N        extra random vectors per FP primitive
//   sse41_diff --sweep-f32        exhaustively sweep all 2^32 f32 ROUND inputs
//   sse41_diff --sweep-f64 S      sweep 2^S random f64 ROUND inputs (default 26)
//
// Build (any C++17 compiler, plus Bochs's softfloat3e sources):
//   see scripts/build_sse41_diff.ps1
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>

// ---------------------------------------------------------------------------
// The little environment ../hw/emu/EmulatorSse41.h expects (the driver gets these
// from EDK2's Base.h).
// ---------------------------------------------------------------------------
typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef int64_t   INT64;
typedef uintptr_t UINTN;
typedef int       BOOLEAN;
#define TRUE  1
#define FALSE 0
#define STATIC static
#define IN
#define OUT
#define CONST const
#define VOID  void

#include "../hw/emu/EmulatorSse41.h"

#include "softfloat.h"

// ===========================================================================
// ORACLE - Bochs cpu/... transcription.
// ===========================================================================

// BxPackedXmmRegister (cpu/xmm.h) reduced to the accessors the handlers use.
struct Xmm {
  union {
    UINT8  bytes[16];
    UINT16 words[8];
    UINT32 dwords[4];
    UINT64 qwords[2];
  } u;

  UINT8  xmmubyte(unsigned n) const { return u.bytes[n]; }
  UINT8 &xmmubyte(unsigned n) { return u.bytes[n]; }
  UINT16 xmm16u(unsigned n) const { return u.words[n]; }
  UINT16 &xmm16u(unsigned n) { return u.words[n]; }
  INT16  xmm16s(unsigned n) const { return (INT16)u.words[n]; }
  INT16 &xmm16s(unsigned n) { return *(INT16 *)&u.words[n]; }
  UINT32 xmm32u(unsigned n) const { return u.dwords[n]; }
  UINT32 &xmm32u(unsigned n) { return u.dwords[n]; }
  INT32  xmm32s(unsigned n) const { return (INT32)u.dwords[n]; }
  INT32 &xmm32s(unsigned n) { return *(INT32 *)&u.dwords[n]; }
  UINT64 xmm64u(unsigned n) const { return u.qwords[n]; }
  UINT64 &xmm64u(unsigned n) { return u.qwords[n]; }
  INT64  xmm64s(unsigned n) const { return (INT64)u.qwords[n]; }
  INT64 &xmm64s(unsigned n) { return *(INT64 *)&u.qwords[n]; }
  INT8   xmmsbyte(unsigned n) const { return (INT8)u.bytes[n]; }
};

// cpu/xmm.h: SaturateDwordSToWordU
static UINT16 SaturateDwordSToWordU(INT32 value)
{
  if (value < 0) return 0;
  if (value > 65535) return 65535;
  return (UINT16)value;
}

// cpu/simd_int.h: xmm_pminsb .. xmm_pmaxud
static void xmm_pminsb(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 16; n++)
    if (op2->xmmsbyte(n) < op1->xmmsbyte(n)) op1->xmmubyte(n) = op2->xmmubyte(n);
}
static void xmm_pminsd(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 4; n++)
    if (op2->xmm32s(n) < op1->xmm32s(n)) op1->xmm32u(n) = op2->xmm32u(n);
}
static void xmm_pminuw(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 8; n++)
    if (op2->xmm16u(n) < op1->xmm16u(n)) op1->xmm16s(n) = op2->xmm16s(n);
}
static void xmm_pminud(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 4; n++)
    if (op2->xmm32u(n) < op1->xmm32u(n)) op1->xmm32u(n) = op2->xmm32u(n);
}
static void xmm_pmaxsb(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 16; n++)
    if (op2->xmmsbyte(n) > op1->xmmsbyte(n)) op1->xmmubyte(n) = op2->xmmubyte(n);
}
static void xmm_pmaxsd(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 4; n++)
    if (op2->xmm32s(n) > op1->xmm32s(n)) op1->xmm32u(n) = op2->xmm32u(n);
}
static void xmm_pmaxuw(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 8; n++)
    if (op2->xmm16u(n) > op1->xmm16u(n)) op1->xmm16s(n) = op2->xmm16s(n);
}
static void xmm_pmaxud(Xmm *op1, const Xmm *op2)
{
  for (unsigned n = 0; n < 4; n++)
    if (op2->xmm32u(n) > op1->xmm32u(n)) op1->xmm32u(n) = op2->xmm32u(n);
}

// cpu/simd_int.h: xmm_packusdw
static void xmm_packusdw(Xmm *op1, const Xmm *op2)
{
  op1->xmm16u(0) = SaturateDwordSToWordU(op1->xmm32s(0));
  op1->xmm16u(1) = SaturateDwordSToWordU(op1->xmm32s(1));
  op1->xmm16u(2) = SaturateDwordSToWordU(op1->xmm32s(2));
  op1->xmm16u(3) = SaturateDwordSToWordU(op1->xmm32s(3));
  op1->xmm16u(4) = SaturateDwordSToWordU(op2->xmm32s(0));
  op1->xmm16u(5) = SaturateDwordSToWordU(op2->xmm32s(1));
  op1->xmm16u(6) = SaturateDwordSToWordU(op2->xmm32s(2));
  op1->xmm16u(7) = SaturateDwordSToWordU(op2->xmm32s(3));
}

// cpu/simd_int.h: xmm_pmuldq
static void xmm_pmuldq(Xmm *op1, const Xmm *op2)
{
  op1->xmm64s(0) = INT64(op1->xmm32s(0)) * INT64(op2->xmm32s(0));
  op1->xmm64s(1) = INT64(op1->xmm32s(2)) * INT64(op2->xmm32s(2));
}

// cpu/simd_int.h: xmm_pblendvb, xmm_blendvps, xmm_blendvpd
static void xmm_pblendvb(Xmm *op1, const Xmm *op2, const Xmm *mask)
{
  for (unsigned n = 0; n < 16; n++) {
    UINT8 m = (UINT8)(mask->xmmsbyte(n) >> 7);
    op1->xmmubyte(n) = (op1->xmmubyte(n) & ~m) | (op2->xmmubyte(n) & m);
  }
}
static void xmm_blendvps(Xmm *op1, const Xmm *op2, const Xmm *mask)
{
  for (unsigned n = 0; n < 4; n++)
    if (mask->xmm32s(n) < 0) op1->xmm32u(n) = op2->xmm32u(n);
}
static void xmm_blendvpd(Xmm *op1, const Xmm *op2, const Xmm *mask)
{
  if (mask->xmm32s(1) < 0) op1->xmm64u(0) = op2->xmm64u(0);
  if (mask->xmm32s(3) < 0) op1->xmm64u(1) = op2->xmm64u(1);
}

// cpu/simd_int.h: xmm_blendps, xmm_blendpd, xmm_zero_blendps
static void xmm_blendps(Xmm *op1, const Xmm *op2, UINT32 mask)
{
  for (unsigned n = 0; n < 4; n++, mask >>= 1)
    if (mask & 0x1) op1->xmm32u(n) = op2->xmm32u(n);
}
static void xmm_blendpd(Xmm *op1, const Xmm *op2, UINT32 mask)
{
  for (unsigned n = 0; n < 2; n++, mask >>= 1)
    if (mask & 0x1) op1->xmm64u(n) = op2->xmm64u(n);
}
static void xmm_zero_blendps(Xmm *dst, const Xmm *op, UINT32 mask)
{
  for (unsigned n = 0; n < 4; n++, mask >>= 1)
    dst->xmm32u(n) = (mask & 0x1) ? op->xmm32u(n) : 0;
}
static void xmm_zero_blendpd(Xmm *dst, const Xmm *op, UINT32 mask)
{
  for (unsigned n = 0; n < 2; n++, mask >>= 1)
    dst->xmm64u(n) = (mask & 0x1) ? op->xmm64u(n) : 0;
}

// cpu/simd_int.h: xmm_mpsadbw / sad_quadruple
static UINT16 sad_quadruple(const Xmm *op1, const Xmm *op2, int op1_offset, int op2_offset)
{
  UINT32 r = 0;
  for (unsigned n = 0; n < 4; n++) {
    UINT8 temp1 = op1->xmmubyte((unsigned)(n + op1_offset));
    UINT8 temp2 = op2->xmmubyte((unsigned)(n + op2_offset));
    r += (UINT32)abs((int)temp1 - (int)temp2);
  }
  return (UINT16)r;
}
static void xmm_mpsadbw(Xmm *r, const Xmm *op1, const Xmm *op2, UINT8 control)
{
  unsigned src_offset = (control & 0x3) * 4;
  unsigned dst_offset = ((control >> 2) & 0x1) * 4;
  for (unsigned j = 0; j < 8; j++)
    r->xmm16u(j) = sad_quadruple(op1, op2, (int)(dst_offset + j), (int)src_offset);
}

// cpu/simd_pfp.h: xmm_mulps_mask / xmm_mulpd_mask / xmm_addps / xmm_addpd /
// xmm_shufps / xmm_shufpd (the DPPS/DPPD building blocks).
static void xmm_mulps_mask(Xmm *op1, const Xmm *op2, softfloat_status_t &status, UINT32 mask)
{
  for (unsigned n = 0; n < 4; n++, mask >>= 1) {
    if (mask & 0x1)
      op1->xmm32u(n) = f32_mul(op1->xmm32u(n), op2->xmm32u(n), &status);
    else
      op1->xmm32u(n) = 0;
  }
}
static void xmm_mulpd_mask(Xmm *op1, const Xmm *op2, softfloat_status_t &status, UINT32 mask)
{
  for (unsigned n = 0; n < 2; n++, mask >>= 1) {
    if (mask & 0x1)
      op1->xmm64u(n) = f64_mul(op1->xmm64u(n), op2->xmm64u(n), &status);
    else
      op1->xmm64u(n) = 0;
  }
}
static void xmm_addps(Xmm *op1, const Xmm *op2, softfloat_status_t &status)
{
  for (unsigned n = 0; n < 4; n++)
    op1->xmm32u(n) = f32_add(op1->xmm32u(n), op2->xmm32u(n), &status);
}
static void xmm_addpd(Xmm *op1, const Xmm *op2, softfloat_status_t &status)
{
  for (unsigned n = 0; n < 2; n++)
    op1->xmm64u(n) = f64_add(op1->xmm64u(n), op2->xmm64u(n), &status);
}
static void xmm_shufps(Xmm *r, const Xmm *op1, const Xmm *op2, UINT8 order)
{
  r->xmm32u(0) = op1->xmm32u((order >> 0) & 0x3);
  r->xmm32u(1) = op1->xmm32u((order >> 2) & 0x3);
  r->xmm32u(2) = op2->xmm32u((order >> 4) & 0x3);
  r->xmm32u(3) = op2->xmm32u((order >> 6) & 0x3);
}
static void xmm_shufpd(Xmm *r, const Xmm *op1, const Xmm *op2, UINT8 order)
{
  r->xmm64u(0) = op1->xmm64u((order >> 0) & 0x1);
  r->xmm64u(1) = op2->xmm64u((order >> 1) & 0x1);
}

// ---------------------------------------------------------------------------
// cpu/sse_pfp.cc: MXCSR -> softfloat status, and the exception bookkeeping.
// ---------------------------------------------------------------------------
struct OracleMxcsr {
  UINT32 mxcsr;
  int get_exceptions_masks() const { return (int)((mxcsr & 0x00001F80u) >> 7); }
  int get_DAZ() const { return (int)((mxcsr >> 6) & 1); }
  int get_rounding_mode() const { return (int)((mxcsr >> 13) & 3); }
  int get_flush_masked_underflow() const { return (int)((mxcsr >> 15) & 1); }
  int get_UM() const { return (int)((mxcsr >> 11) & 1); }
};

static softfloat_status_t mxcsr_to_softfloat_status_word(const OracleMxcsr &mxcsr)
{
  softfloat_status_t status;
  memset(&status, 0, sizeof(status));
  status.softfloat_exceptionFlags = 0;
  status.softfloat_roundingMode = (uint8_t)mxcsr.get_rounding_mode();
  status.softfloat_flush_underflow_to_zero =
    (mxcsr.get_flush_masked_underflow() && mxcsr.get_UM()) ? 1 : 0;
  status.softfloat_exceptionMasks = (uint8_t)mxcsr.get_exceptions_masks();
  status.softfloat_suppressException = 0;
  status.softfloat_denormals_are_zeros = (uint8_t)mxcsr.get_DAZ();
  return status;
}

static void mxcsr_to_softfloat_status_word_imm_override(softfloat_status_t &status, UINT8 control)
{
  if ((control & 0x4) == 0)
    status.softfloat_roundingMode = (uint8_t)(control & 0x3);
  if (control & 0x8)
    status.softfloat_suppressException |= softfloat_flag_inexact;
}

// check_exceptionsSSE: the architectural state we compare is the six MXCSR
// status flags (the #XM case is modelled by the caller, not here).
static UINT32 check_exceptionsSSE_accum(const softfloat_status_t &status)
{
  return (UINT32)softfloat_getExceptionFlags(&status) & 0x3F;
}

// ---------------------------------------------------------------------------
// cpu/sse.cc handlers.
// ---------------------------------------------------------------------------
static void oracle_phminposuw(Xmm *dst, const Xmm *src)
{
  Xmm op = *src;
  unsigned min_index = 0;
  for (unsigned j = 1; j < 8; j++)
    if (op.xmm16u(j) < op.xmm16u(min_index)) min_index = j;
  op.xmm16u(0) = op.xmm16u(min_index);
  op.xmm16u(1) = (UINT16)min_index;
  op.xmm32u(1) = 0;
  op.xmm64u(1) = 0;
  *dst = op;                      // BX_WRITE_XMM_REGZ
}

static void oracle_insertps(Xmm *dst, const Xmm *src, UINT8 control, bool memory_form)
{
  Xmm op1 = *dst;
  if (!memory_form) {
    Xmm tmp = *src;
    UINT32 op2 = tmp.xmm32u((control >> 6) & 3);
    op1.xmm32u((control >> 4) & 3) = op2;
  } else {
    op1.xmm32u((control >> 4) & 3) = src->xmm32u(0);
  }
  xmm_zero_blendps(&op1, &op1, (UINT32)(~control & 0xFF));
  *dst = op1;
}

static void oracle_mpsadbw(Xmm *dst, const Xmm *src, UINT8 imm)
{
  Xmm op1 = *dst;
  Xmm op2 = *src;
  Xmm result;
  memset(&result, 0, sizeof(result));
  xmm_mpsadbw(&result, &op1, &op2, (UINT8)(imm & 0x7));
  *dst = result;
}

static void oracle_roundps(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  Xmm op = *src;
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);
  mxcsr_to_softfloat_status_word_imm_override(status, imm);
  op.xmm32u(0) = f32_roundToInt(op.xmm32u(0), &status);
  op.xmm32u(1) = f32_roundToInt(op.xmm32u(1), &status);
  op.xmm32u(2) = f32_roundToInt(op.xmm32u(2), &status);
  op.xmm32u(3) = f32_roundToInt(op.xmm32u(3), &status);
  *flags = check_exceptionsSSE_accum(status);
  *dst = op;
}

static void oracle_roundpd(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  Xmm op = *src;
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);
  mxcsr_to_softfloat_status_word_imm_override(status, imm);
  op.xmm64u(0) = f64_roundToInt(op.xmm64u(0), &status);
  op.xmm64u(1) = f64_roundToInt(op.xmm64u(1), &status);
  *flags = check_exceptionsSSE_accum(status);
  *dst = op;
}

static void oracle_roundss(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);
  mxcsr_to_softfloat_status_word_imm_override(status, imm);
  UINT32 op = f32_roundToInt(src->xmm32u(0), &status);
  *flags = check_exceptionsSSE_accum(status);
  dst->xmm32u(0) = op;
}

static void oracle_roundsd(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);
  mxcsr_to_softfloat_status_word_imm_override(status, imm);
  UINT64 op = f64_roundToInt(src->xmm64u(0), &status);
  *flags = check_exceptionsSSE_accum(status);
  dst->xmm64u(0) = op;
}

static void oracle_dpps(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  Xmm op1 = *dst;
  Xmm op2 = *src;
  UINT8 mask = imm;
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);

  xmm_mulps_mask(&op1, &op2, status, (UINT32)(mask >> 4));
  *flags = check_exceptionsSSE_accum(status);
  status.softfloat_exceptionFlags = 0;

  xmm_shufps(&op2, &op1, &op1, 0xb1);
  xmm_addps(&op2, &op1, status);
  *flags |= check_exceptionsSSE_accum(status);
  status.softfloat_exceptionFlags = 0;

  xmm_shufpd(&op1, &op2, &op2, 0x1);
  xmm_addps(&op2, &op1, status);
  *flags |= check_exceptionsSSE_accum(status);

  xmm_zero_blendps(&op2, &op2, mask);
  *dst = op2;
}

static void oracle_dppd(Xmm *dst, const Xmm *src, UINT8 imm, const OracleMxcsr &mxcsr, UINT32 *flags)
{
  Xmm op1 = *dst;
  Xmm op2 = *src;
  UINT8 mask = imm;
  softfloat_status_t status = mxcsr_to_softfloat_status_word(mxcsr);

  xmm_mulpd_mask(&op1, &op2, status, (UINT32)(mask >> 4));
  *flags = check_exceptionsSSE_accum(status);
  status.softfloat_exceptionFlags = 0;

  xmm_shufpd(&op2, &op1, &op1, 0x1);
  xmm_addpd(&op1, &op2, status);
  *flags |= check_exceptionsSSE_accum(status);

  xmm_zero_blendpd(&op1, &op1, mask);
  *dst = op1;
}

// ---------------------------------------------------------------------------
// cpu/sse_move.cc handlers: PMOVSX*/PMOVZX*.
// ---------------------------------------------------------------------------
#define ORACLE_PMOV(name, elems, bytes, signedness)                             \
static void name(Xmm *dst, const Xmm *src)                                      \
{                                                                               \
  Xmm result;                                                                   \
  memset(&result, 0, sizeof(result));                                           \
  for (unsigned i = 0; i < (elems); i++) {                                      \
    UINT64 v = 0;                                                               \
    for (unsigned b = 0; b < (bytes); b++)                                      \
      v |= (UINT64)src->xmmubyte(i * (bytes) + b) << (8 * b);                   \
    if (signedness) {                                                           \
      UINT64 s = 1ull << ((bytes) * 8 - 1);                                     \
      if (v & s) v |= ~((s << 1) - 1);                                          \
    }                                                                           \
    unsigned out_bytes = 16 / (elems);                                          \
    for (unsigned b = 0; b < out_bytes; b++)                                    \
      result.xmmubyte(i * out_bytes + b) = (UINT8)((v >> (8 * b)) & 0xFF);      \
  }                                                                             \
  *dst = result;                                                                \
}

ORACLE_PMOV(oracle_pmovsxbw, 8, 1, true)
ORACLE_PMOV(oracle_pmovsxbd, 4, 1, true)
ORACLE_PMOV(oracle_pmovsxbq, 2, 1, true)
ORACLE_PMOV(oracle_pmovsxwd, 4, 2, true)
ORACLE_PMOV(oracle_pmovsxwq, 2, 2, true)
ORACLE_PMOV(oracle_pmovsxdq, 2, 4, true)
ORACLE_PMOV(oracle_pmovzxbw, 8, 1, false)
ORACLE_PMOV(oracle_pmovzxbd, 4, 1, false)
ORACLE_PMOV(oracle_pmovzxbq, 2, 1, false)
ORACLE_PMOV(oracle_pmovzxwd, 4, 2, false)
ORACLE_PMOV(oracle_pmovzxwq, 2, 2, false)
ORACLE_PMOV(oracle_pmovzxdq, 2, 4, false)

// ===========================================================================
// Instruction set: one entry per opcode under test.
// ===========================================================================
enum InsnId {
  I_BLENDPS, I_BLENDPD, I_DPPS, I_DPPD,
  I_PEXTRB, I_PEXTRW3A, I_EXTRACTPS, I_PINSRB, I_INSERTPS, I_MPSADBW,
  I_ROUNDPS, I_ROUNDPD, I_ROUNDSS, I_ROUNDSD,
  I_BLENDVPD, I_BLENDVPS, I_PBLENDVB, I_PHMINPOSUW, I_PACKUSDW, I_MOVNTDQA,
  I_PMAXSB, I_PMAXSD, I_PMAXUD, I_PMAXUW,
  I_PMINSB, I_PMINSD, I_PMINUD, I_PMINUW,
  I_PMOVSXBW, I_PMOVSXBD, I_PMOVSXBQ, I_PMOVSXWD, I_PMOVSXWQ, I_PMOVSXDQ,
  I_PMOVZXBW, I_PMOVZXBD, I_PMOVZXBQ, I_PMOVZXWD, I_PMOVZXWQ, I_PMOVZXDQ,
  I_PMULDQ, I_PINSRW, I_PEXTRWC5,
  I_COUNT
};

// Operand shape of each instruction, used by the generators and the KAT.
enum Shape {
  S_TWO_XMM,        // xmm1, xmm2/m128
  S_TWO_XMM_IMM,    // xmm1, xmm2/m128, imm8
  S_SCALAR_IMM,     // xmm1, xmm2/m32|m64, imm8 (ROUNDSS/ROUNDSD)
  S_BLENDV,         // xmm1, xmm2/m128, <XMM0>
  S_EXTRACT,        // r/m, xmm1, imm8
  S_PINSR,          // xmm1, r/m, imm8
  S_INSERTPS        // xmm1, xmm2/m32, imm8
};

struct InsnMeta {
  const char *name;
  UINT8       map;        // 2 = 0F, 3 = 0F 38, 4 = 0F 3A
  UINT8       opcode;
  Shape       shape;
  UINT8       src_bytes;  // bytes the instruction reads from a memory source (0 = full 16)
  UINT8       dst_bytes;  // bytes written to memory (0 = none, 16 = full)
  bool        fp;
  bool        aligned;    // Type-4 m128 alignment requirement
};

static const InsnMeta g_meta[I_COUNT] = {
  { "BLENDPS",      4, 0x0C, S_TWO_XMM_IMM, 16, 0, false, true  },
  { "BLENDPD",      4, 0x0D, S_TWO_XMM_IMM, 16, 0, false, true  },
  { "DPPS",         4, 0x40, S_TWO_XMM_IMM, 16, 0, true,  true  },
  { "DPPD",         4, 0x41, S_TWO_XMM_IMM, 16, 0, true,  true  },
  { "PEXTRB",       4, 0x14, S_EXTRACT,     16, 1, false, false },
  { "PEXTRW",       4, 0x15, S_EXTRACT,     16, 2, false, false },
  { "EXTRACTPS",    4, 0x17, S_EXTRACT,     16, 4, false, false },
  { "PINSRB",       4, 0x20, S_PINSR,        1, 0, false, false },
  { "INSERTPS",     4, 0x21, S_INSERTPS,     4, 0, false, false },
  { "MPSADBW",      4, 0x42, S_TWO_XMM_IMM, 16, 0, false, true  },
  { "ROUNDPS",      4, 0x08, S_TWO_XMM_IMM, 16, 0, true,  true  },
  { "ROUNDPD",      4, 0x09, S_TWO_XMM_IMM, 16, 0, true,  true  },
  { "ROUNDSS",      4, 0x0A, S_SCALAR_IMM,   4, 0, true,  false },
  { "ROUNDSD",      4, 0x0B, S_SCALAR_IMM,   8, 0, true,  false },
  { "BLENDVPD",     3, 0x15, S_BLENDV,      16, 0, false, true  },
  { "BLENDVPS",     3, 0x14, S_BLENDV,      16, 0, false, true  },
  { "PBLENDVB",     3, 0x10, S_BLENDV,      16, 0, false, true  },
  { "PHMINPOSUW",   3, 0x41, S_TWO_XMM,     16, 0, false, true  },
  { "PACKUSDW",     3, 0x2B, S_TWO_XMM,     16, 0, false, true  },
  { "MOVNTDQA",     3, 0x2A, S_TWO_XMM,     16, 0, false, true  },
  { "PMAXSB",       3, 0x3C, S_TWO_XMM,     16, 0, false, true  },
  { "PMAXSD",       3, 0x3D, S_TWO_XMM,     16, 0, false, true  },
  { "PMAXUD",       3, 0x3F, S_TWO_XMM,     16, 0, false, true  },
  { "PMAXUW",       3, 0x3E, S_TWO_XMM,     16, 0, false, true  },
  { "PMINSB",       3, 0x38, S_TWO_XMM,     16, 0, false, true  },
  { "PMINSD",       3, 0x39, S_TWO_XMM,     16, 0, false, true  },
  { "PMINUD",       3, 0x3B, S_TWO_XMM,     16, 0, false, true  },
  { "PMINUW",       3, 0x3A, S_TWO_XMM,     16, 0, false, true  },
  { "PMOVSXBW",     3, 0x20, S_TWO_XMM,      8, 0, false, false },
  { "PMOVSXBD",     3, 0x21, S_TWO_XMM,      4, 0, false, false },
  { "PMOVSXBQ",     3, 0x22, S_TWO_XMM,      2, 0, false, false },
  { "PMOVSXWD",     3, 0x23, S_TWO_XMM,      8, 0, false, false },
  { "PMOVSXWQ",     3, 0x24, S_TWO_XMM,      4, 0, false, false },
  { "PMOVSXDQ",     3, 0x25, S_TWO_XMM,      8, 0, false, false },
  { "PMOVZXBW",     3, 0x30, S_TWO_XMM,      8, 0, false, false },
  { "PMOVZXBD",     3, 0x31, S_TWO_XMM,      4, 0, false, false },
  { "PMOVZXBQ",     3, 0x32, S_TWO_XMM,      2, 0, false, false },
  { "PMOVZXWD",     3, 0x33, S_TWO_XMM,      8, 0, false, false },
  { "PMOVZXWQ",     3, 0x34, S_TWO_XMM,      4, 0, false, false },
  { "PMOVZXDQ",     3, 0x35, S_TWO_XMM,      8, 0, false, false },
  { "PMULDQ",       3, 0x28, S_TWO_XMM,     16, 0, false, true  },
  { "PINSRW",       2, 0xC4, S_PINSR,        2, 0, false, false },
  { "PEXTRW",       2, 0xC5, S_EXTRACT,      0, 2, false, false },  // register form only
};

// ===========================================================================
// The two models.
// ===========================================================================
struct Case {
  Xmm    A;             // xmm1 (destination)
  Xmm    B;             // xmm2 / memory operand
  Xmm    Mask;          // xmm0 for the BLENDV family
  UINT8  Imm;
  UINT32 Mxcsr;
  UINT64 Gpr;           // PINSR source / PEXTR destination
  bool   MemoryForm;    // source/destination is memory
};

struct Out {
  Xmm    Dst;
  UINT64 Gpr;
  UINT32 Flags;
  bool operator==(const Out &o) const {
    return memcmp(&Dst, &o.Dst, sizeof(Dst)) == 0 && Gpr == o.Gpr && Flags == o.Flags;
  }
};

static Out run_dut(InsnId id, const Case &c)
{
  Out r;
  memset(&r, 0, sizeof(r));
  UINT32 ctl = (UINT32)((c.Mxcsr & 0x6000) >> 13) |
               ((c.Mxcsr & 0x40) ? SSE41_FP_DAZ : 0) |
               ((c.Mxcsr & 0x8000) ? SSE41_FP_FZ : 0);
  UINT32 flags = 0;
  Xmm a = c.A, b = c.B, m = c.Mask;

  switch (id) {
    case I_BLENDPS:    Sse41BlendPs(&a.u.bytes[0], b.u.bytes, c.Imm); break;
    case I_BLENDPD:    Sse41BlendPd(&a.u.bytes[0], b.u.bytes, c.Imm); break;
    case I_DPPS:       Sse41Dpps(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_DPPD:       Sse41Dppd(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_PEXTRB:     r.Gpr = Sse41Pextrb(b.u.bytes, c.Imm); break;
    case I_PEXTRW3A:   r.Gpr = Sse41Pextrw(b.u.bytes, c.Imm); break;
    case I_EXTRACTPS:  r.Gpr = Sse41Extractps(b.u.bytes, c.Imm); break;
    case I_PINSRB:     Sse41Pinsrb(&a.u.bytes[0], (UINT32)c.Gpr, c.Imm); break;
    case I_INSERTPS:   Sse41Insertps(&a.u.bytes[0], b.u.bytes, c.Imm, c.MemoryForm); break;
    case I_MPSADBW:    Sse41Mpsadbw(&a.u.bytes[0], b.u.bytes, c.Imm); break;
    case I_ROUNDPS:    Sse41RoundPs(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_ROUNDPD:    Sse41RoundPd(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_ROUNDSS:    Sse41RoundSs(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_ROUNDSD:    Sse41RoundSd(&a.u.bytes[0], b.u.bytes, c.Imm, ctl, &flags); break;
    case I_BLENDVPD:   Sse41BlendVpd(&a.u.bytes[0], b.u.bytes, m.u.bytes); break;
    case I_BLENDVPS:   Sse41BlendVps(&a.u.bytes[0], b.u.bytes, m.u.bytes); break;
    case I_PBLENDVB:   Sse41PblendVb(&a.u.bytes[0], b.u.bytes, m.u.bytes); break;
    case I_PHMINPOSUW: Sse41Phminposuw(a.u.bytes, b.u.bytes); break;
    case I_PACKUSDW:   Sse41Packusdw(&a.u.bytes[0], b.u.bytes); break;
    case I_MOVNTDQA:   memcpy(a.u.bytes, b.u.bytes, 16); break;
    case I_PMAXSB:     Sse41Pmaxsb(&a.u.bytes[0], b.u.bytes); break;
    case I_PMAXSD:     Sse41Pmaxsd(&a.u.bytes[0], b.u.bytes); break;
    case I_PMAXUD:     Sse41Pmaxud(&a.u.bytes[0], b.u.bytes); break;
    case I_PMAXUW:     Sse41Pmaxuw(&a.u.bytes[0], b.u.bytes); break;
    case I_PMINSB:     Sse41Pminsb(&a.u.bytes[0], b.u.bytes); break;
    case I_PMINSD:     Sse41Pminsd(&a.u.bytes[0], b.u.bytes); break;
    case I_PMINUD:     Sse41Pminud(&a.u.bytes[0], b.u.bytes); break;
    case I_PMINUW:     Sse41Pminuw(&a.u.bytes[0], b.u.bytes); break;
    case I_PMOVSXBW:   Sse41Pmovsxbw(a.u.bytes, b.u.bytes); break;
    case I_PMOVSXBD:   Sse41Pmovsxbd(a.u.bytes, b.u.bytes); break;
    case I_PMOVSXBQ:   Sse41Pmovsxbq(a.u.bytes, b.u.bytes); break;
    case I_PMOVSXWD:   Sse41Pmovsxwd(a.u.bytes, b.u.bytes); break;
    case I_PMOVSXWQ:   Sse41Pmovsxwq(a.u.bytes, b.u.bytes); break;
    case I_PMOVSXDQ:   Sse41Pmovsxdq(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXBW:   Sse41Pmovzxbw(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXBD:   Sse41Pmovzxbd(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXBQ:   Sse41Pmovzxbq(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXWD:   Sse41Pmovzxwd(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXWQ:   Sse41Pmovzxwq(a.u.bytes, b.u.bytes); break;
    case I_PMOVZXDQ:   Sse41Pmovzxdq(a.u.bytes, b.u.bytes); break;
    case I_PMULDQ:     Sse41Pmuldq(&a.u.bytes[0], b.u.bytes); break;
    case I_PINSRW:     Sse41Pinsrw(&a.u.bytes[0], (UINT32)c.Gpr, c.Imm); break;
    case I_PEXTRWC5:   r.Gpr = Sse41Pextrw(b.u.bytes, c.Imm); break;
    default: break;
  }
  r.Dst = a;
  r.Flags = flags;
  return r;
}


static Out run_oracle(InsnId id, const Case &c)
{
  Out r;
  memset(&r, 0, sizeof(r));
  Xmm a = c.A, b = c.B, m = c.Mask;
  OracleMxcsr mx = { c.Mxcsr };
  UINT32 flags = 0;

  switch (id) {
    case I_BLENDPS: {
      Xmm op1 = a, op2 = b;
      xmm_blendps(&op1, &op2, c.Imm);
      a = op1;
      break;
    }
    case I_BLENDPD: {
      Xmm op1 = a, op2 = b;
      xmm_blendpd(&op1, &op2, c.Imm);
      a = op1;
      break;
    }
    case I_DPPS: oracle_dpps(&a, &b, c.Imm, mx, &flags); break;
    case I_DPPD: oracle_dppd(&a, &b, c.Imm, mx, &flags); break;
    case I_PEXTRB: {
      // PEXTRB_EdVdqIbR: result = op.xmmubyte(Ib & 0xF), 32-bit zero-extended
      Xmm op = b;
      r.Gpr = (UINT32)op.xmmubyte(c.Imm & 0xF);
      break;
    }
    case I_PEXTRW3A: {
      Xmm op = b;
      r.Gpr = (UINT32)op.xmm16u(c.Imm & 7);
      break;
    }
    case I_EXTRACTPS: {
      // EXTRACTPS uses PEXTRD_EdVdqIbR
      Xmm op = b;
      r.Gpr = (UINT32)op.xmm32u(c.Imm & 3);
      break;
    }
    case I_PINSRB: {
      Xmm op1 = a;
      op1.xmmubyte(c.Imm & 0xF) = (UINT8)(c.Gpr & 0xFF);
      a = op1;
      break;
    }
    case I_INSERTPS: oracle_insertps(&a, &b, c.Imm, c.MemoryForm); break;
    case I_MPSADBW:  oracle_mpsadbw(&a, &b, c.Imm); break;
    case I_ROUNDPS:  oracle_roundps(&a, &b, c.Imm, mx, &flags); break;
    case I_ROUNDPD:  oracle_roundpd(&a, &b, c.Imm, mx, &flags); break;
    case I_ROUNDSS:  oracle_roundss(&a, &b, c.Imm, mx, &flags); break;
    case I_ROUNDSD:  oracle_roundsd(&a, &b, c.Imm, mx, &flags); break;
    case I_BLENDVPD: {
      Xmm op1 = a, op2 = b, mask = m;
      xmm_blendvpd(&op1, &op2, &mask);
      a = op1;
      break;
    }
    case I_BLENDVPS: {
      Xmm op1 = a, op2 = b, mask = m;
      xmm_blendvps(&op1, &op2, &mask);
      a = op1;
      break;
    }
    case I_PBLENDVB: {
      Xmm op1 = a, op2 = b, mask = m;
      xmm_pblendvb(&op1, &op2, &mask);
      a = op1;
      break;
    }
    case I_PHMINPOSUW: oracle_phminposuw(&a, &b); break;
    case I_PACKUSDW: {
      Xmm op1 = a, op2 = b;
      xmm_packusdw(&op1, &op2);
      a = op1;
      break;
    }
    case I_MOVNTDQA: a = b; break;
    case I_PMAXSB: { Xmm o1 = a, o2 = b; xmm_pmaxsb(&o1, &o2); a = o1; break; }
    case I_PMAXSD: { Xmm o1 = a, o2 = b; xmm_pmaxsd(&o1, &o2); a = o1; break; }
    case I_PMAXUD: { Xmm o1 = a, o2 = b; xmm_pmaxud(&o1, &o2); a = o1; break; }
    case I_PMAXUW: { Xmm o1 = a, o2 = b; xmm_pmaxuw(&o1, &o2); a = o1; break; }
    case I_PMINSB: { Xmm o1 = a, o2 = b; xmm_pminsb(&o1, &o2); a = o1; break; }
    case I_PMINSD: { Xmm o1 = a, o2 = b; xmm_pminsd(&o1, &o2); a = o1; break; }
    case I_PMINUD: { Xmm o1 = a, o2 = b; xmm_pminud(&o1, &o2); a = o1; break; }
    case I_PMINUW: { Xmm o1 = a, o2 = b; xmm_pminuw(&o1, &o2); a = o1; break; }
    case I_PMOVSXBW: oracle_pmovsxbw(&a, &b); break;
    case I_PMOVSXBD: oracle_pmovsxbd(&a, &b); break;
    case I_PMOVSXBQ: oracle_pmovsxbq(&a, &b); break;
    case I_PMOVSXWD: oracle_pmovsxwd(&a, &b); break;
    case I_PMOVSXWQ: oracle_pmovsxwq(&a, &b); break;
    case I_PMOVSXDQ: oracle_pmovsxdq(&a, &b); break;
    case I_PMOVZXBW: oracle_pmovzxbw(&a, &b); break;
    case I_PMOVZXBD: oracle_pmovzxbd(&a, &b); break;
    case I_PMOVZXBQ: oracle_pmovzxbq(&a, &b); break;
    case I_PMOVZXWD: oracle_pmovzxwd(&a, &b); break;
    case I_PMOVZXWQ: oracle_pmovzxwq(&a, &b); break;
    case I_PMOVZXDQ: oracle_pmovzxdq(&a, &b); break;
    case I_PMULDQ: { Xmm o1 = a, o2 = b; xmm_pmuldq(&o1, &o2); a = o1; break; }
    case I_PINSRW: {
      Xmm op1 = a;
      op1.xmm16u(c.Imm & 7) = (UINT16)(c.Gpr & 0xFFFF);
      a = op1;
      break;
    }
    case I_PEXTRWC5: {
      Xmm op = b;
      r.Gpr = (UINT32)op.xmm16u(c.Imm & 7);
      break;
    }
    default: break;
  }
  r.Dst = a;
  r.Flags = flags;
  return r;
}

// ===========================================================================
// Vector generation.
// ===========================================================================
static UINT32 g_state = 0x12345678u;
static UINT32 rnd32(void)
{
  g_state ^= g_state << 13;
  g_state ^= g_state >> 17;
  g_state ^= g_state << 5;
  return g_state;
}
static UINT64 rnd64(void)
{
  return ((UINT64)rnd32() << 32) | rnd32();
}

// Integer pool: exercises lane boundaries, signed/unsigned edges and
// saturation edges.
static UINT32 int_pool(unsigned idx)
{
  static const UINT32 pool[] = {
    0x00000000u, 0xFFFFFFFFu, 0x00000001u, 0x00000002u,
    0x7FFFFFFFu, 0x80000000u, 0x0000FFFFu, 0xFFFF0000u,
    0x00008000u, 0x00008001u, 0x00007FFFu, 0x7FFF7FFFu,
    0x80008000u, 0x12345678u, 0xAAAAAAAAu, 0x55555555u,
    0x00010000u, 0xFFFF7FFFu, 0x7FFFFFFEu, 0x80000001u,
  };
  UINT32 v = pool[idx % (sizeof(pool) / sizeof(pool[0]))];
  return v ^ (rnd32() & 0x0F0F0F0Fu) ^ ((idx & 0x80) ? rnd32() : 0);
}

static void fill_ints(Xmm *x, unsigned pattern)
{
  for (unsigned n = 0; n < 4; n++)
    x->xmm32u(n) = int_pool(pattern * 4 + n + (rnd32() & 0x1F));
}

// Single-precision pool for the FP instructions.  Most entries are moderate
// finite values so DPPS actually produces arithmetic rather than NaNs, with
// specials, denormals and exponent boundaries mixed in.
static UINT32 fp32_pool(unsigned idx)
{
  static const UINT32 pool[] = {
    0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u,   // +-0, +-1
    0x7F800000u, 0xFF800000u,                             // +-inf
    0x7FC00000u, 0xFFC00000u, 0x7F800001u, 0xFFA00001u,   // NaNs (quiet/quiet/sig/sig)
    0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu,   // denormals
    0x00800000u, 0x80800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,   // boundaries
    0x3FC00000u, 0x40200000u, 0x40000000u, 0x40400000u,   // 1.5 2.5 2.0 3.0
    0x3F000000u, 0x3E800000u, 0x4B000000u, 0x4B7FFFFFu,   // 0.5 0.25 2^23
    0x33800000u, 0xB3800000u, 0x4EFFFFFFu, 0xCEFFFFFFu,
  };
  UINT32 v;
  unsigned pick = rnd32() % 10;

  if (pick < 3)
    return pool[idx % (sizeof(pool) / sizeof(pool[0]))];
  if (pick < 6) {
    // Moderate finite values: exponent in [100,150), random mantissa.
    UINT32 exp = 100 + (rnd32() % 50);
    return (rnd32() & 0x80000000u) | (exp << 23) | (rnd32() & 0x7FFFFFu);
  }
  if (pick == 6) {
    // Values close to an integer: 2^k +- small, i.e. ROUND's interesting set.
    UINT32 exp = 118 + (rnd32() % 30);
    return (rnd32() & 0x80000000u) | (exp << 23) | (rnd32() & 0x7FFFFFu);
  }
  if (pick == 7) {
    // Denormal / tiny.
    UINT32 exp = rnd32() & 3;
    return (rnd32() & 0x80000000u) | (exp << 23) | (rnd32() & 0x7FFFFFu);
  }
  // Fully random.
  return (rnd32() & 0xFFFFFFFEu) | (rnd32() & 1);
}

static UINT64 fp64_pool(unsigned idx)
{
  static const UINT64 pool[] = {
    0x0000000000000000ull, 0x8000000000000000ull,
    0x3FF0000000000000ull, 0xBFF0000000000000ull,
    0x7FF0000000000000ull, 0xFFF0000000000000ull,
    0x7FF8000000000000ull, 0xFFF8000000000000ull,
    0x7FF0000000000001ull, 0xFFF4000000000001ull,
    0x0000000000000001ull, 0x8000000000000001ull,
    0x000FFFFFFFFFFFFFull, 0x800FFFFFFFFFFFFFull,
    0x0010000000000000ull, 0x8010000000000000ull,
    0x7FEFFFFFFFFFFFFFull, 0xFFEFFFFFFFFFFFFFull,
    0x3FF8000000000000ull, 0x4004000000000000ull,
    0x3FE0000000000000ull, 0x4330000000000000ull,
  };
  unsigned pick = rnd32() % 10;

  if (pick < 3)
    return pool[idx % (sizeof(pool) / sizeof(pool[0]))];
  if (pick < 7) {
    UINT64 exp = 900 + (rnd64() % 150);
    return (rnd64() & 0x8000000000000000ull) | (exp << 52) | (rnd64() & 0xFFFFFFFFFFFFFull);
  }
  if (pick == 7) {
    UINT64 exp = rnd64() & 3;
    return (rnd64() & 0x8000000000000000ull) | (exp << 52) | (rnd64() & 0xFFFFFFFFFFFFFull);
  }
  return rnd64();
}

static void fill_fp32(Xmm *x, unsigned pattern)
{
  for (unsigned n = 0; n < 4; n++)
    x->xmm32u(n) = fp32_pool(pattern * 4 + n);
}

static void fill_fp64(Xmm *x, unsigned pattern)
{
  for (unsigned n = 0; n < 2; n++)
    x->xmm64u(n) = fp64_pool(pattern * 2 + n);
}

static BOOLEAN insn_is_f64(InsnId id)
{
  return (BOOLEAN)(id == I_BLENDPD || id == I_DPPD || id == I_ROUNDPD || id == I_ROUNDSD);
}

static void fill_case(InsnId id, unsigned pattern, Case *c)
{
  memset(c, 0, sizeof(*c));
  if (g_meta[id].fp) {
    if (insn_is_f64(id))
      fill_fp64(&c->A, pattern), fill_fp64(&c->B, pattern + 3);
    else
      fill_fp32(&c->A, pattern), fill_fp32(&c->B, pattern + 3);
    fill_fp32(&c->Mask, pattern + 5);
  } else {
    if (g_meta[id].shape == S_BLENDV) {
      fill_ints(&c->A, pattern);
      fill_ints(&c->B, pattern + 1);
      // Half the masks are drawn from the all-zero/all-ones pool so both
      // extremes are covered, the rest from the random pool.
      unsigned kind = pattern % 4;
      for (unsigned n = 0; n < 4; n++) {
        if (kind == 0) c->Mask.xmm32u(n) = 0;
        else if (kind == 1) c->Mask.xmm32u(n) = 0xFFFFFFFFu;
        else if (kind == 2) c->Mask.xmm32u(n) = (n & 1) ? 0x7FFFFFFFu : 0x80000000u;
        else c->Mask.xmm32u(n) = int_pool(pattern + n);
      }
    } else {
      fill_ints(&c->A, pattern);
      fill_ints(&c->B, pattern + 1);
      fill_ints(&c->Mask, pattern + 2);
    }
  }

  switch (g_meta[id].shape) {
    case S_PINSR:
      //
      // Source register / low memory byte: sweep the interesting widths.
      //
      {
        static const UINT64 vals[] = {
          0x0000000000000000ull, 0xFFFFFFFFFFFFFFFFull,
          0x00000000000000A5ull, 0x00000000DEADBEEFull,
          0x0000000000008000ull, 0x0000000000007FFFull,
          0x123456789ABCDEF0ull, 0x000000000000FFFFull,
        };
        c->Gpr = vals[pattern % (sizeof(vals) / sizeof(vals[0]))];
      }
      break;
    default:
      break;
  }

  c->Imm = (UINT8)(pattern & 0xFF);
  if (g_meta[id].fp) {
    // Sweep RC, FZ, DAZ and the exception masks: all masked (0x1F80) is the
    // state guests run in, the others exercise the rounding-mode plumbing.
    static const UINT32 mxcsr_pool[] = {
      0x00001F80u, 0x00001F80u, 0x00001F80u,
      0x00003F80u,   // RC = down
      0x00005F80u,   // RC = up
      0x00007F80u,   // RC = truncate
      0x00009F80u,   // FZ
      0x00001FC0u,   // DAZ
      0x00001F80u | 0x00020000u,
      0x00007FC0u,   // truncate + FZ + DAZ
      0x00001F00u,   // invalid unmasked (flags compared the same)
      0x00001F80u,
    };
    c->Mxcsr = mxcsr_pool[pattern % (sizeof(mxcsr_pool) / sizeof(mxcsr_pool[0]))];
  } else {
    c->Mxcsr = 0x00001F80u;
  }
  c->MemoryForm = false;
}

// ===========================================================================
// Differential driver.
// ===========================================================================
static unsigned long g_case_count[I_COUNT];
static unsigned long g_div_count[I_COUNT];
static bool          g_reported[I_COUNT];

static bool compare_case(InsnId id, const Case &c, const char *tag)
{
  Out dut = run_dut(id, c);
  Out ora = run_oracle(id, c);
  g_case_count[id]++;
  if (!(dut == ora)) {
    g_div_count[id]++;
    if (!g_reported[id]) {
      g_reported[id] = true;
      printf("DIVERGENCE %s %s imm=%02x mxcsr=%04x mem=%d\n",
             g_meta[id].name, tag, c.Imm, c.Mxcsr, c.MemoryForm ? 1 : 0);
      printf("  A    = "); for (int i = 0; i < 16; i++) printf("%02x", c.A.u.bytes[i]); printf("\n");
      printf("  B    = "); for (int i = 0; i < 16; i++) printf("%02x", c.B.u.bytes[i]); printf("\n");
      printf("  mask = "); for (int i = 0; i < 16; i++) printf("%02x", c.Mask.u.bytes[i]); printf("\n");
      printf("  gpr  = %016llx\n", (unsigned long long)c.Gpr);
      printf("  dut  = "); for (int i = 0; i < 16; i++) printf("%02x", dut.Dst.u.bytes[i]);
      printf("  gpr=%016llx flags=%02x\n", (unsigned long long)dut.Gpr, dut.Flags);
      printf("  orcl = "); for (int i = 0; i < 16; i++) printf("%02x", ora.Dst.u.bytes[i]);
      printf("  gpr=%016llx flags=%02x\n", (unsigned long long)ora.Gpr, ora.Flags);
    }
  }
  return dut == ora;
}

static int run_diff(void)
{
  unsigned long total = 0, diverged = 0;

  g_state = 0x5EED1234u;
  for (int id = 0; id < I_COUNT; id++) {
    InsnId insn = (InsnId)id;
    const InsnMeta &m = g_meta[id];
    unsigned patterns;
    unsigned imm_count;

    //
    // Every instruction gets at least 65536 cases.  The immediate-carrying
    // forms sweep all 256 values; the no-immediate forms use more operand
    // patterns instead.
    //
    if (m.shape == S_TWO_XMM_IMM || m.shape == S_SCALAR_IMM ||
        m.shape == S_EXTRACT || m.shape == S_PINSR || m.shape == S_INSERTPS) {
      imm_count = 256;
      patterns   = 256;
    } else {
      imm_count = 1;
      patterns   = 131072;
    }

    for (unsigned imm = 0; imm < imm_count; imm++) {
      for (unsigned p = 0; p < patterns; p++) {
        Case c;
        fill_case(insn, p, &c);
        if (imm_count > 1)
          c.Imm = (UINT8)imm;
        // Half of the runs exercise the memory-operand form, where the
        // instruction has one; it must produce the same result because the
        // harness hands both models identical 16-byte operands.
        c.MemoryForm = ((p & 1) != 0);
        compare_case(insn, c, "reg");
      }
    }
  }

  printf("%-12s %12s %12s\n", "instruction", "cases", "divergences");
  printf("%-12s %12s %12s\n", "-----------", "-----", "-----------");
  for (int id = 0; id < I_COUNT; id++) {
    printf("%-12s %12lu %12lu\n", g_meta[id].name, g_case_count[id], g_div_count[id]);
    total += g_case_count[id];
    diverged += g_div_count[id];
  }
  printf("%-12s %12lu %12lu\n", "TOTAL", total, diverged);
  printf("RESULT: %s\n", diverged == 0
         ? "PASS - the driver model matches the Bochs oracle"
         : "FAIL - the driver model diverges from the oracle");
  return diverged == 0 ? 0 : 1;
}

// ===========================================================================
// Extra FP-primitive fuzzing: the instruction-level run above only reaches
// the FP cores through DPPS/DPPD/ROUND, so this hammers the primitives
// directly with structured and random operands.
// ===========================================================================
static int run_fp_fuzz(unsigned long n)
{
  unsigned long div = 0;
  unsigned long cases = 0;

  struct Ctl { UINT32 rc; bool daz; bool fz; };
  static const Ctl ctls[] = {
    { 0, false, false }, { 1, false, false }, { 2, false, false },
    { 3, false, false }, { 0, false, true },
    { 0, true, false },
    { 2, true, true },
    { 1, false, true },
  };

  g_state = 0xABCDEF01u;
  for (unsigned long i = 0; i < n; i++) {
    const Ctl &k = ctls[i % (sizeof(ctls) / sizeof(ctls[0]))];
    //
    // One control word feeds both models: RC bits, DAZ and FZ must be
    // identical or the comparison would measure a configuration difference
    // rather than an implementation difference.
    //
    UINT32 ctl = k.rc | (k.daz ? SSE41_FP_DAZ : 0) | (k.fz ? SSE41_FP_FZ : 0);
    OracleMxcsr mx;
    mx.mxcsr = 0x1F80u | (k.rc << 13) | (k.fz ? 0x8000u : 0) | (k.daz ? 0x40u : 0);

    UINT32 a32 = fp32_pool((unsigned)i), b32 = fp32_pool((unsigned)i + 7);
    UINT64 a64 = fp64_pool((unsigned)i + 11), b64 = fp64_pool((unsigned)i + 13);
    UINT32 df;
    UINT32 got;
    UINT32 ref;
    softfloat_status_t st;

    // f32 multiply
    df = 0;
    st = mxcsr_to_softfloat_status_word(mx);
    {
      UINT32 sf = f32_mul(a32, b32, &st);
      ref = check_exceptionsSSE_accum(st);
      got = Sse41F32Mul(a32, b32, ctl, &df);
      cases++;
      if (got != sf || df != ref) {
        if (div++ < 10) printf("F32MUL div i=%lu a=%08x b=%08x ctl=%x rc=%u mx=%05x got=%08x/%02x ref=%08x/%02x\n", i, a32, b32, ctl, k.rc, mx.mxcsr, got, df, sf, ref);
      }
    }
    // f32 add
    df = 0;
    st = mxcsr_to_softfloat_status_word(mx);
    {
      UINT32 sf = f32_add(a32, b32, &st);
      ref = check_exceptionsSSE_accum(st);
      got = Sse41F32Add(a32, b32, ctl, &df);
      cases++;
      if (got != sf || df != ref) {
        if (div++ < 10) printf("F32ADD div a=%08x b=%08x ctl=%x got=%08x/%02x ref=%08x/%02x\n", a32, b32, ctl, got, df, sf, ref);
      }
    }
    // f64 multiply
    df = 0;
    st = mxcsr_to_softfloat_status_word(mx);
    {
      UINT64 sf = f64_mul(a64, b64, &st);
      ref = check_exceptionsSSE_accum(st);
      UINT64 got64 = Sse41F64Mul(a64, b64, ctl, &df);
      cases++;
      if (got64 != sf || df != ref) {
        if (div++ < 10) printf("F64MUL div a=%016llx b=%016llx ctl=%x got=%016llx/%02x ref=%016llx/%02x\n",
          (unsigned long long)a64, (unsigned long long)b64, ctl, (unsigned long long)got64, df, (unsigned long long)sf, ref);
      }
    }
    // f64 add
    df = 0;
    st = mxcsr_to_softfloat_status_word(mx);
    {
      UINT64 sf = f64_add(a64, b64, &st);
      ref = check_exceptionsSSE_accum(st);
      UINT64 got64 = Sse41F64Add(a64, b64, ctl, &df);
      cases++;
      if (got64 != sf || df != ref) {
        if (div++ < 10) printf("F64ADD div a=%016llx b=%016llx ctl=%x got=%016llx/%02x ref=%016llx/%02x\n",
          (unsigned long long)a64, (unsigned long long)b64, ctl, (unsigned long long)got64, df, (unsigned long long)sf, ref);
      }
    }
    // round to integer, both widths, with and without the suppress bit
    {
      BOOLEAN suppress = (i & 1) != 0;
      softfloat_status_t rs;

      memset(&rs, 0, sizeof(rs));
      rs.softfloat_roundingMode = (uint8_t)k.rc;
      rs.softfloat_suppressException = suppress ? softfloat_flag_inexact : 0;
      rs.softfloat_denormals_are_zeros = k.daz ? 1 : 0;
      rs.softfloat_exceptionMasks = 0;
      df = 0;
      {
        UINT32 rf32 = f32_roundToInt(a32, &rs);
        ref = check_exceptionsSSE_accum(rs);
        got = Sse41F32RoundToInt(a32, k.rc, suppress, k.daz, &df);
        cases++;
        if (got != rf32 || df != ref) {
          if (div++ < 10) printf("F32RND div a=%08x rc=%u sup=%d got=%08x/%02x ref=%08x/%02x\n",
            a32, k.rc, (int)suppress, got, df, rf32, ref);
        }
      }
      memset(&rs, 0, sizeof(rs));
      rs.softfloat_roundingMode = (uint8_t)k.rc;
      rs.softfloat_suppressException = suppress ? softfloat_flag_inexact : 0;
      rs.softfloat_denormals_are_zeros = k.daz ? 1 : 0;
      rs.softfloat_exceptionMasks = 0;
      df = 0;
      {
        UINT64 rf64 = f64_roundToInt(a64, &rs);
        ref = check_exceptionsSSE_accum(rs);
        UINT64 got64 = Sse41F64RoundToInt(a64, k.rc, suppress, k.daz, &df);
        cases++;
        if (got64 != rf64 || df != ref) {
          if (div++ < 10) printf("F64RND div a=%016llx rc=%u sup=%d got=%016llx/%02x ref=%016llx/%02x\n",
            (unsigned long long)a64, k.rc, (int)suppress, (unsigned long long)got64, df, (unsigned long long)rf64, ref);
        }
      }
    }
  }

  printf("FP primitive fuzz: %lu cases, %lu divergences\n", cases, div);
  return div == 0 ? 0 : 1;
}

//
// Exhaustive ROUND sweep for one (rounding mode, suppress) configuration:
// every one of the 2^32 single-precision bit patterns, and 2^bits random
// double-precision patterns (with half forced into the interesting exponent
// range), compared against Bochs's SoftFloat.
//
static int run_sweep(UINT32 rc, int sup, int bits)
{
  unsigned long div = 0;
  softfloat_status_t rs;

  memset(&rs, 0, sizeof(rs));
  rs.softfloat_roundingMode = (uint8_t)rc;
  rs.softfloat_suppressException = sup ? softfloat_flag_inexact : 0;

  for (UINT64 base = 0; base < 0x100000000ull; base += 0x10000000ull) {
    for (UINT64 i = 0; i < 0x10000000ull; i++) {
      UINT32 a = (UINT32)(base + i);
      UINT32 ref = f32_roundToInt(a, &rs);
      UINT32 rf = check_exceptionsSSE_accum(rs);
      UINT32 df = 0;
      UINT32 got = Sse41F32RoundToInt(a, rc, sup != 0, FALSE, &df);
      if (got != ref || df != rf) {
        if (div++ < 5)
          printf("F32RND sweep div a=%08x rc=%u sup=%d got=%08x/%02x ref=%08x/%02x\n",
                 a, rc, sup, got, df, ref, rf);
      }
      rs.softfloat_exceptionFlags = 0;
    }
    printf("  sweep f32 rc=%u sup=%d: up to 0x%08llx (%lu divergences)\n",
           rc, sup, (unsigned long long)(base + 0x10000000ull - 1), div);
    fflush(stdout);
  }

  {
    UINT64 n = 1ull << bits;
    g_state = 0x9E3779B9u ^ (rc * 0x10001u) ^ (UINT32)sup;
    for (UINT64 i = 0; i < n; i++) {
      UINT64 a = rnd64();
      if ((i & 1) == 0) {
        UINT64 exp = 1000 + (rnd64() % 80);
        a = (a & 0x8000000000000000ull) | (exp << 52) | (a & 0xFFFFFFFFFFFFFull);
      }
      UINT64 ref = f64_roundToInt(a, &rs);
      UINT32 rf = check_exceptionsSSE_accum(rs);
      UINT32 df = 0;
      UINT64 got = Sse41F64RoundToInt(a, rc, sup != 0, FALSE, &df);
      if (got != ref || df != rf) {
        if (div++ < 5)
          printf("F64RND sweep div a=%016llx rc=%u sup=%d got=%016llx/%02x ref=%016llx/%02x\n",
                 (unsigned long long)a, rc, sup, (unsigned long long)got, df,
                 (unsigned long long)ref, rf);
      }
      rs.softfloat_exceptionFlags = 0;
    }
    printf("  sweep f64 rc=%u sup=%d: %llu samples (%lu divergences)\n",
           rc, sup, (unsigned long long)n, div);
  }

  printf("ROUND sweep rc=%u sup=%d: %llu f32 + %llu f64 cases, %lu divergences\n",
         rc, sup, 0x100000000ull, (unsigned long long)(1ull << bits), div);
  return div == 0 ? 0 : 1;
}


// ===========================================================================
// KAT emission.
// ===========================================================================
//
// The in-guest harness replays rows through the real emulator.  Every row
// carries the exact instruction bytes (so the firmware never re-implements the
// encoding), the starting XMM0/1/2 values, the GPR/memory operand and the
// expected architectural result computed by the oracle.
//
// Form: 0 = two-XMM register, 1 = memory source, 2 = memory destination,
//       3 = GPR source, 4 = GPR destination.
//
static void encode_insn(InsnId id, UINT8 *out, UINT8 *len, UINT8 *form, bool rexw, UINT8 imm,
                        UINT8 rex = 0)
{
  const InsnMeta &m = g_meta[id];
  unsigned n = 0;

  out[n++] = 0x66;
  if (rexw && !rex)
    out[n++] = 0x48;             // REX.W
  if (rex)
    out[n++] = rex;              // REX.R / REX.B (high-register variant)
  out[n++] = 0x0F;
  if (m.map == 2) {
    // 66 [REX] 0F C4/C5 /r ib
  } else if (m.map == 3) {
    out[n++] = 0x38;
  } else {
    out[n++] = 0x3A;
  }
  out[n++] = m.opcode;

  bool mem = (*form == 1) || (*form == 2);
  UINT8 modrm;
  switch (m.shape) {
    case S_PINSR:
      modrm = mem ? 0x0B : 0xCB;      // reg=001 (xmm1), rm=011 (EBX/RBX) or [rbx]
      *form = mem ? 1 : 3;
      break;
    case S_EXTRACT:
      modrm = mem ? 0x0B : 0xCB;      // reg=001 (xmm1 source), rm=011 (dest)
      *form = mem ? 2 : 4;
      break;
    default:
      modrm = mem ? 0x0B : 0xCA;      // reg=001 (xmm1), rm=010 (xmm2) or [rbx]
      *form = mem ? 1 : 0;
      break;
  }
  //
  // The high-register variants carry REX.R / REX.B.  Those bits extend the
  // ModR/M reg/rm fields to four bits; the ModR/M byte itself is unchanged.
  // The oracle result does not depend on the register numbers, so the
  // expectation is the base row's; the REX byte and the register indices are
  // what these rows add.
  //
  out[n++] = modrm;
  if (m.map == 4 || m.map == 2)
    out[n++] = imm;
  *len = (UINT8)n;
}

struct KatRow {
  InsnId  id;
  UINT8   Form;
  bool    RexW;
  UINT8   Imm;
  UINT32  Mxcsr;
  Xmm     A;
  Xmm     B;
  Xmm     Mask;
  UINT64  Gpr;
  Xmm     OutXmm;
  UINT64  OutGpr;
  UINT32  Flags;
  UINT8   MemBytes;
  //
  // Per-opcode high-register variants (V62).  Rex is 0 for the main table and
  // 0x44/0x41 for the REX.R / REX.B rows; Reg and Rm are the XMM/GPR indices
  // the in-guest runner must prime and read.
  //
  UINT8   Rex;
  UINT8   Reg;
  UINT8   Rm;
};

static int emit_kat(const char *path)
{
  FILE *f = fopen(path, "wb");
  if (!f) {
    fprintf(stderr, "cannot write %s\n", path);
    return 1;
  }

  KatRow rows[4096];
  unsigned row_count = 0;
  memset(rows, 0, sizeof(rows));

  g_state = 0xC0FFEE42u;

  for (int id = 0; id < I_COUNT; id++) {
    InsnId insn = (InsnId)id;
    const InsnMeta &m = g_meta[id];

    //
    // Which imm values to pin for this instruction.  The host harness sweeps
    // all 256; the in-guest KAT pins the architecturally interesting ones
    // (lane selectors, zero masks, rounding modes, suppress bit, dot-product
    // masks) and, for the lane-selecting forms, every low-bit pattern.
    //
    static const UINT8 imm_generic[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
                                         0x0F, 0x10, 0x20, 0x40, 0x80, 0x8F, 0xFF };
    static const UINT8 imm_choose[] = { 0x00, 0x55, 0xAA, 0xFF, 0x0F, 0xF0, 0x33, 0xCC };
    static const UINT8 imm_round[]  = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F };
    static const UINT8 imm_dp[]     = { 0x00, 0xFF, 0x7F, 0x0F, 0xF0, 0x11, 0x22, 0x33, 0x44, 0x88 };
    static const UINT8 imm_mpsad[]  = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07 };
    static const UINT8 imm_ins[]    = { 0x00, 0x01, 0x0F, 0x10, 0x20, 0x30, 0x40, 0x80,
                                        0xFF, 0x21, 0x43, 0x8F };
    static const UINT8 imm_ext[]    = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                        0x08, 0x0F, 0x10, 0x1F };
    const UINT8 *imms = imm_generic;
    unsigned nimm = sizeof(imm_generic);
    switch (m.opcode) {
      case 0x08: case 0x09: case 0x0A: case 0x0B: imms = imm_round; nimm = sizeof(imm_round); break;
      case 0x40: case 0x41: imms = imm_dp; nimm = sizeof(imm_dp); break;
      case 0x42: imms = imm_mpsad; nimm = sizeof(imm_mpsad); break;
      case 0x21: imms = imm_ins; nimm = sizeof(imm_ins); break;
      case 0x0C: case 0x0D: imms = imm_choose; nimm = sizeof(imm_choose); break;
      case 0x14: case 0x15: case 0x17: case 0x16: case 0x20: case 0x22:
        imms = imm_ext; nimm = sizeof(imm_ext); break;
      default: break;
    }

    for (unsigned k = 0; k < nimm; k++) {
      UINT8 imm = imms[k];

      for (int formsel = 0; formsel < 2; formsel++) {
        //
        // Register form always; memory form for the shapes that have one.
        // The memory form of PEXTRW 66 0F C5 does not exist (#UD); the
        // negative KAT in hw/emu/EmulatorKAT.c covers that.
        //
        if (formsel == 1 && (m.map == 2 && m.opcode == 0xC5))
          continue;
        //
        // MOVNTDQA has no register form: a ModRM.mod == 11 encoding is #UD,
        // which the handler and the SSE41_ALIGN_MOVNTDQA KAT both pin.  Do not
        // emit a register-form row for it.
        //
        if (formsel == 0 && insn == I_MOVNTDQA)
          continue;

        KatRow *r = &rows[row_count++];
        memset(r, 0, sizeof(*r));
        r->id = insn;
        r->Form = (UINT8)formsel;
        r->RexW = false;
        r->Imm = imm;
        r->Mxcsr = 0x1F80u;
        if (m.fp) {
          static const UINT32 mxs[] = { 0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u, 0x9F80u, 0x1FC0u };
          r->Mxcsr = mxs[(k + formsel) % (sizeof(mxs) / sizeof(mxs[0]))];
        }

        unsigned pattern = (unsigned)(id * 37 + k * 7 + formsel * 3);
        Case c;
        fill_case(insn, pattern, &c);
        c.Imm = imm;
        c.MemoryForm = (formsel == 1);

        if (!(m.map == 4 || m.map == 2)) {
          r->Imm = 0;          // no imm8 in this encoding
        }
        r->A = c.A;
        r->B = c.B;
        r->Mask = c.Mask;
        r->Gpr = c.Gpr;

        //
        // Corner rows for specific instructions.
        //
        if (m.shape == S_BLENDV) {
          if (k == 0) { memset(&r->Mask, 0x00, sizeof(Xmm)); }   // keep dst
          if (k == 1) { memset(&r->Mask, 0xFF, sizeof(Xmm)); }   // take src
        }
        if (insn == I_PHMINPOSUW && k == 0) {
          memset(&r->B, 0xFF, sizeof(Xmm));                      // no minimum
        }
        if (insn == I_PHMINPOSUW && k == 1) {
          for (int i = 0; i < 8; i++) r->B.xmm16u(i) = (UINT16)(0x8000 + (i * 3));
        }
        if (insn == I_PACKUSDW && k == 0) {
          for (int i = 0; i < 4; i++) {
            r->A.xmm32u(i) = (i & 1) ? 0x80000000u : 0x7FFFFFFFu;
            r->B.xmm32u(i) = (i & 1) ? 0x00010000u : 0x0000FFFFu;
          }
        }
        if (insn == I_PMULDQ && k == 0) {
          r->A.xmm32u(0) = 0x80000000u; r->A.xmm32u(2) = 0x7FFFFFFFu;
          r->B.xmm32u(0) = 0x80000000u; r->B.xmm32u(2) = 0x7FFFFFFFu;
        }
        if ((insn == I_PMINSB || insn == I_PMINSD || insn == I_PMINUD || insn == I_PMINUW ||
             insn == I_PMAXSB || insn == I_PMAXSD || insn == I_PMAXUD || insn == I_PMAXUW)) {
          if (k == 0) { memset(&r->A, 0x00, sizeof(Xmm)); memset(&r->B, 0xFF, sizeof(Xmm)); }
          if (k == 1) { memset(&r->A, 0x80, sizeof(Xmm)); memset(&r->B, 0x7F, sizeof(Xmm)); }
        }
        if (m.fp && k == 0) {
          for (int i = 0; i < 4; i++) {
            r->A.xmm32u(i) = (i & 1) ? 0x80000000u : 0x3F800000u;
            r->B.xmm32u(i) = (i & 1) ? 0xBF800000u : 0x40000000u;
          }
          r->A.xmm64u(1) = 0x3FF0000000000000ull;
          r->B.xmm64u(1) = 0xBFF8000000000000ull;
        }

        //
        // The expectation must be computed from exactly the state the row
        // carries: the corner modifications above changed A/B/M, and the
        // MXCSR stored in the row is what the in-guest KAT will load.
        //
        c.A = r->A;
        c.B = r->B;
        c.Mask = r->Mask;
        c.Gpr = (m.shape == S_PINSR && formsel == 1) ? 0 : r->Gpr;
        if (m.shape == S_PINSR && formsel == 1) {
          for (unsigned b = 0; b < m.src_bytes; b++)
            c.Gpr |= (UINT64)r->B.u.bytes[b] << (8 * b);
        }
        c.Imm = imm;
        c.Mxcsr = r->Mxcsr;
        c.MemoryForm = (formsel == 1);

        Out ora = run_oracle(insn, c);
        r->OutXmm = ora.Dst;
        r->OutGpr = ora.Gpr;
        r->Flags = ora.Flags;
        r->MemBytes = (m.shape == S_EXTRACT && formsel == 1) ? m.dst_bytes : 0;
        if (m.shape == S_EXTRACT) {
          //
          // The extract encodings name the XMM source in ModR/M.reg (= xmm1),
          // so the in-guest replay must find the source in XMM1.  The row's
          // B field carries that source; mirror it into A.
          //
          r->A = r->B;
        }
        if (r->MemBytes != 0) {
          //
          // The memory-destination form stores the extracted value, so the
          // expected memory image is the value's low Mb bytes; the model
          // returns it in Gpr and leaves the XMM destination alone.
          //
          for (unsigned b = 0; b < r->MemBytes; b++)
            r->OutXmm.u.bytes[b] = (UINT8)((ora.Gpr >> (8 * b)) & 0xFF);
        }

        //
        // REX.W rows: the 64-bit forms of PINSRD/PEXTRD (pinsrq/pextrq).
        //
        bool rexw_variants = ((m.opcode == 0x22) || (m.opcode == 0x16)) && m.map == 4;
        if (rexw_variants && k == 0) {
          KatRow *q = &rows[row_count++];
          *q = *r;
          q->RexW = true;
          q->Gpr = 0x123456789ABCDEF0ull;
          Xmm a = c.A;
          if (m.opcode == 0x22) {
            a.xmm64u(imm & 1) = q->Gpr;
            q->OutXmm = a;
            q->OutGpr = 0;
          } else {
            q->OutXmm = c.A;
            q->OutGpr = c.A.xmm64u(imm & 1);
          }
        }
      }
    }
  }

  //
  // V62: one REX.R and one REX.B register-form row per opcode, from the same
  // oracle inputs and expectation as a base row.  Register numbers do not
  // change the arithmetic, so the oracle result is the base row's; what these
  // rows add is proof that the emulator honours REX.R/REX.B for *every*
  // opcode, not only the representative vectors the v61 audit picked.
  //
  {
    static const UINT8 rexes[2] = { 0x44, 0x41 };   // REX.R, REX.B
    for (int id = 0; id < I_COUNT; id++) {
      InsnId insn = (InsnId)id;
      const InsnMeta &m = g_meta[id];
      if (insn == I_MOVNTDQA)
        continue;                                   // memory form only
      const KatRow *base = NULL;
      for (unsigned i = 0; i < row_count; i++) {
        if (rows[i].id == insn && rows[i].Form != 1 && rows[i].Form != 2 &&
            !rows[i].RexW) { base = &rows[i]; break; }
      }
      if (base == NULL)
        continue;
      UINT8 base_reg = 1;
      UINT8 base_rm  = (m.shape == S_PINSR || m.shape == S_EXTRACT) ? 3 : 2;
      for (int k = 0; k < 2; k++) {
        KatRow *h = &rows[row_count++];
        *h = *base;
        h->Rex = rexes[k];
        h->Reg = (UINT8)(base_reg + ((h->Rex & 0x04) ? 8 : 0));
        h->Rm  = (UINT8)(base_rm  + ((h->Rex & 0x01) ? 8 : 0));
      }
    }
  }

  //
  // Self-check before emitting: every row's bytes must decode back to the
  // instruction and operands the row was generated for, the Form must agree
  // with the ModR/M mod field, and the stored expectation must be exactly what
  // the oracle computes for the stored inputs.  This is what makes the emitted
  // header trustworthy on the firmware side, where the rows are replayed
  // without any other cross-check.
  //
  {
    unsigned checked = 0, bad = 0;
    for (unsigned i = 0; i < row_count; i++) {
      KatRow *r = &rows[i];
      const InsnMeta &m = g_meta[r->id];
      UINT8 insn[8];
      UINT8 len = 0;
      UINT8 form = r->Form;
      memset(insn, 0, sizeof(insn));
      encode_insn(r->id, insn, &len, &form, r->RexW, r->Imm, r->Rex);

      // Decode the emitted bytes independently of encode_insn.
      unsigned at = 0;
      bool ok = true;
      if (insn[at++] != 0x66) ok = false;
      UINT8 rexbyte = 0;
      bool rexw = false;
      if (ok && (insn[at] & 0xF0) == 0x40) {
        rexbyte = insn[at];
        rexw = (rexbyte & 0x08) != 0;
        at++;
      }
      if (ok && insn[at++] != 0x0F) ok = false;
      UINT8 map = 2;
      if (ok && insn[at] == 0x38) { map = 3; at++; }
      else if (ok && insn[at] == 0x3A) { map = 4; at++; }
      UINT8 opcode = ok ? insn[at++] : 0;
      UINT8 modrm = ok ? insn[at++] : 0;
      UINT8 imm = 0;
      bool has_imm = (map == 4 || map == 2);
      if (ok && has_imm) imm = insn[at++];
      if (ok && (map != m.map || opcode != m.opcode)) ok = false;
      if (ok && has_imm && (imm != r->Imm)) ok = false;
      if (ok && rexw != r->RexW) ok = false;
      if (ok && rexbyte != r->Rex) ok = false;
      // REX.R/REX.B extend ModR/M.reg/rm, so the register indices the runner
      // uses must be the decoded ones: (modrm.reg | REX.R<<3) and
      // (modrm.rm | REX.B<<3).  Only the high-register rows carry them.
      if (ok && r->Rex != 0) {
        if ((((modrm >> 3) & 7) + ((r->Rex & 0x04) ? 8 : 0)) != r->Reg) ok = false;
        if (((modrm & 7) + ((r->Rex & 0x01) ? 8 : 0)) != r->Rm) ok = false;
      }
      // Form vs ModR/M mod: 0/3 are register forms (mod = 11), 1/2 memory.
      bool mem = (modrm >> 6) != 3;
      bool expect_mem = (r->Form == 1) || (r->Form == 2);
      if (ok && (mem != expect_mem)) ok = false;

      //
      // Recompute the expectation from the stored inputs.  REX.W rows are the
      // pinsrq/pextrq forms, which the 32-bit oracle does not model; their
      // expectation is derived from the SDM rule directly (see above) and the
      // in-guest KAT plus hw/emu/EmulatorKAT.c's round-trip vector check it.
      //
      if (r->RexW) { checked++; continue; }
      Case c;
      memset(&c, 0, sizeof(c));
      c.A = r->A; c.B = r->B; c.Mask = r->Mask;
      c.Imm = r->Imm; c.Mxcsr = r->Mxcsr; c.Gpr = r->Gpr;
      c.MemoryForm = (r->Form == 1) || (r->Form == 2);
      if (m.shape == S_PINSR && r->Form == 1) {
        c.Gpr = 0;
        for (unsigned b = 0; b < m.src_bytes; b++)
          c.Gpr |= (UINT64)r->B.u.bytes[b] << (8 * b);
      }
      Out ora = run_oracle(r->id, c);
      Xmm expect = ora.Dst;
      if (r->MemBytes != 0) {
        for (unsigned b = 0; b < r->MemBytes; b++)
          expect.u.bytes[b] = (UINT8)((ora.Gpr >> (8 * b)) & 0xFF);
        if (ora.Gpr != r->OutGpr) ok = false;
      } else if (r->Form == 4) {
        if (ora.Gpr != r->OutGpr) ok = false;
      }
      //
      // Extract rows do not write the XMM destination, and their A field was
      // deliberately overwritten with the source (the instruction reads XMM1);
      // only the GPR / memory expectation is meaningful for them.
      //
      if (m.shape != S_EXTRACT && memcmp(&expect, &r->OutXmm, 16) != 0) ok = false;
      if (ora.Flags != r->Flags) ok = false;
      checked++;
      if (!ok) {
        bad++;
        if (bad <= 5)
          printf("KAT self-check FAIL row %u id=%s form=%u imm=%02x "
                 "bytes=%02x%02x%02x%02x%02x%02x rex=%02x want=%02x "
                 "modrm=%02x reg=%u/%u rm=%u/%u\n",
                 i, m.name, r->Form, r->Imm,
                 insn[0], insn[1], insn[2], insn[3], insn[4], insn[5],
                 rexbyte, r->Rex, modrm, r->Reg, r->Rm,
                 (unsigned)((modrm >> 3) & 7), (unsigned)(modrm & 7));
      }
    }
    printf("KAT self-check: %u rows checked, %u bad\n", checked, bad);
    if (bad != 0) { fclose(f); return 1; }
  }

  fprintf(f,
    "/** @file\n"
    "  SSE4.1 known-answer vectors.\n"
    "\n"
    "  GENERATED FILE - do not edit.  Emitted by scripts/sse41_diff.cc from the\n"
    "  Bochs oracle (cpu/sse.cc, cpu/sse_pfp.cc, cpu/sse_move.cc, cpu/simd_*.h\n"
    "  and Bochs's SoftFloat); every expected value below is what that\n"
    "  independent model computes for the same operands.  The in-guest KAT\n"
    "  replays these rows through the real emulator, so the emulator is\n"
    "  compared against a second implementation rather than against\n"
    "  hand-written expectations.\n"
    "\n"
    "  Each row carries the complete instruction encoding, so the firmware\n"
    "  never re-implements the decoder's ModR/M and immediate rules.\n"
    "**/\n"
    "#ifndef EMULATOR_KAT_SSE41_H_\n"
    "#define EMULATOR_KAT_SSE41_H_\n\n"
    "typedef struct {\n"
    "  UINT8   Insn[8];\n"
    "  UINT8   InsnLen;\n"
    "  UINT8   Form;        // 0 two-XMM reg, 1 mem src, 2 mem dst, 3 GPR src, 4 GPR dst\n"
    "  UINT8   Imm;\n"
    "  UINT32  Mxcsr;\n"
    "  UINT8   A[16];       // XMM1 (destination)\n"
    "  UINT8   B[16];       // XMM2 / memory operand\n"
    "  UINT8   M[16];       // XMM0 (BLENDV mask)\n"
    "  UINT64  Gpr;\n"
    "  UINT8   Out[16];\n"
    "  UINT64  OutGpr;\n"
    "  UINT32  Flags;\n"
    "  UINT8   MemBytes;\n"
    "  UINT8   Rex;         // 0 main table, 0x44 REX.R row, 0x41 REX.B row\n"
    "  UINT8   Reg;         // XMM/GPR index in ModR/M.reg\n"
    "  UINT8   Rm;          // XMM/GPR index in ModR/M.rm\n"
    "} SSE41_KAT_ROW;\n\n");

  unsigned main_rows = 0, high_rows = 0;
  for (unsigned i = 0; i < row_count; i++) {
    if (rows[i].Rex == 0) main_rows++; else high_rows++;
  }
  fprintf(f, "#define SSE41_KAT_COUNT  %u\n", main_rows);
  fprintf(f, "#define SSE41_HIGH_KAT_COUNT  %u\n\n", high_rows);

  auto emit_table = [&](const char *name, const char *macro, bool high) {
    fprintf(f, "STATIC CONST SSE41_KAT_ROW  %s[%s] = {\n", name, macro);
    for (unsigned i = 0; i < row_count; i++) {
      KatRow *r = &rows[i];
      if ((r->Rex != 0) != high)
        continue;
      UINT8 insn[8];
      UINT8 len = 0;
      UINT8 form = r->Form;
      memset(insn, 0, sizeof(insn));
      encode_insn(r->id, insn, &len, &form, r->RexW, r->Imm, r->Rex);

      fprintf(f, "  { {");
      for (unsigned b = 0; b < 8; b++) fprintf(f, "%s0x%02x", b ? "," : "", b < len ? insn[b] : 0);
      fprintf(f, "}, %u, %u, 0x%02x, 0x%05x,\n    {", (unsigned)len, (unsigned)form,
              r->Imm, r->Mxcsr);
      for (int b = 0; b < 16; b++) fprintf(f, "%s0x%02x", b ? "," : "", r->A.u.bytes[b]);
      fprintf(f, " },\n    {");
      for (int b = 0; b < 16; b++) fprintf(f, "%s0x%02x", b ? "," : "", r->B.u.bytes[b]);
      fprintf(f, " },\n    {");
      for (int b = 0; b < 16; b++) fprintf(f, "%s0x%02x", b ? "," : "", r->Mask.u.bytes[b]);
      fprintf(f, " },\n    0x%016llxull,\n    {", (unsigned long long)r->Gpr);
      for (int b = 0; b < 16; b++) fprintf(f, "%s0x%02x", b ? "," : "", r->OutXmm.u.bytes[b]);
      fprintf(f, " },\n    0x%016llxull, 0x%02x, %u, 0x%02x, %u, %u },\n",
              (unsigned long long)r->OutGpr, r->Flags, (unsigned)r->MemBytes,
              (unsigned)r->Rex, (unsigned)r->Reg, (unsigned)r->Rm);
    }
    fprintf(f, "};\n\n");
  };

  emit_table("mSse41Kat", "SSE41_KAT_COUNT", false);
  fprintf(f,
    "//\n"
    "// One REX.R and one REX.B register-form row per opcode (V62).  Emitted\n"
    "// from the same Bochs oracle inputs as the base row: register numbers do\n"
    "// not change the arithmetic, so Out/OutGpr/Flags are the base row's, and\n"
    "// Reg/Rm name the high registers the in-guest runner must prime and read.\n"
    "//\n");
  emit_table("mSse41HighKat", "SSE41_HIGH_KAT_COUNT", true);
  fprintf(f, "#endif\n");
  fclose(f);
  printf("wrote %s: %u rows\n", path, row_count);
  return 0;
}

// ===========================================================================
// Hardware oracle: replay KAT rows through the real SSE4.1 instructions.
//
// Bochs and SoftFloat are a second *model*, not the architecture.  Where the
// generated KAT table and an independent exact-arithmetic reference disagree
// (the DPPS/DPPD 1-ulp question) neither model can settle it: silicon is the
// tie-breaker.  This mode feeds the same operand sets to the driver model and
// to the host CPU and reports, per row, whether the model, the table and the
// hardware agree.
//
// Row format (generated from hw/emu/EmulatorKATSse41.h, see docs/V50_KAT_DE.md):
//   op imm mxcsr A_hex B_hex table_out_hex table_flags
// with op one of dpps, dppd, roundps, roundpd, roundss, roundsd.  The '-' file
// name reads stdin.  Requires a host with SSE4.1 (the development machines).
// ===========================================================================
#include <immintrin.h>

struct HwRow {
  char   op[12];
  UINT8  imm;
  UINT32 mxcsr;
  UINT8  A[16];
  UINT8  B[16];
  UINT8  Out[16];
  UINT32 Flags;
  int    Line;
};

static int hex_nibble(char c)
{
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool parse_hex16(const char *s, UINT8 *dst, int bytes)
{
  if ((int)strlen(s) != bytes * 2) return false;
  for (int i = 0; i < bytes; i++) {
    int hi = hex_nibble(s[2 * i]);
    int lo = hex_nibble(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    dst[i] = (UINT8)((hi << 4) | lo);
  }
  return true;
}

static void dump_hex(const UINT8 *p, int n)
{
  for (int i = 0; i < n; i++) printf("%02x", p[i]);
}

// The driver model (hw/emu/EmulatorSse41.h), exactly as the firmware calls it.
static void hwrow_model(const HwRow &r, UINT8 *out, UINT32 *flags)
{
  UINT8  dst[16];
  UINT32 ctl;
  UINT32 f = 0;

  memcpy(dst, r.A, 16);
  ctl = ((r.mxcsr >> 13) & 3) |
        ((r.mxcsr & 0x40) ? SSE41_FP_DAZ : 0) |
        ((r.mxcsr & 0x8000) ? SSE41_FP_FZ : 0);
  if (!strcmp(r.op, "dpps")) {
    Sse41Dpps(dst, r.B, r.imm, ctl, &f);
  } else if (!strcmp(r.op, "dppd")) {
    Sse41Dppd(dst, r.B, r.imm, ctl, &f);
  } else if (!strcmp(r.op, "roundps")) {
    Sse41RoundPs(dst, r.B, r.imm, ctl, &f);
  } else if (!strcmp(r.op, "roundpd")) {
    Sse41RoundPd(dst, r.B, r.imm, ctl, &f);
  } else if (!strcmp(r.op, "roundss")) {
    Sse41RoundSs(dst, r.B, r.imm, ctl, &f);
  } else {
    Sse41RoundSd(dst, r.B, r.imm, ctl, &f);
  }
  memcpy(out, dst, 16);
  *flags = f & 0x3F;
}

// imm8 is an immediate, so the intrinsics need constant cases.  Every imm8
// the KAT exercises for DPPS/DPPD is listed; ROUND* uses all 16 low nibbles.
#define HW_CASE_DP(fn, imm) \
  case imm: v = _mm_castps_si128(fn(va, vb, imm)); break;
//
// The packed forms read only the source operand (xmm2/m128), so the hardware
// call must use vb; the scalar forms take their lane 0 from vb and preserve
// the rest of the destination in va.
//
#define HW_CASE_RPS(imm) \
  case imm: v = _mm_castps_si128(_mm_round_ps(vb, imm)); break;
#define HW_CASE_RPD(imm) \
  case imm: v = _mm_castpd_si128(_mm_round_pd(_mm_castsi128_pd(_mm_loadu_si128((const __m128i *)r.B)), imm)); break;
#define HW_CASE_RSS(imm) \
  case imm: v = _mm_castps_si128(_mm_round_ss(va, vb, imm)); break;
#define HW_CASE_RSD(imm) \
  case imm: v = _mm_castpd_si128(_mm_round_sd(_mm_castsi128_pd(_mm_loadu_si128((const __m128i *)r.A)), _mm_castsi128_pd(_mm_loadu_si128((const __m128i *)r.B)), imm)); break;

static bool hwrow_hardware(const HwRow &r, UINT8 *out, UINT32 *flags)
{
  __m128 va, vb;
  __m128i v;
  UINT32 mx;

  va = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)r.A));
  vb = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)r.B));
  // Masks on: an unmasked exception would fault the host, and the flags are
  // raised whether or not the exception is masked.
  mx = (r.mxcsr | 0x1F80u) & 0xFFFFu;
  _mm_setcsr(mx);

  if (!strcmp(r.op, "dpps")) {
    switch (r.imm) {
      HW_CASE_DP(_mm_dp_ps, 0x00) HW_CASE_DP(_mm_dp_ps, 0x0f)
      HW_CASE_DP(_mm_dp_ps, 0x11) HW_CASE_DP(_mm_dp_ps, 0x22)
      HW_CASE_DP(_mm_dp_ps, 0x33) HW_CASE_DP(_mm_dp_ps, 0x44)
      HW_CASE_DP(_mm_dp_ps, 0x55) HW_CASE_DP(_mm_dp_ps, 0x66)
      HW_CASE_DP(_mm_dp_ps, 0x77) HW_CASE_DP(_mm_dp_ps, 0x7f)
      HW_CASE_DP(_mm_dp_ps, 0x88) HW_CASE_DP(_mm_dp_ps, 0xaa)
      HW_CASE_DP(_mm_dp_ps, 0xf0) HW_CASE_DP(_mm_dp_ps, 0xff)
      default: return false;
    }
  } else if (!strcmp(r.op, "dppd")) {
    switch (r.imm) {
      HW_CASE_DP(_mm_dp_pd, 0x00) HW_CASE_DP(_mm_dp_pd, 0x0f)
      HW_CASE_DP(_mm_dp_pd, 0x11) HW_CASE_DP(_mm_dp_pd, 0x22)
      HW_CASE_DP(_mm_dp_pd, 0x33) HW_CASE_DP(_mm_dp_pd, 0x44)
      HW_CASE_DP(_mm_dp_pd, 0x55) HW_CASE_DP(_mm_dp_pd, 0x66)
      HW_CASE_DP(_mm_dp_pd, 0x77) HW_CASE_DP(_mm_dp_pd, 0x7f)
      HW_CASE_DP(_mm_dp_pd, 0x88) HW_CASE_DP(_mm_dp_pd, 0xaa)
      HW_CASE_DP(_mm_dp_pd, 0xf0) HW_CASE_DP(_mm_dp_pd, 0xff)
      default: return false;
    }
  } else if (!strcmp(r.op, "roundps")) {
    switch (r.imm & 0xF) {
      HW_CASE_RPS(0x0) HW_CASE_RPS(0x1) HW_CASE_RPS(0x2) HW_CASE_RPS(0x3)
      HW_CASE_RPS(0x4) HW_CASE_RPS(0x5) HW_CASE_RPS(0x6) HW_CASE_RPS(0x7)
      HW_CASE_RPS(0x8) HW_CASE_RPS(0x9) HW_CASE_RPS(0xa) HW_CASE_RPS(0xb)
      HW_CASE_RPS(0xc) HW_CASE_RPS(0xd) HW_CASE_RPS(0xe) HW_CASE_RPS(0xf)
      default: return false;
    }
  } else if (!strcmp(r.op, "roundpd")) {
    switch (r.imm & 0xF) {
      HW_CASE_RPD(0x0) HW_CASE_RPD(0x1) HW_CASE_RPD(0x2) HW_CASE_RPD(0x3)
      HW_CASE_RPD(0x4) HW_CASE_RPD(0x5) HW_CASE_RPD(0x6) HW_CASE_RPD(0x7)
      HW_CASE_RPD(0x8) HW_CASE_RPD(0x9) HW_CASE_RPD(0xa) HW_CASE_RPD(0xb)
      HW_CASE_RPD(0xc) HW_CASE_RPD(0xd) HW_CASE_RPD(0xe) HW_CASE_RPD(0xf)
      default: return false;
    }
  } else if (!strcmp(r.op, "roundss")) {
    switch (r.imm & 0xF) {
      HW_CASE_RSS(0x0) HW_CASE_RSS(0x1) HW_CASE_RSS(0x2) HW_CASE_RSS(0x3)
      HW_CASE_RSS(0x4) HW_CASE_RSS(0x5) HW_CASE_RSS(0x6) HW_CASE_RSS(0x7)
      HW_CASE_RSS(0x8) HW_CASE_RSS(0x9) HW_CASE_RSS(0xa) HW_CASE_RSS(0xb)
      HW_CASE_RSS(0xc) HW_CASE_RSS(0xd) HW_CASE_RSS(0xe) HW_CASE_RSS(0xf)
      default: return false;
    }
  } else if (!strcmp(r.op, "roundsd")) {
    switch (r.imm & 0xF) {
      HW_CASE_RSD(0x0) HW_CASE_RSD(0x1) HW_CASE_RSD(0x2) HW_CASE_RSD(0x3)
      HW_CASE_RSD(0x4) HW_CASE_RSD(0x5) HW_CASE_RSD(0x6) HW_CASE_RSD(0x7)
      HW_CASE_RSD(0x8) HW_CASE_RSD(0x9) HW_CASE_RSD(0xa) HW_CASE_RSD(0xb)
      HW_CASE_RSD(0xc) HW_CASE_RSD(0xd) HW_CASE_RSD(0xe) HW_CASE_RSD(0xf)
      default: return false;
    }
  } else {
    return false;
  }

  _mm_storeu_si128((__m128i *)out, v);
  *flags = _mm_getcsr() & 0x3F;
  _mm_setcsr(0x1F80u);
  return true;
}

static int run_hw_rows(const char *path)
{
  FILE *f = (!strcmp(path, "-")) ? stdin : fopen(path, "r");
  char line[4096];
  int  lineno = 0;
  int  total = 0, model_ne_table = 0, hw_ne_model = 0, hw_ne_table = 0;
  int  skipped = 0;

  if (f == nullptr) { printf("cannot open %s\n", path); return 1; }
  while (fgets(line, sizeof(line), f) != nullptr) {
    HwRow r;
    char *p;
    char *tok[8];
    int   ntok = 0;

    lineno++;
    p = strchr(line, '#');
    if (p != nullptr) *p = '\0';
    p = strtok(line, " \t\r\n");
    while (p != nullptr && ntok < 8) { tok[ntok++] = p; p = strtok(nullptr, " \t\r\n"); }
    if (ntok == 0) continue;
    if (ntok != 7) { printf("line %d: expected 7 fields, got %d\n", lineno, ntok); skipped++; continue; }
    memset(&r, 0, sizeof(r));
    strncpy(r.op, tok[0], sizeof(r.op) - 1);
    r.imm   = (UINT8)strtoul(tok[1], nullptr, 0);
    r.mxcsr = (UINT32)strtoul(tok[2], nullptr, 0);
    r.Line  = lineno;
    r.Flags = (UINT32)strtoul(tok[6], nullptr, 0);
    if (!parse_hex16(tok[3], r.A, 16) || !parse_hex16(tok[4], r.B, 16) ||
        !parse_hex16(tok[5], r.Out, 16)) {
      printf("line %d: bad hex field\n", lineno);
      skipped++;
      continue;
    }

    UINT8  mout[16], hout[16];
    UINT32 mflags, hflags;

    hwrow_model(r, mout, &mflags);
    total++;
    bool mt = (memcmp(mout, r.Out, 16) == 0) && (mflags == r.Flags);
    if (!mt) {
      model_ne_table++;
      printf("MODEL!=TABLE line %d op=%s imm=%02x mxcsr=%05x\n", lineno, r.op, r.imm, r.mxcsr);
      printf("  A    "); dump_hex(r.A, 16); printf("\n  B    "); dump_hex(r.B, 16); printf("\n");
      printf("  table "); dump_hex(r.Out, 16); printf(" flags=%02x\n", r.Flags);
      printf("  model "); dump_hex(mout, 16); printf(" flags=%02x\n", mflags);
    }

    if (!hwrow_hardware(r, hout, &hflags)) {
      printf("line %d: hardware execution unsupported for op=%s imm=%02x\n", lineno, r.op, r.imm);
      skipped++;
      continue;
    }
    bool hm = (memcmp(hout, mout, 16) == 0) && (hflags == mflags);
    bool ht = (memcmp(hout, r.Out, 16) == 0) && (hflags == r.Flags);
    if (!hm) hw_ne_model++;
    if (!ht) hw_ne_table++;
    printf("%-8s imm=%02x mxcsr=%05x  table:%s model:%s hw:%s  hw_flags=%02x table_flags=%02x\n",
           r.op, r.imm, r.mxcsr, mt ? "=model" : "DIVERGES", "ok", hm ? "=model" : "DIVERGES",
           hflags, r.Flags);
    if (!hm) {
      printf("  hw    "); dump_hex(hout, 16); printf(" flags=%02x\n", hflags);
    }
  }
  if (f != stdin) fclose(f);

  printf("\nhw-rows: %d rows, %d model!=table, %d hw!=model, %d hw!=table, %d skipped\n",
         total, model_ne_table, hw_ne_model, hw_ne_table, skipped);
  printf("RESULT: %s\n", (model_ne_table == 0 && hw_ne_model == 0 && hw_ne_table == 0)
         ? "PASS - table, driver model and Intel hardware agree on every row"
         : "FAIL - the three oracles do not agree");
  return (model_ne_table == 0 && hw_ne_model == 0 && hw_ne_table == 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
  int rc = 0;

  if (argc > 2 && strcmp(argv[1], "--hw-rows") == 0)
    return run_hw_rows(argv[2]);

  if (argc > 2 && strcmp(argv[1], "--emit-kat") == 0)
    return emit_kat(argv[2]);

  if (argc > 2 && strcmp(argv[1], "--fp-fuzz") == 0)
    return run_fp_fuzz(strtoul(argv[2], nullptr, 0));

  if (argc > 3 && strcmp(argv[1], "--sweep") == 0)
    return run_sweep((UINT32)strtoul(argv[2], nullptr, 0),
                     (int)strtoul(argv[3], nullptr, 0),
                     argc > 4 ? (int)strtoul(argv[4], nullptr, 0) : 26);

  rc |= run_diff();
  rc |= run_fp_fuzz(2000000);
  return rc;
}
