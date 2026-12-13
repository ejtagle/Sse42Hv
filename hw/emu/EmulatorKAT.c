/** @file
  Comprehensive known-answer test harness for the SSE4.2 emulator.

  This file is the C counterpart of scripts/gen_emulator_kat.py.  The
  Python script computes reference expected values for every supported
  instruction form (independently of the C emulator) and emits the
  expected byte patterns into EmulatorKAT.h.  This file drives each
  KAT through EmulatorEmulateStream() and prints PASS/FAIL.

  Coverage (the SSE4.1 set is the 1,048-row oracle table in
  EmulatorKATSse41.h, replayed once per row, plus the targeted KATs listed
  below; the PCMPxSTRx table is a separate 1,049-row table):
    POPCNT        12 KATs  (r32/rm32 zero, allset, partial; r64/rm64;
                            r64 with a memory operand; r64 with REX.B/r11;
                            VM86 and 32-bit-mode addressing; the per-encoding
                            table)
    CRC32         19 KATs  (r32/rm8 'A'; r32/rm32 dword; r32/rm16 word - added v0.24.1;
                             r/m8 byte-register decode: SIL/DIL/BPL/SPL with REX and
                             AH/CH/DH/BH without REX - added for the Windows-critical
                             REX_B-vs-Rex bug; R8B..R15B (REX.B byte-register
                             forms))
    PCMPEQQ        3 KATs  (reg-reg mixed eq/neq; REX.R/xmm8 form; 16-bit-mode
                            [bx] memory operand)
    PCMPGTQ        1 KAT   (signed 64-bit)
    PTEST          1 KAT   (partial overlap, CF+ZF semantics)
    PMULLD         1 KAT   (4 - 32-bit lanes)
    PBLENDW        1 KAT   (imm8=0x55)
    PINSRD         1 KAT   (lane 1)
    PINSRQ         1 KAT   (lane 1, REX.W 64-bit insert - V31 C-4)
    PEXTRD         1 KAT   (lane 2)
    PEXTRQ         1 KAT   (lane 1, REX.W 64-bit extract - V31 C-4)
    PCMPISTRI      9 KATs  (byte/word, signed/unsigned, ranges/equal-any/
                            equal-ordered, plus one m128 memory operand)
    PCMPESTRI      1 KAT   (equal-any, imm8=0, explicit length - added v0.24.1)
    PCMPxSTRx      7 KATs  (table-driven differential over the 1,049-row
                            PCMPxSTRx table: every imm8 of every form plus the
                            polarity 1/3 sweeps; the *M forms - PCMPISTRM and
                            PCMPESTRM - and the polarity-1/3 aggregation are
                            covered here.  One row is one vector; the polarity
                            sweeps re-run a subset, so the number of instruction
                            replays is larger than the row count)
    PCMPISTRM      1 KAT   (equal-any, imm8=0x40 bitmask)
    AESENC         1 KAT   (FIPS-197 vector)
    AESENCLAST     1 KAT
    AESDEC         1 KAT
    AESDECLAST     1 KAT
    AESIMC         1 KAT
    AESKEYGENASSIST 1 KAT  (rcon=0x01)
    PCLMULQDQ      5 KATs (lo*lo, lo*hi, hi*hi, all-ones carry, lo*hi lane 01)
    RDRAND         1 KAT   (behavioral: CF=1, two reads differ)
    RDSEED         1 KAT   (behavioral: CF=1)
    MOVBE          2 KATs  (32-bit load + 32-bit store, both [rbx])

  Form coverage added for LV15: every vector above except the last three POPCNT
  entries and the three MOVBE ones used mod=11 register operands in the 0..3
  range, so the ModR/M memory forms, the REX.B/REX.R high registers and the
  16-bit vector forms had no KAT at all.  Those corners are now covered
  explicitly (POPCNT64_MEM_RBX, POPCNT64_REXB_R11, PCMPISTRI_MEM_RAX,
  PCMPEQQ_REXR_XMM8, PCMPEQQ_MEM16_VM86).

  V62 closed the residuals V61 named: MOVBE in a 16-bit code segment (four
  vectors), REX.W variants of the Mod=3 fault forms (three), 67 address-size
  forms of the v61 memory operands (twelve), per-opcode high registers (the
  generated mSse41HighKat table, 84 rows, plus 31 vectors for the non-table
  instructions), RDRAND/RDSEED Mod!=3 faults (two) and the XSAVEOPT
  skip-freedom coherence check (one).  The run-time total is 269; see
  docs/V62_KAT_RESIDUAL_FORMS.md for the oracle behind every group.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>

#include "Emulator.h"
#include "VmxExit.h"
#include "Internal.h"
#include "CpuGate.h"
#include "Apic.h"
#include "EmulatorKAT.h"
#include "EmulatorKATForms.h"
#include "EmulatorKATPopcnt.h"
#include "EmulatorKATPcmpxstr.h"
#include "EmulatorKATSse41.h"
#include "VmxExit.h"
#include "Msr.h"
#include "GuestMemory.h"
#include "Vmx.h"
#include "Sipi.h"

//
// v50 (KAT audit, P3): EMULATOR_KAT_COUNT was 53 while the enum ended at id 50.
// Nothing iterated the enum, so the drift was invisible; this assertion makes
// any future id addition (or a forgotten macro update) a build error.
//
STATIC_ASSERT (
  EMULATOR_KAT_COUNT == (EmuKat_SIPI_VM86_GP_INTERCEPT + 1),
  "EMULATOR_KAT_COUNT must equal the number of ids in EMULATOR_KAT_ID"
  );

//
// v52 (audit L-6): the generated differential tables must contain exactly the
// row count their headers advertise.  C11 6.7.9p21 zero-fills a short
// initializer list, so a truncated table would not be a build error - it
// would silently become a set of all-zero rows that all pass trivially.
//
// NOTE: the three ARRAY_SIZE() asserts below are tautological - the array is
// declared with the macro as its bound, so ARRAY_SIZE always equals it, and a
// short initialiser zero-fills rather than shrinking the array.  They document
// the contract; they do not verify the row count.  tools/kat_row_counts.py
// (run by verify.yml) counts initialisers and is the real check.
//
STATIC_ASSERT (ARRAY_SIZE (mPcmpxstrKat) == PCMPXSTR_KAT_COUNT,
               "mPcmpxstrKat must have exactly PCMPXSTR_KAT_COUNT rows");
STATIC_ASSERT (ARRAY_SIZE (mSse41Kat) == SSE41_KAT_COUNT,
               "mSse41Kat must have exactly SSE41_KAT_COUNT rows");
STATIC_ASSERT (ARRAY_SIZE (mSse41HighKat) == SSE41_HIGH_KAT_COUNT,
               "mSse41HighKat must have exactly SSE41_HIGH_KAT_COUNT rows");
STATIC_ASSERT (ARRAY_SIZE (mPopcntKat) == POPCNT_KAT_COUNT,
               "mPopcntKat must have exactly POPCNT_KAT_COUNT rows");

//
// Reference byte patterns emitted by gen_emulator_kat.py.
// These mirror the values the Python oracle computed independently.
//

//
// Per-test expected values, computed by gen_emulator_kat.py.
// Each entry is the post-state we compare against the live emulator
// output.  Stored as bytes for XMM results and as UINT32/UINT64 for
// GPR results.
//

// KAT entry context: per-test scratch buffer for memory operands.
// mKatMem16 is the operand of the 16-bit-mode PCMPEQQ KAT, so it MUST be
// 16-byte aligned: PCMPEQQ is a Type-4 SSE instruction and an unaligned m128
// operand is #GP(0) (V29 alignment check).
STATIC UINT32  mKatMem32;
STATIC UINT64  mKatMem64;
STATIC UINT8   mKatMem16[16] __attribute__((aligned (16)));

//
// VM86 / 16-bit regression vectors (v0.25.11).  In a 16-bit context the
// default operand size is 16 bits and the 66/67 prefixes toggle *up* to 32,
// ModR/M uses the 16-bit addressing forms and the data-segment base is part
// of the effective address.  Before this, such an instruction was decoded as
// long-mode code: wrong length, wrong operand width, address without base.
//
STATIC CONST UINT8  mKatInsn_POPCNT16_MEM_VM86[]     = { 0xF3,0x0F,0xB8,0x07 };
STATIC CONST UINT8  mKatInsn_POPCNT32_MEM_VM86_66[]  = { 0x66,0xF3,0x0F,0xB8,0x07 };
STATIC CONST UINT8  mKatInsn_POPCNT32_SSDI_VM86[]    = { 0x66,0x36,0xF3,0x0F,0xB8,0x85,0x34,0x12 };

//
// XSAVE-family encodings for the architectural guards (NV3a) and for the
// request-mask (RFBM) KATs.  XSAVE [rax] is 0F AE /4 with a memory operand;
// XSAVE [rbx] (ModR/M 0x23) exists because EDX:EAX is the instruction's
// request mask and RAX therefore cannot also hold the area pointer.  XGETBV
// has no ModR/M and its trailing 0xD0 byte decodes as Mod=3, Reg=2, Rm=0.
//
STATIC CONST UINT8  mKatInsn_XSAVE_RAX[]             = { 0x0F,0xAE,0x20 };
STATIC CONST UINT8  mKatInsn_XSAVE_RBX[]             = { 0x0F,0xAE,0x23 };
STATIC CONST UINT8  mKatInsn_XSETBV[]                = { 0x0F,0x01,0xD1 };
STATIC CONST UINT8  mKatInsn_XGETBV[]                = { 0x0F,0x01,0xD0 };
//
// XRSTOR [rbx]: 0F AE /5 with mod=00, reg=101, rm=011 -> ModR/M 0x2B.
//
STATIC CONST UINT8  mKatInsn_XRSTOR_RBX[]            = { 0x0F,0xAE,0x2B };
//
// The REX.W forms, declared here (v61) so the XSAVEOPT KAT earlier in the file
// can use them; the XSAVE legacy-region KAT further down uses the same arrays.
//
STATIC CONST UINT8  mKatInsn_XSAVE64_RBX[]           = { 0x48,0x0F,0xAE,0x23 };
STATIC CONST UINT8  mKatInsn_XRSTOR64_RBX[]          = { 0x48,0x0F,0xAE,0x2B };
//
// V30-E prefix vectors.  Redundant legacy prefixes are legal on x86-64 as long
// as the whole instruction fits in 15 bytes.  PCMPEQQ with five 66 prefixes is
// still one PCMPEQQ; the decoder used to stop after four and treat the fifth
// prefix as the opcode, so the guest received a #UD for a legal instruction.
//
STATIC CONST UINT8  mKatInsn_PCMPEQQ_5PFX[]          =
  { 0x66,0x66,0x66,0x66,0x66, 0x0F,0x38,0x29,0xC1 };   // pcmpeqq xmm0, xmm1
//
// The same opcode with fourteen prefixes is 18 bytes - longer than the 15-byte
// architectural limit - so it must be rejected (and must not read past the
// decode buffer; the buffer is deliberately larger than 15 bytes).
//
STATIC CONST UINT8  mKatInsn_PCMPEQQ_OVERLONG[]      =
  { 0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,
    0x66,0x66,0x66,0x66,0x66,0x66, 0x0F,0x38,0x29,0xC1 };
//
// Alignment vectors: m128 memory operand addressed as [rbx] (mod=00, rm=011).
//
STATIC CONST UINT8  mKatInsn_PCMPEQQ_MEM_RBX[]       = { 0x66,0x0F,0x38,0x29,0x03 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_MEM_RBX[]     = { 0x66,0x0F,0x3A,0x63,0x03,0x00 };

// PCMPEQQ: lane0 eq (0xFF-8), lane1 neq (0x00-8)
STATIC CONST UINT8  mKatExpected_PCMPEQQ[] = {
  0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

// PCMPGTQ: lane0 (0 > -1 = true), lane1 (INT64_MAX > 0 = true) -> both 0xFF
STATIC CONST UINT8  mKatExpected_PCMPGTQ[] = {
  0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
  0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
};

// PMULLD: 1*10, 2*20, 3*30, 4*40 = 10, 40, 90, 160
STATIC CONST UINT8  mKatExpected_PMULLD[] = {
  0x0A,0x00,0x00,0x00,  0x28,0x00,0x00,0x00,
  0x5A,0x00,0x00,0x00,  0xA0,0x00,0x00,0x00,
};

// PBLENDW imm=0x55: alternating AA/BB words
STATIC CONST UINT8  mKatExpected_PBLENDW55[] = {
  0xBB,0xBB, 0xAA,0xAA, 0xBB,0xBB, 0xAA,0xAA,
  0xBB,0xBB, 0xAA,0xAA, 0xBB,0xBB, 0xAA,0xAA,
};

// PINSRD imm=1: 0xDEADBEEF at lane 1
STATIC CONST UINT8  mKatExpected_PINSRD1[] = {
  0x00,0x00,0x00,0x00,
  0xEF,0xBE,0xAD,0xDE,
  0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,
};

// PINSRQ imm=1 (REX.W): the whole 64-bit 0x1122334455667788 in quadword lane 1.
// The 32-bit form would have written 0x55667788 into dword lane 1 instead.
STATIC CONST UINT8  mKatExpected_PINSRQ1[] = {
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
};

// AESENC reference (state=0..15, rk=0x10..0x1F, computed by gen_emulator_kat.py)
STATIC CONST UINT8  mKatExpected_AESENC[] = {
  0x7A,0x7B,0x4E,0x56,0x38,0x78,0x25,0x46,
  0xA8,0xC0,0x47,0x7A,0x3B,0x81,0x3F,0x43,
};

// AESENCLAST reference
STATIC CONST UINT8  mKatExpected_AESENCLAST[] = {
  0x73,0x7A,0x75,0x65,0xE6,0x14,0xBD,0x6C,
  0x28,0xCE,0x6D,0xDE,0xE2,0x61,0x71,0x34,
};

// AESDEC reference
STATIC CONST UINT8  mKatExpected_AESDEC[] = {
  0x03,0xB2,0x84,0x0F,0x3A,0x0C,0x3F,0x79,
  0x0F,0x56,0xE8,0xA9,0xDA,0xA0,0x85,0x4E,
};

// AESDECLAST reference
STATIC CONST UINT8  mKatExpected_AESDECLAST[] = {
  0x42,0xE2,0xB1,0x2B,0x24,0x1C,0xC1,0x89,
  0xA7,0x2F,0x70,0xE0,0x9D,0x5D,0xBB,0xCA,
};

// AESIMC reference (state=0..15)
STATIC CONST UINT8  mKatExpected_AESIMC[] = {
  0x0A,0x0F,0x08,0x0D,0x0E,0x0B,0x0C,0x09,
  0x02,0x07,0x00,0x05,0x06,0x03,0x04,0x01,
};

//
// AESKEYGENASSIST imm8=0x01 reference (SDM lanes, derived independently).
//
// Input 12 34 56 78 9A BC DE F0 12 34 56 78 9A BC DE F0:
//   X1 = X3 = 9A BC DE F0 -> SubWord = B8 65 1D 8C
//   lane 0 = SubWord(X1)                  = B8 65 1D 8C
//   lane 1 = RotWord(SubWord(X1)) ^ RCON  = 64 1D 8C B8
//   lane 2 = SubWord(X3)                  = B8 65 1D 8C
//   lane 3 = RotWord(SubWord(X3)) ^ RCON  = 64 1D 8C B8
//
// The previous constant had zeros in lanes 0/2 and no RotWord/RCON in lane 1:
// it was generated from the implementation instead of the SDM, which is why the
// wrong lane wiring passed the boot KAT.  S-box values here come from the
// published FIPS-197 S-box (S(9A)=B8, S(BC)=65, S(DE)=1D, S(F0)=8C).
//
STATIC CONST UINT8  mKatExpected_AESKEYGENASSIST01[] = {
  0xB8,0x65,0x1D,0x8C,
  0x64,0x1D,0x8C,0xB8,
  0xB8,0x65,0x1D,0x8C,
  0x64,0x1D,0x8C,0xB8,
};

// PCLMULQDQ lo*lo: 2*3=6
STATIC CONST UINT8  mKatExpected_PCLMUL_lo_lo[] = {
  0x06,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

// PCLMULQDQ lo*hi: 2*3=6
STATIC CONST UINT8  mKatExpected_PCLMUL_lo_hi[] = {
  0x06,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

// PCLMULQDQ hi*hi: 2*3=6
STATIC CONST UINT8  mKatExpected_PCLMUL_hi_hi[] = {
  0x06,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

//
// v50: dense-operand PCLMULQDQ vectors.  Both expected values were derived
// independently of EmulatorCrypto.c with a bit-at-a-time carry-less multiply
// (scripts/verify_crypto.py --check): an all-ones * all-ones product puts a set
// bit in every even position of the 128-bit result, so any dropped or
// mis-shifted 64x64->128 term shows up; the second selects A's HIGH lane and
// B's LOW lane (imm8=0x01), the one lane pair the original three KATs missed.
//
STATIC CONST UINT8  mKatExpected_PCLMUL_carry[] = {
  0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,
  0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,
};

STATIC CONST UINT8  mKatExpected_PCLMUL_lane01[] = {
  0x31,0x40,0x71,0x80,0xB1,0xC0,0xF1,0x00,
  0x31,0x40,0x71,0x80,0xB1,0xC0,0xF1,0x00,
};

// PCMPISTRI equal-any imm=0: index = position of first match in B (the SOURCE)
// 'hello' vs 'world' - A=[h,e,l,l,o] B=[w,o,r,l,d]
// Imm=0: equal-any, find LSB set.  Equal-any sets bit j when B[j] is in A:
//   B[0]='w' in A? no
//   B[1]='o' in A? yes -> bit 1 set
//   B[2]='r' in A? no
//   B[3]='l' in A? yes -> bit 3 set
//   B[4]='d' in A? no
//   IntRes1 = 0b01010 = 0x0A; LSB set = bit 1 -> index = 1
#define  mKatExpected_PCMPISTRI_idx   1U

// PCMPISTRM equal-any imm=0x20 (masked positive, raw mask): XMM0 = IntRes1
// zero-extended into the low 16 bits.  'abc' vs 'axc' - A=[a,b,c], B=[a,x,c]
//   B[0]='a' in A? yes -> bit 0
//   B[1]='x' in A? no
//   B[2]='c' in A? yes -> bit 2
//   IntRes1 = 0b101 = 0x05 -> XMM0 = {0x05, 0x00, 0x00, ...}
#define  mKatExpected_PCMPISTRM_mask 0x0005U
STATIC CONST UINT8  mKatExpected_PCMPISTRM_xmm[] = {
  0x05,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

//
// Helper: compare 16-byte XMM register against an expected byte array.
//
STATIC
BOOLEAN
KatCompareXmm (
  IN UINT8        XmmIndex,
  IN CONST UINT8  *Expected
  )
{
  UINT8  Got[16];
  X86GetXmm (XmmIndex, Got);
  return CompareMem (Got, Expected, 16) == 0;
}

//
// Helper: pretty-print XMM contents on failure.
//
STATIC
VOID
KatDumpXmm (
  IN UINT8  XmmIndex
  )
{
  UINT8  Got[16];
  X86GetXmm (XmmIndex, Got);
  DEBUG ((DEBUG_ERROR,
          "    xmm%d = %02x %02x %02x %02x %02x %02x %02x %02x "
          "%02x %02x %02x %02x %02x %02x %02x %02x\n",
          XmmIndex,
          Got[0], Got[1], Got[2], Got[3], Got[4], Got[5], Got[6], Got[7],
          Got[8], Got[9], Got[10], Got[11], Got[12], Got[13], Got[14], Got[15]));
}

//
// Pass/fail counters, visible to the caller.
//
STATIC UINTN  mKatPass = 0;
STATIC UINTN  mKatFail = 0;

//
// v60 (first real-hardware boot): the FIRST failing check.  The target board
// has no serial port, so the "[KAT] FAIL <name>" lines are invisible there;
// the driver copies this name into its refusal record and the boot menu puts
// it on screen.  The harness is sequential, so the first failure is the cause
// of every later one.
//
STATIC CONST CHAR8  *mKatFirstFailureName = NULL;
STATIC UINTN         mKatFirstFailureStep = 0;

//
// v61 (form coverage): the labels that PASSED in this run.  KatFormCoverage()
// runs last and requires every row of mKatForms[] (EmulatorKATForms.h) to be
// present here, so a form whose vector was deleted, renamed or skipped is a
// boot failure that names the missing form - no serial port required.
//
#define KAT_MAX_RECORDED_PASSES  512
STATIC CONST CHAR8  *mKatPassedNames[KAT_MAX_RECORDED_PASSES];
STATIC UINTN         mKatPassedCount = 0;

STATIC
VOID
KatNotePass (
  IN CONST CHAR8  *Name
  )
{
  if (mKatPassedCount < KAT_MAX_RECORDED_PASSES) {
    mKatPassedNames[mKatPassedCount++] = Name;
  }
}

STATIC
BOOLEAN
KatLabelPassed (
  IN CONST CHAR8  *Name
  )
{
  UINTN  i;

  for (i = 0; i < mKatPassedCount; i++) {
    if (AsciiStrCmp (mKatPassedNames[i], Name) == 0) {
      return TRUE;
    }
  }
  return FALSE;
}


#define KAT_NOTE_FAILURE(name)  \
  do { \
    if (mKatFirstFailureName == NULL) { \
      mKatFirstFailureName = #name; \
      mKatFirstFailureStep = mKatPass + mKatFail + 1; \
    } \
  } while (0)

//
// Run one KAT entry, comparing its post-state to the expected.
// Returns TRUE on pass, FALSE on fail.
//

#define KAT_BEGIN()  \
  do { ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent)); gGuestCurrent->OrigRip = 0x1000; } while (0)

#define KAT_RUN(name)  \
  Status = EmulatorEmulateStream (mKatInsn_##name, sizeof (mKatInsn_##name)); \
  if (EFI_ERROR (Status)) { \
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL %a: emulator returned %r\n", #name, Status)); \
    KAT_NOTE_FAILURE (name); \
    mKatFail++;  return; \
  }

#define KAT_PASS(name)  \
  do { DEBUG ((DEBUG_INFO, "[KAT] PASS %a\n", #name)); KatNotePass (#name); mKatPass++; } while (0)

//
// KAT_FAIL takes (name, fmt, ...) where fmt is a printf-style format
// string and the variadic args are its arguments.  We pass #name as
// the first arg so the format MUST include "%a: " at the start to
// receive it.  Use as:  KAT_FAIL (Foo, "%a: rax=0x%lx", "tag", Rax);
//
#define KAT_FAIL(name, fmt, ...)  \
  do { DEBUG ((DEBUG_ERROR, "[KAT] FAIL %a: " fmt "\n", #name, ##__VA_ARGS__)); KAT_NOTE_FAILURE (name); mKatFail++; } while (0)

//
// Per-KAT procedures.  Each is a small static function so the compiler
// can keep the test scaffolding small.
//

STATIC
VOID
KatPopcnt32_EAX_EBX_partial (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = 0xF0F0F0F0F0F0F0F0ULL;
  KAT_RUN (POPCNT32_EAX_EBX);
  if (gGuestCurrent->Rax != 0x10) {
    KAT_FAIL (POPCNT32_EAX_EBX, "rax=0x%lx expected 0x10", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_EAX_EBX);
}

STATIC
VOID
KatPopcnt64_RAX_RBX (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = 0xF0F0F0F0F0F0F0F0ULL;
  KAT_RUN (POPCNT64_RAX_RBX);
  if (gGuestCurrent->Rax != 0x20) {
    KAT_FAIL (POPCNT64_RAX_RBX, "rax=0x%lx expected 0x20", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT64_RAX_RBX);
}

STATIC
VOID
KatPopcnt32_zero (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = 0;
  KAT_RUN (POPCNT32_EAX_EBX_zero);
  if (gGuestCurrent->Rax != 0) {
    KAT_FAIL (POPCNT32_EAX_EBX_zero, "rax=0x%lx expected 0", gGuestCurrent->Rax);
    return;
  }
  // ZF should be set when result is zero
  if ((gGuestCurrent->OrigRflags & BIT6) == 0) {
    KAT_FAIL (POPCNT32_EAX_EBX_zero, "ZF not set on zero result");
    return;
  }
  KAT_PASS (POPCNT32_EAX_EBX_zero);
}

STATIC
VOID
KatPopcnt32_allset (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = 0xFFFFFFFFULL;
  KAT_RUN (POPCNT32_EAX_EBX_allset);
  if (gGuestCurrent->Rax != 32) {
    KAT_FAIL (POPCNT32_EAX_EBX_allset, "rax=0x%lx expected 32", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_EAX_EBX_allset);
}

//
// POPCNT AX, [BX] in a 16-bit context: no 66 prefix, so the operand is 16
// bits; [BX] is the 16-bit addressing form; DS base supplies the high part of
// the linear address.
//
STATIC
VOID
KatPopcnt16_mem_vm86 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0x0000000F;                      // low word = 0x000F -> 4 bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x10);
  gGuestCurrent->Rbx = 0x10;                   // [bx] -> the scratch buffer
  KAT_RUN (POPCNT16_MEM_VM86);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if ((gGuestCurrent->Rax & 0xFFFF) != 4) {
    KAT_FAIL (POPCNT16_MEM_VM86, "rax=0x%lx expected 4 (16-bit operand)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT16_MEM_VM86);
}

//
// POPCNT EAX, [BX] in a 16-bit context: the 66 prefix raises the operand to
// 32 bits (the opposite of its long-mode meaning).
//
STATIC
VOID
KatPopcnt32_mem_vm86_66 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0xF0F0F0F0;                      // 16 set bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x10);
  gGuestCurrent->Rbx = 0x10;
  KAT_RUN (POPCNT32_MEM_VM86_66);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_MEM_VM86_66, "rax=0x%lx expected 16 (66 raises to 32)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_MEM_VM86_66);
}

//
// POPCNT EAX, SS:[DI+0x1234]: disp16 addressing plus the SS override, whose
// base must be used instead of DS.
//
STATIC
VOID
KatPopcnt32_ssdi_vm86 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0x0000FFFF;                      // 16 set bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_SS, (UINT64)Base - 0x1234);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  gGuestCurrent->Rdi = 0;                      // [di+0x1234] -> the buffer
  KAT_RUN (POPCNT32_SSDI_VM86);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_SS, 0);
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_SSDI_VM86, "rax=0x%lx expected 16 (SS base + disp16)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_SSDI_VM86);
}

//
// POPCNT RAX, [RBX] in long mode: the ModR/M addressing path with a memory
// operand.  Every other POPCNT KAT is register-to-register, so a wrong
// effective address was invisible to the harness.
//
STATIC
VOID
KatPopcnt64_mem_rbx (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  mKatMem64 = 0xFFFF0000FFFF0000ULL;             // 32 set bits
  gGuestCurrent->Rbx = (UINT64)(UINTN)&mKatMem64;
  KAT_RUN (POPCNT64_MEM_RBX);
  if (gGuestCurrent->Rax != 32) {
    KAT_FAIL (POPCNT64_MEM_RBX, "rax=0x%lx expected 32 (r64 memory operand)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT64_MEM_RBX);
}

//
// V32/B1: 32-bit compatibility mode, absolute [disp32] memory operand.
//
//   F3 0F B8 05 <disp32>   popcnt eax, dword ptr [disp32]
//
// In long mode mod=00 rm=101 is RIP-relative; in 32-bit mode it is an
// absolute address.  The old two-mode decoder classified CS.L=0,D=1 as long
// mode, so this instruction read from (RIP + 8 + disp32) instead of disp32 -
// exactly the WOW64/32-bit-CRT "absolute global" failure (audit 1.6).  The
// test also pins the operand size: in 32-bit mode the default operand is
// 32-bit, so the 32-bit result must zero-extend into RAX.
//
STATIC
VOID
KatPopcnt32_mem_abs_mode32 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Insn[8] = { 0xF3, 0x0F, 0xB8, 0x05, 0x00, 0x00, 0x00, 0x00 };

  KAT_BEGIN ();
  if ((UINTN)&mKatMem32 > 0xFFFFFFFFULL) {
    KAT_FAIL (POPCNT32_MEM_ABS_MODE32,
              "test scratch 0x%lx is above 4 GiB - a 32-bit absolute operand "
              "cannot address it", (UINT64)(UINTN)&mKatMem32);
    return;
  }
  mKatMem32 = 0xF0F0F0F0u;                       // 16 set bits
  *(UINT32 *)(Insn + 4) = (UINT32)(UINTN)&mKatMem32;
  gGuestCurrent->Rax = 0xDEADBEEFDEADBEEFULL;    // must become 16 (zero-extended)
  EmulatorSetDecodeMode (X86_DECODE_MODE_32);
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (POPCNT32_MEM_ABS_MODE32,
              "emulator returned %r (32-bit absolute [disp32] not decoded)",
              Status);
    return;
  }
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_MEM_ABS_MODE32,
              "rax=0x%lx expected 16 (abs [0x%lx], 32-bit operand)",
              gGuestCurrent->Rax, (UINT64)(UINTN)&mKatMem32);
    return;
  }
  KAT_PASS (POPCNT32_MEM_ABS_MODE32);
}

//
// V32/B1: 32-bit mode applies the REAL data-segment base.  Same POPCNT
// absolute form, but DS.base = 0x1000 and the displacement points 0x1000
// below the scratch, so only "disp32 + DS.base" reaches the data.  This is
// the legacy-protected-mode case (the SIPI/S3 32-bit phases run with
// EFER.LMA=0, where CS/DS bases are descriptor bases, not the long-mode
// forced zero).
//
STATIC
VOID
KatPopcnt32_mem_abs_dsbase_mode32 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Insn[8] = { 0xF3, 0x0F, 0xB8, 0x05, 0x00, 0x00, 0x00, 0x00 };
  UINT32      Addr = (UINT32)(UINTN)&mKatMem32;

  KAT_BEGIN ();
  if (((UINTN)&mKatMem32 > 0xFFFFFFFFULL) || (Addr < 0x1000)) {
    KAT_FAIL (POPCNT32_MEM_ABS_DSBASE_MODE32,
              "test scratch 0x%lx cannot be addressed through DS.base=0x1000",
              (UINT64)(UINTN)&mKatMem32);
    return;
  }
  mKatMem32 = 0x0000FFFFu;                       // 16 set bits
  *(UINT32 *)(Insn + 4) = Addr - 0x1000;
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0x1000);
  gGuestCurrent->Rax = 0;
  EmulatorSetDecodeMode (X86_DECODE_MODE_32);
  Status = EmulatorEmulateStream (Insn, sizeof (Insn));
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (POPCNT32_MEM_ABS_DSBASE_MODE32,
              "emulator returned %r (32-bit DS base not applied)", Status);
    return;
  }
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_MEM_ABS_DSBASE_MODE32,
              "rax=0x%lx expected 16 (disp32 0x%x + DS.base 0x1000)",
              gGuestCurrent->Rax, Addr - 0x1000);
    return;
  }
  KAT_PASS (POPCNT32_MEM_ABS_DSBASE_MODE32);
}

//
// POPCNT RAX, R11: REX.B selects a GPR above R8.  The decoder extends
// ModR/M.rm with REX.B; no emulated KAT used a high GPR before this one.
//
STATIC
VOID
KatPopcnt64_rexb_r11 (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  gGuestCurrent->R11 = 0x0000000000000007ULL;    // 3 set bits
  KAT_RUN (POPCNT64_REXB_R11);
  if (gGuestCurrent->Rax != 3) {
    KAT_FAIL (POPCNT64_REXB_R11, "rax=0x%lx expected 3 (REX.B r11 operand)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT64_REXB_R11);
}

//
// Per-encoding POPCNT table (EmulatorKATPopcnt.h).
//
// Every other POPCNT KAT above is a hand-written corner case; this one is
// the encoding contract.  Each row carries the complete instruction bytes
// (prefixes included), the synthetic machine state, the exact post-state
// (full destination GPR and full RFLAGS) and the expected fault, and the
// real decoder and semantics are replayed against it.
//
// The memory rows need a controlled linear address.  The synthetic KAT
// path runs with VMX off, so the runner installs FS/GS bases through the
// test hook (EmulatorSetTestSegmentBase) instead of a VMCS.  The disp32 in
// every segment row is 0x80000000: in long mode that is the sign-extended
// address 0xFFFFFFFF80000000, and the base is chosen so the correct row
// lands exactly on buffer A or B.  If the override were ignored, the read
// would target 0xFFFFFFFF80000000 (unmapped), and if FS and GS were
// swapped the row would read the other buffer - both are observable.
//
// Buffer A's 16/32/64-bit counts are 4/12/44 and buffer B's are 2/2/34, so
// a wrong operand width changes the answer.  The counts are plain integer
// popcounts; docs/EMULATED_POPCNT.md records the derivation and the
// independent disassembly of every row.
//
STATIC UINT8  mPopcntKatBufA[16] __attribute__((aligned (16))) = {
  0x0F, 0x00, 0x0F, 0x0F, 0xFF, 0xFF, 0xFF, 0xFF,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
STATIC UINT8  mPopcntKatBufB[16] __attribute__((aligned (16))) = {
  0x03, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

STATIC
BOOLEAN
KatPopcntEncodingsRun (
  VOID
  )
{
  UINTN       v;
  UINTN       Failed;

  Failed = 0;
  for (v = 0; v < POPCNT_KAT_COUNT; v++) {
    CONST POPCNT_KAT_ROW  *K = &mPopcntKat[v];
    EFI_STATUS             Status;
    UINT64                 DstGot;
    BOOLEAN                Bad;
    BOOLEAN                PendingFault;

    KAT_BEGIN ();
    EmulatorClearPendingFault ();
    gGuestCurrent->OrigRflags = K->InitRflags;
    X86SetGpr64 ((X86_GPR)K->DstReg, K->DstInit);
    if (K->SrcReg != POPCNT_KAT_NO_SRC_REG) {
      X86SetGpr64 ((X86_GPR)K->SrcReg, K->SrcValue);
    }
    switch (K->AddrKind) {
      case POPCNT_KAT_ADDR_RBX:
        X86SetGpr64 (REG_RBX, (UINT64)(UINTN)mPopcntKatBufA);
        break;
      case POPCNT_KAT_ADDR_FS:
      case POPCNT_KAT_ADDR_GS:
        //
        // Sign-extended disp32 + base = buffer A / B: FS points at A and
        // GS at B, so a swapped or ignored override cannot pass.
        //
        EmulatorSetTestSegmentBase (X86_SEG_FS,
          (UINT64)(UINTN)mPopcntKatBufA + 0x80000000ULL);
        EmulatorSetTestSegmentBase (X86_SEG_GS,
          (UINT64)(UINTN)mPopcntKatBufB + 0x80000000ULL);
        break;
      case POPCNT_KAT_ADDR_67_FS:
        //
        // 67 zero-extends the disp32 before the base is added, so FS.base
        // is A - 0x80000000.  Ignoring 67 sign-extends instead and reads
        // A - 2^32, not buffer A.
        //
        EmulatorSetTestSegmentBase (X86_SEG_FS,
          (UINT64)(UINTN)mPopcntKatBufA - 0x80000000ULL);
        EmulatorSetTestSegmentBase (X86_SEG_GS,
          (UINT64)(UINTN)mPopcntKatBufB - 0x80000000ULL);
        break;
      default:
        break;
    }

    Status = EmulatorEmulateStream (K->Insn, K->InsnLen);

    if ((K->AddrKind == POPCNT_KAT_ADDR_FS) ||
        (K->AddrKind == POPCNT_KAT_ADDR_GS) ||
        (K->AddrKind == POPCNT_KAT_ADDR_67_FS)) {
      EmulatorClearTestSegmentBase (X86_SEG_FS);
      EmulatorClearTestSegmentBase (X86_SEG_GS);
    }

    DstGot = X86GetGpr64 ((X86_GPR)K->DstReg);
    PendingFault = EmulatorGetPendingFault (NULL, NULL, NULL);
    Bad = FALSE;

    if (K->ExpectedFault == POPCNT_KAT_FAULT_UD) {
      //
      // #UD is not a pending fault here: the dispatcher re-injects it when
      // the emulator returns EFI_UNSUPPORTED.  The instruction must not
      // retire and must not modify its destination or RFLAGS.
      //
      if (Status != EFI_UNSUPPORTED) {
        Bad = TRUE;
      } else if (gGuestCurrent->OrigRip != 0x1000) {
        Bad = TRUE;
      } else if (PendingFault) {
        Bad = TRUE;
      } else if (DstGot != K->ExpectedDst) {
        Bad = TRUE;
      } else if (gGuestCurrent->OrigRflags != K->ExpectedRflags) {
        Bad = TRUE;
      }
    } else {
      if (EFI_ERROR (Status)) {
        Bad = TRUE;
      } else if (gGuestCurrent->OrigRip != 0x1000 + K->InsnLen) {
        Bad = TRUE;
      } else if (DstGot != K->ExpectedDst) {
        Bad = TRUE;
      } else if (gGuestCurrent->OrigRflags != K->ExpectedRflags) {
        Bad = TRUE;
      } else if (PendingFault) {
        Bad = TRUE;
      }
    }

    if (Bad) {
      Failed++;
      if (Failed <= 8) {
        DEBUG ((DEBUG_ERROR,
                "[KAT]   popcnt row %a: status=%r rip=0x%lx dst=0x%lx "
                "rflags=0x%lx expected dst=0x%lx rflags=0x%lx%a\n",
                K->Name, Status, gGuestCurrent->OrigRip, DstGot,
                gGuestCurrent->OrigRflags, K->ExpectedDst, K->ExpectedRflags,
                (K->ExpectedFault == POPCNT_KAT_FAULT_UD) ? " (expected #UD)" : ""));
      }
    }
  }

  if (Failed != 0) {
    DEBUG ((DEBUG_ERROR, "[KAT]   %lu of %lu POPCNT encodings failed\n",
            (UINT64)Failed, (UINT64)POPCNT_KAT_COUNT));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO, "[KAT]   %lu POPCNT encodings match the per-encoding table\n",
          (UINT64)POPCNT_KAT_COUNT));
  return TRUE;
}

STATIC
VOID
KatPopcntEncodings (
  VOID
  )
{
  KAT_BEGIN ();
  if (!KatPopcntEncodingsRun ()) {
    KAT_FAIL (POPCNT_ENCODINGS, "%a", "encoding row mismatch (first eight above)");
    return;
  }
  KAT_PASS (POPCNT_ENCODINGS);
}

//
// PCMPISTRI XMM0, [RAX], 0: the SSE path with a memory operand.  Same operands
// and expectation as PCMPISTRI_equal_any, which uses XMM1 instead.
//
STATIC
VOID
KatPcmpistri_mem_rax (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 'h','e','l','l','o',0 };

  KAT_BEGIN ();
  X86SetXmm (0, A);
  ZeroMem (mKatMem16, sizeof (mKatMem16));
  CopyMem (mKatMem16, "world", 5);
  gGuestCurrent->Rax = (UINT64)(UINTN)mKatMem16;
  KAT_RUN (PCMPISTRI_MEM_RAX);
  if (gGuestCurrent->Rcx != mKatExpected_PCMPISTRI_idx) {
    KAT_FAIL (PCMPISTRI_MEM_RAX, "rcx=0x%lx expected %d (m128 operand)",
              gGuestCurrent->Rcx, mKatExpected_PCMPISTRI_idx);
    return;
  }
  KAT_PASS (PCMPISTRI_MEM_RAX);
}

//
// PCMPEQQ XMM8, XMM1: REX.R selects an XMM register above XMM7.
//
STATIC
VOID
KatPcmpeqq_rexr_xmm8 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                        0x00,0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99 };
  UINT8       B[16] = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                        0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88 };
  UINT8       Expect[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
                             0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };

  KAT_BEGIN ();
  X86SetXmm (8, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPEQQ_REXR_XMM8);
  if (!KatCompareXmm (8, Expect)) {
    KAT_FAIL (PCMPEQQ_REXR_XMM8, "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (PCMPEQQ_REXR_XMM8);
}

//
// PCMPEQQ XMM0, [BX] in a 16-bit context: the only 16-bit vector KAT besides
// the three POPCNT ones.  The 66 prefix is the opcode's mandatory prefix, the
// addressing form is the 16-bit one, and DS supplies the segment base.
//
STATIC
VOID
KatPcmpeqq_mem16_vm86 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINT8       A[16] = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                        0x00,0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99 };
  UINT8       B[16] = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                        0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88 };
  UINT8       Expect[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
                             0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };

  KAT_BEGIN ();
  CopyMem (mKatMem16, B, sizeof (B));
  Base = (UINTN)mKatMem16;
  X86SetXmm (0, A);
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x10);
  gGuestCurrent->Rbx = 0x10;                   // [bx] -> the scratch buffer
  KAT_RUN (PCMPEQQ_MEM16_VM86);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (!KatCompareXmm (0, Expect)) {
    KAT_FAIL (PCMPEQQ_MEM16_VM86, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPEQQ_MEM16_VM86);
}

STATIC
VOID
KatCrc32_byte (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x41;   // 'A'
  KAT_RUN (CRC32_byte_A);
  // CRC32c(0xFFFFFFFF, 'A') = 0x1E923211 (Castagnoli, reflected form)
  if (gGuestCurrent->Rax != 0x1E923211UL) {
    KAT_FAIL (CRC32_byte_A, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_A);
}

STATIC
VOID
KatCrc32_dword (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x12345678ULL;
  KAT_RUN (CRC32_dword);
  // CRC32c(0xFFFFFFFF, 0x12345678 dword) = 0x4DECE20C
  if (gGuestCurrent->Rax != 0x4DECE20CUL) {
    KAT_FAIL (CRC32_dword, "rax=0x%lx expected 0x4DECE20C", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_dword);
}

//
// CRC32 r32, r/m16 - the 0x66 operand-size prefix selects the 16-bit
// source.  Source = 0x1234 in EBX (only the low 16 bits participate;
// the upper 16 bits of EBX are ignored).  Reference value computed
// independently via Python with the CRC32c (Castagnoli, reflected)
// polynomial 0x82F63B78, processing the 2 source bytes little-endian
// (0x34 then 0x12).
//
STATIC
VOID
KatCrc32_word (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0xFFFF1234ULL;   // upper 16 bits must be ignored
  KAT_RUN (CRC32_word);
  // CRC32c(0xFFFFFFFF, 0x1234 word) = 0xF13F4CEA
  if (gGuestCurrent->Rax != 0xF13F4CEAUL) {
    KAT_FAIL (CRC32_word, "rax=0x%lx expected 0xF13F4CEA", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_word);
}

//
// CRC32 r32, r/m8 byte-register decode: any REX prefix means SPL/BPL/SIL/DIL,
// no REX at all means AH/CH/DH/BH.  Each vector deliberately places a
// different value in the byte register that the OTHER decode would have read,
// so a wrong decode yields a different CRC.
//
STATIC
VOID
KatCrc32_byte_SIL_rex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rsi = 0x41;        // SIL = 'A' - the byte that must be read
  gGuestCurrent->Rdx = 0x4200;      // DH = 0x42 - what the REX_B bug read
  KAT_RUN (CRC32_byte_SIL_rex);
  // CRC32c(0xFFFFFFFF, 'A') = 0x1E923211 (CRC32c of 0x42 would be 0x0DC2C1E5)
  if (gGuestCurrent->Rax != 0x1E923211UL) {
    KAT_FAIL (CRC32_byte_SIL_rex, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_SIL_rex);
}

STATIC
VOID
KatCrc32_byte_DIL_rex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rdi = 0x44;        // DIL = 0x44
  gGuestCurrent->Rbx = 0x4300;      // BH = 0x43
  KAT_RUN (CRC32_byte_DIL_rex);
  // CRC32c(0xFFFFFFFF, 0x44) = 0x2B63260D
  if (gGuestCurrent->Rax != 0x2B63260DUL) {
    KAT_FAIL (CRC32_byte_DIL_rex, "rax=0x%lx expected 0x2B63260D", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_DIL_rex);
}

STATIC
VOID
KatCrc32_byte_BPL_rex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbp = 0x46;        // BPL = 0x46
  gGuestCurrent->Rcx = 0x4500;      // CH = 0x45
  KAT_RUN (CRC32_byte_BPL_rex);
  // CRC32c(0xFFFFFFFF, 0x46) = 0xCA5856FA
  if (gGuestCurrent->Rax != 0xCA5856FAUL) {
    KAT_FAIL (CRC32_byte_BPL_rex, "rax=0x%lx expected 0xCA5856FA", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_BPL_rex);
}

STATIC
VOID
KatCrc32_byte_SPL_rex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  //
  // EAX is both the CRC input and, through AH, the byte a wrong decode would
  // read; use CRC input 0x47FF so AH = 0x47 and SPL = 0x48 differ.
  //
  gGuestCurrent->Rax = 0x000047FFULL;
  gGuestCurrent->OrigRsp = 0x48;        // SPL = 0x48
  KAT_RUN (CRC32_byte_SPL_rex);
  // CRC32c(0x47FF, 0x48) = 0x66DF1665
  if (gGuestCurrent->Rax != 0x66DF1665UL) {
    KAT_FAIL (CRC32_byte_SPL_rex, "rax=0x%lx expected 0x66DF1665", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_SPL_rex);
}

STATIC
VOID
KatCrc32_byte_AH_norex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x000047FFULL;   // AH = 0x47, CRC input 0x47FF
  gGuestCurrent->OrigRsp = 0x48;            // SPL must NOT be read without REX
  KAT_RUN (CRC32_byte_AH_norex);
  // CRC32c(0x47FF, 0x47) = 0x38CC2A41
  if (gGuestCurrent->Rax != 0x38CC2A41UL) {
    KAT_FAIL (CRC32_byte_AH_norex, "rax=0x%lx expected 0x38CC2A41", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_AH_norex);
}

STATIC
VOID
KatCrc32_byte_CH_norex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rcx = 0x4100;      // CH = 0x41
  KAT_RUN (CRC32_byte_CH_norex);
  // CRC32c(0xFFFFFFFF, 0x41) = 0x1E923211
  if (gGuestCurrent->Rax != 0x1E923211UL) {
    KAT_FAIL (CRC32_byte_CH_norex, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_CH_norex);
}

STATIC
VOID
KatCrc32_byte_DH_norex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rdx = 0x4200;      // DH = 0x42
  KAT_RUN (CRC32_byte_DH_norex);
  // CRC32c(0xFFFFFFFF, 0x42) = 0x0DC2C1E5
  if (gGuestCurrent->Rax != 0x0DC2C1E5UL) {
    KAT_FAIL (CRC32_byte_DH_norex, "rax=0x%lx expected 0x0DC2C1E5", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_DH_norex);
}

STATIC
VOID
KatCrc32_byte_BH_norex (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x4300;      // BH = 0x43
  KAT_RUN (CRC32_byte_BH_norex);
  // CRC32c(0xFFFFFFFF, 0x43) = 0xFFA942E6
  if (gGuestCurrent->Rax != 0xFFA942E6UL) {
    KAT_FAIL (CRC32_byte_BH_norex, "rax=0x%lx expected 0xFFA942E6", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_BH_norex);
}

//
// CRC32 r32, R8B..R15B (REX.B byte-register forms).
//
// Each vector puts a DIFFERENT byte in the source register (0x41..0x48) and
// also leaves 0xFF/0xAA in RAX/RCX, so the pre-V29 bug - masking In->Rm with 7
// and reading AL..BL instead of the R8B..R15B low bytes - produces a different
// CRC and fails.  The expected values are CRCs of those single bytes over an
// initial 0xFFFFFFFF (computed independently of the emulator).
//
STATIC
VOID
KatCrc32_byte_R8B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rcx = 0xAA;        // the wrong decode would read this
  gGuestCurrent->R8  = 0x41;        // 'A'
  KAT_RUN (CRC32_byte_R8B);
  // CRC32c(0xFFFFFFFF, 0x41) = 0x1E923211
  if (gGuestCurrent->Rax != 0x1E923211UL) {
    KAT_FAIL (CRC32_byte_R8B, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R8B);
}

STATIC
VOID
KatCrc32_byte_R9B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R9  = 0x42;
  KAT_RUN (CRC32_byte_R9B);
  // CRC32c(0xFFFFFFFF, 0x42) = 0x0DC2C1E5
  if (gGuestCurrent->Rax != 0x0DC2C1E5UL) {
    KAT_FAIL (CRC32_byte_R9B, "rax=0x%lx expected 0x0DC2C1E5", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R9B);
}

STATIC
VOID
KatCrc32_byte_R10B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R10 = 0x43;
  KAT_RUN (CRC32_byte_R10B);
  // CRC32c(0xFFFFFFFF, 0x43) = 0xFFA942E6
  if (gGuestCurrent->Rax != 0xFFA942E6UL) {
    KAT_FAIL (CRC32_byte_R10B, "rax=0x%lx expected 0xFFA942E6", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R10B);
}

STATIC
VOID
KatCrc32_byte_R11B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R11 = 0x44;
  KAT_RUN (CRC32_byte_R11B);
  // CRC32c(0xFFFFFFFF, 0x44) = 0x2B63260D
  if (gGuestCurrent->Rax != 0x2B63260DUL) {
    KAT_FAIL (CRC32_byte_R11B, "rax=0x%lx expected 0x2B63260D", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R11B);
}

STATIC
VOID
KatCrc32_byte_R12B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R12 = 0x45;
  KAT_RUN (CRC32_byte_R12B);
  // CRC32c(0xFFFFFFFF, 0x45) = 0xD908A50E
  if (gGuestCurrent->Rax != 0xD908A50EUL) {
    KAT_FAIL (CRC32_byte_R12B, "rax=0x%lx expected 0xD908A50E", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R12B);
}

STATIC
VOID
KatCrc32_byte_R13B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R13 = 0x46;
  KAT_RUN (CRC32_byte_R13B);
  // CRC32c(0xFFFFFFFF, 0x46) = 0xCA5856FA
  if (gGuestCurrent->Rax != 0xCA5856FAUL) {
    KAT_FAIL (CRC32_byte_R13B, "rax=0x%lx expected 0xCA5856FA", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R13B);
}

STATIC
VOID
KatCrc32_byte_R14B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R14 = 0x47;
  KAT_RUN (CRC32_byte_R14B);
  // CRC32c(0xFFFFFFFF, 0x47) = 0x3833D5F9
  if (gGuestCurrent->Rax != 0x3833D5F9UL) {
    KAT_FAIL (CRC32_byte_R14B, "rax=0x%lx expected 0x3833D5F9", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R14B);
}

STATIC
VOID
KatCrc32_byte_R15B (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R15 = 0x48;
  KAT_RUN (CRC32_byte_R15B);
  // CRC32c(0xFFFFFFFF, 0x48) = 0x6620E9DD
  if (gGuestCurrent->Rax != 0x6620E9DDUL) {
    KAT_FAIL (CRC32_byte_R15B, "rax=0x%lx expected 0x6620E9DD", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_byte_R15B);
}

//
// Architectural XMM guards.  The KAT harness runs with VMX off, so CR0/CR4
// are supplied through the test override; what is checked is the emulator's
// status (which the VM-exit dispatcher turns into the guest exception) and
// that guest RIP was NOT advanced.
//
STATIC
VOID
KatGuard_NM_CR0_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1, sizeof (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_NM) {
    KAT_FAIL (GUARD_NM_CR0_TS, "status=%r expected EMULATOR_STATUS_NM (#NM)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (GUARD_NM_CR0_TS, "rip=0x%lx advanced but #NM must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (GUARD_NM_CR0_TS);
}

STATIC
VOID
KatGuard_UD_CR0_EM (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  EmulatorSetTestControlState (CR0_EM, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1, sizeof (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_UD) {
    KAT_FAIL (GUARD_UD_CR0_EM, "status=%r expected EMULATOR_STATUS_UD", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (GUARD_UD_CR0_EM, "rip=0x%lx advanced but #UD must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (GUARD_UD_CR0_EM);
}

STATIC
VOID
KatGuard_UD_NO_OSFXSR (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  EmulatorSetTestControlState (0, 0);          // CR4.OSFXSR = 0
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1, sizeof (mKatInsn_PCMPEQQ_eq_lane0_neq_lane1));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_UD) {
    KAT_FAIL (GUARD_UD_NO_OSFXSR, "status=%r expected EMULATOR_STATUS_UD", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (GUARD_UD_NO_OSFXSR, "rip=0x%lx advanced but #UD must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (GUARD_UD_NO_OSFXSR);
}

STATIC
VOID
KatGuard_POPCNT_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = 0xF0F0F0F0F0F0F0F0ULL;
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_POPCNT32_EAX_EBX, sizeof (mKatInsn_POPCNT32_EAX_EBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || (gGuestCurrent->Rax != 0x10)) {
    KAT_FAIL (GUARD_POPCNT_TS, "status=%r rax=0x%lx (POPCNT must ignore TS)",
              Status, gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (GUARD_POPCNT_TS);
}

STATIC
VOID
KatGuard_CRC32_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x41;
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_CRC32_byte_A, sizeof (mKatInsn_CRC32_byte_A));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || (gGuestCurrent->Rax != 0x1E923211UL)) {
    KAT_FAIL (GUARD_CRC32_TS, "status=%r rax=0x%lx (CRC32 must ignore TS)",
              Status, gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (GUARD_CRC32_TS);
}

STATIC
VOID
KatGuard_MOVBE_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  mKatMem32 = 0x12345678;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = (UINT64)(UINTN)&mKatMem32;
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_MOVBE_load32, sizeof (mKatInsn_MOVBE_load32));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || (gGuestCurrent->Rax != 0x78563412UL)) {
    KAT_FAIL (GUARD_MOVBE_TS, "status=%r rax=0x%lx (MOVBE must ignore TS)",
              Status, gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (GUARD_MOVBE_TS);
}

STATIC
VOID
KatGuard_RDRAND_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_RDRAND_EAX_behavioral, sizeof (mKatInsn_RDRAND_EAX_behavioral));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || ((gGuestCurrent->OrigRflags & BIT0) == 0)) {
    KAT_FAIL (GUARD_RDRAND_TS, "status=%r CF=%lu (RDRAND must ignore TS)",
              Status, (UINT64)(gGuestCurrent->OrigRflags & BIT0));
    return;
  }
  KAT_PASS (GUARD_RDRAND_TS);
}

STATIC
VOID
KatGuard_RDSEED_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  EmulatorSetTestControlState (CR0_TS, CR4_OSFXSR);
  Status = EmulatorEmulateStream (mKatInsn_RDSEED_EAX_behavioral, sizeof (mKatInsn_RDSEED_EAX_behavioral));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || ((gGuestCurrent->OrigRflags & BIT0) == 0)) {
    KAT_FAIL (GUARD_RDSEED_TS, "status=%r CF=%lu (RDSEED must ignore TS)",
              Status, (UINT64)(gGuestCurrent->OrigRflags & BIT0));
    return;
  }
  KAT_PASS (GUARD_RDSEED_TS);
}

//
// NV3a: the XSAVE family was not covered by the SSE guard, so an emulated
// XSAVE ignored CR0.TS and XGETBV ran with CR4.OSXSAVE=0.  These four KATs pin
// the architectural response and the fact that XGETBV is *not* TS-sensitive.
//
STATIC
VOID
KatGuard_XSAVE_TS (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  EmulatorSetTestControlState (CR0_TS, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RAX, sizeof (mKatInsn_XSAVE_RAX));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_NM) {
    KAT_FAIL (GUARD_XSAVE_TS, "status=%r expected EMULATOR_STATUS_NM (#NM)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (GUARD_XSAVE_TS, "rip=0x%lx advanced but #NM must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (GUARD_XSAVE_TS);
}

STATIC
VOID
KatGuard_XSAVE_NO_OSXSAVE (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  EmulatorSetTestControlState (0, 0);           // CR4.OSXSAVE = 0, TS = 0
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RAX, sizeof (mKatInsn_XSAVE_RAX));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_UD) {
    KAT_FAIL (GUARD_XSAVE_NO_OSXSAVE, "status=%r expected EMULATOR_STATUS_UD", Status);
    return;
  }
  KAT_PASS (GUARD_XSAVE_NO_OSXSAVE);
}

STATIC
VOID
KatGuard_XGETBV_NO_OSXSAVE (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rcx = 0;
  EmulatorSetTestControlState (0, 0);           // CR4.OSXSAVE = 0
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  if (Status != EMULATOR_STATUS_UD) {
    KAT_FAIL (GUARD_XGETBV_NO_OSXSAVE, "status=%r expected EMULATOR_STATUS_UD", Status);
    return;
  }
  KAT_PASS (GUARD_XGETBV_NO_OSXSAVE);
}

STATIC
VOID
KatGuard_XGETBV_TS_OK (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rcx = 0;
  EmulatorSetTestControlState (CR0_TS, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (GUARD_XGETBV_TS_OK, "status=%r (XGETBV must ignore CR0.TS)", Status);
    return;
  }
  KAT_PASS (GUARD_XGETBV_TS_OK);
}

//
// XSAVE request-mask (RFBM) KATs.  SDM Vol. 1, 13.7: RFBM := XCR0 AND EDX:EAX,
// and only the components selected by RFBM are written to the area.  The rest
// of the legacy region is left untouched and its XSTATE_BV bits are preserved.
//
// Windows' context switcher issues exactly these partial saves (EAX=1 for x87
// state, EAX=2 for SSE state), so an XSAVE that ignores EDX:EAX corrupts
// thread state across context switches.  The old DXE self-test passed with the
// bug because it parked the XSAVE-area pointer in RAX; these KATs pin the
// architectural contract for masks 1, 2 and 3 instead.
//
#define KAT_XSAVE_AREA_SIZE   576u
#define KAT_XSAVE_BV_OFF      0x200u
#define KAT_XSAVE_XMM_OFF     0x0A0u
#define KAT_XSAVE_SENTINEL    0xA5u

STATIC UINT8  mKatXsaveArea[KAT_XSAVE_AREA_SIZE] __attribute__((aligned (64)));

//
// Run one partial XSAVE and compare the produced area against the exact image
// the instruction is required to produce.  Returns TRUE when every check
// passes; FailMask names the failed check(s) for the caller's message:
//   bit 0 XSTATE_BV, bit 1 legacy image, bit 2 header tail, bit 3 setup.
//
STATIC
BOOLEAN
KatXsavePartialRun (
  IN  UINT64  Mask,
  OUT UINT64  *GotBv,
  OUT UINT32  *FailMask
  )
{
  EFI_STATUS  Status;
  UINT8       Ref[512] __attribute__((aligned (16)));
  UINT8       Expect[512];
  UINT8       Xmm[16];
  UINT8       Pat[16] = { 0xEF,0xCD,0xAB,0x89,0x67,0x45,0x23,0x01,
                          0xEF,0xCD,0xAB,0x89,0x67,0x45,0x23,0x01 };
  UINTN       i;

  *GotBv    = 0;
  *FailMask = 0;

  //
  // XCR0 = 0x3 through the real XSETBV path (the XSAVE guard requires the
  // guest's CR4.OSXSAVE, which the synthetic CR4 view supplies).
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    *FailMask |= 0x8;
    return FALSE;
  }

  //
  // Set up the guest state the XSAVE will see, THEN take the reference image.
  // The XMM bank of the saved area comes from gGuestCurrent (the emulator's
  // software image, XsaveBuildLegacy patches it over the FXSAVE output), so
  // gGuestCurrent must be final before the reference is built - zeroing it
  // afterwards (as a previous version did) made the reference contain the
  // pattern while the instruction saved zeros, and only the SSE half failed.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = (UINT32)Mask;                  // EDX:EAX request mask
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;  // memory operand [RBX]
  gGuestCurrent->OrigRip = 0x1000;
  X86SetXmm (0, Pat);

  //
  // Reference legacy image: the guest's live x87/MXCSR state from FXSAVE64,
  // with XMM0..15 taken from the emulator's software image exactly as
  // XsaveBuildLegacy does.  V32/B4: FXSAVE64, not AsmFxSave - the 64-bit
  // layout (64-bit FIP/FDP, XMM8..XMM15 at 0x120..0x19F) is what the
  // implementation now produces, and for this 64-bit (VMX-off) test guest
  // that is the architectural layout.
  //
  VmxFxSave64 (Ref);
  for (i = 0; i < XMM_COUNT; i++) {
    X86GetXmm ((UINT8)i, Xmm);
    CopyMem (Ref + KAT_XSAVE_XMM_OFF + i * 16, Xmm, 16);
  }

  //
  // Expected area: every byte is the sentinel unless the component is selected,
  // in which case it is the reference byte.  The FXSAVE-reserved tail
  // 0x1A0..0x1FF is never written by the implementation and must stay 0xA5.
  //
  SetMem (Expect, sizeof (Expect), KAT_XSAVE_SENTINEL);
  CopyMem (Expect + 0x00, Ref + 0x00, 0x18);   // x87 environment
  CopyMem (Expect + 0x18, Ref + 0x18, 0x08);   // MXCSR / MXCSR_MASK
  CopyMem (Expect + 0x20, Ref + 0x20, 0x80);   // ST0..ST7 / MMX
  CopyMem (Expect + 0xA0, Ref + 0xA0, 0x100);  // XMM0..XMM15
  if ((Mask & BIT0) == 0) {
    SetMem (Expect + 0x00, 0x18, KAT_XSAVE_SENTINEL);
    SetMem (Expect + 0x20, 0x80, KAT_XSAVE_SENTINEL);
  }
  if ((Mask & BIT1) == 0) {
    SetMem (Expect + 0x18, 0x08, KAT_XSAVE_SENTINEL);
    SetMem (Expect + 0xA0, 0x100, KAT_XSAVE_SENTINEL);
  }

  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);     // XSTATE_BV starts 0

  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    *FailMask |= 0x8;
    return FALSE;
  }

  *GotBv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (*GotBv != Mask) {
    *FailMask |= 0x1;
  }
  if (CompareMem (mKatXsaveArea, Expect, sizeof (Expect)) != 0) {
    *FailMask |= 0x2;
  }
  //
  // The rest of the header (COMP_BV and the reserved bytes) must be zero.
  //
  for (i = 8; i < 64; i++) {
    if (mKatXsaveArea[KAT_XSAVE_BV_OFF + i] != 0) {
      *FailMask |= 0x4;
      break;
    }
  }
  return *FailMask == 0;
}

//
// Print the state the partial XSAVE actually produced: XSTATE_BV and whether
// each component's bytes in the area still hold the 0xA5 sentinel (= untouched)
// or were written.  This is the evidence line the report cites; the comparison
// above already asserted the bytes match the reference exactly.
//
STATIC
VOID
KatXsaveEvidence (
  IN UINT32  Mask,
  IN UINT64  Bv
  )
{
  UINTN    i;
  BOOLEAN  X87Written = FALSE;
  BOOLEAN  SseWritten = FALSE;

  for (i = 0; i < 0x18; i++) {
    if (mKatXsaveArea[i] != KAT_XSAVE_SENTINEL) { X87Written = TRUE; }
  }
  for (i = 0; i < 0x80; i++) {
    if (mKatXsaveArea[0x20 + i] != KAT_XSAVE_SENTINEL) { X87Written = TRUE; }
  }
  for (i = 0; i < 0x08; i++) {
    if (mKatXsaveArea[0x18 + i] != KAT_XSAVE_SENTINEL) { SseWritten = TRUE; }
  }
  for (i = 0; i < 0x100; i++) {
    if (mKatXsaveArea[0xA0 + i] != KAT_XSAVE_SENTINEL) { SseWritten = TRUE; }
  }
  DEBUG ((DEBUG_INFO,
          "[KAT] XSAVE RFBM=0x%x: XSTATE_BV=0x%lx x87_written=%u sse_written=%u "
          "(expected x87=%u sse=%u)\n",
          Mask, Bv, X87Written ? 1 : 0, SseWritten ? 1 : 0,
          (Mask & 1) ? 1 : 0, (Mask & 2) ? 1 : 0));
}

STATIC
VOID
KatXsavePartialX87 (
  VOID
  )
{
  UINT64  Bv = 0;
  UINT32  Fail = 0;

  KAT_BEGIN ();
  if (!KatXsavePartialRun (1, &Bv, &Fail)) {
    KAT_FAIL (XSAVE_PARTIAL_X87, "mask=1 xstate_bv=0x%lx fail=0x%x", Bv, Fail);
    return;
  }
  KatXsaveEvidence (1, Bv);
  KAT_PASS (XSAVE_PARTIAL_X87);
}

STATIC
VOID
KatXsavePartialSse (
  VOID
  )
{
  UINT64  Bv = 0;
  UINT32  Fail = 0;

  KAT_BEGIN ();
  if (!KatXsavePartialRun (2, &Bv, &Fail)) {
    KAT_FAIL (XSAVE_PARTIAL_SSE, "mask=2 xstate_bv=0x%lx fail=0x%x", Bv, Fail);
    return;
  }
  KatXsaveEvidence (2, Bv);
  KAT_PASS (XSAVE_PARTIAL_SSE);
}

STATIC
VOID
KatXsavePartialBoth (
  VOID
  )
{
  UINT64  Bv = 0;
  UINT32  Fail = 0;

  KAT_BEGIN ();
  if (!KatXsavePartialRun (3, &Bv, &Fail)) {
    KAT_FAIL (XSAVE_PARTIAL_BOTH, "mask=3 xstate_bv=0x%lx fail=0x%x", Bv, Fail);
    return;
  }
  KatXsaveEvidence (3, Bv);
  KAT_PASS (XSAVE_PARTIAL_BOTH);
}

//
// Architectural XCR0 contract (item C).  SDM Vol. 1, 13.3: "XCR0[0] is always
// 1. The other bits in XCR0 are all 0 coming out of RESET."  So the value a
// guest must read before it establishes the OSXSAVE contract is 0x1, NOT 0x3;
// XSETBV(0x1) is legal (clearing SSE state while AVX is clear is allowed),
// XSETBV(0x0) is a #GP (x87 state cannot be disabled), and XSETBV(0x3)
// enables SSE state.  Pins XsaveResetCpu's target and the exact XCR0 XGETBV
// reports, so a fabricated "at least 0x3" default cannot creep back in.
//
STATIC
VOID
KatXsaveXcr0Contract (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Cpu;

  KAT_BEGIN ();
  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = 0;
  }

  //
  // (1) Reset value: XGETBV(0) must read 0x1 (the architectural RESET state).
  //
  XsaveResetCpu (Cpu);
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || gGuestCurrent->Rax != 0x1 || gGuestCurrent->Rdx != 0) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "reset XGETBV rax=0x%lx rdx=0x%lx status=%r (expected 1/0)",
              gGuestCurrent->Rax, gGuestCurrent->Rdx, Status);
    return;
  }

  //
  // (2) XSETBV(0x1) is legal: a guest may leave SSE state disabled.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x1;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x1) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(1) status=%r xcr0=0x%lx (legal: SSE state may be off)",
              Status, XsaveGetGuestXcr0 ());
    return;
  }

  //
  // (3) XSETBV(0x0) must #GP: x87 state is mandatory.  v49 (audit 3.3): the
  // faulted instruction must not retire, so RIP stays on it.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x0;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (Status != EFI_DEVICE_ERROR || XsaveGetGuestXcr0 () != 0x1) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(0) status=%r xcr0=0x%lx (must #GP and keep XCR0=1)",
              Status, XsaveGetGuestXcr0 ());
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(0) advanced RIP to 0x%lx but #GP must not retire",
              gGuestCurrent->OrigRip);
    return;
  }

  //
  // (4) XSETBV(0x3) enables SSE state and reads back unchanged.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(3) status=%r xcr0=0x%lx", Status, XsaveGetGuestXcr0 ());
    return;
  }

  //
  // (5) v49 (audit 3.3): an XCR0 bit CPUID does not advertise (bit 2, AVX)
  // must #GP with XCR0 and RIP unchanged.  This is the bad-bit case the audit
  // found unpinned; it is the one a state-component probe actually tries.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x7;                 // x87 | SSE | AVX
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (Status != EFI_DEVICE_ERROR || XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(0x7) status=%r xcr0=0x%lx (unsupported bit must #GP, "
              "XCR0 must stay 0x3)", Status, XsaveGetGuestXcr0 ());
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_XCR0_CONTRACT,
              "XSETBV(0x7) advanced RIP to 0x%lx but #GP must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVE_XCR0_CONTRACT);
}

//
// V26-1 invariant: XCR0 must survive INIT.  INIT is not RESET - only a
// power-on RESET clears XCR0 to 0x1 (SDM Vol. 1, 13.3; Bochs init.cc) - so the
// INIT exit handler must not touch the guest's virtual XCR0.  The exit handler
// itself cannot be driven from here: it is a STATIC VMX exit path in
// VmxExit.c and needs a loaded VMCS.  The KAT therefore pins the two
// expressible halves of the invariant:
//
//   (1) the guest-visible XCR0 after the per-exit FPU snapshot round trip that
//       every VM exit - INIT included - traverses in VmxExitDispatch, and
//   (2) the XSAVE result a demoted shadow used to corrupt: with XCR0 = 0x3 and
//       request mask 0x3, XSTATE_BV[1] must be set and the XMM bytes really
//       written.  A reset to 0x1 makes RFBM = XCR0 & EDX:EAX = 1, so
//       XSTATE_BV[1] = 0 and the XMM state is neither saved nor restored - the
//       cross-thread SSE corruption behind the intermittent 0xD1.
//
STATIC
VOID
KatXsaveXcr0InitSurvival (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      Bv;
  UINT8       Pat[16];
  UINTN       i;

  KAT_BEGIN ();
  //
  // XCR0 = 0x3 through the real XSETBV path, at CPL 0.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (0);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XSAVE_XCR0_INIT_SURVIVAL,
              "setup XSETBV(3) status=%r xcr0=0x%lx", Status,
              XsaveGetGuestXcr0 ());
    return;
  }

  //
  // (1) The exit-entry snapshot / resume-time reinstatement pair.  XCR0 is not
  // part of the FPU image and must read back unchanged afterwards.
  //
  XsaveGuestFpuSave ();
  XsaveGuestFpuRestore ();

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status) || gGuestCurrent->Rax != 0x3 || gGuestCurrent->Rdx != 0) {
    KAT_FAIL (XSAVE_XCR0_INIT_SURVIVAL,
              "XGETBV after the exit snapshot round trip rax=0x%lx rdx=0x%lx "
              "status=%r (XCR0 must stay 0x3: INIT is not RESET)",
              gGuestCurrent->Rax, gGuestCurrent->Rdx, Status);
    return;
  }

  //
  // (2) The save must still cover the XMM component.  Write a recognisable
  // pattern into XMM0 first: the saved area's XMM bank comes from the
  // emulator's software image (XsaveBuildLegacy patches it over FXSAVE).
  //
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  for (i = 0; i < 16; i++) {
    Pat[i] = (UINT8)(0xC0 + i);
  }
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  X86SetXmm (0, Pat);
  gGuestCurrent->Rax = 0x3;                    // request mask = x87|SSE
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_XCR0_INIT_SURVIVAL, "XSAVE status=%r", Status);
    return;
  }
  Bv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (Bv != 0x3) {
    KAT_FAIL (XSAVE_XCR0_INIT_SURVIVAL,
              "XSTATE_BV=0x%lx after XSAVE(mask=3) (bit 1 clear means the XMM "
              "state was not saved - XCR0 may have been demoted)", Bv);
    return;
  }
  if (CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF, Pat, 16) != 0) {
    KAT_FAIL (XSAVE_XCR0_INIT_SURVIVAL,
              "%a", "XMM0 bytes not written to the XSAVE area");
    return;
  }
  KAT_PASS (XSAVE_XCR0_INIT_SURVIVAL);
}

//
// XGETBV selects an XCR with ECX.  ECX = 1 would be XSS, but XGETBV with
// ECX = 1 is architecturally valid only when CPUID.(EAX=0DH,ECX=1):EAX[2]
// (XG1) = 1 - this driver reports it as 0 (no XSAVES / IA32_XSS) - and the
// SDM's XGETBV #GP list says so explicitly.  ECX = 1 must therefore #GP, as
// must any other selector, without modifying EDX:EAX or advancing RIP.
//
STATIC
VOID
KatXsaveXgetbvXss (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Selector;

  for (Selector = 1; Selector <= 2; Selector++) {
    KAT_BEGIN ();
    gGuestCurrent->Rax = 0xAAAA;
    gGuestCurrent->Rdx = 0xBBBB;
    gGuestCurrent->Rcx = Selector;
    gGuestCurrent->OrigRip = 0x1000;
    EmulatorSetTestControlState (0, CR4_OSXSAVE);
    Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
    EmulatorClearTestControlState ();
    if (Status != EFI_DEVICE_ERROR) {
      KAT_FAIL (XSAVE_XGETBV_XSS,
                "ecx=%lu status=%r expected EFI_DEVICE_ERROR (#GP: XG1=0)",
                (UINT64)Selector, Status);
      return;
    }
    if (gGuestCurrent->Rax != 0xAAAA || gGuestCurrent->Rdx != 0xBBBB) {
      KAT_FAIL (XSAVE_XGETBV_XSS,
                "ecx=%lu EDX:EAX was modified on #GP (0x%lx:0x%lx)",
                (UINT64)Selector, gGuestCurrent->Rdx, gGuestCurrent->Rax);
      return;
    }
    if (gGuestCurrent->OrigRip != 0x1000) {
      KAT_FAIL (XSAVE_XGETBV_XSS,
                "ecx=%lu RIP advanced to 0x%lx but #GP must not retire",
                (UINT64)Selector, gGuestCurrent->OrigRip);
      return;
    }
  }
  KAT_PASS (XSAVE_XGETBV_XSS);
}

//
// XSETBV is a ring-0 instruction: the SDM's first #GP(0) condition is "the
// current privilege level is not 0".  The #UD intercept that dispatches XSAVE
// instructions fires at every CPL, so the emulator has to enforce the rule
// itself - otherwise a ring-3 guest could rewrite XCR0.  A CPL-3 attempt must
// #GP and leave XCR0 unchanged; the same write at CPL 0 must still succeed
// (positive control, so the check cannot silently break the OS path).
//
STATIC
VOID
KatXsaveXsetbvCpl3 (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // Establish XCR0 = 0x3 at CPL 0.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (0);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XSAVE_XSETBV_CPL3, "setup XSETBV(3) status=%r xcr0=0x%lx",
              Status, XsaveGetGuestXcr0 ());
    return;
  }

  //
  // Same instruction at CPL 3: #GP, XCR0 stays 0x3, RIP not retired.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x1;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (3);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XSETBV_CPL3,
              "status=%r expected EFI_DEVICE_ERROR (XSETBV at CPL 3)", Status);
    return;
  }
  if (XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XSAVE_XSETBV_CPL3,
              "xcr0=0x%lx after the rejected CPL-3 write (must stay 0x3)",
              XsaveGetGuestXcr0 ());
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_XSETBV_CPL3, "RIP advanced to 0x%lx but #GP must not retire",
              gGuestCurrent->OrigRip);
    return;
  }

  //
  // CPL 0 positive control: the write executes and XCR0 changes.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x1;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (0);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x1) {
    KAT_FAIL (XSAVE_XSETBV_CPL3,
              "CPL-0 control XSETBV(1) status=%r xcr0=0x%lx", Status,
              XsaveGetGuestXcr0 ());
    return;
  }
  KAT_PASS (XSAVE_XSETBV_CPL3);
}

//
// v49 (audit 3.2): the VM-exit (reason 55) XSETBV handler must #GP(0) with
// guest RIP unadvanced when the write is rejected, and XCR0 must not change.
// The old code advanced RIP by the exit instruction length after the same
// rejection, so the guest believed a state component it never enabled was on.
//
// The handler is static in VmxExit.c; VmxTestHandleXsetbv() calls the real
// handler with VMX off and VmxTestLastEntryInterruptInfo() returns the event
// the handler armed (VmxWriteEntryInterrupt records it even when the VMCS write
// itself fails).  XsaveResetCpu() establishes the architectural XCR0 = 0x1.
//
STATIC
EFI_STATUS
KatXsetbvExitReject (
  IN UINT64   Xcr0,
  IN UINT32   Selector
  )
{
  EXIT_ACTION  Action;
  UINT32       Info;
  UINTN        Cpu;
  UINT64       Xcr0Before;

  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = 0;
  }
  XsaveResetCpu (Cpu);
  Xcr0Before = XsaveGetGuestXcr0 ();

  KAT_BEGIN ();
  gGuestCurrent->Rcx = Selector;
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rax = Xcr0;
  EmulatorSetTestCpl (0);
  Action = VmxTestHandleXsetbv ();
  EmulatorClearTestCpl ();
  Info = VmxTestLastEntryInterruptInfo ();

  if (Action != ExitActionResume) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] XSETBV reject (xcr0=0x%lx ecx=%u): action=%u expected Resume\n",
            Xcr0, Selector, (UINT32)Action));
    return EFI_DEVICE_ERROR;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] XSETBV reject (xcr0=0x%lx ecx=%u): RIP advanced to 0x%lx - "
            "the instruction must not retire\n",
            Xcr0, Selector, gGuestCurrent->OrigRip));
    return EFI_DEVICE_ERROR;
  }
  if (XsaveGetGuestXcr0 () != Xcr0Before) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] XSETBV reject (xcr0=0x%lx ecx=%u): XCR0 changed 0x%lx -> "
            "0x%lx\n", Xcr0, Selector, Xcr0Before, XsaveGetGuestXcr0 ()));
    return EFI_DEVICE_ERROR;
  }
  if (!VmxTestEntryInfoMatches (0x0D, TRUE)) {   // #GP with an error code
    DEBUG ((DEBUG_ERROR,
            "[KAT] XSETBV reject (xcr0=0x%lx ecx=%u): armed info=0x%x, "
            "expected valid hardware-exception #GP(0)\n",
            Xcr0, Selector, Info));
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC
VOID
KatXsetbvExitNoRipAdvance (
  VOID
  )
{
  //
  // Unsupported AVX bit (2) with x87 still set, x87 bit cleared, and a
  // non-zero selector: the three #GP conditions XsaveXsetbvCore enforces.  All
  // three must take the exit handler's failure path, not its RIP+=3 success
  // path.
  //
  if (EFI_ERROR (KatXsetbvExitReject (0x5, 0))) {
    KAT_FAIL (XSETBV_EXIT_NO_RIP_ADVANCE, "%a", "unsupported XCR0 bit");
    return;
  }
  if (EFI_ERROR (KatXsetbvExitReject (0x2, 0))) {
    KAT_FAIL (XSETBV_EXIT_NO_RIP_ADVANCE, "%a", "XCR0 bit 0 clear");
    return;
  }
  if (EFI_ERROR (KatXsetbvExitReject (0x1, 1))) {
    KAT_FAIL (XSETBV_EXIT_NO_RIP_ADVANCE, "%a", "non-zero selector");
    return;
  }
  KAT_PASS (XSETBV_EXIT_NO_RIP_ADVANCE);
}

//
// v49 (audit 3.1): CPUID emulation failure must not advance RIP.  CpuidHandle
// cannot fail naturally (the host CPUID it starts from always succeeds), so the
// failure is injected through CpuidSetTestForceFailure and the *real*
// HandleCpuid is called through VmxTestHandleCpuid.  The handler must resume
// with the guest still on the CPUID and have armed #UD; the old code added the
// exit instruction length and resumed as if the leaf had been answered.
//
STATIC
VOID
KatCpuidFailureNoRipAdvance (
  VOID
  )
{
  EXIT_ACTION  Action;
  UINT32       Info;

  KAT_BEGIN ();
  CpuidSetTestForceFailure (TRUE);
  Action = VmxTestHandleCpuid ();
  CpuidSetTestForceFailure (FALSE);
  Info = VmxTestLastEntryInterruptInfo ();

  if (Action != ExitActionResume) {
    KAT_FAIL (CPUID_FAILURE_NO_RIP_ADVANCE,
              "action=%u expected Resume (the guest's #UD handler must run)",
              (UINT32)Action);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (CPUID_FAILURE_NO_RIP_ADVANCE,
              "RIP advanced to 0x%lx - a failed CPUID must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  if (!VmxTestEntryInfoMatches (0x06, FALSE)) {  // #UD, no error code
    KAT_FAIL (CPUID_FAILURE_NO_RIP_ADVANCE,
              "armed info=0x%x expected a valid hardware-exception #UD "
              "without an error code", Info);
    return;
  }
  KAT_PASS (CPUID_FAILURE_NO_RIP_ADVANCE);
}

//
// v49 (audit 3.7): per-pass accounting in the ACPI \_S3 scanner.  The policy
// pass's "found vs renamed" diagnostic is only meaningful if both counters
// describe that pass; the old code compared the policy pass's renamed count
// with mS3FoundTotal (a whole-boot accumulator), so the line was either dead or
// spuriously fired.  Sse42HvAcpiScanAccountingSelfTest drives the real scanner
// over the synthetic DSDT: rename pass must report 4/4, the following rename
// pass 0/0.
//
STATIC
VOID
KatAcpiScanPerPass (
  VOID
  )
{
  if (!Sse42HvAcpiScanAccountingSelfTest ()) {
    KAT_FAIL (ACPI_SCAN_PER_PASS,
              "%a", "per-pass counters are not per pass (see the ACPI line)");
    return;
  }
  KAT_PASS (ACPI_SCAN_PER_PASS);
}

//
// XRSTOR XSAVE-header validation (SDM Vol. 1, 13.8 / the instruction's #GP
// list).  These KATs pin the four architectural rejections that the emulator
// used to miss: a compacted-format flag (XCOMP_BV[63]=1, but CPUID reports
// XSAVEC=0), any other XCOMP_BV bit set in the standard form, a non-zero
// reserved header byte, and an XSTATE_BV bit for a component XCR0 has disabled.
// A malformed area must return EFI_DEVICE_ERROR, which the exit handler turns
// into #GP(0); a well-formed one must still succeed (positive control).
//
STATIC UINT8  mKatXrstorArea[KAT_XSAVE_AREA_SIZE] __attribute__((aligned (64)));

STATIC
EFI_STATUS
KatXrstorAreaRun (
  IN UINT64  XstateBv,
  IN UINT64  CompBv,
  IN UINT8   Reserved16,
  IN UINT32  Mxcsr
  )
{
  EFI_STATUS  Status;

  //
  // XCR0 = 0x3 through the real XSETBV path (the XSAVE guard needs the test
  // CR4.OSXSAVE view).
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (mKatXrstorArea, sizeof (mKatXrstorArea));
  *(UINT64 *)(mKatXrstorArea + KAT_XSAVE_BV_OFF)     = XstateBv;
  *(UINT64 *)(mKatXrstorArea + KAT_XSAVE_BV_OFF + 8) = CompBv;
  mKatXrstorArea[KAT_XSAVE_BV_OFF + 16]              = Reserved16;
  //
  // The MXCSR the header-only controls hand the instruction: 0x1F80 (the
  // architectural init value) unless a KAT is deliberately testing the
  // reserved-bit rule.
  //
  *(UINT32 *)(mKatXrstorArea + 0x18) = Mxcsr;

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;                    // restore mask = x87|SSE
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXrstorArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_RBX, sizeof (mKatInsn_XRSTOR_RBX));
  EmulatorClearTestControlState ();
  return Status;
}

STATIC
VOID
KatXsaveXrstorHeaderOk (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = KatXrstorAreaRun (0, 0, 0, 0x1F80);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_XRSTOR_HEADER_OK, "status=%r (well-formed area must succeed)", Status);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_HEADER_OK);
}

STATIC
VOID
KatXsaveXrstorCompacted (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = KatXrstorAreaRun (0, BIT63, 0, 0x1F80);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_COMPACTED,
              "status=%r expected EFI_DEVICE_ERROR (compacted form, XSAVEC=0)", Status);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_COMPACTED);
}

STATIC
VOID
KatXsaveXrstorCompBv (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = KatXrstorAreaRun (0, 0x1, 0, 0x1F80);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_COMP_BV,
              "status=%r expected EFI_DEVICE_ERROR (XCOMP_BV != 0 in standard form)",
              Status);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_COMP_BV);
}

STATIC
VOID
KatXsaveXrstorReserved (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = KatXrstorAreaRun (0, 0, 0x01, 0x1F80);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_RESERVED,
              "status=%r expected EFI_DEVICE_ERROR (reserved header byte set)", Status);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_RESERVED);
}

STATIC
VOID
KatXsaveXrstorXstateBv (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  //
  // Bit 3 (unused/AVX-adjacent component) is not in XCR0=3: the standard form
  // must reject an image that claims it is present.
  //
  Status = KatXrstorAreaRun (BIT3, 0, 0, 0x1F80);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_XSTATE_BV,
              "status=%r expected EFI_DEVICE_ERROR (XSTATE_BV bit not in XCR0)", Status);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_XSTATE_BV);
}

//
// MXCSR validity is checked on RFBM[1] alone, not on XSTATE_BV[1].  SDM Vol. 1,
// 13.8 (XRSTOR, standard form): MXCSR is loaded from the legacy region whenever
// RFBM[1] = 1 OR RFBM[2] = 1, and that load precedes the XSTATE_BV decision -
// when XSTATE_BV[1] = 0 only the XMM registers are initialized ("this step does
// not initialize MXCSR").  An illegal MXCSR (reserved bits 31:16 set) must
// therefore #GP in both cases.  RFBM[2] is unreachable here because XCR0[2]
// cannot be set.
//
STATIC
VOID
KatXsaveXrstorMxcsr (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  //
  // (1) SSE component present: the old condition already caught this one.
  //
  Status = KatXrstorAreaRun (0x3, 0, 0, 0x00010000u);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_MXCSR,
              "status=%r expected EFI_DEVICE_ERROR (illegal MXCSR, "
              "XSTATE_BV[1]=1)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_XRSTOR_MXCSR,
              "RIP advanced to 0x%lx but the #GP must not retire the XRSTOR",
              gGuestCurrent->OrigRip);
    return;
  }
  //
  // (2) SSE component absent but selected: the old condition missed this one
  // even though the architecture still loads (and validates) MXCSR.
  //
  Status = KatXrstorAreaRun (0x1, 0, 0, 0x00010000u);
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XSAVE_XRSTOR_MXCSR,
              "status=%r expected EFI_DEVICE_ERROR (illegal MXCSR, "
              "XSTATE_BV[1]=0 but RFBM[1]=1)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_XRSTOR_MXCSR,
              "RIP advanced to 0x%lx but the #GP must not retire the XRSTOR",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVE_XRSTOR_MXCSR);
}

//
// V30-B: a partial XRSTOR must not touch state its restore mask does not
// select.  With RFBM = x87 only (EDX:EAX = 1) all sixteen XMM registers must
// be left exactly as the guest had them.
//
// The emulated XMM image lives in gGuestCurrent->Xmm[]: X86SetXmm writes only
// that array (an emulated SSE4.2 instruction never executes a real SSE
// instruction), and the exit trampoline reloads the hardware registers from it
// at VMRESUME.  XsaveApplyLegacy used to FXSAVE the LIVE hardware registers and
// copy them back into gGuest, so a partial XRSTOR that selected only x87
// silently overwrote every XMM register with whatever root-mode code (or a
// stale pre-emulation value) happened to be in the hardware.
//
// The KAT makes the two sources deliberately different - FXRSTOR installs a
// "hardware" pattern, X86SetXmm installs the guest pattern - so the old
// behaviour fails the check deterministically.
//
STATIC UINT8  mKatFxSaved[512] __attribute__((aligned (16)));
STATIC UINT8  mKatFxHard[512]  __attribute__((aligned (16)));

STATIC
VOID
KatXsaveXrstorPartialXmm (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Soft[16];
  UINT8       Got[16];
  UINTN       i;

  KAT_BEGIN ();
  //
  // (1) XCR0 = 0x3 through the real XSETBV path (the XSAVE guard needs the
  // test CR4.OSXSAVE view).
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_XRSTOR_PARTIAL_XMM, "setup XSETBV(3) status=%r", Status);
    return;
  }

  //
  // (2) Make the LIVE hardware XMM state different from the emulated image.
  // Save the old state first so the KAT leaves root exactly as it found it.
  // V32/B4: FXSAVE64/FXRSTOR64 (the driver's own wrappers), so the saved image
  // is the 64-bit layout with all sixteen XMM registers.
  //
  VmxFxSave64 (mKatFxSaved);
  //
  // Start the synthetic image from the saved one: the live image is a complete,
  // valid FXSAVE64 area (a hand-built zeroed buffer would be fine for the CPU,
  // but copying keeps every field the test does not deliberately change).
  //
  CopyMem (mKatFxHard, mKatFxSaved, sizeof (mKatFxHard));
  *(UINT16 *)(mKatFxHard + 0x00) = 0x037F;   // FCW: architectural init value
  *(UINT32 *)(mKatFxHard + 0x18) = 0x1F80;   // MXCSR: architectural init value
  *(UINT32 *)(mKatFxHard + 0x1C) = 0xFFFF;   // MXCSR_MASK
  for (i = 0; i < XMM_COUNT; i++) {
    SetMem (Soft, 16, (UINT8)(0x11 + i));
    CopyMem (mKatFxHard + KAT_XSAVE_XMM_OFF + i * 16, Soft, 16);
  }
  VmxFxRestore64 (mKatFxHard);

  //
  // (3) The guest's authoritative XMM image, a distinct per-register pattern.
  //
  for (i = 0; i < XMM_COUNT; i++) {
    SetMem (Soft, 16, (UINT8)(0x80 + i));
    X86SetXmm ((UINT8)i, Soft);
  }

  //
  // (4) A well-formed area, XSTATE_BV = 0, RFBM = 1: only the x87 component is
  // selected, so the SSE bytes of the area must be ignored entirely.
  //
  ZeroMem (mKatXrstorArea, sizeof (mKatXrstorArea));
  *(UINT32 *)(mKatXrstorArea + 0x18) = 0x1F80;
  gGuestCurrent->Rax = 0x1;                  // RFBM = x87 only
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXrstorArea;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_RBX, sizeof (mKatInsn_XRSTOR_RBX));
  EmulatorClearTestControlState ();
  //
  // Reinstate the root FPU state before any assertion, whatever the result.
  //
  VmxFxRestore64 (mKatFxSaved);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_XRSTOR_PARTIAL_XMM,
              "status=%r for a well-formed XRSTOR with RFBM=1", Status);
    return;
  }

  //
  // (5) Every XMM register must still hold the emulated pattern.
  //
  for (i = 0; i < XMM_COUNT; i++) {
    SetMem (Soft, 16, (UINT8)(0x80 + i));
    X86GetXmm ((UINT8)i, Got);
    if (CompareMem (Got, Soft, 16) != 0) {
      KAT_FAIL (XSAVE_XRSTOR_PARTIAL_XMM,
                "xmm%lu changed by an XRSTOR that did not select the SSE "
                "component (first byte 0x%02x, expected 0x%02x)",
                (UINT64)i, Got[0], Soft[0]);
      return;
    }
  }
  KAT_PASS (XSAVE_XRSTOR_PARTIAL_XMM);
}

//
// V30-E: the legacy-prefix cap.  x86-64 permits any number of legacy prefixes
// while the instruction stays within 15 bytes, and repeats are legal; the
// decoder's old four-prefix cap mis-parsed a five-prefix encoding of an
// emulated instruction (fifth prefix consumed as the opcode), so the #UD path
// re-injected #UD for an instruction real hardware executes.
//
STATIC
VOID
KatDecodeRedundantPrefixes (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 1,0,0,0,0,0,0,0, 1,0,0,0,0,0,0,0 };
  UINT8       B[16] = { 1,0,0,0,0,0,0,0, 2,0,0,0,0,0,0,0 };

  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_5PFX,
                                  sizeof (mKatInsn_PCMPEQQ_5PFX));
  if (EFI_ERROR (Status)) {
    KAT_FAIL (DECODE_REDUNDANT_PREFIXES,
              "status=%r for a legal five-prefix PCMPEQQ (prefixes must be "
              "accepted, not treated as an opcode)", Status);
    return;
  }
  if (!KatCompareXmm (0, mKatExpected_PCMPEQQ)) {
    KAT_FAIL (DECODE_REDUNDANT_PREFIXES,
              "xmm0 mismatch: the five-prefix encoding decoded as the wrong "
              "instruction");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (DECODE_REDUNDANT_PREFIXES);
}

//
// V30-E (second half): an encoding longer than 15 bytes is not an instruction.
// The decoder must reject it instead of reading past the decode buffer (which
// is why the scratch buffer is larger than the architectural maximum), and the
// architectural fault for an over-long encoding is #GP(0) (SDM Vol. 2A
// 2.3.11), not #UD: the decoder records a pending #GP which the dispatcher
// injects with RIP still at the instruction.
//
STATIC
VOID
KatDecodeOverlongRejected (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 1,0,0,0,0,0,0,0, 1,0,0,0,0,0,0,0 };
  UINT8       B[16] = { 1,0,0,0,0,0,0,0, 2,0,0,0,0,0,0,0 };
  UINT8       FaultVector = 0;

  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_OVERLONG,
                                  sizeof (mKatInsn_PCMPEQQ_OVERLONG));
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (DECODE_OVERLONG_REJECTED,
              "status=%r expected EFI_DEVICE_ERROR (over-long -> #GP)", Status);
    return;
  }
  if (!EmulatorGetPendingFault (&FaultVector, NULL, NULL) ||
      (FaultVector != 13)) {          // 13 = #GP
    EmulatorClearPendingFault ();
    KAT_FAIL (DECODE_OVERLONG_REJECTED,
              "pending fault vector=%u expected #GP(13) for an 18-byte encoding",
              (UINT32)FaultVector);
    return;
  }
  EmulatorClearPendingFault ();       // do not leak the test's pending fault
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (DECODE_OVERLONG_REJECTED,
              "RIP advanced to 0x%lx but the overlong encoding must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (DECODE_OVERLONG_REJECTED);
}

//
// V30-A: A/D-bit semantics of the guest page-table walker (SDM Vol. 3A 4.8).
//
// The walker used to set the leaf's accessed bit BEFORE the permission checks,
// so a translation that then faulted still claimed the access; the multi-page
// write preflight had the same effect on pages the transfer never wrote.  These
// KATs drive the real walker against a synthetic page-table image with fake
// physical-memory callbacks - no guest, no VMCS, no VMX - so both halves are
// pinned deterministically.
//
#define KAT_PTE_P    0x001ULL
#define KAT_PTE_RW   0x002ULL
#define KAT_PTE_US   0x004ULL
#define KAT_PTE_A    0x020ULL
#define KAT_PTE_D    0x040ULL
#define KAT_PTE_PS   0x080ULL
//
// The walker's #PF error-code bits (GuestMemory.c).  Spelled out here because
// the walker's internal defines are private to that translation unit.
//
#define PFEC_PRESENT 0x01u
#define PFEC_WRITE   0x02u
#define PFEC_USER    0x04u
#define PFEC_RSVD    0x08u
#define PFEC_INSTR   0x10u

typedef struct {
  UINT8   *Base;
  UINT64   PhysBase;
  UINTN    Size;
} KAT_FAKE_RAM;

//
// 4 page-table pages at +0x0000/+0x1000/+0x2000/+0x3000 and two data pages at
// +0x5000/+0x6000.  The physical base is 0x100000 rather than the host address
// of the array: the walker masks CR3/entries to the guest's 36-bit physical
// width, so the KAT must present addresses that survive that mask.
//
#define KAT_FAKE_PHYS_BASE  0x100000ULL
STATIC UINT8 mKatPageRam[0x8000] __attribute__((aligned (4096)));

STATIC
EFI_STATUS
EFIAPI
KatFakeRead (
  IN  VOID    *Context,
  IN  UINT64   PhysicalAddress,
  OUT VOID    *Buffer,
  IN  UINTN    Length
  )
{
  KAT_FAKE_RAM  *Mem = (KAT_FAKE_RAM *)Context;

  if (PhysicalAddress < Mem->PhysBase ||
      (PhysicalAddress - Mem->PhysBase) + Length > Mem->Size) {
    return EFI_DEVICE_ERROR;
  }
  CopyMem (Buffer, Mem->Base + (UINTN)(PhysicalAddress - Mem->PhysBase), Length);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KatFakeWrite (
  IN  VOID       *Context,
  IN  UINT64      PhysicalAddress,
  IN  CONST VOID *Buffer,
  IN  UINTN       Length
  )
{
  KAT_FAKE_RAM  *Mem = (KAT_FAKE_RAM *)Context;

  if (PhysicalAddress < Mem->PhysBase ||
      (PhysicalAddress - Mem->PhysBase) + Length > Mem->Size) {
    return EFI_DEVICE_ERROR;
  }
  CopyMem (Mem->Base + (UINTN)(PhysicalAddress - Mem->PhysBase), Buffer, Length);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KatFakeOr64 (
  IN  VOID     *Context,
  IN  UINT64    PhysicalAddress,
  IN  UINT64    Expected,
  IN  UINT64    Bits,
  OUT UINT64   *Observed,
  OUT BOOLEAN  *Applied
  )
{
  KAT_FAKE_RAM  *Mem = (KAT_FAKE_RAM *)Context;
  UINT64        *Slot;

  if (PhysicalAddress < Mem->PhysBase ||
      (PhysicalAddress - Mem->PhysBase) + sizeof (*Slot) > Mem->Size) {
    return EFI_DEVICE_ERROR;
  }
  Slot = (UINT64 *)(Mem->Base + (UINTN)(PhysicalAddress - Mem->PhysBase));
  if (*Slot != Expected) {
    *Observed = *Slot;
    *Applied  = FALSE;
    return EFI_SUCCESS;
  }
  *Slot    |= Bits;
  *Observed = *Slot;
  *Applied  = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
KatGuestMemSetup (
  OUT KAT_FAKE_RAM         *Mem,
  OUT GUEST_PAGING_STATE   *State
  )
{
  UINT64  *Pml4;
  UINT64  *Pdpt;
  UINT64  *Pd;
  UINT64  *Pt;

  ZeroMem (mKatPageRam, sizeof (mKatPageRam));
  Pml4 = (UINT64 *)(mKatPageRam + 0x0000);
  Pdpt = (UINT64 *)(mKatPageRam + 0x1000);
  Pd   = (UINT64 *)(mKatPageRam + 0x2000);
  Pt   = (UINT64 *)(mKatPageRam + 0x3000);

  Pml4[0] = (KAT_FAKE_PHYS_BASE + 0x1000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;
  Pdpt[0] = (KAT_FAKE_PHYS_BASE + 0x2000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;
  Pd[0]   = (KAT_FAKE_PHYS_BASE + 0x3000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;
  //
  // LA 0x1000 -> PA PhysBase+0x5000, present, writable, user.
  //
  Pt[1]   = (KAT_FAKE_PHYS_BASE + 0x5000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;

  Mem->Base     = mKatPageRam;
  Mem->PhysBase = KAT_FAKE_PHYS_BASE;
  Mem->Size     = sizeof (mKatPageRam);

  ZeroMem (State, sizeof (*State));
  State->Cr0 = BIT31 | BIT16;          // PG | WP
  State->Cr3 = KAT_FAKE_PHYS_BASE;
  State->Cr4 = BIT5;                   // PAE
  State->Efer = BIT10;                 // LMA
  State->Cpl = 0;
  State->PhysicalAddressBits = 36;
}

//
// A successful read sets A (on the directories and the leaf) but never D; a
// successful write sets A and D on the leaf.
//
STATIC
VOID
KatGuestMemAdOnSuccess (
  VOID
  )
{
  KAT_FAKE_RAM         Mem;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  UINT64               *Pt;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  KatGuestMemSetup (&Mem, &State);
  Pt = (UINT64 *)(mKatPageRam + 0x3000);

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemRead,
                                  KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
  if (EFI_ERROR (Status) || Pa != KAT_FAKE_PHYS_BASE + 0x5000) {
    KAT_FAIL (GUESTMEM_AD_READ,
              "status=%r pa=0x%lx (expected success and 0x%lx)",
              Status, Pa, KAT_FAKE_PHYS_BASE + 0x5000);
    return;
  }
  if ((Pt[1] & KAT_PTE_A) == 0) {
    KAT_FAIL (GUESTMEM_AD_READ, "%a", "a successful read must set the leaf A bit");
    return;
  }
  if ((Pt[1] & KAT_PTE_D) != 0) {
    KAT_FAIL (GUESTMEM_AD_READ, "%a", "a read must not set the leaf D bit");
    return;
  }

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemWrite,
                                  KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (GUESTMEM_AD_READ, "write status=%r (must succeed)", Status);
    return;
  }
  if ((Pt[1] & (KAT_PTE_A | KAT_PTE_D)) != (KAT_PTE_A | KAT_PTE_D)) {
    KAT_FAIL (GUESTMEM_AD_READ,
              "leaf=0x%lx after a successful write (expected A|D set)",
              Pt[1]);
    return;
  }
  KAT_PASS (GUESTMEM_AD_READ);
}

//
// A translation that faults on the leaf's permissions must not set A (or D) on
// that leaf: the access did not happen.
//
STATIC
VOID
KatGuestMemNoAOnFault (
  VOID
  )
{
  KAT_FAKE_RAM         Mem;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  UINT64               *Pt;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  KatGuestMemSetup (&Mem, &State);
  Pt = (UINT64 *)(mKatPageRam + 0x3000);
  //
  // Present + user, but read-only; CPL 0 with CR0.WP=1 -> #PF on a write.
  //
  Pt[1] = (KAT_FAKE_PHYS_BASE + 0x5000) | KAT_PTE_P | KAT_PTE_US;

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemWrite,
                                  KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
  if (Status != EFI_NO_MAPPING) {
    KAT_FAIL (GUESTMEM_NO_A_ON_FAULT,
              "status=%r expected EFI_NO_MAPPING (write to a read-only leaf)",
              Status);
    return;
  }
  if (Pf != 0x3) {          // P=1 (present) | W=1 (write)
    KAT_FAIL (GUESTMEM_NO_A_ON_FAULT,
              "pf=0x%x expected 0x3 (present|write)", Pf);
    return;
  }
  if ((Pt[1] & (KAT_PTE_A | KAT_PTE_D)) != 0) {
    KAT_FAIL (GUESTMEM_NO_A_ON_FAULT,
              "leaf=0x%lx: a faulting translation must not set A or D",
              Pt[1]);
    return;
  }
  KAT_PASS (GUESTMEM_NO_A_ON_FAULT);
}

//
// The multi-page write preflight only proves that every page WOULD translate.
// When a later page is not present, nothing was written, so the earlier page
// must not be left with A or D set (the preflight used to run the normal walk
// and set both).
//
STATIC
VOID
KatGuestMemPreflightNoAd (
  VOID
  )
{
  KAT_FAKE_RAM         Mem;
  GUEST_PAGING_STATE   State;
  UINT8                Data[16];
  UINT32               Pf = 0;
  UINT64               FaultLa = 0;
  UINT64               *Pt;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  KatGuestMemSetup (&Mem, &State);
  Pt = (UINT64 *)(mKatPageRam + 0x3000);
  //
  // Page 0x1000 maps and is writable; page 0x2000 is not present, so the
  // 16-byte store at 0x1FF8 faults on it during the preflight.
  //
  SetMem (Data, sizeof (Data), 0x5A);

  Status = GuestMemoryWriteLinearEx (&State, 0x1FF8, Data, sizeof (Data),
                                     KatFakeRead, KatFakeWrite, KatFakeOr64,
                                     &Mem, &Pf, &FaultLa);
  if (Status != EFI_NO_MAPPING) {
    KAT_FAIL (GUESTMEM_PREFLIGHT_NO_AD,
              "status=%r expected EFI_NO_MAPPING (second page not present)",
              Status);
    return;
  }
  if (FaultLa != 0x2000) {
    KAT_FAIL (GUESTMEM_PREFLIGHT_NO_AD,
              "fault address 0x%lx expected 0x2000", FaultLa);
    return;
  }
  if ((Pt[1] & (KAT_PTE_A | KAT_PTE_D)) != 0) {
    KAT_FAIL (GUESTMEM_PREFLIGHT_NO_AD,
              "leaf=0x%lx: the preflight left A/D set on a page the transfer "
              "never wrote", Pt[1]);
    return;
  }
  KAT_PASS (GUESTMEM_PREFLIGHT_NO_AD);
}

//
// 128-bit SSE memory-operand alignment (SDM Vol. 2A, Table 2-21 "Type 4").
//
// PCMPEQQ/PCMPGTQ/PTEST/PMULLD/PBLENDW/AES*/PCLMULQDQ are Type 4: an m128
// memory operand must be 16-byte aligned or the instruction raises #GP(0).  The
// PCMPxSTRx family is the documented exception - its SDM entry says it "does
// not cause #GP if the memory operand is not aligned" - so the emulator must
// reject the first kind and accept the second.  Both vectors address one byte
// into a 16-byte-aligned scratch buffer, so only the alignment differs.
//
STATIC UINT8  mKatAlignBuf[32] __attribute__((aligned (16)));

STATIC
VOID
KatAlignPcmpeqqUnaligned (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  SetMem (mKatAlignBuf, sizeof (mKatAlignBuf), 0x5A);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatAlignBuf + 1;
  Status = EmulatorEmulateStream (mKatInsn_PCMPEQQ_MEM_RBX, sizeof (mKatInsn_PCMPEQQ_MEM_RBX));
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (ALIGN_PCMPEQQ_UNALIGNED,
              "status=%r expected EFI_DEVICE_ERROR (#GP for unaligned m128)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (ALIGN_PCMPEQQ_UNALIGNED, "rip=0x%lx advanced but #GP must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (ALIGN_PCMPEQQ_UNALIGNED);
}

STATIC
VOID
KatAlignPcmpistriUnaligned (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  SetMem (mKatAlignBuf, sizeof (mKatAlignBuf), 0x00);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatAlignBuf + 1;
  Status = EmulatorEmulateStream (mKatInsn_PCMPISTRI_MEM_RBX, sizeof (mKatInsn_PCMPISTRI_MEM_RBX));
  if (EFI_ERROR (Status)) {
    KAT_FAIL (ALIGN_PCMPISTRI_UNALIGNED,
              "status=%r (PCMPISTRI must accept an unaligned m128 operand)", Status);
    return;
  }
  KAT_PASS (ALIGN_PCMPISTRI_UNALIGNED);
}

//
// x2APIC self-IPI (IA32_X2APIC_SELF_IPI, MSR 0x83F).  The old handler wrote
// the physical ICR low word directly, bypassing both the destination decode
// and the delivery-status poll; hardware silently drops an ICR write made
// while the previous delivery is still busy, which deadlocks Windows' frequent
// DISPATCH_LEVEL/APC_LEVEL self-IPIs.  These two KATs pin the two halves of
// the single-source fix: the self shorthand decodes to exactly the sender, and
// the 0x83F write really goes through that decoder instead of straight to the
// ICR.
//
#define KAT_X2APIC_SELF_IPI_MSR      0x83Fu
#define KAT_XAPIC_ICR_SELF_SHORTHAND 0x00040000u

STATIC
VOID
KatApicSelfIpiDecode (
  VOID
  )
{
  UINT64   Mask = 0;
  UINT64   OtherMask = 0;
  UINTN    Count;
  UINTN    OtherCount;
  UINT32   SavedApicId;
  BOOLEAN  SavedPresent;
  UINT64   SelfIpi;
  CONST UINTN Tester = 1;

  KAT_BEGIN ();
  SelfIpi = KAT_XAPIC_ICR_SELF_SHORTHAND | 0x2Fu;   // fixed, vector 0x2F

  //
  // The decoder is the single destination authority for both the ICR MSR and
  // the self-IPI MSR.  Give an unused slot an identity and make it present so
  // the self shorthand can be evaluated without the running CPU being involved.
  //
  SavedApicId = gVmxContext[Tester].ApicId;
  SavedPresent = gVmxContext[Tester].Present;
  gVmxContext[Tester].ApicId = 0x11;
  gVmxContext[Tester].Present = TRUE;
  Count = ApicIcrTargetMask (SelfIpi, Tester, &Mask);
  OtherCount = ApicIcrTargetMask (SelfIpi, 0, &OtherMask);
  gVmxContext[Tester].ApicId = SavedApicId;
  gVmxContext[Tester].Present = SavedPresent;

  if (Count != 1 || Mask != ((UINT64)1 << Tester) ||
      OtherCount != 0 || OtherMask != 0) {
    KAT_FAIL (APIC_SELF_IPI_DECODE,
              "self shorthand count=%lu mask=0x%lx other=%lu/0x%lx",
              (UINT64)Count, Mask, (UINT64)OtherCount, OtherMask);
    return;
  }
  KAT_PASS (APIC_SELF_IPI_DECODE);
}

STATIC
VOID
KatApicSelfIpiRoutes (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      Before = 0;
  UINT64      After = 0;
  UINT64      DropBefore;
  UINT64      DropAfter;
  BOOLEAN     Saved[SSE42HV_MAX_VCPU];
  UINTN       i;

  KAT_BEGIN ();

  //
  // With no vCPU mapped, the shared decoder must drop the IPI.  The old
  // direct-MMIO path would instead write the self shorthand into the real
  // ICR low word.  Vector 0 keeps the probe interrupt-free even if the bug
  // is present (an illegal vector is reported in the APIC error status, it
  // is never delivered as an interrupt).
  //
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    Saved[i] = gVmxContext[i].Present;
    gVmxContext[i].Present = FALSE;
  }
  ApicMsrRead (0x830, &Before);
  DropBefore = ApicGetIpiDropped ();
  Status = ApicMsrWrite (KAT_X2APIC_SELF_IPI_MSR, 0);
  DropAfter = ApicGetIpiDropped ();
  ApicMsrRead (0x830, &After);
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    gVmxContext[i].Present = Saved[i];
  }

  if (EFI_ERROR (Status)) {
    KAT_FAIL (APIC_SELF_IPI_ROUTES, "status=%r", Status);
    return;
  }
  if (After != Before) {
    KAT_FAIL (APIC_SELF_IPI_ROUTES,
              "ICR changed 0x%lx -> 0x%lx: 0x83F bypassed the shared decoder",
              Before, After);
    return;
  }
  if (DropAfter != DropBefore + 1) {
    KAT_FAIL (APIC_SELF_IPI_ROUTES,
              "drop counter %lu -> %lu: 0x83F did not use ApicIcrTargetMask",
              DropBefore, DropAfter);
    return;
  }
  DEBUG ((DEBUG_INFO,
          "[KAT] self-IPI 0x83F: ICR 0x%lx -> 0x%lx, decoder drops %lu -> %lu\n",
          Before, After, DropBefore, DropAfter));
  KAT_PASS (APIC_SELF_IPI_ROUTES);
}

STATIC
VOID
KatPcmpeqq (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 1,0,0,0,0,0,0,0, 1,0,0,0,0,0,0,0 };
  UINT8       B[16] = { 1,0,0,0,0,0,0,0, 2,0,0,0,0,0,0,0 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPEQQ_eq_lane0_neq_lane1);
  if (!KatCompareXmm (0, mKatExpected_PCMPEQQ)) {
    KAT_FAIL (PCMPEQQ_eq_lane0_neq_lane1, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPEQQ_eq_lane0_neq_lane1);
}

STATIC
VOID
KatPcmpgtq (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0,0,0,0,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F };
  UINT8       B[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0,0,0,0,0,0,0,0 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPGTQ_signed);
  if (!KatCompareXmm (0, mKatExpected_PCMPGTQ)) {
    KAT_FAIL (PCMPGTQ_signed, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPGTQ_signed);
}

STATIC
VOID
KatPtest (
  VOID
  )
{
  EFI_STATUS  Status;
  //
  // Use a test vector where the CF and ZF semantics are unambiguous:
  //   A = all-ones (every bit set in every byte)
  //   B = only byte 0 set
  // Then:
  //   A AND B = byte0=0xFF (nonzero) -> ZF = 0
  //   (~A) AND B = 0 AND B = 0 (all zero) -> CF = 1
  // (Both Intel SDM interpretations of CF - `(A AND NOT B) == 0` and
  //  `(NOT A AND B) == 0` - agree here because A is all-ones.)
  //
  UINT8       A[16];
  UINT8       B[16] = { 0xFF,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0 };
  SetMem (A, 16, 0xFF);
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PTEST_partial_overlap);
  if ((gGuestCurrent->OrigRflags & BIT6) != 0) {
    KAT_FAIL (PTEST_partial_overlap, "ZF=1 but A AND B nonzero (byte 0 set in both)");
    return;
  }
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (PTEST_partial_overlap, "CF=0 but (NOT A) AND B all zero (A all-ones)");
    return;
  }
  KAT_PASS (PTEST_partial_overlap);
}

STATIC
VOID
KatPmulld (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0 };
  UINT8       B[16] = { 10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PMULLD_basic);
  if (!KatCompareXmm (0, mKatExpected_PMULLD)) {
    KAT_FAIL (PMULLD_basic, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PMULLD_basic);
}

STATIC
VOID
KatPblendw (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16];
  UINT8       B[16];
  SetMem (A, 16, 0xAA);
  SetMem (B, 16, 0xBB);
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PBLENDW_imm55);
  if (!KatCompareXmm (0, mKatExpected_PBLENDW55)) {
    KAT_FAIL (PBLENDW_imm55, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PBLENDW_imm55);
}

STATIC
VOID
KatPinsrd (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Dst[16] = { 0 };
  KAT_BEGIN ();
  X86SetXmm (0, Dst);
  gGuestCurrent->Rax = 0xDEADBEEFULL;
  KAT_RUN (PINSRD_lane1);
  if (!KatCompareXmm (0, mKatExpected_PINSRD1)) {
    KAT_FAIL (PINSRD_lane1, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PINSRD_lane1);
}

STATIC
VOID
KatPextrd (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Src[16] = {
    0x11,0x22,0x33,0x44, 0x55,0x66,0x77,0x88,
    0x99,0xAA,0xBB,0xCC, 0xDD,0xEE,0xFF,0x00
  };
  KAT_BEGIN ();
  X86SetXmm (0, Src);
  KAT_RUN (PEXTRD_lane2);
  if (gGuestCurrent->Rax != 0xCCBBAA99UL) {
    KAT_FAIL (PEXTRD_lane2, "rax=0x%lx expected 0xCCBBAA99", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (PEXTRD_lane2);
}

STATIC
VOID
KatPinsrq (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Dst[16] = { 0 };

  KAT_BEGIN ();
  X86SetXmm (0, Dst);
  gGuestCurrent->Rax = 0x1122334455667788ULL;
  KAT_RUN (PINSRQ_lane1);
  if (!KatCompareXmm (0, mKatExpected_PINSRQ1)) {
    KAT_FAIL (PINSRQ_lane1, "xmm0 mismatch (REX.W pinsrq: 64-bit value in quadword lane 1)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PINSRQ_lane1);
}

STATIC
VOID
KatPextrq (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Src[16] = {
    0x11,0x22,0x33,0x44, 0x55,0x66,0x77,0x88,
    0x99,0xAA,0xBB,0xCC, 0xDD,0xEE,0xFF,0x00
  };

  KAT_BEGIN ();
  X86SetXmm (0, Src);
  //
  // Poison the destination: a 32-bit-form extract would leave the upper half
  // untouched and write 0xCCBBAA99, which must NOT pass.
  //
  gGuestCurrent->Rax = 0xA5A5A5A5A5A5A5A5ULL;
  KAT_RUN (PEXTRQ_lane1);
  if (gGuestCurrent->Rax != 0x00FFEEDDCCBBAA99ULL) {
    KAT_FAIL (PEXTRQ_lane1,
              "rax=0x%lx expected 0x00FFEEDDCCBBAA99 (REX.W pextrq, quadword lane 1)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (PEXTRQ_lane1);
}

STATIC
VOID
KatAesenc (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  KAT_BEGIN ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESENC_KAT);
  if (!KatCompareXmm (0, mKatExpected_AESENC)) {
    KAT_FAIL (AESENC_KAT, "xmm0 mismatch (FIPS-197 vector)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESENC_KAT);
}

STATIC
VOID
KatAesenclast (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  KAT_BEGIN ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESENCLAST_KAT);
  if (!KatCompareXmm (0, mKatExpected_AESENCLAST)) {
    KAT_FAIL (AESENCLAST_KAT, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESENCLAST_KAT);
}

STATIC
VOID
KatAesdec (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  KAT_BEGIN ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESDEC_KAT);
  if (!KatCompareXmm (0, mKatExpected_AESDEC)) {
    KAT_FAIL (AESDEC_KAT, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESDEC_KAT);
}

STATIC
VOID
KatAesdeclast (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  KAT_BEGIN ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESDECLAST_KAT);
  if (!KatCompareXmm (0, mKatExpected_AESDECLAST)) {
    KAT_FAIL (AESDECLAST_KAT, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESDECLAST_KAT);
}

STATIC
VOID
KatAesimc (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  KAT_BEGIN ();
  //
  // v50: AESIMC reads xmm2/m128, it does not transform the destination's old
  // value.  The original KAT only loaded xmm0, so it passed against an
  // emulator that ignored the source; load both operands explicitly.
  //
  X86SetXmm (0, State);
  X86SetXmm (1, State);
  KAT_RUN (AESIMC_KAT);
  if (!KatCompareXmm (0, mKatExpected_AESIMC)) {
    KAT_FAIL (AESIMC_KAT, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESIMC_KAT);
}

STATIC
VOID
KatAeskeygenassist (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       In[16] = {
    0x12,0x34,0x56,0x78, 0x9A,0xBC,0xDE,0xF0,
    0x12,0x34,0x56,0x78, 0x9A,0xBC,0xDE,0xF0
  };
  UINT8       Poison[16];

  KAT_BEGIN ();
  //
  // v56 (audit C-3): AESKEYGENASSIST reads xmm2/m128 (ModR/M rm = xmm1), so
  // the input goes there; xmm0 (the destination) is poisoned to prove the
  // emulator does not read its own destination's old value.
  //
  SetMem (Poison, sizeof (Poison), 0xFF);
  X86SetXmm (0, Poison);
  X86SetXmm (1, In);
  KAT_RUN (AESKEYGENASSIST_rcon01);
  if (!KatCompareXmm (0, mKatExpected_AESKEYGENASSIST01)) {
    KAT_FAIL (AESKEYGENASSIST_rcon01, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESKEYGENASSIST_rcon01);
}

STATIC
VOID
KatPclmulqdq_lo_lo (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0x02 };
  UINT8       B[16] = { 0x03 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCLMULQDQ_lo_lo);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_lo_lo)) {
    KAT_FAIL (PCLMULQDQ_lo_lo, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_lo_lo);
}

STATIC
VOID
KatPclmulqdq_lo_hi (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0x02 };
  UINT8       B[16] = { 0,0,0,0,0,0,0,0, 0x03 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCLMULQDQ_lo_hi);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_lo_hi)) {
    KAT_FAIL (PCLMULQDQ_lo_hi, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_lo_hi);
}

STATIC
VOID
KatPclmulqdq_hi_hi (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0,0,0,0,0,0,0,0, 0x02 };
  UINT8       B[16] = { 0,0,0,0,0,0,0,0, 0x03 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCLMULQDQ_hi_hi);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_hi_hi)) {
    KAT_FAIL (PCLMULQDQ_hi_hi, "xmm0 mismatch");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_hi_hi);
}

STATIC
VOID
KatPclmulqdq_carry (
  VOID
  )
{
  EFI_STATUS  Status;
  //
  // 0xFFFFFFFFFFFFFFFF * 0xFFFFFFFFFFFFFFFF in GF(2)[x]:
  //   (x^64-1)^2 = x^127 + x^125 + ... + x + 1 -> 0x5555...5555
  // Every term of the 64x64 product is set, so the 64-bit lane assembly and
  // the low-half/high-half XOR both have to be exactly right.
  //
  UINT8       A[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
                        0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
  UINT8       B[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
                        0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCLMULQDQ_carry);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_carry)) {
    KAT_FAIL (PCLMULQDQ_carry, "xmm0 mismatch (all-ones carry-less product)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_carry);
}

STATIC
VOID
KatPclmulqdq_lane01 (
  VOID
  )
{
  EFI_STATUS  Status;
  //
  // imm8=0x01: A's HIGH qword times B's LOW qword.  A1 = 0x0FEDCBA987654321,
  // B0 = 0x1111111111111111 -> 0x00F1C0B18071403100F1C0B180714031.
  //
  UINT8       A[16] = { 0xF0,0xDE,0xBC,0x9A,0x78,0x56,0x34,0x12,
                        0x21,0x43,0x65,0x87,0xA9,0xCB,0xED,0x0F };
  UINT8       B[16] = { 0x11,0x11,0x11,0x11,0x11,0x11,0x11,0x11,
                        0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x22 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCLMULQDQ_lane01);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_lane01)) {
    KAT_FAIL (PCLMULQDQ_lane01, "xmm0 mismatch (A high x B low)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_lane01);
}

STATIC
VOID
KatRdrand (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      V1, V2;
  DEBUG ((DEBUG_INFO, "[KAT] begin RDRAND\n"));
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  KAT_RUN (RDRAND_EAX_behavioral);
  DEBUG ((DEBUG_INFO, "[KAT] RDRAND first emulate done\n"));
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (RDRAND_EAX_behavioral, "CF not set (must always succeed)");
    return;
  }
  V1 = gGuestCurrent->Rax;
  // Run a second time; PRNG must advance (different value, except
  // for the astronomically-unlikely case where two consecutive
  // xorshift128+ outputs collide).
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->OrigRip = 0x1000;
  gGuestCurrent->OrigRflags = 0;
  Status = EmulatorEmulateStream (mKatInsn_RDRAND_EAX_behavioral, sizeof (mKatInsn_RDRAND_EAX_behavioral));
  if (EFI_ERROR (Status)) {
    KAT_FAIL (RDRAND_EAX_behavioral, "second call returned %r", Status);
    return;
  }
  V2 = gGuestCurrent->Rax;
  if (V1 == 0 && V2 == 0) {
    KAT_FAIL (RDRAND_EAX_behavioral, "PRNG appears stuck at zero");
    return;
  }
  KAT_PASS (RDRAND_EAX_behavioral);
}

STATIC
VOID
KatRdseed (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  KAT_RUN (RDSEED_EAX_behavioral);
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (RDSEED_EAX_behavioral, "CF not set (must always succeed)");
    return;
  }
  KAT_PASS (RDSEED_EAX_behavioral);
}

STATIC
VOID
KatMovbe_load32 (
  VOID
  )
{
  EFI_STATUS  Status;
  mKatMem32 = 0x12345678;
  KAT_BEGIN ();
  gGuestCurrent->Rbx = (UINT64)(UINTN)&mKatMem32;
  KAT_RUN (MOVBE_load32);
  if (gGuestCurrent->Rax != 0x78563412UL) {
    KAT_FAIL (MOVBE_load32, "rax=0x%lx expected 0x78563412", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (MOVBE_load32);
}

STATIC
VOID
KatMovbe_store32 (
  VOID
  )
{
  EFI_STATUS  Status;
  mKatMem32 = 0;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x12345678ULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)&mKatMem32;
  KAT_RUN (MOVBE_store32);
  if (mKatMem32 != 0x78563412UL) {
    KAT_FAIL (MOVBE_store32, "mem=0x%x expected 0x78563412", mKatMem32);
    return;
  }
  KAT_PASS (MOVBE_store32);
}

// ===========================================================================
// v61 form coverage: the operand/width forms the emulator implements but the
// earlier KATs never executed.
//
// Oracle: every expected value below was produced by scripts/kat_form_probe.c
// on a real Intel i7-4790 (Haswell) - the probe executes the same instruction
// with the same operands and prints these exact bytes/words.  The AES,
// PCLMULQDQ and SSE4.x arithmetic constants are the ones the register-form
// KATs already use (FIPS-197 and the independent Python model); the probe
// re-confirms each through the memory-operand encoding.  Nothing below was
// generated by running the emulator.
//
// RDSEED is not present on the probe's Haswell, so its 16/64-bit semantics
// come from the SDM (Vol. 2B RDSEED: the destination is the effective operand
// size, a 16-bit write leaves bits 63:16 alone, CF=1 on success) and the
// probe's RDRAND measurements, which are architecturally identical.
// ===========================================================================

// MOVBE 16/64-bit forms.  ModR/M 0x03 = mod=00, reg=000 (RAX), rm=011 ([RBX]).
STATIC CONST UINT8  mKatInsn_MOVBE_load16[]  = { 0x66,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_MOVBE_store16[] = { 0x66,0x0F,0x38,0xF1,0x03 };
STATIC CONST UINT8  mKatInsn_MOVBE_load64[]  = { 0x48,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_MOVBE_store64[] = { 0x48,0x0F,0x38,0xF1,0x03 };

// RDRAND/RDSEED widths.  0x66 selects the 16-bit destination, REX.W|B the
// 64-bit destination R11 (rm=3 extended by REX.B; reg=6 = RDRAND, 7 = RDSEED).
STATIC CONST UINT8  mKatInsn_RDRAND_r16[] = { 0x66,0x0F,0xC7,0xF2 };
STATIC CONST UINT8  mKatInsn_RDRAND_r64[] = { 0x49,0x0F,0xC7,0xF3 };
STATIC CONST UINT8  mKatInsn_RDSEED_r16[] = { 0x66,0x0F,0xC7,0xFA };
STATIC CONST UINT8  mKatInsn_RDSEED_r64[] = { 0x49,0x0F,0xC7,0xFB };

// CRC32 REX.W and memory forms.  ModR/M 0x03 = [RBX] source/destination.
STATIC CONST UINT8  mKatInsn_CRC32_R64_BYTE_REG[] = { 0xF2,0x48,0x0F,0x38,0xF0,0xC3 };
STATIC CONST UINT8  mKatInsn_CRC32_R64_BYTE_MEM[] = { 0xF2,0x48,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_R64_REG[]      = { 0xF2,0x48,0x0F,0x38,0xF1,0xC3 };
STATIC CONST UINT8  mKatInsn_CRC32_R64_MEM[]      = { 0xF2,0x48,0x0F,0x38,0xF1,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_BYTE_MEM[]     = { 0xF2,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_WORD_MEM[]     = { 0xF2,0x66,0x0F,0x38,0xF1,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_DWORD_MEM[]    = { 0xF2,0x0F,0x38,0xF1,0x03 };

// AES-NI / PCLMULQDQ m128 forms: ModR/M 0x03 = mod=00, reg=000 (xmm0), [RBX].
STATIC CONST UINT8  mKatInsn_AESENC_MEM[]          = { 0x66,0x0F,0x38,0xDC,0x03 };
STATIC CONST UINT8  mKatInsn_AESENCLAST_MEM[]      = { 0x66,0x0F,0x38,0xDD,0x03 };
STATIC CONST UINT8  mKatInsn_AESDEC_MEM[]          = { 0x66,0x0F,0x38,0xDE,0x03 };
STATIC CONST UINT8  mKatInsn_AESDECLAST_MEM[]      = { 0x66,0x0F,0x38,0xDF,0x03 };
STATIC CONST UINT8  mKatInsn_AESIMC_MEM[]          = { 0x66,0x0F,0x38,0xDB,0x03 };
STATIC CONST UINT8  mKatInsn_AESKEYGENASSIST_MEM[] = { 0x66,0x0F,0x3A,0xDF,0x03,0x01 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_MEM[]       = { 0x66,0x0F,0x3A,0x44,0x03,0x00 };

// The Type-4 alignment fault: the same m128 operand at [RBX+1].
STATIC CONST UINT8  mKatInsn_AESENC_M128_ALIGN[]     = { 0x66,0x0F,0x38,0xDC,0x43,0x01 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_M128_ALIGN[]  = { 0x66,0x0F,0x3A,0x44,0x43,0x01,0x00 };

// The SSE4.x opcodes implemented outside the 43-opcode table, memory forms.
STATIC CONST UINT8  mKatInsn_PCMPGTQ_MEM[]   = { 0x66,0x0F,0x38,0x37,0x03 };
STATIC CONST UINT8  mKatInsn_PTEST_MEM[]     = { 0x66,0x0F,0x38,0x17,0x03 };
STATIC CONST UINT8  mKatInsn_PMULLD_MEM[]    = { 0x66,0x0F,0x38,0x40,0x03 };
STATIC CONST UINT8  mKatInsn_PBLENDW_MEM[]   = { 0x66,0x0F,0x3A,0x0E,0x03,0x55 };
STATIC CONST UINT8  mKatInsn_PINSRD_MEM[]    = { 0x66,0x0F,0x3A,0x22,0x03,0x01 };
STATIC CONST UINT8  mKatInsn_PINSRQ_MEM[]    = { 0x66,0x48,0x0F,0x3A,0x22,0x03,0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRD_MEM[]    = { 0x66,0x0F,0x3A,0x16,0x03,0x02 };
STATIC CONST UINT8  mKatInsn_PEXTRQ_MEM[]    = { 0x66,0x48,0x0F,0x3A,0x16,0x03,0x01 };

// PCMPxSTRx memory forms (B operand in memory, A in xmm0).
STATIC CONST UINT8  mKatInsn_PCMPISTRM_MEM[] = { 0x66,0x0F,0x3A,0x62,0x03,0x20 };
STATIC CONST UINT8  mKatInsn_PCMPESTRI_MEM[] = { 0x66,0x0F,0x3A,0x61,0x03,0x00 };
STATIC CONST UINT8  mKatInsn_PCMPESTRM_MEM[] = { 0x66,0x0F,0x3A,0x60,0x03,0x00 };

// XSAVEOPT (0F AE /6) and XSAVEOPT64 (REX.W 0F AE /6), memory operand [RBX].
STATIC CONST UINT8  mKatInsn_XSAVEOPT_RBX[]  = { 0x0F,0xAE,0x33 };
STATIC CONST UINT8  mKatInsn_XSAVEOPT64_RBX[] = { 0x48,0x0F,0xAE,0x33 };

// ===========================================================================
// V62 residual forms.  Oracle per group is named beside it; the native probe
// that produced the values is scripts/kat_residual_probe.c (Haswell) and the
// fault classifier is scripts/kat_fault_probe.c.  Nothing here was generated
// by running the emulator.
// ===========================================================================

//
// MOVBE in a 16-bit code segment (CS.D=0, default operand size 16).  The four
// encodings are the independent assembler's own: nasm 3.02 `bits 16` emits
// them and ndisasm -b 16 decodes them back as movbe ax,[bx] / [bx],ax and the
// 66-prefixed 32-bit pair.  Operand-size rule: SDM Vol. 1 3.6 (default 16,
// 66 toggles to 32 in a 16-bit CS).  Values: the byte-swap measured by the
// Haswell probe in 64-bit mode (16-bit 0x1122, 32-bit 0x11223344).
//
STATIC CONST UINT8  mKatInsn_MOVBE_CS16_LOAD16[]  = { 0x0F,0x38,0xF0,0x07 };
STATIC CONST UINT8  mKatInsn_MOVBE_CS16_STORE16[] = { 0x0F,0x38,0xF1,0x07 };
STATIC CONST UINT8  mKatInsn_MOVBE_CS16_LOAD32[]  = { 0x66,0x0F,0x38,0xF0,0x07 };
STATIC CONST UINT8  mKatInsn_MOVBE_CS16_STORE32[] = { 0x66,0x0F,0x38,0xF1,0x07 };

//
// REX.W variants of the Mod=3 XSAVE-family encodings.  Oracle: the Haswell
// fault probe, which classifies 48 0F AE E0 as #UD and 48 0F AE E8 / F0 as
// LFENCE/MFENCE (no fault).  REX.W does not assign the unassigned encoding and
// does not turn the fences into XRSTOR/XSAVEOPT.
//
STATIC CONST UINT8  mKatInsn_XSAVE_REG_OPERAND_REXW_UD[]    = { 0x48,0x0F,0xAE,0xE0 };
STATIC CONST UINT8  mKatInsn_XRSTOR_REG_OPERAND_REXW_UD[]   = { 0x48,0x0F,0xAE,0xE8 };
STATIC CONST UINT8  mKatInsn_XSAVEOPT_REG_OPERAND_REXW_UD[] = { 0x48,0x0F,0xAE,0xF0 };

//
// 67 address-size forms of the v61 memory operands.  In 64-bit mode 67 selects
// a 32-bit address (SDM Vol. 2A 2.2.1.2); each encoding below is what nasm
// emits and ndisasm decodes, and scripts/kat_residual_probe.c executed the
// same bytes on Haswell.  The values equal the 64-bit-address forms' because
// the operand bytes are the same; what the rows add is the 32-bit effective
// address path (EAX, zero-extended).
//
STATIC CONST UINT8  mKatInsn_MOVBE_LOAD16_ADDR32[]   = { 0x67,0x66,0x0F,0x38,0xF0,0x08 };
STATIC CONST UINT8  mKatInsn_MOVBE_LOAD64_ADDR32[]   = { 0x67,0x48,0x0F,0x38,0xF0,0x08 };
STATIC CONST UINT8  mKatInsn_MOVBE_STORE16_ADDR32[]  = { 0x67,0x66,0x0F,0x38,0xF1,0x08 };
STATIC CONST UINT8  mKatInsn_MOVBE_STORE64_ADDR32[]  = { 0x67,0x48,0x0F,0x38,0xF1,0x08 };
STATIC CONST UINT8  mKatInsn_CRC32_R64_BYTE_ADDR32[] = { 0x67,0xF2,0x48,0x0F,0x38,0xF0,0x08 };
STATIC CONST UINT8  mKatInsn_CRC32_R64_MEM_ADDR32[]  = { 0x67,0xF2,0x48,0x0F,0x38,0xF1,0x08 };
STATIC CONST UINT8  mKatInsn_AESENC_MEM_ADDR32[]     = { 0x67,0x66,0x0F,0x38,0xDC,0x00 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_MEM_ADDR32[]  = { 0x67,0x66,0x0F,0x3A,0x44,0x00,0x00 };
STATIC CONST UINT8  mKatInsn_PCMPGTQ_MEM_ADDR32[]    = { 0x67,0x66,0x0F,0x38,0x37,0x00 };
STATIC CONST UINT8  mKatInsn_PINSRQ_MEM_ADDR32[]     = { 0x67,0x66,0x48,0x0F,0x3A,0x22,0x00,0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRQ_MEM_ADDR32[]     = { 0x67,0x66,0x48,0x0F,0x3A,0x16,0x00,0x01 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_MEM_ADDR32[]  = { 0x67,0x66,0x0F,0x3A,0x63,0x00,0x00 };

//
// Per-opcode high-register forms of the instructions implemented outside the
// 43-opcode generated table.  The 43 table opcodes get the same treatment from
// the generator (mSse41HighKat, one REX.R and one REX.B row per opcode).
// Oracle: scripts/kat_residual_probe.c on Haswell; the arithmetic is
// register-number independent, so the expected value is the low-register
// vector's.
//
STATIC CONST UINT8  mKatInsn_MOVBE_LOAD32_REX_R8[]   = { 0x44,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_MOVBE_STORE32_REX_R9[]  = { 0x44,0x0F,0x38,0xF1,0x0B };
STATIC CONST UINT8  mKatInsn_MOVBE_LOAD32_REX_B_R11[]= { 0x41,0x0F,0x38,0xF0,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_R8_MEM[]          = { 0xF2,0x44,0x0F,0x38,0xF1,0x03 };
STATIC CONST UINT8  mKatInsn_CRC32_MEM_R11[]         = { 0xF2,0x41,0x0F,0x38,0xF1,0x03 };
STATIC CONST UINT8  mKatInsn_RDRAND_R8D[]            = { 0x41,0x0F,0xC7,0xF0 };
STATIC CONST UINT8  mKatInsn_RDSEED_R8D[]            = { 0x41,0x0F,0xC7,0xF8 };
//
// RDRAND/RDSEED are register-only: Mod!=3 is #UD.  Oracle: Haswell fault probe
// (`rdrand [rbx]` and `rdseed [rbx]` both #UD, 0xC000001D) and SDM Vol. 2B.
//
STATIC CONST UINT8  mKatInsn_RDRAND_MEM_UD[]         = { 0x0F,0xC7,0x33 };
STATIC CONST UINT8  mKatInsn_RDSEED_MEM_UD[]         = { 0x0F,0xC7,0x3B };
STATIC CONST UINT8  mKatInsn_AESENC_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x38,0xDC,0xC1 };
STATIC CONST UINT8  mKatInsn_AESENCLAST_REXR_XMM8[]  = { 0x66,0x44,0x0F,0x38,0xDD,0xC1 };
STATIC CONST UINT8  mKatInsn_AESDEC_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x38,0xDE,0xC1 };
STATIC CONST UINT8  mKatInsn_AESDECLAST_REXR_XMM8[]  = { 0x66,0x44,0x0F,0x38,0xDF,0xC1 };
STATIC CONST UINT8  mKatInsn_AESIMC_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x38,0xDB,0xC1 };
STATIC CONST UINT8  mKatInsn_AESKEYGEN_REXR_XMM8[]   = { 0x66,0x44,0x0F,0x3A,0xDF,0xC1,0x01 };
STATIC CONST UINT8  mKatInsn_AESENC_REXB_XMM9[]      = { 0x66,0x41,0x0F,0x38,0xDC,0xC9 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_REXR_XMM8[]   = { 0x66,0x44,0x0F,0x3A,0x44,0xC1,0x00 };
STATIC CONST UINT8  mKatInsn_PCMPEQQ_REXB_XMM9[]     = { 0x66,0x41,0x0F,0x38,0x29,0xC9 };
STATIC CONST UINT8  mKatInsn_PCMPGTQ_REXR_XMM8[]     = { 0x66,0x44,0x0F,0x38,0x37,0xC1 };
STATIC CONST UINT8  mKatInsn_PTEST_REXR_XMM8[]       = { 0x66,0x44,0x0F,0x38,0x17,0xC1 };
STATIC CONST UINT8  mKatInsn_PMULLD_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x38,0x40,0xC1 };
STATIC CONST UINT8  mKatInsn_PBLENDW_REXR_XMM8[]     = { 0x66,0x44,0x0F,0x3A,0x0E,0xC1,0x55 };
STATIC CONST UINT8  mKatInsn_PINSRD_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x3A,0x22,0xC0,0x01 };
STATIC CONST UINT8  mKatInsn_PINSRQ_REXR_XMM8[]      = { 0x66,0x4C,0x0F,0x3A,0x22,0xC0,0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRD_REXR_XMM8[]      = { 0x66,0x44,0x0F,0x3A,0x16,0xC0,0x02 };
STATIC CONST UINT8  mKatInsn_PEXTRQ_REXR_XMM8[]      = { 0x66,0x4C,0x0F,0x3A,0x16,0xC0,0x01 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_REXR_XMM8[]   = { 0x66,0x44,0x0F,0x3A,0x63,0xC1,0x00 };
STATIC CONST UINT8  mKatInsn_PCMPISTRM_REXR_XMM8[]   = { 0x66,0x44,0x0F,0x3A,0x62,0xC1,0x20 };
STATIC CONST UINT8  mKatInsn_PCMPESTRI_REXR_XMM9[]   = { 0x66,0x44,0x0F,0x3A,0x61,0xCA,0x00 };
STATIC CONST UINT8  mKatInsn_PCMPESTRM_REXR_XMM9[]   = { 0x66,0x44,0x0F,0x3A,0x60,0xCA,0x00 };
STATIC CONST UINT8  mKatInsn_XSAVE_REXB_R11[]        = { 0x41,0x0F,0xAE,0x23 };
STATIC CONST UINT8  mKatInsn_XSAVEOPT_REXB_R11[]      = { 0x41,0x0F,0xAE,0x33 };
STATIC CONST UINT8  mKatInsn_XRSTOR_REXB_R11[]       = { 0x41,0x0F,0xAE,0x2B };

// XRSTOR/XRSTOR64 encodings for KatXsaveopt(): the shared arrays declared at
// the top of this file.

// PCMPESTRM "hello" vs "world", equal-any bytes: IntRes2 = 0x0A, raw mask.
STATIC CONST UINT8  mKatExpected_PCMPESTRM_mem[] = {
  0x0A,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

// 16-byte aligned scratch for the m128 operands (Type-4 instructions fault on
// an unaligned address; the alignment KAT deliberately adds 1 by hand).
STATIC UINT8  mKatMem128[16] __attribute__((aligned (16)));

STATIC
VOID
KatMovbeWidths (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // MOVBE r16, m16: memory 0x11 0x22 reads as 0x2211 and byte-swaps to 0x1122.
  // A 16-bit write preserves the destination's upper 48 bits.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22;
  gGuestCurrent->Rax = 0xA5A5A5A512345678ULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (MOVBE_load16);
  if (gGuestCurrent->Rax != 0xA5A5A5A512341122ULL) {
    KAT_FAIL (MOVBE_LOAD16, "rax=0x%lx expected 0xA5A5A5A512341122 (16-bit load, upper 48 kept)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (MOVBE_LOAD16);

  //
  // MOVBE m16, r16: 0x1234 stores as bytes 34 12.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rax = 0x1234;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (MOVBE_store16);
  if (*(UINT16 *)mKatMem128 != 0x3412) {
    KAT_FAIL (MOVBE_STORE16, "mem=0x%x expected 0x3412 (16-bit store)", *(UINT16 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_STORE16);

  //
  // MOVBE r64, m64: 0x11..0x88 reads as 0x8877665544332211, swaps to 0x1122334455667788.
  //
  KAT_BEGIN ();
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22; mKatMem128[2] = 0x33; mKatMem128[3] = 0x44;
  mKatMem128[4] = 0x55; mKatMem128[5] = 0x66; mKatMem128[6] = 0x77; mKatMem128[7] = 0x88;
  gGuestCurrent->Rax = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (MOVBE_load64);
  if (gGuestCurrent->Rax != 0x1122334455667788ULL) {
    KAT_FAIL (MOVBE_LOAD64, "rax=0x%lx expected 0x1122334455667788 (64-bit load)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (MOVBE_LOAD64);

  //
  // MOVBE m64, r64: the store must write all eight bytes byte-reversed.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rax = 0x1122334455667788ULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (MOVBE_store64);
  if (*(UINT64 *)mKatMem128 != 0x8877665544332211ULL) {
    KAT_FAIL (MOVBE_STORE64, "mem=0x%lx expected 0x8877665544332211 (64-bit store)",
              *(UINT64 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_STORE64);
}

//
// RDRAND/RDSEED width forms.  The destination is random, so the test pins the
// architectural semantics that DO not depend on the value:
//   * CF = 1 (success), OF/SF/ZF/AF/PF cleared;
//   * a 16-bit write leaves bits 63:16 untouched;
//   * a 32-bit write zero-extends (the existing EAX KATs cover that width);
//   * a 64-bit write actually fills the high 32 bits - checked over eight
//     draws, so a 32-bit implementation (which would leave them zero) fails
//     with probability 1 - 2^-256, and a working one with 2^-256.
//
STATIC
VOID
KatRdrandWidths (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       i;
  UINT64      V;
  BOOLEAN     HighSeen;

  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  gGuestCurrent->Rdx = 0xFFFFFFFFFFFFFFFFULL;
  KAT_RUN (RDRAND_r16);
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (RDRAND_r16, "%a", "CF not set");
    return;
  }
  if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
    KAT_FAIL (RDRAND_r16, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
              gGuestCurrent->OrigRflags);
    return;
  }
  if ((gGuestCurrent->Rdx >> 16) != 0x0000FFFFFFFFFFFFULL) {
    KAT_FAIL (RDRAND_r16, "rdx=0x%lx: a 16-bit write must preserve bits 63:16 (got 0x%lx)",
              gGuestCurrent->Rdx, gGuestCurrent->Rdx >> 16);
    return;
  }
  KAT_PASS (RDRAND_r16);

  HighSeen = FALSE;
  for (i = 0; i < 8; i++) {
    KAT_BEGIN ();
    gGuestCurrent->OrigRflags = 0;
    gGuestCurrent->R11 = 0;
    Status = EmulatorEmulateStream (mKatInsn_RDRAND_r64, sizeof (mKatInsn_RDRAND_r64));
    if (EFI_ERROR (Status)) {
      KAT_FAIL (RDRAND_r64, "draw %lu returned %r", (UINT64)i, Status);
      return;
    }
    if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
      KAT_FAIL (RDRAND_r64, "draw %lu: CF not set", (UINT64)i);
      return;
    }
    if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
      KAT_FAIL (RDRAND_r64, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
                gGuestCurrent->OrigRflags);
      return;
    }
    V = gGuestCurrent->R11;
    if ((V >> 32) != 0) {
      HighSeen = TRUE;
    }
  }
  if (!HighSeen) {
    KAT_FAIL (RDRAND_r64, "%a",
              "eight 64-bit draws all had bits 63:32 zero - the destination is 32-bit wide");
    return;
  }
  KAT_PASS (RDRAND_r64);
}

STATIC
VOID
KatRdseedWidths (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       i;
  UINT64      V;
  BOOLEAN     HighSeen;

  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  gGuestCurrent->Rdx = 0xFFFFFFFFFFFFFFFFULL;
  KAT_RUN (RDSEED_r16);
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (RDSEED_r16, "%a", "CF not set");
    return;
  }
  if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
    KAT_FAIL (RDSEED_r16, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
              gGuestCurrent->OrigRflags);
    return;
  }
  if ((gGuestCurrent->Rdx >> 16) != 0x0000FFFFFFFFFFFFULL) {
    KAT_FAIL (RDSEED_r16, "rdx=0x%lx: a 16-bit write must preserve bits 63:16",
              gGuestCurrent->Rdx);
    return;
  }
  KAT_PASS (RDSEED_r16);

  HighSeen = FALSE;
  for (i = 0; i < 8; i++) {
    KAT_BEGIN ();
    gGuestCurrent->OrigRflags = 0;
    gGuestCurrent->R11 = 0;
    Status = EmulatorEmulateStream (mKatInsn_RDSEED_r64, sizeof (mKatInsn_RDSEED_r64));
    if (EFI_ERROR (Status)) {
      KAT_FAIL (RDSEED_r64, "draw %lu returned %r", (UINT64)i, Status);
      return;
    }
    if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
      KAT_FAIL (RDSEED_r64, "draw %lu: CF not set", (UINT64)i);
      return;
    }
    if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
      KAT_FAIL (RDSEED_r64, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
                gGuestCurrent->OrigRflags);
      return;
    }
    V = gGuestCurrent->R11;
    if ((V >> 32) != 0) {
      HighSeen = TRUE;
    }
  }
  if (!HighSeen) {
    KAT_FAIL (RDSEED_r64, "%a",
              "eight 64-bit draws all had bits 63:32 zero - the destination is 32-bit wide");
    return;
  }
  KAT_PASS (RDSEED_r64);
}

//
// CRC32 REX.W and memory forms.  Values from the Haswell probe:
//   CRC32c(0xFFFFFFFF, "A")             = 0x1E923211
//   CRC32c(0xFFFFFFFF, 0x1234 bytes)    = 0xF13F4CEA
//   CRC32c(0xFFFFFFFF, 0x12345678)      = 0x4DECE20C
//   CRC32c(0xFFFFFFFF, 0x1122334455667788) = 0x50A6AEE9
//
STATIC
VOID
KatCrc32Widths (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // CRC32 r64, r/m8 (register): REX.W selects the 64-bit destination; the
  // result is zero-extended.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x41;
  KAT_RUN (CRC32_R64_BYTE_REG);
  if (gGuestCurrent->Rax != 0x1E923211ULL) {
    KAT_FAIL (CRC32_R64_BYTE_REG, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_R64_BYTE_REG);

  //
  // CRC32 r64, r/m8 (memory): one byte from [RBX].
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x41;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (CRC32_R64_BYTE_MEM);
  if (gGuestCurrent->Rax != 0x1E923211ULL) {
    KAT_FAIL (CRC32_R64_BYTE_MEM, "rax=0x%lx expected 0x1E923211 (byte from memory)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_R64_BYTE_MEM);

  //
  // CRC32 r64, r/m64 (register and memory).
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = 0x1122334455667788ULL;
  KAT_RUN (CRC32_R64_REG);
  if (gGuestCurrent->Rax != 0x50A6AEE9ULL) {
    KAT_FAIL (CRC32_R64_REG, "rax=0x%lx expected 0x50A6AEE9", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_R64_REG);

  KAT_BEGIN ();
  *(UINT64 *)mKatMem128 = 0x1122334455667788ULL;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (CRC32_R64_MEM);
  if (gGuestCurrent->Rax != 0x50A6AEE9ULL) {
    KAT_FAIL (CRC32_R64_MEM, "rax=0x%lx expected 0x50A6AEE9 (qword from memory)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_R64_MEM);

  //
  // The 8/16/32-bit memory sources.
  //
  KAT_BEGIN ();
  mKatMem128[0] = 0x41;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (CRC32_BYTE_MEM);
  if (gGuestCurrent->Rax != 0x1E923211ULL) {
    KAT_FAIL (CRC32_BYTE_MEM, "rax=0x%lx expected 0x1E923211", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_BYTE_MEM);

  KAT_BEGIN ();
  *(UINT16 *)mKatMem128 = 0x1234;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (CRC32_WORD_MEM);
  if (gGuestCurrent->Rax != 0xF13F4CEAULL) {
    KAT_FAIL (CRC32_WORD_MEM, "rax=0x%lx expected 0xF13F4CEA", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_WORD_MEM);

  KAT_BEGIN ();
  *(UINT32 *)mKatMem128 = 0x12345678UL;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (CRC32_DWORD_MEM);
  if (gGuestCurrent->Rax != 0x4DECE20CULL) {
    KAT_FAIL (CRC32_DWORD_MEM, "rax=0x%lx expected 0x4DECE20C", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (CRC32_DWORD_MEM);
}

//
// MOVBE in a 16-bit code segment.  The four encodings are the independent
// assembler's: nasm 3.02 `bits 16` emits them and ndisasm -b 16 decodes them
// as movbe ax,[bx] / movbe [bx],ax / movbe eax,[bx] / movbe [bx],eax.  The
// operand-size rule is SDM Vol. 1 3.6; the byte-swapped values are the ones
// the Haswell probe measured for the same operand bytes.
//
STATIC
VOID
KatMovbeCs16 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  Base = (UINTN)mKatMem128;

  //
  // MOVBE AX, [BX]: no 66, so the default 16-bit operand size applies, and
  // [bx] is the 16-bit addressing form with the DS base.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22;
  gGuestCurrent->Rax = 0xA5A5A5A5A5A5A5A5ULL;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)(Base - 0x20));
  gGuestCurrent->Rbx = 0x20;
  KAT_RUN (MOVBE_CS16_LOAD16);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (gGuestCurrent->Rax != 0xA5A5A5A5A5A51122ULL) {
    KAT_FAIL (MOVBE_CS16_LOAD16,
              "rax=0x%lx expected 0xA5A5A5A5A5A51122 "
              "(16-bit CS, default operand 16, [bx])", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (MOVBE_CS16_LOAD16);

  //
  // MOVBE [BX], AX: a 16-bit store writes two bytes, byte-reversed.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rax = 0x1234;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)(Base - 0x20));
  gGuestCurrent->Rbx = 0x20;
  KAT_RUN (MOVBE_CS16_STORE16);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (*(UINT16 *)mKatMem128 != 0x3412) {
    KAT_FAIL (MOVBE_CS16_STORE16, "mem=0x%x expected 0x3412 (16-bit CS, 16-bit store)",
              *(UINT16 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_CS16_STORE16);

  //
  // MOVBE EAX, [BX]: the 66 prefix raises the operand to 32 bits in a 16-bit
  // CS (the opposite of its long-mode meaning), and a 32-bit write
  // zero-extends the destination.
  //
  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22; mKatMem128[2] = 0x33; mKatMem128[3] = 0x44;
  gGuestCurrent->Rax = 0xA5A5A5A5A5A5A5A5ULL;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)(Base - 0x20));
  gGuestCurrent->Rbx = 0x20;
  KAT_RUN (MOVBE_CS16_LOAD32);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (gGuestCurrent->Rax != 0x11223344ULL) {
    KAT_FAIL (MOVBE_CS16_LOAD32,
              "rax=0x%lx expected 0x11223344 (16-bit CS, 66 -> 32-bit operand)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (MOVBE_CS16_LOAD32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rax = 0x12345678ULL;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)(Base - 0x20));
  gGuestCurrent->Rbx = 0x20;
  KAT_RUN (MOVBE_CS16_STORE32);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (*(UINT32 *)mKatMem128 != 0x78563412UL) {
    KAT_FAIL (MOVBE_CS16_STORE32,
              "mem=0x%x expected 0x78563412 (16-bit CS, 66 -> 32-bit store)",
              *(UINT32 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_CS16_STORE32);
}

//
// REX.W variants of the XSAVE-family Mod=3 encodings.  Oracle: the Haswell
// fault probe (scripts/kat_fault_probe.c):
//   48 0F AE E0  -> #UD   (unassigned)
//   48 0F AE E8  -> none  (LFENCE; REX.W is ignored)
//   48 0F AE F0  -> none  (MFENCE; REX.W is ignored)
// The emulator must decline all three (EFI_UNSUPPORTED -> #UD), never claim
// the fence encodings, and never retire them.
//
STATIC
VOID
KatXsaveRegOperandsRexW (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_REG_OPERAND_REXW_UD,
                                  sizeof (mKatInsn_XSAVE_REG_OPERAND_REXW_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XSAVE_REG_OPERAND_REXW_UD,
              "status=%r expected EFI_UNSUPPORTED (#UD); Haswell raises #UD "
              "(0xC000001D) for 48 0F AE E0", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_REG_OPERAND_REXW_UD,
              "RIP advanced to 0x%lx but #UD must not retire", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVE_REG_OPERAND_REXW_UD);

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_REG_OPERAND_REXW_UD,
                                  sizeof (mKatInsn_XRSTOR_REG_OPERAND_REXW_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XRSTOR_REG_OPERAND_REXW_NOT_LFENCE,
              "status=%r expected EFI_UNSUPPORTED; 48 0F AE E8 is LFENCE on "
              "Haswell, not XRSTOR", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XRSTOR_REG_OPERAND_REXW_NOT_LFENCE,
              "RIP advanced to 0x%lx but a non-XRSTOR encoding must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XRSTOR_REG_OPERAND_REXW_NOT_LFENCE);

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_REG_OPERAND_REXW_UD,
                                  sizeof (mKatInsn_XSAVEOPT_REG_OPERAND_REXW_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XSAVEOPT_REG_OPERAND_REXW_NOT_MFENCE,
              "status=%r expected EFI_UNSUPPORTED; 48 0F AE F0 is MFENCE on "
              "Haswell, not XSAVEOPT", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVEOPT_REG_OPERAND_REXW_NOT_MFENCE,
              "RIP advanced to 0x%lx but a non-XSAVEOPT encoding must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVEOPT_REG_OPERAND_REXW_NOT_MFENCE);
}

//
// 67 address-size forms.  In 64-bit mode 67 selects a 32-bit effective
// address; [eax] is the operand, zero-extended.  Oracle: nasm/ndisasm for the
// encodings and scripts/kat_residual_probe.c (Haswell) for the values.
//
STATIC
VOID
KatAddr32Forms (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      Base;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  UINT8       Src[16]   = { 0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
                            0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00 };
  UINT8       A[16]     = { 0,0,0,0,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F };
  UINT8       B[16]     = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0,0,0,0,0,0,0,0 };
  UINT8       Hello[16] = { 'h','e','l','l','o',0 };
  UINT8       World[16] = { 'w','o','r','l','d',0 };
  UINT8       Ones[16];
  UINT8       Got[16];

  Base = (UINT64)(UINTN)mKatMem128;
  //
  // [eax] can only reach the low 4 GiB.  The firmware image on the target rig
  // is loaded below 4 GiB; if it ever is not, report a precondition instead of
  // silently testing a different address.
  //
  if (Base > 0xFFFFFFFFULL) {
    KAT_FAIL (MOVBE_LOAD16_ADDR32,
              "precondition: the m128 scratch is at 0x%lx, above the 4 GiB a "
              "32-bit address can reach", Base);
    return;
  }

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22;
  gGuestCurrent->Rcx = 0xA5A5A5A5A5A5A5A5ULL;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (MOVBE_LOAD16_ADDR32);
  if (gGuestCurrent->Rcx != 0xA5A5A5A5A5A51122ULL) {
    KAT_FAIL (MOVBE_LOAD16_ADDR32, "rcx=0x%lx expected 0xA5A5A5A5A5A51122 "
              "(67, movbe cx,[eax])", gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (MOVBE_LOAD16_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x11; mKatMem128[1] = 0x22; mKatMem128[2] = 0x33; mKatMem128[3] = 0x44;
  mKatMem128[4] = 0x55; mKatMem128[5] = 0x66; mKatMem128[6] = 0x77; mKatMem128[7] = 0x88;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (MOVBE_LOAD64_ADDR32);
  if (gGuestCurrent->Rcx != 0x1122334455667788ULL) {
    KAT_FAIL (MOVBE_LOAD64_ADDR32, "rcx=0x%lx expected 0x1122334455667788 "
              "(67, movbe rcx,[eax])", gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (MOVBE_LOAD64_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rcx = 0x1234;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (MOVBE_STORE16_ADDR32);
  if (*(UINT16 *)mKatMem128 != 0x3412) {
    KAT_FAIL (MOVBE_STORE16_ADDR32, "mem=0x%x expected 0x3412 (67, movbe [eax],cx)",
              *(UINT16 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_STORE16_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  gGuestCurrent->Rcx = 0x1122334455667788ULL;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (MOVBE_STORE64_ADDR32);
  if (*(UINT64 *)mKatMem128 != 0x8877665544332211ULL) {
    KAT_FAIL (MOVBE_STORE64_ADDR32, "mem=0x%lx expected 0x8877665544332211 "
              "(67, movbe [eax],rcx)", *(UINT64 *)mKatMem128);
    return;
  }
  KAT_PASS (MOVBE_STORE64_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  mKatMem128[0] = 0x41;
  gGuestCurrent->Rcx = 0xFFFFFFFFULL;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (CRC32_R64_BYTE_ADDR32);
  if (gGuestCurrent->Rcx != 0x1E923211ULL) {
    KAT_FAIL (CRC32_R64_BYTE_ADDR32, "rcx=0x%lx expected 0x1E923211 "
              "(67, crc32 rcx,byte [eax])", gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (CRC32_R64_BYTE_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  *(UINT64 *)mKatMem128 = 0x1122334455667788ULL;
  gGuestCurrent->Rcx = 0xFFFFFFFFULL;
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (CRC32_R64_MEM_ADDR32);
  if (gGuestCurrent->Rcx != 0x50A6AEE9ULL) {
    KAT_FAIL (CRC32_R64_MEM_ADDR32, "rcx=0x%lx expected 0x50A6AEE9 "
              "(67, crc32 rcx,qword [eax])", gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (CRC32_R64_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  CopyMem (mKatMem128, Rk, sizeof (Rk));
  X86SetXmm (0, State);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (AESENC_MEM_ADDR32);
  if (!KatCompareXmm (0, mKatExpected_AESENC)) {
    KAT_FAIL (AESENC_MEM_ADDR32, "%a", "xmm0 mismatch (67, aesenc xmm0,[eax])");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESENC_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  SetMem (Ones, sizeof (Ones), 0xFF);
  CopyMem (mKatMem128, Ones, 16);
  X86SetXmm (0, Ones);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (PCLMULQDQ_MEM_ADDR32);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_carry)) {
    KAT_FAIL (PCLMULQDQ_MEM_ADDR32, "%a", "xmm0 mismatch (67, pclmulqdq [eax])");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  CopyMem (mKatMem128, B, 16);
  X86SetXmm (0, A);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (PCMPGTQ_MEM_ADDR32);
  if (!KatCompareXmm (0, mKatExpected_PCMPGTQ)) {
    KAT_FAIL (PCMPGTQ_MEM_ADDR32, "%a", "xmm0 mismatch (67, pcmpgtq [eax])");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPGTQ_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  *(UINT64 *)mKatMem128 = 0x1122334455667788ULL;
  SetMem (Got, sizeof (Got), 0);
  X86SetXmm (0, Got);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (PINSRQ_MEM_ADDR32);
  X86GetXmm (0, Got);
  if (Got[8] != 0x88 || Got[9] != 0x77 || Got[10] != 0x66 || Got[11] != 0x55 ||
      Got[12] != 0x44 || Got[13] != 0x33 || Got[14] != 0x22 || Got[15] != 0x11) {
    KAT_FAIL (PINSRQ_MEM_ADDR32, "%a", "xmm0 lane1 mismatch (67, pinsrq [eax],1)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PINSRQ_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  X86SetXmm (0, Src);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (PEXTRQ_MEM_ADDR32);
  if (*(UINT64 *)mKatMem128 != 0x00FFEEDDCCBBAA99ULL) {
    KAT_FAIL (PEXTRQ_MEM_ADDR32, "mem=0x%lx expected 0x00FFEEDDCCBBAA99 "
              "(67, pextrq [eax],xmm0,1)", *(UINT64 *)mKatMem128);
    return;
  }
  KAT_PASS (PEXTRQ_MEM_ADDR32);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  CopyMem (mKatMem128, World, 16);
  X86SetXmm (0, Hello);
  gGuestCurrent->Rax = (UINT64)(UINT32)Base;
  KAT_RUN (PCMPISTRI_MEM_ADDR32);
  if (gGuestCurrent->Rcx != mKatExpected_PCMPISTRI_idx) {
    KAT_FAIL (PCMPISTRI_MEM_ADDR32, "rcx=0x%lx expected %d "
              "(67, pcmpistri xmm0,[eax],0)", gGuestCurrent->Rcx,
              mKatExpected_PCMPISTRI_idx);
    return;
  }
  KAT_PASS (PCMPISTRI_MEM_ADDR32);
}

//
// RDRAND/RDSEED are register-only.  Oracle: scripts/kat_fault_probe.c on
// Haswell executes `0F C7 /3` (Mod!=3) for both and reports #UD, and SDM
// Vol. 2B says the ModR/M mod field must be 11b.  The emulator must decline
// the encoding (EFI_UNSUPPORTED -> #UD) and must not retire it.
//
STATIC
VOID
KatRdrandRdseedFaults (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_RDRAND_MEM_UD,
                                  sizeof (mKatInsn_RDRAND_MEM_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (RDRAND_MEM_UD, "status=%r expected EFI_UNSUPPORTED (#UD)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (RDRAND_MEM_UD, "RIP advanced to 0x%lx but #UD must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (RDRAND_MEM_UD);

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_RDSEED_MEM_UD,
                                  sizeof (mKatInsn_RDSEED_MEM_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (RDSEED_MEM_UD, "status=%r expected EFI_UNSUPPORTED (#UD)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (RDSEED_MEM_UD, "RIP advanced to 0x%lx but #UD must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (RDSEED_MEM_UD);
}

//
// Per-opcode high-register forms of the instructions implemented outside the
// 43-opcode generated table.  The 43 table opcodes are covered by the
// generated mSse41HighKat table (one REX.R and one REX.B row per opcode).
// Oracle: scripts/kat_residual_probe.c on Haswell; the arithmetic does not
// depend on the register number, so each expectation is the low-register
// vector's, which is itself hardware- or FIPS-pinned.
//
STATIC
VOID
KatHighRegsEmulated (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  UINT8       KeyIn[16] = { 0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0,
                            0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0 };
  UINT8       Src[16]   = { 0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
                            0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00 };
  UINT8       A[16]     = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                            0x00,0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99 };
  UINT8       B[16]     = { 0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                            0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88 };
  //
  // PCMPGTQ's operands are the ones the existing PCMPGTQ_signed vector and
  // scripts/kat_residual_probe.c use (lane0 0 > -1, lane1 INT64_MAX > 0):
  // the shared PCMPEQQ A/B above deliberately have equal lane0 operands,
  // for which the correct answer is 0x00.., not 0xFF.. (the probe says so:
  // "PCMPGTQ xmm8,xmm1 (shared A/B) 0000..0000 FFFF..FFFF").
  //
  UINT8       GtA[16]   = { 0,0,0,0,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F };
  UINT8       GtB[16]   = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0,0,0,0,0,0,0,0 };
  UINT8       AllOnes[16];
  UINT8       Poison[16];
  UINT8       Got[16];
  UINT8       M32[16];
  UINT8       MulA[16]  = { 10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0 };
  UINT8       MulB[16]  = { 1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0 };
  UINT8       Abc[16]   = { 'a','b','c',0 };
  UINT8       Axc[16]   = { 'a','x','c',0 };
  UINT8       Hello[16] = { 'h','e','l','l','o',0 };
  UINT8       World[16] = { 'w','o','r','l','d',0 };

  SetMem (AllOnes, sizeof (AllOnes), 0xFF);
  SetMem (Poison, sizeof (Poison), 0x5A);

  //
  // MOVBE REX.R (destination R8D) and REX.B (address base R11).
  //
  KAT_BEGIN ();
  SetMem (M32, sizeof (M32), 0);
  M32[0] = 0x11; M32[1] = 0x22; M32[2] = 0x33; M32[3] = 0x44;
  gGuestCurrent->R8 = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)M32;
  KAT_RUN (MOVBE_LOAD32_REX_R8);
  if (gGuestCurrent->R8 != 0x11223344ULL) {
    KAT_FAIL (HIGH_MOVBE_REXR, "r8=0x%lx expected 0x11223344 (movbe r8d,[rbx])",
              gGuestCurrent->R8);
    return;
  }
  KAT_PASS (HIGH_MOVBE_REXR);

  KAT_BEGIN ();
  SetMem (M32, sizeof (M32), 0);
  gGuestCurrent->R9 = 0x12345678ULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)M32;
  KAT_RUN (MOVBE_STORE32_REX_R9);
  if (*(UINT32 *)M32 != 0x78563412UL) {
    KAT_FAIL (HIGH_MOVBE_REXR_STORE, "mem=0x%x expected 0x78563412 "
              "(movbe [rbx],r9d, REX.R source)", *(UINT32 *)M32);
    return;
  }
  KAT_PASS (HIGH_MOVBE_REXR_STORE);

  KAT_BEGIN ();
  SetMem (M32, sizeof (M32), 0);
  M32[0] = 0x11; M32[1] = 0x22; M32[2] = 0x33; M32[3] = 0x44;
  gGuestCurrent->Rax = 0;
  gGuestCurrent->R11 = (UINT64)(UINTN)M32;
  KAT_RUN (MOVBE_LOAD32_REX_B_R11);
  if (gGuestCurrent->Rax != 0x11223344ULL) {
    KAT_FAIL (HIGH_MOVBE_ADDRB, "rax=0x%lx expected 0x11223344 (movbe eax,[r11])",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (HIGH_MOVBE_ADDRB);

  //
  // CRC32 REX.R (destination R8D) and REX.B (address base R11).
  //
  KAT_BEGIN ();
  SetMem (M32, sizeof (M32), 0);
  *(UINT32 *)M32 = 0x11223344UL;
  gGuestCurrent->R8 = 0xFFFFFFFFULL;
  gGuestCurrent->Rbx = (UINT64)(UINTN)M32;
  KAT_RUN (CRC32_R8_MEM);
  if (gGuestCurrent->R8 != 0xA62F0B41ULL) {
    KAT_FAIL (HIGH_CRC32_REXR, "r8=0x%lx expected 0xA62F0B41 (crc32 r8d,[rbx])",
              gGuestCurrent->R8);
    return;
  }
  KAT_PASS (HIGH_CRC32_REXR);

  KAT_BEGIN ();
  SetMem (M32, sizeof (M32), 0);
  *(UINT32 *)M32 = 0x11223344UL;
  gGuestCurrent->Rax = 0xFFFFFFFFULL;
  gGuestCurrent->R11 = (UINT64)(UINTN)M32;
  KAT_RUN (CRC32_MEM_R11);
  if (gGuestCurrent->Rax != 0xA62F0B41ULL) {
    KAT_FAIL (HIGH_CRC32_REXB, "rax=0x%lx expected 0xA62F0B41 (crc32 eax,[r11])",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (HIGH_CRC32_REXB);

  //
  // RDRAND/RDSEED REX.B destination R8D: CF=1, status flags clear.
  //
  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  gGuestCurrent->R8 = 0;
  KAT_RUN (RDRAND_R8D);
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (HIGH_RDRAND_REXB, "%a", "CF not set");
    return;
  }
  if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
    KAT_FAIL (HIGH_RDRAND_REXB, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
              gGuestCurrent->OrigRflags);
    return;
  }
  KAT_PASS (HIGH_RDRAND_REXB);

  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  gGuestCurrent->R8 = 0;
  KAT_RUN (RDSEED_R8D);
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (HIGH_RDSEED_REXB, "%a", "CF not set");
    return;
  }
  if ((gGuestCurrent->OrigRflags & (BIT2 | BIT4 | BIT6 | BIT7 | BIT11)) != 0) {
    KAT_FAIL (HIGH_RDSEED_REXB, "rflags=0x%lx expected OF/SF/ZF/AF/PF clear",
              gGuestCurrent->OrigRflags);
    return;
  }
  KAT_PASS (HIGH_RDSEED_REXB);

  //
  // AES-NI: REX.R (destination XMM8) and REX.B (source XMM9).
  //
  KAT_BEGIN ();
  X86SetXmm (8, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESENC_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESENC)) {
    KAT_FAIL (HIGH_AESENC_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESENC_REXR);

  KAT_BEGIN ();
  X86SetXmm (1, State);
  X86SetXmm (9, Rk);
  KAT_RUN (AESENC_REXB_XMM9);
  if (!KatCompareXmm (1, mKatExpected_AESENC)) {
    KAT_FAIL (HIGH_AESENC_REXB, "%a", "xmm1 mismatch");
    KatDumpXmm (1);
    return;
  }
  KAT_PASS (HIGH_AESENC_REXB);

  KAT_BEGIN ();
  X86SetXmm (8, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESENCLAST_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESENCLAST)) {
    KAT_FAIL (HIGH_AESENCLAST_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESENCLAST_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESDEC_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESDEC)) {
    KAT_FAIL (HIGH_AESDEC_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESDEC_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, State);
  X86SetXmm (1, Rk);
  KAT_RUN (AESDECLAST_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESDECLAST)) {
    KAT_FAIL (HIGH_AESDECLAST_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESDECLAST_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, Poison);
  X86SetXmm (1, State);
  KAT_RUN (AESIMC_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESIMC)) {
    KAT_FAIL (HIGH_AESIMC_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESIMC_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, Poison);
  X86SetXmm (1, KeyIn);
  KAT_RUN (AESKEYGEN_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_AESKEYGENASSIST01)) {
    KAT_FAIL (HIGH_AESKEYGENASSIST_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_AESKEYGENASSIST_REXR);

  //
  // PCLMULQDQ REX.R: all-ones x all-ones -> 0x55 in every byte.
  //
  KAT_BEGIN ();
  X86SetXmm (8, AllOnes);
  X86SetXmm (1, AllOnes);
  KAT_RUN (PCLMULQDQ_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_PCLMUL_carry)) {
    KAT_FAIL (HIGH_PCLMULQDQ_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PCLMULQDQ_REXR);

  //
  // SSE4.x opcodes outside the generated table: REX.R / REX.B.
  //
  KAT_BEGIN ();
  X86SetXmm (1, A);
  X86SetXmm (9, B);
  KAT_RUN (PCMPEQQ_REXB_XMM9);
  if (!KatCompareXmm (1, mKatExpected_PCMPEQQ)) {
    KAT_FAIL (HIGH_PCMPEQQ_REXB, "%a", "xmm1 mismatch");
    KatDumpXmm (1);
    return;
  }
  KAT_PASS (HIGH_PCMPEQQ_REXB);

  KAT_BEGIN ();
  X86SetXmm (8, GtA);
  X86SetXmm (1, GtB);
  KAT_RUN (PCMPGTQ_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_PCMPGTQ)) {
    KAT_FAIL (HIGH_PCMPGTQ_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PCMPGTQ_REXR);

  KAT_BEGIN ();
  gGuestCurrent->OrigRflags = 0;
  X86SetXmm (8, AllOnes);
  SetMem (B, 16, 0);
  B[0] = 0xFF;
  X86SetXmm (1, B);
  KAT_RUN (PTEST_REXR_XMM8);
  if ((gGuestCurrent->OrigRflags & BIT6) != 0) {
    KAT_FAIL (HIGH_PTEST_REXR, "ZF set; A AND B is nonzero");
    return;
  }
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (HIGH_PTEST_REXR, "CF clear; ~A AND B is zero");
    return;
  }
  KAT_PASS (HIGH_PTEST_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, MulA);
  X86SetXmm (1, MulB);
  KAT_RUN (PMULLD_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_PMULLD)) {
    KAT_FAIL (HIGH_PMULLD_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PMULLD_REXR);

  KAT_BEGIN ();
  SetMem (M32, 16, 0xAA);
  X86SetXmm (8, M32);
  SetMem (M32, 16, 0xBB);
  X86SetXmm (1, M32);
  KAT_RUN (PBLENDW_REXR_XMM8);
  if (!KatCompareXmm (8, mKatExpected_PBLENDW55)) {
    KAT_FAIL (HIGH_PBLENDW_REXR, "%a", "xmm8 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PBLENDW_REXR);

  KAT_BEGIN ();
  SetMem (Got, 16, 0);
  X86SetXmm (8, Got);
  gGuestCurrent->Rax = 0xDEADBEEFULL;
  KAT_RUN (PINSRD_REXR_XMM8);
  X86GetXmm (8, Got);
  if (Got[4] != 0xEF || Got[5] != 0xBE || Got[6] != 0xAD || Got[7] != 0xDE) {
    KAT_FAIL (HIGH_PINSRD_REXR, "%a", "xmm8 lane1 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PINSRD_REXR);

  KAT_BEGIN ();
  SetMem (Got, 16, 0);
  X86SetXmm (8, Got);
  gGuestCurrent->Rax = 0x1122334455667788ULL;
  KAT_RUN (PINSRQ_REXR_XMM8);
  X86GetXmm (8, Got);
  if (Got[8] != 0x88 || Got[9] != 0x77 || Got[10] != 0x66 || Got[11] != 0x55 ||
      Got[12] != 0x44 || Got[13] != 0x33 || Got[14] != 0x22 || Got[15] != 0x11) {
    KAT_FAIL (HIGH_PINSRQ_REXR, "%a", "xmm8 lane1 mismatch");
    KatDumpXmm (8);
    return;
  }
  KAT_PASS (HIGH_PINSRQ_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, Src);
  KAT_RUN (PEXTRD_REXR_XMM8);
  if (gGuestCurrent->Rax != 0xCCBBAA99ULL) {
    KAT_FAIL (HIGH_PEXTRD_REXR, "rax=0x%lx expected 0xCCBBAA99", gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (HIGH_PEXTRD_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, Src);
  KAT_RUN (PEXTRQ_REXR_XMM8);
  if (gGuestCurrent->Rax != 0x00FFEEDDCCBBAA99ULL) {
    KAT_FAIL (HIGH_PEXTRQ_REXR, "rax=0x%lx expected 0x00FFEEDDCCBBAA99",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (HIGH_PEXTRQ_REXR);

  KAT_BEGIN ();
  X86SetXmm (8, Hello);
  X86SetXmm (1, World);
  KAT_RUN (PCMPISTRI_REXR_XMM8);
  if (gGuestCurrent->Rcx != mKatExpected_PCMPISTRI_idx) {
    KAT_FAIL (HIGH_PCMPISTRI_REXR, "rcx=0x%lx expected %d", gGuestCurrent->Rcx,
              mKatExpected_PCMPISTRI_idx);
    return;
  }
  KAT_PASS (HIGH_PCMPISTRI_REXR);

  //
  // PCMPISTRM/PCMPESTRM write the mask to XMM0 - the destination is implicit,
  // not the ModR/M.reg operand.  REX.R/REX.B extend the two SOURCE operands
  // here, so the check reads XMM0.  (A run with the check on xmm8 failed:
  // xmm8 still held A; the emulator was right.)
  //
  KAT_BEGIN ();
  X86SetXmm (8, Abc);
  X86SetXmm (1, Axc);
  KAT_RUN (PCMPISTRM_REXR_XMM8);
  if (!KatCompareXmm (0, mKatExpected_PCMPISTRM_xmm)) {
    KAT_FAIL (HIGH_PCMPISTRM_REXR, "%a", "xmm0 mismatch (implicit destination)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (HIGH_PCMPISTRM_REXR);

  KAT_BEGIN ();
  X86SetXmm (9, Hello);
  X86SetXmm (2, World);
  gGuestCurrent->Rax = 5;
  gGuestCurrent->Rdx = 5;
  KAT_RUN (PCMPESTRI_REXR_XMM9);
  if (gGuestCurrent->Rcx != mKatExpected_PCMPISTRI_idx) {
    KAT_FAIL (HIGH_PCMPESTRI_REXR, "rcx=0x%lx expected %d", gGuestCurrent->Rcx,
              mKatExpected_PCMPISTRI_idx);
    return;
  }
  KAT_PASS (HIGH_PCMPESTRI_REXR);

  KAT_BEGIN ();
  X86SetXmm (9, Hello);
  X86SetXmm (2, World);
  gGuestCurrent->Rax = 5;
  gGuestCurrent->Rdx = 5;
  KAT_RUN (PCMPESTRM_REXR_XMM9);
  if (!KatCompareXmm (0, mKatExpected_PCMPESTRM_mem)) {
    KAT_FAIL (HIGH_PCMPESTRM_REXR, "%a", "xmm0 mismatch (implicit destination)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (HIGH_PCMPESTRM_REXR);
}

//
// AES-NI m128 forms.  The round key lives in memory; the expected values are
// the same FIPS-197/Python constants the register-form KATs use, re-confirmed
// by the Haswell probe through the memory encoding.
//
STATIC
VOID
KatAesMemOps (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  UINT8       In[16]    = { 0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0,
                            0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0 };
  UINT8       Poison[16];

  SetMem (Poison, sizeof (Poison), 0xFF);
  CopyMem (mKatMem128, Rk, sizeof (Rk));

  KAT_BEGIN ();
  X86SetXmm (0, State);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESENC_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESENC)) {
    KAT_FAIL (AESENC_MEM, "%a", "xmm0 mismatch (m128 round key)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESENC_MEM);

  KAT_BEGIN ();
  X86SetXmm (0, State);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESENCLAST_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESENCLAST)) {
    KAT_FAIL (AESENCLAST_MEM, "%a", "xmm0 mismatch (m128 round key)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESENCLAST_MEM);

  KAT_BEGIN ();
  X86SetXmm (0, State);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESDEC_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESDEC)) {
    KAT_FAIL (AESDEC_MEM, "%a", "xmm0 mismatch (m128 round key)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESDEC_MEM);

  KAT_BEGIN ();
  X86SetXmm (0, State);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESDECLAST_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESDECLAST)) {
    KAT_FAIL (AESDECLAST_MEM, "%a", "xmm0 mismatch (m128 round key)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESDECLAST_MEM);

  //
  // AESIMC reads its SOURCE (memory here), not the old destination: poison
  // xmm0 and require InvMixColumns(State) in the result.
  //
  KAT_BEGIN ();
  CopyMem (mKatMem128, State, sizeof (State));
  X86SetXmm (0, Poison);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESIMC_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESIMC)) {
    KAT_FAIL (AESIMC_MEM, "%a", "xmm0 mismatch (AESIMC must read its m128 source)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESIMC_MEM);

  //
  // AESKEYGENASSIST also reads its SOURCE: poison xmm0, put the FIPS-197
  // expansion input in memory.
  //
  KAT_BEGIN ();
  CopyMem (mKatMem128, In, sizeof (In));
  X86SetXmm (0, Poison);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (AESKEYGENASSIST_MEM);
  if (!KatCompareXmm (0, mKatExpected_AESKEYGENASSIST01)) {
    KAT_FAIL (AESKEYGENASSIST_MEM, "%a", "xmm0 mismatch (source is the m128 operand)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (AESKEYGENASSIST_MEM);
}

STATIC
VOID
KatPclmulqdqMem (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16];

  SetMem (A, sizeof (A), 0xFF);
  SetMem (mKatMem128, sizeof (mKatMem128), 0xFF);
  KAT_BEGIN ();
  X86SetXmm (0, A);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PCLMULQDQ_MEM);
  if (!KatCompareXmm (0, mKatExpected_PCLMUL_carry)) {
    KAT_FAIL (PCLMULQDQ_MEM, "%a", "xmm0 mismatch (m128 operand, all-ones carryless product)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCLMULQDQ_MEM);
}

//
// Type-4 alignment: AESENC and PCLMULQDQ with an m128 operand at [RBX+1] must
// report #GP(0) (EFI_DEVICE_ERROR) and must not retire.  Oracle: SDM Vol. 2A
// Table 2-21 (Type 4) and the existing SSE4.1 alignment KATs.
//
STATIC
VOID
KatCryptoMemAlign (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  gGuestCurrent->Rbx = (UINT64)(UINTN)(mKatMem128 + 1);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_AESENC_M128_ALIGN,
                                  sizeof (mKatInsn_AESENC_M128_ALIGN));
  EmulatorClearTestControlState ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (AESENC_M128_ALIGN, "status=%r expected EFI_DEVICE_ERROR (#GP, unaligned m128)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (AESENC_M128_ALIGN, "RIP advanced to 0x%lx but #GP must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (AESENC_M128_ALIGN);

  KAT_BEGIN ();
  gGuestCurrent->Rbx = (UINT64)(UINTN)(mKatMem128 + 1);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_PCLMULQDQ_M128_ALIGN,
                                  sizeof (mKatInsn_PCLMULQDQ_M128_ALIGN));
  EmulatorClearTestControlState ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (PCLMULQDQ_M128_ALIGN, "status=%r expected EFI_DEVICE_ERROR (#GP, unaligned m128)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (PCLMULQDQ_M128_ALIGN, "RIP advanced to 0x%lx but #GP must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (PCLMULQDQ_M128_ALIGN);
}

//
// The SSE4.x opcodes implemented outside the 43-opcode table, with a memory
// operand.  The arithmetic is identical to the register-form vectors, whose
// expected values come from the independent Python model; the Haswell probe
// confirms each memory-encoded result.
//
STATIC
VOID
KatSse42MemOperands (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16];
  UINT8       B[16];

  //
  // PCMPGTQ: A = {0, INT64_MAX}, B = {-1, 0} -> both lanes true.
  //
  {
    UINT8  PqA[16] = { 0,0,0,0,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F };
    UINT8  PqB[16] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0,0,0,0,0,0,0,0 };
    KAT_BEGIN ();
    X86SetXmm (0, PqA);
    CopyMem (mKatMem128, PqB, sizeof (PqB));
    gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
    KAT_RUN (PCMPGTQ_MEM);
    if (!KatCompareXmm (0, mKatExpected_PCMPGTQ)) {
      KAT_FAIL (PCMPGTQ_MEM, "%a", "xmm0 mismatch (m128 operand)");
      KatDumpXmm (0);
      return;
    }
    KAT_PASS (PCMPGTQ_MEM);
  }

  //
  // PTEST: A all ones, B (memory) = { FF, 0... }: ZF=0, CF=1.
  //
  SetMem (A, sizeof (A), 0xFF);
  SetMem (B, sizeof (B), 0);
  B[0] = 0xFF;
  KAT_BEGIN ();
  X86SetXmm (0, A);
  CopyMem (mKatMem128, B, sizeof (B));
  gGuestCurrent->OrigRflags = 0;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PTEST_MEM);
  if ((gGuestCurrent->OrigRflags & BIT6) != 0) {
    KAT_FAIL (PTEST_MEM, "%a", "ZF=1 but A AND [mem] is nonzero");
    return;
  }
  if ((gGuestCurrent->OrigRflags & BIT0) == 0) {
    KAT_FAIL (PTEST_MEM, "%a", "CF=0 but (NOT A) AND [mem] is all zero");
    return;
  }
  KAT_PASS (PTEST_MEM);

  //
  // PMULLD: {1,2,3,4} * memory {10,20,30,40}.
  //
  {
    UINT8  Ma[16] = { 1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0 };
    UINT8  Mb[16] = { 10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0 };
    KAT_BEGIN ();
    X86SetXmm (0, Ma);
    CopyMem (mKatMem128, Mb, sizeof (Mb));
    gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
    KAT_RUN (PMULLD_MEM);
    if (!KatCompareXmm (0, mKatExpected_PMULLD)) {
      KAT_FAIL (PMULLD_MEM, "%a", "xmm0 mismatch (m128 operand)");
      KatDumpXmm (0);
      return;
    }
    KAT_PASS (PMULLD_MEM);
  }

  //
  // PBLENDW imm8=0x55, A=0xAA, memory=0xBB.
  //
  SetMem (A, sizeof (A), 0xAA);
  SetMem (B, sizeof (B), 0xBB);
  KAT_BEGIN ();
  X86SetXmm (0, A);
  CopyMem (mKatMem128, B, sizeof (B));
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PBLENDW_MEM);
  if (!KatCompareXmm (0, mKatExpected_PBLENDW55)) {
    KAT_FAIL (PBLENDW_MEM, "%a", "xmm0 mismatch (m128 operand, imm8=0x55)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PBLENDW_MEM);
}

//
// PINSRD/PINSRQ/PEXTRD/PEXTRQ with a memory operand - the forms the original
// KATs never encoded (they used Mod=11 only).
//
STATIC
VOID
KatPinsrPextrMem (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Src[16] = {
    0x11,0x22,0x33,0x44, 0x55,0x66,0x77,0x88,
    0x99,0xAA,0xBB,0xCC, 0xDD,0xEE,0xFF,0x00
  };

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  *(UINT32 *)mKatMem128 = 0xDEADBEEFUL;
  X86SetXmm (0, Src);   // must be overwritten in lane 1, other lanes kept
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PINSRD_MEM);
  {
    UINT8  Expect[16];
    CopyMem (Expect, Src, 16);
    Expect[4] = 0xEF; Expect[5] = 0xBE; Expect[6] = 0xAD; Expect[7] = 0xDE;
    if (!KatCompareXmm (0, Expect)) {
      KAT_FAIL (PINSRD_MEM, "%a", "xmm0 mismatch (m32 source, imm8=1)");
      KatDumpXmm (0);
      return;
    }
  }
  KAT_PASS (PINSRD_MEM);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  *(UINT64 *)mKatMem128 = 0x1122334455667788ULL;
  X86SetXmm (0, Src);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PINSRQ_MEM);
  {
    UINT8  Expect[16];
    CopyMem (Expect, Src, 16);
    Expect[8] = 0x88; Expect[9] = 0x77; Expect[10] = 0x66; Expect[11] = 0x55;
    Expect[12] = 0x44; Expect[13] = 0x33; Expect[14] = 0x22; Expect[15] = 0x11;
    if (!KatCompareXmm (0, Expect)) {
      KAT_FAIL (PINSRQ_MEM, "%a", "xmm0 mismatch (m64 source, imm8=1)");
      KatDumpXmm (0);
      return;
    }
  }
  KAT_PASS (PINSRQ_MEM);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  X86SetXmm (0, Src);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PEXTRD_MEM);
  if (*(UINT32 *)mKatMem128 != 0xCCBBAA99UL) {
    KAT_FAIL (PEXTRD_MEM, "mem=0x%x expected 0xCCBBAA99 (m32 destination, lane 2)",
              *(UINT32 *)mKatMem128);
    return;
  }
  KAT_PASS (PEXTRD_MEM);

  KAT_BEGIN ();
  SetMem (mKatMem128, 16, 0);
  X86SetXmm (0, Src);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PEXTRQ_MEM);
  if (*(UINT64 *)mKatMem128 != 0x00FFEEDDCCBBAA99ULL) {
    KAT_FAIL (PEXTRQ_MEM, "mem=0x%lx expected 0x00FFEEDDCCBBAA99 (m64 destination, lane 1)",
              *(UINT64 *)mKatMem128);
    return;
  }
  KAT_PASS (PEXTRQ_MEM);
}

//
// PCMPxSTRx with the B operand in memory.  The expected results are the SDM
// aggregation for these operands (and the Haswell probe's output): PCMPISTRM
// and PCMPESTRM write the raw IntRes2 mask into XMM0, PCMPESTRI the index into
// ECX.  The register forms are covered by the 1,049-row oracle table.
//
STATIC
VOID
KatPcmpxstrMem (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Abc[16]   = { 'a','b','c',0 };
  UINT8       Axc[16]   = { 'a','x','c',0 };
  UINT8       Hello[16] = { 'h','e','l','l','o',0 };
  UINT8       World[16] = { 'w','o','r','l','d',0 };

  KAT_BEGIN ();
  X86SetXmm (0, Abc);
  CopyMem (mKatMem128, Axc, sizeof (Axc));
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PCMPISTRM_MEM);
  if (!KatCompareXmm (0, mKatExpected_PCMPISTRM_xmm)) {
    KAT_FAIL (PCMPISTRM_MEM, "%a", "xmm0 mismatch (B operand in memory, imm8=0x20)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPISTRM_MEM);

  KAT_BEGIN ();
  X86SetXmm (0, Hello);
  CopyMem (mKatMem128, World, sizeof (World));
  gGuestCurrent->Rax = 5;
  gGuestCurrent->Rdx = 5;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PCMPESTRI_MEM);
  if (gGuestCurrent->Rcx != 1) {
    KAT_FAIL (PCMPESTRI_MEM, "rcx=0x%lx expected 1 (B operand in memory)",
              gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (PCMPESTRI_MEM);

  KAT_BEGIN ();
  X86SetXmm (0, Hello);
  CopyMem (mKatMem128, World, sizeof (World));
  gGuestCurrent->Rax = 5;
  gGuestCurrent->Rdx = 5;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatMem128;
  KAT_RUN (PCMPESTRM_MEM);
  if (!KatCompareXmm (0, mKatExpected_PCMPESTRM_mem)) {
    KAT_FAIL (PCMPESTRM_MEM, "%a", "xmm0 mismatch (B operand in memory, explicit lengths)");
    KatDumpXmm (0);
    return;
  }
  KAT_PASS (PCMPESTRM_MEM);
}

STATIC
VOID
KatXsaveSetXcr0_3 (
  VOID
  )
{
  EFI_STATUS  Status;
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  (VOID)Status;
}

//
// XSAVEOPT (0F AE /6) and XSAVEOPT64 (REX.W /6).  CPUID.0DH.1:EAX[0] is
// advertised (Cpuid.c), so both forms must work.  SDM Vol. 1 13.7: XSAVEOPT
// may skip unchanged state, but XSTATE_BV and the state an area claims must be
// coherent; this implementation always writes (documented in Xsave.c), which
// XSAVEOPT permits, so the test requires the written area to restore.
//
// The live FPU is primed through FXRSTOR64 (the same mechanism as
// XSAVE_LEGACY_FDP) because XSAVE saves the live x87/XMM file, not the
// synthetic gGuestCurrent->Xmm copy.  The caller runs this at TPL_HIGH.
//
STATIC
VOID
KatXsaveopt (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Pattern0[16] = {
    0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
    0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF
  };
  UINT8       Pattern1[16] = {
    0xFF,0xEE,0xDD,0xCC,0xBB,0xAA,0x99,0x88,
    0x77,0x66,0x55,0x44,0x33,0x22,0x11,0x00
  };
  UINT8       Got[16];
  UINT64      Bv;

  KAT_BEGIN ();
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  KatXsaveSetXcr0_3 ();

  //
  // (1) XSAVEOPT, REX.W=0.  The XMM bank is saved from gGuestCurrent->Xmm[]
  // (XsaveBuildLegacy overlays it on the FXSAVE image), so prime the software
  // XMM state - the same contract a guest sees.
  //
  X86SetXmm (0, Pattern0);
  X86SetXmm (1, Pattern1);
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  gGuestCurrent->Rax = 0x3;                       // RFBM = x87 | SSE
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_RBX,
                                  sizeof (mKatInsn_XSAVEOPT_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT, "XSAVEOPT status=%r", Status);
    return;
  }
  Bv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (Bv != 0x3) {
    KAT_FAIL (XSAVEOPT, "XSTATE_BV=0x%lx expected 0x3", Bv);
    return;
  }
  if ((CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF, Pattern0, 16) != 0) ||
      (CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF + 16, Pattern1, 16) != 0)) {
    KAT_FAIL (XSAVEOPT,
              "saved xmm0=%02x%02x%02x%02x... xmm1=%02x%02x%02x%02x... "
              "expected %02x%02x%02x%02x / %02x%02x%02x%02x",
              mKatXsaveArea[KAT_XSAVE_XMM_OFF + 0], mKatXsaveArea[KAT_XSAVE_XMM_OFF + 1],
              mKatXsaveArea[KAT_XSAVE_XMM_OFF + 2], mKatXsaveArea[KAT_XSAVE_XMM_OFF + 3],
              mKatXsaveArea[KAT_XSAVE_XMM_OFF + 16], mKatXsaveArea[KAT_XSAVE_XMM_OFF + 17],
              mKatXsaveArea[KAT_XSAVE_XMM_OFF + 18], mKatXsaveArea[KAT_XSAVE_XMM_OFF + 19],
              Pattern0[0], Pattern0[1], Pattern0[2], Pattern0[3],
              Pattern1[0], Pattern1[1], Pattern1[2], Pattern1[3]);
    return;
  }
  //
  // Restore from the area into a cleared software XMM state and require the
  // saved image back.  A no-op or partial XRSTOR leaves the cleared state.
  //
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  //
  // XRSTOR's EDX:EAX is the restore mask; select x87+SSE, or the instruction
  // restores nothing and the cleared XMM state would look like a defect.
  //
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR64_RBX,
                                  sizeof (mKatInsn_XRSTOR64_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT, "XRSTOR64 of the XSAVEOPT area status=%r", Status);
    return;
  }
  X86GetXmm (0, Got);
  if (CompareMem (Got, Pattern0, 16) != 0) {
    KAT_FAIL (XSAVEOPT, "%a", "XRSTOR64 did not restore the XMM state XSAVEOPT saved");
    return;
  }
  KAT_PASS (XSAVEOPT);

  //
  // (2) XSAVEOPT64, REX.W=1: same contract.
  //
  KAT_BEGIN ();
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  KatXsaveSetXcr0_3 ();
  X86SetXmm (0, Pattern0);
  X86SetXmm (1, Pattern1);
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT64_RBX,
                                  sizeof (mKatInsn_XSAVEOPT64_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT64, "XSAVEOPT64 status=%r", Status);
    return;
  }
  Bv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (Bv != 0x3) {
    KAT_FAIL (XSAVEOPT64, "XSTATE_BV=0x%lx expected 0x3", Bv);
    return;
  }
  if (CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF, Pattern0, 16) != 0) {
    KAT_FAIL (XSAVEOPT64, "%a", "the saved XMM image does not match the guest XMM state");
    return;
  }
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  //
  // XRSTOR's EDX:EAX is the restore mask; select x87+SSE, or the instruction
  // restores nothing and the cleared XMM state would look like a defect.
  //
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR64_RBX,
                                  sizeof (mKatInsn_XRSTOR64_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT64, "XRSTOR64 of the XSAVEOPT64 area status=%r", Status);
    return;
  }
  X86GetXmm (0, Got);
  if (CompareMem (Got, Pattern0, 16) != 0) {
    KAT_FAIL (XSAVEOPT64, "%a", "XRSTOR64 did not restore the XMM state XSAVEOPT64 saved");
    return;
  }
  KAT_PASS (XSAVEOPT64);

  //
  // (3) skip-freedom / coherence.  XSAVEOPT is permitted to skip components
  // that are unchanged, and this implementation chooses to always write.  A
  // guest's observable contract is not "the bytes are untouched": it is that
  // every component XSTATE_BV claims is present and that an XRSTOR of the
  // area yields the guest state.  Prove that contract across a repeated save
  // into the same area: the second XSAVEOPT must leave the area describing
  // the same state, and the XRSTOR must restore it.  (A guest may not modify
  // the area between the saves; hardware's skip assumes it did not.)
  //
  KAT_BEGIN ();
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  KatXsaveSetXcr0_3 ();
  X86SetXmm (0, Pattern0);
  X86SetXmm (1, Pattern1);
  SetMem (mKatXsaveArea, KAT_XSAVE_AREA_SIZE, KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_RBX,
                                  sizeof (mKatInsn_XSAVEOPT_RBX));
  if (EFI_ERROR (Status)) {
    EmulatorClearTestControlState ();
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM, "first XSAVEOPT status=%r", Status);
    return;
  }
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_RBX,
                                  sizeof (mKatInsn_XSAVEOPT_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM, "second XSAVEOPT status=%r", Status);
    return;
  }
  Bv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (Bv != 0x3) {
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM,
              "repeated XSAVEOPT XSTATE_BV=0x%lx expected 0x3", Bv);
    return;
  }
  if ((CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF, Pattern0, 16) != 0) ||
      (CompareMem (mKatXsaveArea + KAT_XSAVE_XMM_OFF + 16, Pattern1, 16) != 0)) {
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM,
              "%a", "repeated XSAVEOPT left the area describing a different state");
    return;
  }
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR64_RBX,
                                  sizeof (mKatInsn_XRSTOR64_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM, "XRSTOR64 status=%r", Status);
    return;
  }
  X86GetXmm (0, Got);
  if (CompareMem (Got, Pattern0, 16) != 0) {
    KAT_FAIL (XSAVEOPT_SKIP_FREEDOM, "%a", "XRSTOR64 did not restore the state");
    return;
  }
  KAT_PASS (XSAVEOPT_SKIP_FREEDOM);
}

//
// The unassigned/fence encodings of the XSAVE family.  Oracle: a real Intel
// i7-4790 (Haswell, CR4.OSXSAVE=1, XCR0 with x87+SSE) executes each byte
// sequence under a Windows exception handler (scripts/kat_fault_probe.c):
//
//   0F AE E0  xsave eax      -> #UD (EXCEPTION_ILLEGAL_INSTRUCTION 0xC000001D)
//   0F AE E8  xrstor eax     -> no fault: this encoding is LFENCE
//   0F AE F0  xsaveopt eax   -> no fault: this encoding is MFENCE
//
// XSAVE's Mod=3 encoding is unassigned, so the emulator must return
// EFI_UNSUPPORTED and let the #UD dispatcher re-inject #UD - not
// EFI_DEVICE_ERROR, which injects #GP(0) and hands the guest the wrong
// exception.  The /5 and /6 Mod=3 encodings belong to LFENCE/MFENCE, never to
// XRSTOR/XSAVEOPT; those fences execute natively on every supported host, so
// the emulator must not claim their encoding if it ever sees it.
//
STATIC CONST UINT8  mKatInsn_XSAVE_REG_OPERAND_UD[]   = { 0x0F,0xAE,0xE0 };
STATIC CONST UINT8  mKatInsn_XRSTOR_REG_OPERAND_UD[]  = { 0x0F,0xAE,0xE8 };
STATIC CONST UINT8  mKatInsn_XSAVEOPT_REG_OPERAND_UD[] = { 0x0F,0xAE,0xF0 };

STATIC
VOID
KatXsaveRegOperands (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_REG_OPERAND_UD,
                                  sizeof (mKatInsn_XSAVE_REG_OPERAND_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XSAVE_REG_OPERAND_UD,
              "status=%r expected EFI_UNSUPPORTED (#UD); Haswell raises #UD "
              "(0xC000001D) for 0F AE E0", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVE_REG_OPERAND_UD, "RIP advanced to 0x%lx but #UD must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVE_REG_OPERAND_UD);

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_REG_OPERAND_UD,
                                  sizeof (mKatInsn_XRSTOR_REG_OPERAND_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XRSTOR_REG_OPERAND_NOT_LFENCE,
              "status=%r expected EFI_UNSUPPORTED; 0F AE E8 is LFENCE on "
              "Haswell, not XRSTOR", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XRSTOR_REG_OPERAND_NOT_LFENCE,
              "RIP advanced to 0x%lx but a non-XRSTOR encoding must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XRSTOR_REG_OPERAND_NOT_LFENCE);

  KAT_BEGIN ();
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_REG_OPERAND_UD,
                                  sizeof (mKatInsn_XSAVEOPT_REG_OPERAND_UD));
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (XSAVEOPT_REG_OPERAND_NOT_MFENCE,
              "status=%r expected EFI_UNSUPPORTED; 0F AE F0 is MFENCE on "
              "Haswell, not XSAVEOPT", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XSAVEOPT_REG_OPERAND_NOT_MFENCE,
              "RIP advanced to 0x%lx but a non-XSAVEOPT encoding must not retire",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XSAVEOPT_REG_OPERAND_NOT_MFENCE);
}

//
// The XSAVE-family REX.B high-register forms: the area pointer is R11, not
// RBX.  Oracle: scripts/kat_residual_probe.c (Haswell) for the encoding, and
// the architectural contract the XSAVE KATs already pin (XSTATE_BV=3 and the
// saved XMM image restore).  REX.B only changes the base register.
//
STATIC
VOID
KatHighRegsXsave (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State[16] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
  UINT8       Rk[16]    = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                            0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F };
  UINT8       Got[16];

  KAT_BEGIN ();
  KatXsaveSetXcr0_3 ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  SetMem (mKatXsaveArea, KAT_XSAVE_AREA_SIZE, KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->R11 = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_REXB_R11,
                                  sizeof (mKatInsn_XSAVE_REXB_R11));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (HIGH_XSAVE_REXB, "XSAVE [r11] status=%r", Status);
    return;
  }
  if (*(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF) != 0x3) {
    KAT_FAIL (HIGH_XSAVE_REXB, "XSTATE_BV=0x%lx expected 0x3",
              *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF));
    return;
  }
  KAT_PASS (HIGH_XSAVE_REXB);

  KAT_BEGIN ();
  KatXsaveSetXcr0_3 ();
  X86SetXmm (0, State);
  X86SetXmm (1, Rk);
  SetMem (mKatXsaveArea, KAT_XSAVE_AREA_SIZE, KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 64);
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->R11 = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVEOPT_REXB_R11,
                                  sizeof (mKatInsn_XSAVEOPT_REXB_R11));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (HIGH_XSAVEOPT_REXB, "XSAVEOPT [r11] status=%r", Status);
    return;
  }
  if (*(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF) != 0x3) {
    KAT_FAIL (HIGH_XSAVEOPT_REXB, "XSTATE_BV=0x%lx expected 0x3",
              *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF));
    return;
  }
  KAT_PASS (HIGH_XSAVEOPT_REXB);

  KAT_BEGIN ();
  KatXsaveSetXcr0_3 ();
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->R11 = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_REXB_R11,
                                  sizeof (mKatInsn_XRSTOR_REXB_R11));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (HIGH_XRSTOR_REXB, "XRSTOR [r11] status=%r", Status);
    return;
  }
  X86GetXmm (0, Got);
  if (CompareMem (Got, State, 16) != 0) {
    KAT_FAIL (HIGH_XRSTOR_REXB, "%a", "XRSTOR [r11] did not restore xmm0");
    return;
  }
  KAT_PASS (HIGH_XRSTOR_REXB);
}

//
// The structural check: every form in EmulatorKATForms.h must have PASSED in
// this run.  Runs last.  When an earlier KAT already failed, that KAT is the
// finding and this check stays quiet (it does not add a second failure for a
// vector that was skipped because the battery stopped naming it).
//
STATIC
VOID
KatFormCoverage (
  VOID
  )
{
  UINTN  i;

  if (mKatFail != 0) {
    DEBUG ((DEBUG_INFO,
            "[KAT] form coverage not evaluated: the first failure above is the finding\n"));
    return;
  }
  for (i = 0; i < EMULATOR_KAT_FORM_COUNT; i++) {
    if (!KatLabelPassed (mKatForms[i].Kat)) {
      KAT_FAIL (FORM_COVERAGE,
                "emulated form has no passing vector: %a %a (KAT %a)",
                mKatForms[i].Instruction, mKatForms[i].Form, mKatForms[i].Kat);
      return;
    }
  }
  DEBUG ((DEBUG_INFO, "[KAT] %lu emulated forms each have a passing vector\n",
          (UINT64)EMULATOR_KAT_FORM_COUNT));
  KAT_PASS (FORM_COVERAGE);
}

STATIC
VOID
KatPcmpistri (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 'h','e','l','l','o',0 };
  UINT8       B[16] = { 'w','o','r','l','d',0 };
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPISTRI_equal_any);
  if (gGuestCurrent->Rcx != mKatExpected_PCMPISTRI_idx) {
    KAT_FAIL (PCMPISTRI_equal_any, "rcx=0x%lx expected %d",
              gGuestCurrent->Rcx, mKatExpected_PCMPISTRI_idx);
    return;
  }
  KAT_PASS (PCMPISTRI_equal_any);
}

STATIC
VOID
KatPcmpistriWord (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0x41,0x00,0x42,0x00,0x00,0x00,0,0,0,0,0,0,0,0,0,0 };
  UINT8       B[16] = { 0x43,0x00,0x42,0x00,0x00,0x00,0,0,0,0,0,0,0,0,0,0 };
  UINT32      Rcx;

  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPISTRI_word_eqany);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 1) {
    KAT_FAIL (PCMPISTRI_word_eqany, "rcx=0x%x expected 1 (word equal-any)", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_eqany);
}

STATIC
VOID
KatPcmpistriMore (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       WordA[16] = { 0xF9,0xFF, 0x0A,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       WordB[16] = { 0x01,0x00, 0x14,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       ByteA[16] = { 0xFE, 0x02, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       ByteB[16] = { 0x01, 0x05, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       OrdA[16]  = { 0x41,0x00, 0x42,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       OrdB[16]  = { 0x58,0x00, 0x41,0x00, 0x42,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0 };
  UINT8       SignA[16] = { 0xF0, 0x10, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       SignB[16] = { 0xFF, 0x0F, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       FullA[16] = {
    0x41,0x00, 0x42,0x00, 0x43,0x00, 0x44,0x00,
    0x45,0x00, 0x46,0x00, 0x47,0x00, 0x48,0x00,
  };
  UINT8       FullB[16] = {
    0x41,0x00, 0x5A,0x00, 0x43,0x00, 0x44,0x00,
    0x45,0x00, 0x46,0x00, 0x47,0x00, 0x48,0x00,
  };
  UINT8       NoA[16]   = { 0x01,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       NoB[16]   = { 0x02,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT32      Rcx;

  //
  // Word, signed, ranges: A = { -7, +10 } (one range), B = { +1, +20 }.
  // +1 is inside [-7, +10], +20 is not, so ECX = 0.  With the old unsigned
  // byte view -7 would read as 0xF9 = 249 and the range would be empty.
  // imm8=0x07 is the SDM signed-word encoding; 0x05 (what this vector used to
  // carry) is *unsigned* words, which is why the pre-fix suite passed while
  // testing the opposite convention.
  //
  KAT_BEGIN ();
  X86SetXmm (0, WordA);
  X86SetXmm (1, WordB);
  KAT_RUN (PCMPISTRI_word_ranges_signed);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 0) {
    KAT_FAIL (PCMPISTRI_word_ranges_signed, "rcx=0x%x expected 0", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_ranges_signed);

  //
  // Byte, signed, ranges: A = { -2, +2 }, B = { +1, +5 }: ECX = 0.
  // imm8=0x06 is signed bytes (0x04 would be unsigned).
  //
  KAT_BEGIN ();
  X86SetXmm (0, ByteA);
  X86SetXmm (1, ByteB);
  KAT_RUN (PCMPISTRI_byte_ranges_signed);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 0) {
    KAT_FAIL (PCMPISTRI_byte_ranges_signed, "rcx=0x%x expected 0", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_byte_ranges_signed);

  //
  // Word, unsigned, equal ordered: A = L"AB", B = L"XAB" - the match starts at
  // B lane 1, so ECX = 1.
  //
  KAT_BEGIN ();
  X86SetXmm (0, OrdA);
  X86SetXmm (1, OrdB);
  KAT_RUN (PCMPISTRI_word_eqordered);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 1) {
    KAT_FAIL (PCMPISTRI_word_eqordered, "rcx=0x%x expected 1", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_eqordered);

  //
  // Byte, signed, range across the sign boundary: A = { -16, +16 } and
  // B = { -1, +15 }.  Signed, both source lanes are inside [-16,+16], so
  // IntRes1 = 0b11 -> ECX = 0 and CF = 1.  Read as unsigned the interval is
  // [240,16] (empty) and nothing matches -> ECX = 16, CF = 0.  This is the
  // vector that actively discriminates the two ordering conventions.
  //
  KAT_BEGIN ();
  X86SetXmm (0, SignA);
  X86SetXmm (1, SignB);
  KAT_RUN (PCMPISTRI_byte_ranges_signboundary);
  Rcx = X86GetGpr32 (REG_RCX);
  if ((Rcx != 0) || ((gGuestCurrent->OrigRflags & BIT0) == 0)) {
    KAT_FAIL (PCMPISTRI_byte_ranges_signboundary,
              "rcx=0x%x cf=%u expected 0/1",
              Rcx, (UINT32)((gGuestCurrent->OrigRflags & BIT0) != 0));
    return;
  }
  KAT_PASS (PCMPISTRI_byte_ranges_signboundary);

  //
  // Word, full length: both operands hold 8 non-null word lanes.  SDM sets ZF
  // when B is shorter than 8 *words* (not 16) and SF when A is, so both must be
  // clear here; B[0]='A' matches A[0], so ECX = 0.  The old code compared the
  // lane count against 16, so it set ZF on every word-form result, and its SF
  // scan looked for a zero *byte*, which every ASCII word lane has.
  //
  KAT_BEGIN ();
  X86SetXmm (0, FullA);
  X86SetXmm (1, FullB);
  KAT_RUN (PCMPISTRI_word_full_len);
  Rcx = X86GetGpr32 (REG_RCX);
  if ((Rcx != 0) ||
      ((gGuestCurrent->OrigRflags & BIT6) != 0) ||
      ((gGuestCurrent->OrigRflags & BIT7) != 0)) {
    KAT_FAIL (PCMPISTRI_word_full_len,
              "rcx=0x%x zf=%u sf=%u expected 0/0/0",
              Rcx, (UINT32)((gGuestCurrent->OrigRflags & BIT6) != 0),
              (UINT32)((gGuestCurrent->OrigRflags & BIT7) != 0));
    return;
  }
  KAT_PASS (PCMPISTRI_word_full_len);

  //
  // Word, no match: SDM sets ECX to 8 (the word lane count) when IntRes2 is
  // zero, not to 16.  A = { 1 }, B = { 2 } under word equal-any.
  //
  KAT_BEGIN ();
  X86SetXmm (0, NoA);
  X86SetXmm (1, NoB);
  KAT_RUN (PCMPISTRI_word_nomatch_idx);
  Rcx = X86GetGpr32 (REG_RCX);
  if ((Rcx != 8) || ((gGuestCurrent->OrigRflags & BIT0) != 0)) {
    KAT_FAIL (PCMPISTRI_word_nomatch_idx,
              "rcx=0x%x cf=%u expected 8/0",
              Rcx, (UINT32)((gGuestCurrent->OrigRflags & BIT0) != 0));
    return;
  }
  KAT_PASS (PCMPISTRI_word_nomatch_idx);
}

STATIC
VOID
KatPcmpistrm (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 'a','b','c',0 };
  UINT8       B[16] = { 'a','x','c',0 };
  UINT8       Got[16];
  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPISTRM_equal_any);
  X86GetXmm (0, Got);
  if (CompareMem (Got, mKatExpected_PCMPISTRM_xmm, 16) != 0) {
    KAT_FAIL (PCMPISTRM_equal_any, "xmm0=%02x%02x%02x%02x expected expanded mask",
              Got[0], Got[1], Got[2], Got[3]);
    return;
  }
  KAT_PASS (PCMPISTRM_equal_any);
}

//
// PCMPESTRI xmm1, xmm2, imm8 - the explicit-length variant of PCMPISTRI.
// Lengths come from EAX (len A) and EDX (len B).  We set:
//   EAX = 5, EDX = 5
//   XMM1 = "hello" + zeros   (A - In->Reg=1)
//   XMM2 = "world" + zeros   (B - In->Rm=2)
//   imm8 = 0x00 (byte, unsigned, equal-any, positive polarity, index)
// Equal-any sets IntRes1 bit j when B[j] (the SOURCE) appears in A.  B[1]='o'
// is the first char of B that appears in A -> bit1 set -> LSB index = 1 -> ECX = 1.
//
STATIC
VOID
KatPcmpestri (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Xmm0[16] = { 0 };
  UINT8       A[16] = { 'h','e','l','l','o',0 };
  UINT8       B[16] = { 'w','o','r','l','d',0 };
  KAT_BEGIN ();
  //
  // PCMPESTRI takes the two string lengths from the implicit operands EAX
  // (length of A) and EDX (length of B) - SDM Vol. 2B.  This KAT used to put
  // them in XMM0[7:0]/XMM0[15:8], which pinned the old (incorrect)
  // implementation: the instruction itself never reads XMM0 for the lengths.
  //
  X86SetGpr64 (REG_RAX, 5);
  X86SetGpr64 (REG_RDX, 5);
  X86SetXmm (0, Xmm0);
  X86SetXmm (1, A);
  X86SetXmm (2, B);
  KAT_RUN (PCMPESTRI_equal_any);
  // Expected ECX = 1 (B[1]='o' is the first char of B present in A="hello")
  if (gGuestCurrent->Rcx != 1U) {
    KAT_FAIL (PCMPESTRI_equal_any, "rcx=0x%lx expected 1",
              gGuestCurrent->Rcx);
    return;
  }
  KAT_PASS (PCMPESTRI_equal_any);
}

//
// PCMPxSTRx differential KATs.
//
// Every row of mPcmpxstrKat[] is one (form, imm8, operands, explicit lengths)
// vector whose expected state comes from an independent model of these
// instructions - Bochs's cpu/sse_string.cc, see scripts/pcmpxstr_diff.cc - and
// the rows are executed through the real emulator.  This is therefore a
// differential test against a second implementation, not a table of
// hand-computed answers; the host harness compares the same two models over
// 16,384 inputs, and this one covers every imm8 value on both rigs.
//
// Form: bit0 = *M (XMM0 result), bit1 = explicit-length (*E*) form.
//
// Mode16 selects the half of the table that must run with the 16-bit decoder
// (NV1: the explicit lengths come from the full EAX/EDX and the index is a
// full zero-extended RCX write even in a 16-bit code segment).
//
STATIC
BOOLEAN
KatPcmpxstrRun (
  IN UINT8    Form,          // 0xFF = every form
  IN INT8     Polarity,      // -1 = every polarity
  IN BOOLEAN  Mode16
  )
{
  EFI_STATUS  Status;
  UINTN       v;
  UINTN       Checked = 0;
  UINTN       Failed  = 0;

  EmulatorSetDecodeMode16 (Mode16);
  for (v = 0; v < PCMPXSTR_KAT_COUNT; v++) {
    CONST PCM_PXSTR_KAT_VECTOR  *K = &mPcmpxstrKat[v];
    UINT8                        Insn[6];
    UINT8                        Got[16];
    UINT32                       Flags;
    UINT32                       WantFlags;

    if (((K->Mode16 != 0) != Mode16) ||
        ((Form != 0xFF) && ((K->Form & 3) != Form)) ||
        ((Polarity >= 0) && (((K->Imm >> 4) & 3) != (UINT8)Polarity))) {
      continue;
    }
    Checked++;

    KAT_BEGIN ();
    X86SetXmm (0, (UINT8 *)K->A);
    X86SetXmm (1, (UINT8 *)K->B);
    //
    // The stored length is the 32-bit value the instruction reads; the upper
    // 32 bits of RAX/RDX must not matter (NV1), so place it in EAX exactly.
    //
    gGuestCurrent->Rax = (UINT64)(UINT32)K->LenA;
    gGuestCurrent->Rdx = (UINT64)(UINT32)K->LenB;
    gGuestCurrent->Rcx = 0xAAAAAAAAAAAAAAAAULL;

    Insn[0] = 0x66;
    Insn[1] = 0x0F;
    Insn[2] = 0x3A;
    Insn[3] = (UINT8)((K->Form & 2) ? ((K->Form & 1) ? 0x60 : 0x61)
                                    : ((K->Form & 1) ? 0x62 : 0x63));
    Insn[4] = 0xC1;                    // mod=11, reg=0 (XMM0), rm=1 (XMM1)
    Insn[5] = K->Imm;

    Status = EmulatorEmulateStream (Insn, sizeof (Insn));
    if (EFI_ERROR (Status)) {
      EmulatorSetDecodeMode16 (FALSE);
      DEBUG ((DEBUG_ERROR,
              "[KAT]   pcmp vector %lu (imm=0x%02x form=%u mode16=%u): %r\n",
              (UINT64)v, (UINT64)K->Imm, (UINT64)K->Form,
              (UINT32)(Mode16 ? 1 : 0), Status));
      return FALSE;
    }

    Flags = 0;
    if ((gGuestCurrent->OrigRflags & BIT0)  != 0) Flags |= 0x1;   // CF
    if ((gGuestCurrent->OrigRflags & BIT6)  != 0) Flags |= 0x2;   // ZF
    if ((gGuestCurrent->OrigRflags & BIT7)  != 0) Flags |= 0x4;   // SF
    if ((gGuestCurrent->OrigRflags & BIT11) != 0) Flags |= 0x8;   // OF
    WantFlags = K->Flags;

    if ((K->Form & 1) != 0) {
      X86GetXmm (0, Got);
      if (CompareMem (Got, K->Xmm0, sizeof (Got)) != 0) {
        Failed++;
        if (Failed <= 3) {
          DEBUG ((DEBUG_ERROR,
                  "[KAT]   vector %lu imm=0x%02x form=%u: xmm0=%02x%02x%02x%02x "
                  "expected %02x%02x%02x%02x\n",
                  (UINT64)v, (UINT64)K->Imm, (UINT64)K->Form,
                  (UINT64)Got[3], (UINT64)Got[2], (UINT64)Got[1], (UINT64)Got[0],
                  (UINT64)K->Xmm0[3], (UINT64)K->Xmm0[2],
                  (UINT64)K->Xmm0[1], (UINT64)K->Xmm0[0]));
        }
      }
    } else if (gGuestCurrent->Rcx != (UINT64)K->Index) {
      //
      // Full 64-bit compare: the destination is ECX in every mode, and the
      // 32-bit write zero-extends.  Comparing only the low half would let the
      // old CX-only write (which leaves the upper half of RCX stale) pass.
      //
      Failed++;
      if (Failed <= 3) {
        DEBUG ((DEBUG_ERROR,
                "[KAT]   vector %lu imm=0x%02x form=%u: rcx=0x%lx expected 0x%x\n",
                (UINT64)v, (UINT64)K->Imm, (UINT64)K->Form,
                (UINT64)gGuestCurrent->Rcx, (UINT64)K->Index));
      }
    }

    if (Flags != WantFlags) {
      Failed++;
      if (Failed <= 3) {
        DEBUG ((DEBUG_ERROR,
                "[KAT]   vector %lu imm=0x%02x form=%u: flags=0x%x expected 0x%x\n",
                (UINT64)v, (UINT64)K->Imm, (UINT64)K->Form,
                (UINT64)Flags, (UINT64)WantFlags));
      }
    }
  }
  EmulatorSetDecodeMode16 (FALSE);

  if (Failed != 0) {
    DEBUG ((DEBUG_ERROR, "[KAT]   %lu of %lu PCMPxSTRx vectors failed\n",
            (UINT64)Failed, (UINT64)Checked));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO, "[KAT]   %lu PCMPxSTRx vectors match the oracle\n",
          (UINT64)Checked));
  return TRUE;
}

#define KAT_PCMPXSTR_GROUP(name, form, pol)                     \
  do {                                                          \
    if (KatPcmpxstrRun ((form), (pol), FALSE)) {                \
      KAT_PASS (name);                                          \
    } else {                                                    \
      KAT_FAIL (name, "%a", "vector mismatch (first three above)"); \
    }                                                           \
  } while (0)

STATIC VOID KatPcmpxstrIstri (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_ISTRI, 0x00, -1); }
STATIC VOID KatPcmpxstrIstrm (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_ISTRM, 0x01, -1); }
STATIC VOID KatPcmpxstrEstri (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_ESTRI, 0x02, -1); }
STATIC VOID KatPcmpxstrEstrm (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_ESTRM, 0x03, -1); }

//
// NV1: the 16-bit-mode vectors.  Every other PCMPxSTRx group above runs in long
// mode; these rows are the ones whose explicit lengths carry a non-zero upper
// half, so they prove the lengths come from EAX/EDX and the index is written as
// a full ECX even when the code segment's default operand size is 16.
//
STATIC
VOID
KatPcmpxstrMode16 (
  VOID
  )
{
  if (!KatPcmpxstrRun (0xFF, -1, TRUE)) {
    KAT_FAIL (PCMPXSTR_MODE16, "%a", "16-bit-mode vector mismatch (first three above)");
    return;
  }
  KAT_PASS (PCMPXSTR_MODE16);
}
//
// Polarity 1 (negative) and 3 (masked negative) are applied once to the whole
// aggregate, and both used to be wrong in ways the aggregation itself could not
// show: negative flipped 16 result bits in word mode (IntRes2 is 8 bits wide
// there) and masked negative had to leave the bits past the operand untouched.
// These two groups sweep every imm8 value of those polarities across all four
// instruction forms.
//
STATIC VOID KatPcmpxstrPolarity1 (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_POLARITY1, 0xFF, 1); }
STATIC VOID KatPcmpxstrPolarity3 (VOID) { KAT_PCMPXSTR_GROUP (PCMPXSTR_POLARITY3, 0xFF, 3); }

//
// VM86 interrupt-frame round trip: push a real-mode frame with the exact helper
// the hardware-interrupt emulation uses, then pop it with the exact helper the
// IRET emulation uses, and require the originating CS:IP and FLAGS back.
//
// A 2026 audit claimed this frame was reversed (FLAGS where IRET pops IP) and
// that no test covered it.  The frame was indeed reversed in both VM86
// fallbacks; this KAT is the missing test, run at boot on every platform, so
// neither the push nor the IRET pop can regress silently again.
//
STATIC
VOID
KatVm86IntIretRoundTrip (
  VOID
  )
{
  UINT8   Frame[32];
  UINT64  SsBase;
  UINT16  Sp       = 0x10;
  UINT16  ReturnIp = 0x5678;
  UINT16  ReturnCs = 0x9ABC;
  UINT16  Flags    = 0x0202;
  UINT16  NewSp    = 0;
  UINT16  PopSp    = 0;
  UINT16  GotIp    = 0;
  UINT16  GotCs    = 0;
  UINT16  GotFlags = 0;

  KAT_BEGIN ();
  ZeroMem (Frame, sizeof (Frame));
  SsBase = (UINT64)(UINTN)Frame;

  if (!Vm86PushInterruptFrame (SsBase, Sp, ReturnIp, ReturnCs, Flags, &NewSp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP, "%a: push failed", "frame");
    return;
  }
  if (NewSp != (UINT16)(Sp - 6)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP, "sp=0x%x expected 0x%x",
              (UINT32)NewSp, (UINT32)(UINT16)(Sp - 6));
    return;
  }
  //
  // The raw memory image first: this is what the audit's claim is about.  IRET
  // pops IP from [SP], CS from [SP+2] and FLAGS from [SP+4].
  //
  if ((*(UINT16 *)(UINTN)(SsBase + NewSp) != ReturnIp) ||
      (*(UINT16 *)(UINTN)(SsBase + NewSp + 2) != ReturnCs) ||
      (*(UINT16 *)(UINTN)(SsBase + NewSp + 4) != Flags)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP,
              "frame [sp]=0x%x [sp+2]=0x%x [sp+4]=0x%x expected 0x%x/0x%x/0x%x",
              (UINT32)*(UINT16 *)(UINTN)(SsBase + NewSp),
              (UINT32)*(UINT16 *)(UINTN)(SsBase + NewSp + 2),
              (UINT32)*(UINT16 *)(UINTN)(SsBase + NewSp + 4),
              (UINT32)ReturnIp, (UINT32)ReturnCs, (UINT32)Flags);
    return;
  }

  if (!Vm86PopIretFrame (SsBase, NewSp, &GotIp, &GotCs, &GotFlags, &PopSp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP, "%a: pop failed", "iret");
    return;
  }
  if ((GotIp != ReturnIp) || (GotCs != ReturnCs) || (GotFlags != Flags) ||
      (PopSp != Sp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP,
              "iret -> 0x%x:0x%x flags=0x%x sp=0x%x expected 0x%x:0x%x/0x%x/0x%x",
              (UINT32)GotCs, (UINT32)GotIp, (UINT32)GotFlags, (UINT32)PopSp,
              (UINT32)ReturnCs, (UINT32)ReturnIp, (UINT32)Flags, (UINT32)Sp);
    return;
  }
  //
  // A frame that would wrap below offset 0 must be refused, not written.
  //
  if (Vm86PushInterruptFrame (SsBase, 4, ReturnIp, ReturnCs, Flags, &NewSp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP, "%a", "accepted a stack-wrap frame");
    return;
  }
  //
  // Negative control: write the OLD (reversed) layout by hand - [SP]=FLAGS,
  // [SP+2]=handler CS, [SP+4]=handler IP - and require the pop to see exactly
  // that mis-decode.  Without this, a push and a pop that were both reversed
  // would still pass the positive round trip.
  //
  ZeroMem (Frame, sizeof (Frame));
  *(UINT16 *)(UINTN)(SsBase + Sp - 6) = Flags;
  *(UINT16 *)(UINTN)(SsBase + Sp - 4) = ReturnCs;
  *(UINT16 *)(UINTN)(SsBase + Sp - 2) = ReturnIp;
  if (!Vm86PopIretFrame (SsBase, (UINT16)(Sp - 6), &GotIp, &GotCs, &GotFlags,
                         &PopSp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP, "%a: pop of the reversed control failed",
              "iret");
    return;
  }
  if ((GotIp != Flags) || (GotCs != ReturnCs) || (GotFlags != ReturnIp)) {
    KAT_FAIL (VM86_INT_IRET_ROUNDTRIP,
              "reversed control popped 0x%x:0x%x flags=0x%x, expected the "
              "mis-decode 0x%x:0x%x/0x%x",
              (UINT32)GotCs, (UINT32)GotIp, (UINT32)GotFlags,
              (UINT32)ReturnCs, (UINT32)Flags, (UINT32)ReturnIp);
    return;
  }
  KAT_PASS (VM86_INT_IRET_ROUNDTRIP);
}

//
// V23-1 regression test: the MSR bitmap must PASS THROUGH the two Core 2
// platform-identification MSRs, IA32_FSB_FREQ (0xCD) and IA32_PLATFORM_INFO
// (0xCE).  The v20 audit fix removed them from mEmulatedMsrs[] on the stated
// (but false) assumption that they were already in mWolfdalePassthroughMsrs[];
// they were in neither table, so the bitmap kept trapping them and the
// "not in the emulated table -> 0" fallback answered 0 - Windows then saw no
// P-states and disabled dynamic frequency control.
//
// Express this as a pure bitmap test: it catches the regression even on a
// host (Bochs) that does not model the MSRs, where the value read back would
// otherwise be 0 either way.  Absent MSRs must stay TRAPPED: 0x1AD and 0x64F
// do not exist on Wolfdale, and a bare access in VMX root would #GP.
//
STATIC UINT8  mKatMsrBitmap[4096];

STATIC
VOID
KatMsrPassthroughCore2Platform (
  VOID
  )
{
  UINT32  Msr;
  UINTN   i;
  STATIC CONST UINT32  MustPass[] = { 0xCD, 0xCE };
  //
  // V38A: 0x1A0 (MISC_ENABLE), 0x277 (PAT) and 0x38F (PERF_GLOBAL_CTRL) moved
  // from the pass-through list to the intercept list - a guest WRMSR to any of
  // them used to change the HOST's MSR.  They must now trap and reach the
  // per-CPU shadows.
  //
  STATIC CONST UINT32  MustTrap[] = { 0x1AD, 0x64F, 0x10A,
                                      0x1A0, 0x277, 0x38F };

  SetMem (mKatMsrBitmap, sizeof (mKatMsrBitmap), 0xFF);
  MsrBitmapSetup (mKatMsrBitmap);
  for (i = 0; i < ARRAY_SIZE (MustPass); i++) {
    Msr = MustPass[i];
    if (((mKatMsrBitmap[(Msr & 0x1FFF) >> 3] & (1u << (Msr & 7))) != 0) ||
        ((mKatMsrBitmap[2048 + ((Msr & 0x1FFF) >> 3)] &
          (1u << (Msr & 7))) != 0)) {
      KAT_FAIL (MSR_CORE2_PASSTHROUGH, "MSR 0x%x is still trapped", Msr);
      return;
    }
  }
  for (i = 0; i < ARRAY_SIZE (MustTrap); i++) {
    Msr = MustTrap[i];
    if (((mKatMsrBitmap[(Msr & 0x1FFF) >> 3] & (1u << (Msr & 7))) == 0) ||
        ((mKatMsrBitmap[2048 + ((Msr & 0x1FFF) >> 3)] &
          (1u << (Msr & 7))) == 0)) {
      KAT_FAIL (MSR_CORE2_PASSTHROUGH, "MSR 0x%x is not trapped", Msr);
      return;
    }
  }
  KAT_PASS (MSR_CORE2_PASSTHROUGH);
}

//
// CPU-gate KATs (v0.26 CPU compatibility).  These drive the *same*
// Sse42HvDecodeCpuidSignature() and Sse42HvClassifyCpu() helpers that
// ShouldRunHere() uses, so a regression in the decode (the old code added
// the extended model to the family and could not represent family 0xF) or
// in the family/model boundary policy fails the boot-time KAT instead of
// silently changing which CPUs the driver accepts.
//
STATIC
VOID
KatCpuGateCore2 (
  VOID
  )
{
  UINT32  Family;
  UINT32  Model;
  UINT32  Stepping;

  //
  // Merom T7200: family 6, model 0xF, stepping 6, no extended model.
  //
  Sse42HvDecodeCpuidSignature (0x000006F6, &Family, &Model, &Stepping);
  if ((Family != 6) || (Model != 0xF) || (Stepping != 6)) {
    KAT_FAIL (CPU_GATE_CORE2,
              "Merom 0x000006F6 decoded family %u model 0x%x stepping %u, "
              "expected 6/0xF/6",
              Family, Model, Stepping);
    return;
  }

  //
  // Penryn T9600: family 6, extended model 1 + base model 7 = 0x17.
  //
  Sse42HvDecodeCpuidSignature (0x00010676, &Family, &Model, &Stepping);
  if ((Family != 6) || (Model != 0x17) || (Stepping != 6)) {
    KAT_FAIL (CPU_GATE_CORE2,
              "Penryn 0x00010676 decoded family %u model 0x%x stepping %u, "
              "expected 6/0x17/6",
              Family, Model, Stepping);
    return;
  }

  //
  // Nehalem i7-920: family 6, extended model 1 + base model 0xA = 0x1A.
  //
  Sse42HvDecodeCpuidSignature (0x000106A5, &Family, &Model, &Stepping);
  if ((Family != 6) || (Model != 0x1A) || (Stepping != 5)) {
    KAT_FAIL (CPU_GATE_CORE2,
              "Nehalem 0x000106A5 decoded family %u model 0x%x stepping %u, "
              "expected 6/0x1A/5",
              Family, Model, Stepping);
    return;
  }

  if ((Sse42HvClassifyCpu (6, 0x0F, FALSE) != Sse42HvCpuAccept) ||
      (Sse42HvClassifyCpu (6, 0x17, FALSE) != Sse42HvCpuAccept) ||
      (Sse42HvClassifyCpu (6, 0x1A, FALSE) != Sse42HvCpuAccept)) {
    KAT_FAIL (CPU_GATE_CORE2, "%a", "Merom/Penryn/Nehalem not accepted");
    return;
  }

  KAT_PASS (CPU_GATE_CORE2);
}

STATIC
VOID
KatCpuGateNetBurst (
  VOID
  )
{
  UINT32  Family;
  UINT32  Model;
  UINT32  Stepping;

  //
  // Prescott 3.2 GHz: family 0xF, model 4, stepping 3.
  //
  Sse42HvDecodeCpuidSignature (0x00000F43, &Family, &Model, &Stepping);
  if ((Family != 0xF) || (Model != 4) || (Stepping != 3)) {
    KAT_FAIL (CPU_GATE_NETBURST,
              "Prescott 0x00000F43 decoded family %u model 0x%x stepping %u, "
              "expected 15/4/3",
              Family, Model, Stepping);
    return;
  }

  //
  // Presler / Pentium D 945: family 0xF, model 6, stepping 2.
  //
  Sse42HvDecodeCpuidSignature (0x00000F62, &Family, &Model, &Stepping);
  if ((Family != 0xF) || (Model != 6) || (Stepping != 2)) {
    KAT_FAIL (CPU_GATE_NETBURST,
              "Presler 0x00000F62 decoded family %u model 0x%x stepping %u, "
              "expected 15/6/2",
              Family, Model, Stepping);
    return;
  }

  //
  // Northwood is a family/model *candidate* too (it has no VT-x; the
  // CPUID.VMX check, not the model range, rejects it).
  //
  Sse42HvDecodeCpuidSignature (0x00000F29, &Family, &Model, &Stepping);
  if ((Family != 0xF) || (Model != 2)) {
    KAT_FAIL (CPU_GATE_NETBURST,
              "Northwood 0x00000F29 decoded family %u model 0x%x, expected 15/2",
              Family, Model);
    return;
  }

  //
  // Extended-family boundary: base family 0xF + extended family 1 = 0x10,
  // which is NOT NetBurst and must be rejected.  This is the case the old
  // decode got wrong (it added the extended *model* nibble instead).
  //
  Sse42HvDecodeCpuidSignature (0x00100F00, &Family, &Model, &Stepping);
  if ((Family != 0x10) || (Model != 0)) {
    KAT_FAIL (CPU_GATE_NETBURST,
              "family 0xF/ext-family 1 decoded family %u model 0x%x, "
              "expected 16/0",
              Family, Model);
    return;
  }
  if (Sse42HvClassifyCpu (Family, Model, FALSE) != Sse42HvCpuRejectFamily) {
    KAT_FAIL (CPU_GATE_NETBURST, "%a",
              "extended family 0x10 was not rejected");
    return;
  }

  if ((Sse42HvClassifyCpu (0xF, 0, FALSE) != Sse42HvCpuAccept) ||
      (Sse42HvClassifyCpu (0xF, 6, FALSE) != Sse42HvCpuAccept) ||
      (Sse42HvClassifyCpu (0xF, 7, FALSE) != Sse42HvCpuRejectModel)) {
    KAT_FAIL (CPU_GATE_NETBURST, "%a", "NetBurst model boundary is wrong");
    return;
  }

  KAT_PASS (CPU_GATE_NETBURST);
}

STATIC
VOID
KatCpuGateBoundaries (
  VOID
  )
{
  UINT32  Family;
  UINT32  Model;
  UINT32  Stepping;

  //
  // Family-6 model boundary: 0x24 is still in scope (the driver would
  // install if the CPUID.VMX/control checks pass), 0x25 and 0x2A are
  // "already has SSE4.2" skips.
  //
  Sse42HvDecodeCpuidSignature (0x00020645, &Family, &Model, &Stepping);
  if ((Family != 6) || (Model != 0x24)) {
    KAT_FAIL (CPU_GATE_BOUNDARIES,
              "0x00020645 decoded family %u model 0x%x, expected 6/0x24",
              Family, Model);
    return;
  }
  if (Sse42HvClassifyCpu (Family, Model, FALSE) != Sse42HvCpuAccept) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a", "family 6 model 0x24 not accepted");
    return;
  }

  Sse42HvDecodeCpuidSignature (0x00020655, &Family, &Model, &Stepping);
  if ((Family != 6) || (Model != 0x25)) {
    KAT_FAIL (CPU_GATE_BOUNDARIES,
              "0x00020655 decoded family %u model 0x%x, expected 6/0x25",
              Family, Model);
    return;
  }
  if (Sse42HvClassifyCpu (Family, Model, FALSE) != Sse42HvCpuSkipModel) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a", "family 6 model 0x25 not skipped");
    return;
  }
  if (Sse42HvClassifyCpu (6, 0x2A, FALSE) != Sse42HvCpuSkipModel) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a", "Sandy Bridge 0x2A not skipped");
    return;
  }

  //
  // Hardware SSE4.2 always wins over the family/model range.
  //
  if (Sse42HvClassifyCpu (6, 0x17, TRUE) != Sse42HvCpuSkipHasSse42) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a",
              "family 6 with SSE4.2 was not skipped");
    return;
  }
  if (Sse42HvClassifyCpu (0xF, 6, TRUE) != Sse42HvCpuSkipHasSse42) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a",
              "NetBurst with SSE4.2 was not skipped");
    return;
  }

  //
  // Non-Core/non-NetBurst families are refused.
  //
  Sse42HvDecodeCpuidSignature (0x00000540, &Family, &Model, &Stepping);
  if ((Family != 5) || (Model != 4)) {
    KAT_FAIL (CPU_GATE_BOUNDARIES,
              "0x00000540 decoded family %u model 0x%x, expected 5/4",
              Family, Model);
    return;
  }
  if (Sse42HvClassifyCpu (Family, Model, FALSE) != Sse42HvCpuRejectFamily) {
    KAT_FAIL (CPU_GATE_BOUNDARIES, "%a", "family 5 was not rejected");
    return;
  }

  KAT_PASS (CPU_GATE_BOUNDARIES);
}

//
// CPUID leaves Windows 11 25H2 depends on and a Penryn host does not have.
// These drive CpuidHandle() directly - the handler only reads
// gGuestCurrent->Rax/Rcx plus the guest's CR4 view - so the root-mode KAT
// harness can exercise the whole patching path without a VMCS.
//
// The OSXSAVE half is the Windows-critical one: CPUID.01H:ECX[27] must track
// the guest's virtual CR4.OSXSAVE on every call (Windows sets CR4.OSXSAVE and
// then verifies the 0 -> 1 transition through CPUID; a constant answer in
// either direction bugchecks UNSUPPORTED_PROCESSOR).  In a live guest that
// value comes from VMCS_CR4_READ_SHADOW, but the root-mode harness has no
// VMCS, so CpuidSetTestCr4View() supplies it for the length of this test.
//
STATIC
VOID
KatCpuidXsaveOsxsave (
  VOID
  )
{
  UINT32  EcxOsxsaveOff;
  UINT32  EcxOsxsaveOn;

  KAT_BEGIN ();
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rcx = 0;
  CpuidSetTestCr4View (0);                   // guest CR4.OSXSAVE clear
  if (EFI_ERROR (CpuidHandle ())) {
    CpuidClearTestCr4View ();
    KAT_FAIL (CPUID_XSAVE_OSXSAVE, "%a", "CPUID.1 returned an error");
    return;
  }
  EcxOsxsaveOff = (UINT32)gGuestCurrent->Rcx;

  KAT_BEGIN ();
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rcx = 0;
  CpuidSetTestCr4View (CR4_OSXSAVE);         // guest wrote OSXSAVE=1
  if (EFI_ERROR (CpuidHandle ())) {
    CpuidClearTestCr4View ();
    KAT_FAIL (CPUID_XSAVE_OSXSAVE, "%a", "CPUID.1 returned an error (OSXSAVE)");
    return;
  }
  EcxOsxsaveOn = (UINT32)gGuestCurrent->Rcx;
  CpuidClearTestCr4View ();

  if ((EcxOsxsaveOff & BIT26) == 0) {
    KAT_FAIL (CPUID_XSAVE_OSXSAVE,
              "XSAVE bit clear before OSXSAVE (ecx=0x%x)", EcxOsxsaveOff);
    return;
  }
  if ((EcxOsxsaveOff & BIT27) != 0) {
    KAT_FAIL (CPUID_XSAVE_OSXSAVE,
              "OSXSAVE reported set while CR4.OSXSAVE=0 (ecx=0x%x)",
              EcxOsxsaveOff);
    return;
  }
  if ((EcxOsxsaveOn & BIT27) == 0) {
    KAT_FAIL (CPUID_XSAVE_OSXSAVE,
              "OSXSAVE still clear after CR4.OSXSAVE=1 (ecx=0x%x) - "
              "Windows would bugcheck UNSUPPORTED_PROCESSOR", EcxOsxsaveOn);
    return;
  }
  KAT_PASS (CPUID_XSAVE_OSXSAVE);
}

//
// CPUID.0DH: exactly the state the XSAVE emulator implements - x87 + SSE
// only (XCR0 mask 0x3), a 576-byte standard-format area, XSAVEOPT.  AVX is
// deliberately absent: XSETBV of bits 2/3 must #GP (covered by the XSAVE
// self-test in DxeMain.c and by the emulator itself).
//
STATIC
VOID
KatCpuidLeaf0D (
  VOID
  )
{
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xD;
  gGuestCurrent->Rcx = 0;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0D, "%a", "CPUID.0D.0 returned an error");
    return;
  }
  if ((gGuestCurrent->Rax != 0x3) || (gGuestCurrent->Rbx != 0x240) ||
      (gGuestCurrent->Rcx != 0x240) || (gGuestCurrent->Rdx != 0)) {
    KAT_FAIL (CPUID_LEAF_0D,
              "sub-leaf 0 = eax=0x%lx ebx=0x%lx ecx=0x%lx edx=0x%lx, "
              "expected 0x3/0x240/0x240/0",
              gGuestCurrent->Rax, gGuestCurrent->Rbx,
              gGuestCurrent->Rcx, gGuestCurrent->Rdx);
    return;
  }

  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xD;
  gGuestCurrent->Rcx = 1;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0D, "%a", "CPUID.0D.1 returned an error");
    return;
  }
  if ((gGuestCurrent->Rax != 0x1) || (gGuestCurrent->Rbx != 0x240)) {
    KAT_FAIL (CPUID_LEAF_0D,
              "sub-leaf 1 = eax=0x%lx ebx=0x%lx, expected 0x1/0x240",
              gGuestCurrent->Rax, gGuestCurrent->Rbx);
    return;
  }

  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xD;
  gGuestCurrent->Rcx = 2;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0D, "%a", "CPUID.0D.2 returned an error");
    return;
  }
  if ((gGuestCurrent->Rax | gGuestCurrent->Rbx |
       gGuestCurrent->Rcx | gGuestCurrent->Rdx) != 0) {
    KAT_FAIL (CPUID_LEAF_0D,
              "sub-leaf >= 2 must be all zero, got 0x%lx/0x%lx/0x%lx/0x%lx",
              gGuestCurrent->Rax, gGuestCurrent->Rbx,
              gGuestCurrent->Rcx, gGuestCurrent->Rdx);
    return;
  }
  //
  // The audit's claim that 0DH.2 / 0DH.3 are wrong to be zero is refuted by
  // the same rule at every other unsupported component index: XCR0 is 0x3, so
  // bits 2 and 3 of sub-leaf 0 are clear and the component sub-leaves are all
  // zero.  Check 3 (the audit's other named leaf) and the top of the space as
  // well, so a later "fix" that invents AVX/MPX sizes has to delete this.
  //
  {
    UINT32  SubLeaf;

    for (SubLeaf = 3; SubLeaf != 64; SubLeaf = (SubLeaf == 3) ? 63 : 64) {
      KAT_BEGIN ();
      gGuestCurrent->Rax = 0xD;
      gGuestCurrent->Rcx = SubLeaf;
      if (EFI_ERROR (CpuidHandle ())) {
        KAT_FAIL (CPUID_LEAF_0D, "CPUID.0D.%u returned an error", SubLeaf);
        return;
      }
      if ((gGuestCurrent->Rax | gGuestCurrent->Rbx |
           gGuestCurrent->Rcx | gGuestCurrent->Rdx) != 0) {
        KAT_FAIL (CPUID_LEAF_0D,
                  "sub-leaf %u must be all zero, got 0x%lx/0x%lx/0x%lx/0x%lx",
                  SubLeaf, gGuestCurrent->Rax, gGuestCurrent->Rbx,
                  gGuestCurrent->Rcx, gGuestCurrent->Rdx);
        return;
      }
    }
  }
  KAT_PASS (CPUID_LEAF_0D);
}

//
// CPUID.0BH: extended topology enumeration for the calling vCPU.  EDX must
// be the same x2APIC ID the guest reads from MSR 0x802 (and from CPUID.1's
// initial APIC ID), and EBX at the Core level must be the number of vCPUs the
// platform publishes - otherwise Windows' hal.dll cannot match its CPUs to
// the type-9 MADT entries and dies in HalpSetupAcpiPhase0.
//
STATIC
VOID
KatCpuidLeaf0B (
  VOID
  )
{
  UINT32  RawApicId;
  UINT64  MsrApicId;
  UINT32  Cpus;
  UINTN   i;

  AsmCpuid (1, NULL, &RawApicId, NULL, NULL);
  RawApicId = (RawApicId >> 24) & 0xFF;
  MsrApicId = 0;
  //
  // Same source the x2APIC 0x802 read uses.  Ignore the status: in root mode
  // it still resolves through ApicCpuApicId()'s CPUID fallback.
  //
  (VOID)ApicMsrRead (0x802, &MsrApicId);

  Cpus = 0;
  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    if (gVmxContext[i].Present) {
      Cpus++;
    }
  }
  if (Cpus == 0) {
    Cpus = 1;
  }

  //
  // The reported maximum leaf must include 0BH, or a guest that sizes its
  // CPUID walk from CPUID.0 never asks for the topology.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0;
  gGuestCurrent->Rcx = 0;
  if (EFI_ERROR (CpuidHandle ()) || ((UINT32)gGuestCurrent->Rax < 0xB)) {
    KAT_FAIL (CPUID_LEAF_0B,
              "CPUID.0 max leaf = 0x%lx, expected >= 0xB",
              gGuestCurrent->Rax);
    return;
  }

  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xB;
  gGuestCurrent->Rcx = 0;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0B, "%a", "CPUID.0B.0 returned an error");
    return;
  }
  if ((gGuestCurrent->Rax != 0) || (gGuestCurrent->Rbx != 1) ||
      (gGuestCurrent->Rcx != 0x100) ||
      ((UINT32)gGuestCurrent->Rdx != (UINT32)MsrApicId)) {
    KAT_FAIL (CPUID_LEAF_0B,
              "sub-leaf 0 = 0x%lx/0x%lx/0x%lx/0x%lx, expected 0/1/0x100/0x%x",
              gGuestCurrent->Rax, gGuestCurrent->Rbx,
              gGuestCurrent->Rcx, gGuestCurrent->Rdx, (UINT32)MsrApicId);
    return;
  }
  if (RawApicId != (UINT32)MsrApicId) {
    KAT_FAIL (CPUID_LEAF_0B,
              "CPUID.1 APIC ID 0x%x disagrees with MSR 0x802 0x%x",
              RawApicId, (UINT32)MsrApicId);
    return;
  }

  //
  // V41/F: sub-leaf 1's EAX is the number of APIC-ID bits that select a core
  // in the package, i.e. the shift that yields the package ID: ceil(log2(Cpus))
  // for one thread per core.  The old expectation of 0 (which V31 introduced
  // to replace a hard-coded 4) claims every core is its own package; the
  // table below pins the model independently of how many vCPUs happen to be
  // present at KAT time.
  //
  {
    UINT32  Want = CpuidTopologyCoreShift (Cpus);

    if ((Want != (Cpus <= 1 ? 0u
                 : (Cpus == 2 ? 1u
                 : (Cpus <= 4 ? 2u
                 : (Cpus <= 8 ? 3u : 4u)))))) {
      KAT_FAIL (CPUID_LEAF_0B,
                "CpuidTopologyCoreShift(%u)=%u is not ceil(log2) for a dense "
                "single package", Cpus, Want);
      return;
    }
    if ((Cpus == 1 && CpuidTopologyCoreShift (1) != 0) ||
        (Cpus == 2 && CpuidTopologyCoreShift (2) != 1) ||
        (CpuidTopologyCoreShift (3) != 2) ||
        (CpuidTopologyCoreShift (4) != 2) ||
        (CpuidTopologyCoreShift (8) != 3)) {
      KAT_FAIL (CPUID_LEAF_0B,
                "%a", "topology shift table is wrong for a dense package");
      return;
    }

    KAT_BEGIN ();
    gGuestCurrent->Rax = 0xB;
    gGuestCurrent->Rcx = 1;
    if (EFI_ERROR (CpuidHandle ())) {
      KAT_FAIL (CPUID_LEAF_0B, "%a", "CPUID.0B.1 returned an error");
      return;
    }
    if ((gGuestCurrent->Rax != Want) || (gGuestCurrent->Rbx != CpuidTopologyCoreCount (Cpus)) ||
        (gGuestCurrent->Rcx != 0x201) ||
        ((UINT32)gGuestCurrent->Rdx != (UINT32)MsrApicId)) {
      KAT_FAIL (CPUID_LEAF_0B,
                "sub-leaf 1 = 0x%lx/0x%lx/0x%lx/0x%lx, expected %u/%u/0x201/0x%x "
                "(the core-level shift must yield the package ID)",
                gGuestCurrent->Rax, gGuestCurrent->Rbx,
                gGuestCurrent->Rcx, gGuestCurrent->Rdx,
                Want, CpuidTopologyCoreCount (Cpus), (UINT32)MsrApicId);
      return;
    }
  }

  //
  // Cross-check the other topology sources against the same model: leaf 1's
  // logical-processor count and initial APIC ID, and leaf 4's cores-per-
  // package / APIC ID.  A guest that reads them must see one platform.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rcx = 0;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0B, "%a", "CPUID.1 returned an error");
    return;
  }
  //
  // V43: EBX[23:16] (logical processors per package) is the HOST's value;
  // the V41 overlay was withdrawn together with the leaf-4 synthesis (the
  // pair broke Windows' AP bring-up).  The per-CPU APIC ID is still pinned
  // above and against MSR 0x802 below.
  //
  if (((gGuestCurrent->Rbx >> 24) & 0xFF) != (UINT32)MsrApicId) {
    KAT_FAIL (CPUID_LEAF_0B,
              "CPUID.1 EBX[31:24]=%lu expected MSR 0x802 APIC ID 0x%x",
              (gGuestCurrent->Rbx >> 24) & 0xFF, (UINT32)MsrApicId);
    return;
  }

  //
  // V43: CPUID.4 is passed through from the host again (coherent cache
  // geometry).  The V41 synthesis forced cores-per-package and a per-core
  // cache-sharing count onto the host's cache descriptors; together with the
  // withdrawn leaf-1 overlay that topology made Windows 11 25H2 bugcheck 0xA
  // in ntoskrnl on the AP.  Nothing here is ours to pin now.
  //

  KAT_BEGIN ();
  gGuestCurrent->Rax = 0xB;
  gGuestCurrent->Rcx = 2;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_LEAF_0B, "%a", "CPUID.0B.2 returned an error");
    return;
  }
  if ((gGuestCurrent->Rax != 0) || (gGuestCurrent->Rbx != 0) ||
      (gGuestCurrent->Rcx != 2) ||
      ((UINT32)gGuestCurrent->Rdx != (UINT32)MsrApicId)) {
    KAT_FAIL (CPUID_LEAF_0B,
              "sub-leaf 2 = 0x%lx/0x%lx/0x%lx/0x%lx, expected 0/0/2/0x%x",
              gGuestCurrent->Rax, gGuestCurrent->Rbx,
              gGuestCurrent->Rcx, gGuestCurrent->Rdx, (UINT32)MsrApicId);
    return;
  }
  KAT_PASS (CPUID_LEAF_0B);
}

//
// V28-5: CPUID.80000008H EAX[7:0] (MAXPHYADDR) is a platform claim.  This
// hypervisor has no EPT and enforces 36-bit physical addressing end to end
// (VmxHost.c's identity-map limit, GuestMemory.c's PhysicalMask), so the guest
// must never be told it has more.  The clamp is pinned directly (a narrower
// host value passes through, a wider one becomes 36) and through the live
// CPUID path, where whatever the host/emulator reports must land at <= 36.
//
STATIC
VOID
KatCpuidMaxPhyaddr (
  VOID
  )
{
  UINT32  HostVal;

  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x80000008u;
  gGuestCurrent->Rcx = 0;
  if (EFI_ERROR (CpuidHandle ())) {
    KAT_FAIL (CPUID_MAXPHYADDR, "%a", "CPUID.80000008 returned an error");
    return;
  }
  HostVal = (UINT32)gGuestCurrent->Rax;
  if ((HostVal & 0xFFu) > 36u) {
    KAT_FAIL (CPUID_MAXPHYADDR,
              "guest MAXPHYADDR=%u exceeds the 36-bit identity-map/walker "
              "limit (eax=0x%x)", HostVal & 0xFFu, HostVal);
    return;
  }

  if (CpuidClampMaxPhyaddr (32u) != 32u) {
    KAT_FAIL (CPUID_MAXPHYADDR,
              "%a", "a 32-bit host MAXPHYADDR must pass through unchanged");
    return;
  }
  if (CpuidClampMaxPhyaddr ((UINT32)(40u | (48u << 8))) !=
      (UINT32)(36u | (48u << 8))) {
    KAT_FAIL (CPUID_MAXPHYADDR,
              "40-bit MAXPHYADDR was not clamped to 36 (got 0x%x)",
              CpuidClampMaxPhyaddr ((UINT32)(40u | (48u << 8))));
    return;
  }
  if (CpuidClampMaxPhyaddr ((UINT32)(52u | (57u << 8))) !=
      (UINT32)(36u | (57u << 8))) {
    KAT_FAIL (CPUID_MAXPHYADDR,
              "52-bit MAXPHYADDR was not clamped to 36 with the linear-width "
              "byte preserved (got 0x%x)",
              CpuidClampMaxPhyaddr ((UINT32)(52u | (57u << 8))));
    return;
  }
  KAT_PASS (CPUID_MAXPHYADDR);
}

//
// V28-6: the write handler must consult the WRITE half of the MSR bitmap.
// The two halves are programmed identically by MsrBitmapSetup today, so the
// old read-half lookup was invisible in normal operation; this KAT builds a
// bitmap whose halves DIFFER (the case that makes the bug real: read
// pass-through, write trap) and pins both the low and the high write table.
//
STATIC UINT8  mKatMsrBitmap[4096] __attribute__((aligned (4096)));

STATIC
VOID
KatMsrWriteBitmap (
  VOID
  )
{
  UINTN  BitIndex;
  UINTN  ByteIndex;

  KAT_BEGIN ();
  SetMem (mKatMsrBitmap, sizeof (mKatMsrBitmap), 0);

  //
  // Low MSR 0x1AD: READ half clear (offset 0), WRITE half set (offset 2048).
  //
  BitIndex  = 0x1AD;
  ByteIndex = BitIndex >> 3;
  mKatMsrBitmap[2048 + ByteIndex] |= (UINT8)(1u << (BitIndex & 7));
  if (!MsrBitmapTrapsOnWrite (mKatMsrBitmap, 0x1AD)) {
    KAT_FAIL (MSR_WRITE_BITMAP,
              "%a", "write half set but MsrBitmapTrapsOnWrite says pass-through "
              "- the handler would write the host MSR");
    return;
  }

  //
  // High MSR 0xC0000080 (EFER): WRITE half lives at offset 3072.
  //
  BitIndex  = 0xC0000080u & 0x1FFF;
  ByteIndex = BitIndex >> 3;
  mKatMsrBitmap[3072 + ByteIndex] |= (UINT8)(1u << (BitIndex & 7));
  if (!MsrBitmapTrapsOnWrite (mKatMsrBitmap, 0xC0000080u)) {
    KAT_FAIL (MSR_WRITE_BITMAP,
              "%a", "high-MSR write bit not read from the 3072-byte table");
    return;
  }

  //
  // And through the real setup: platform info (0xCE) is pass-through, the
  // turbo-ratio MSR (0x1AD) must stay trapped.
  //
  SetMem (mKatMsrBitmap, sizeof (mKatMsrBitmap), 0xFF);
  MsrBitmapSetup (mKatMsrBitmap);
  if (MsrBitmapTrapsOnWrite (mKatMsrBitmap, 0x000000CEu)) {
    KAT_FAIL (MSR_WRITE_BITMAP,
              "%a", "IA32_PLATFORM_INFO write must pass through after "
              "MsrBitmapSetup");
    return;
  }
  if (!MsrBitmapTrapsOnWrite (mKatMsrBitmap, 0x000001ADu)) {
    KAT_FAIL (MSR_WRITE_BITMAP,
              "%a", "IA32_TURBO_RATIO_LIMIT write must stay trapped");
    return;
  }
  KAT_PASS (MSR_WRITE_BITMAP);
}

//
// v44: the unknown-MSR deviation allowlist.  v41 made every absent MSR #GP;
// the two intentional exceptions are IA32_PLATFORM_ID (the UEFI boot path reads
// it with no #GP handler) and the thermal/clock-modulation block 0x19A..0x19D
// (the KD-enabled HAL reads all four every boot; the #GP left the KD pipe dead
// and blocked the kernel-online measurement).
//
// The dangerous failure is the opposite direction: an over-broad allowlist
// silently turns "absent means #GP" back into "absent reads 0" - the exact v41
// bug for kernel feature probes.  So this KAT pins both sides: the two
// deviations are allowed, and two MSRs that the Linux rigs are measured to
// probe (0x140 and 0x345 IA32_PERF_CAPABILITIES) are still refused.  A future
// change that emulates or allowlists one of those must update this test - which
// is the point.
//
STATIC
VOID
KatMsrDeviationAllowlist (
  VOID
  )
{
  UINT32  Msr;

  KAT_BEGIN ();

  //
  // 1. IA32_PLATFORM_ID: read answered, write still a fault.
  //
  if (!MsrDeviationAllows (0x00000017, FALSE, NULL)) {
    KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
              "%a: RDMSR 0x17 must be answered - the UEFI boot path has no "
              "#GP handler", "allowlist");
    return;
  }
  if (MsrDeviationAllows (0x00000017, TRUE, NULL)) {
    KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
              "%a: WRMSR 0x17 must still #GP", "allowlist");
    return;
  }

  //
  // 2. The thermal block the KD-enabled HAL reads: read AND write allowed.
  //
  for (Msr = 0x19A; Msr <= 0x19D; Msr++) {
    if (!MsrDeviationAllows (Msr, FALSE, NULL)) {
      KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
                "%a: RDMSR 0x%x must be answered - the KD-enabled HAL reads it "
                "and a #GP kills the debugger", "allowlist", Msr);
      return;
    }
    if (!MsrDeviationAllows (Msr, TRUE, NULL)) {
      KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
                "%a: WRMSR 0x%x must be accepted and discarded", "allowlist",
                Msr);
      return;
    }
  }

  //
  // 3. Genuinely absent MSRs are still absent.  0x140 and 0x345 are the two
  //    the v41 Linux rigs are measured to probe (RDMSR 0x140 / RDMSR 0x345 in
  //    every Linux arm); both must stay #GP on read and on write.
  //
  if (MsrDeviationAllows (0x00000140, FALSE, NULL) ||
      MsrDeviationAllows (0x00000140, TRUE, NULL)) {
    KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
              "%a: 0x140 must not be allowlisted (genuinely absent)", "allowlist");
    return;
  }
  if (MsrDeviationAllows (0x00000345, FALSE, NULL) ||
      MsrDeviationAllows (0x00000345, TRUE, NULL)) {
    KAT_FAIL (MSR_DEVIATION_ALLOWLIST,
              "%a: 0x345 (IA32_PERF_CAPABILITIES) must not be allowlisted",
              "allowlist");
    return;
  }

  KAT_PASS (MSR_DEVIATION_ALLOWLIST);
}

//
// v45: the VM86/SIPI launch's CR0 guest/host mask.
//
// The PG=0 illusion is a state machine whose ONLY exit is the guest's own
// CR0.PG=1 write: that CR-access exit installs the deferred CR3 and re-derives
// EFER.LMA.  A launch that does not host-own PE|PG therefore cannot leave the
// illusion at all - and that is exactly what the 2-CPU S3 wake hit: the S3 park
// guest's VMCS is built with CR0 guest/host mask 0 (VmxSetupVmcsParkGuest), the
// wake SIPI reused it without restoring the mask, and the woken AP's
// `mov cr0,0x80050033` produced no exit.  Its deferred CR3 (0x92000) was never
// installed, EFER.LMA stayed 0, the 64-bit far jump at rip=0x90065 ran with
// CS.L=1/LMA=0 and the AP ended up executing BIOS-shadow data at rip=0xFF65:
// triple fault, CPU1 lost ("CPU1 failed to report alive state", 30.6 s).
//
// So the invariant is pinned mechanically: the shared mask macro must own PE
// and PG (and the cache bits and CR4's OSXSAVE/VMXE must stay host-owned), and
// the predicate production uses for the readback must reject the masks that
// produced the bug.  A future launch that forgets the mask now fails this KAT
// instead of losing an AP.
//
STATIC
VOID
KatVm86LaunchMasks (
  VOID
  )
{
  UINT64  Cr0Mask = SSE42HV_GUEST_CR0_HOST_MASK;
  UINT64  Cr4Mask = SSE42HV_GUEST_CR4_HOST_MASK;

  KAT_BEGIN ();

  //
  // 1. The shared mask owns PE and PG - the two bits whose write must exit.
  //
  if (!VmxCr0MaskOwnsPaging (Cr0Mask)) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: CR0 guest/host mask 0x%lx does not own PE|PG - the guest's "
              "PG=1 write would not exit the PG=0 illusion and the deferred "
              "CR3/LMA commit could never happen", "launch", Cr0Mask);
    return;
  }
  //
  // 2. The cache bits stay host-owned too (guest CR0.CD/NW must not reach the
  //    hardware), and the CR4 mask must hide VMX and carry OSXSAVE in the
  //    shadow.
  //
  if ((Cr0Mask & (UINT64)(CR0_CD | CR0_NW)) != (UINT64)(CR0_CD | CR0_NW)) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: CR0 guest/host mask 0x%lx lost CD|NW (cache control is host "
              "state)", "launch", Cr0Mask);
    return;
  }
  if ((Cr4Mask & (UINT64)(CR4_OSXSAVE | CR4_VMXE)) !=
      (UINT64)(CR4_OSXSAVE | CR4_VMXE)) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: CR4 guest/host mask 0x%lx must own OSXSAVE and VMXE",
              "launch", Cr4Mask);
    return;
  }

  //
  // 3. The predicate must reject the two masks that actually broke an AP:
  //    the S3 park guest's 0 (nothing trapped) and a PE-only mask (the write
  //    that sets PG would not exit).  It must also reject a CD-only mask.
  //
  if (VmxCr0MaskOwnsPaging (0)) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: mask 0 (the S3 park guest's) must NOT be accepted for a "
              "VM86 launch", "predicate");
    return;
  }
  if (VmxCr0MaskOwnsPaging ((UINT64)CR0_PE)) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: a mask with PE but without PG must NOT be accepted - the "
              "PG=1 write would not exit", "predicate");
    return;
  }
  if (VmxCr0MaskOwnsPaging ((UINT64)(CR0_CD | CR0_NW))) {
    KAT_FAIL (VM86_LAUNCH_MASKS,
              "%a: a cache-only mask must NOT be accepted", "predicate");
    return;
  }

  KAT_PASS (VM86_LAUNCH_MASKS);
}

//
// Force test for the 0xD1/0x1E self-trigger.  The predicate must accept both
// corruption shapes (R8 == 0xFF and the sign-extended 0x1E ExceptionCode
// 0xC00000FF) and reject a benign register set; the test then drives the real
// bounded flight dump once, so the output path is exercised too.  See the
// flight-recorder block in VmxExit.c and CR_STATE_VERDICT.txt section 9.
//
STATIC
VOID
KatFlightSelfTrigger (
  VOID
  )
{
  if (!VmxFlightSelfTest ()) {
    KAT_FAIL (FLIGHT_SELF_TRIGGER,
              "%a: predicate missed a corruption shape or accepted 0xFE/0x1",
              "selftest");
    return;
  }
  KAT_PASS (FLIGHT_SELF_TRIGGER);
}

//
// SSE4.1 known-answer tests.
//
// The rows in EmulatorKATSse41.h are generated by scripts/sse41_diff.cc from a
// transcription of Bochs's SSE4.1 handlers running on Bochs's SoftFloat, i.e.
// from an independent implementation of the same instructions.  Each row
// carries the complete instruction encoding, the starting XMM0/1/2 and GPR
// state, and the architectural result the oracle produced for it.  This harness
// replays every row through the real emulator, so a PASS here means the
// firmware's decoder, operand plumbing and arithmetic all agree with the
// oracle - including the memory forms and the REX.W forms, which the host
// harness exercises as pure model calls.
//
// Coverage is every one of the 41 SSE4.1 opcodes this driver implements plus
// the SSE2 PINSRW/PEXTRW pair, in register and memory form, with the
// interesting imm8 values (lane selectors, zero masks, all four rounding modes
// and the suppress-exception bit, the DPPS/DPPD product and output masks) and
// with MXCSR rounding-mode/DAZ/FZ variants for the floating-point ones.  The
// exhaustive per-imm8 sweeps live in the host harness.
//
#include "EmulatorKATSse41.h"

STATIC UINT8  mSse41KatBuf[64] __attribute__((aligned (16)));

/**
  Replay every generated row through the emulator and compare the full
  architectural result: destination XMM or GPR or memory, and the MXCSR
  exception-flag bits.

  @retval TRUE   Every row matched.
  @retval FALSE  At least one row diverged (details on the serial log).
**/
STATIC
BOOLEAN
KatSse41Rows (
  VOID
  )
{
  UINTN       v;
  UINTN       Failed;
  EFI_STATUS  Status;

  Failed = 0;
  //
  // Print the row count itself, not only the pass/fail summary: it is the
  // number the documents quote, CI's COM2 capture carries it, and
  // tools/kat_row_counts.py asserts it against the header and the documents.
  //
  DEBUG ((DEBUG_INFO, "[KAT] %lu SSE4.1 oracle rows\n",
          (UINT64)SSE41_KAT_COUNT));
  for (v = 0; v < SSE41_KAT_COUNT; v++) {
    CONST SSE41_KAT_ROW  *K = &mSse41Kat[v];
    UINT8                Got[16];
    UINT32               Mxcsr;
    UINTN                i;
    BOOLEAN              Mismatch;

    KAT_BEGIN ();
    X86SetXmm (0, (UINT8 *)K->M);
    X86SetXmm (1, (UINT8 *)K->A);
    X86SetXmm (2, (UINT8 *)K->B);
    SetMem (mSse41KatBuf, sizeof (mSse41KatBuf), 0);
    gGuestCurrent->Rbx = 0;
    switch (K->Form) {
      case 1:                                   // memory source
        CopyMem (mSse41KatBuf, (VOID *)K->B, 16);
        gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;
        break;
      case 2:                                   // memory destination
        gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;
        break;
      case 3:                                   // GPR source
      case 4:                                   // GPR destination
        gGuestCurrent->Rbx = K->Gpr;
        break;
      default:
        break;
    }

    EmulatorSetTestMxcsr (K->Mxcsr);
    Status = EmulatorEmulateStream (K->Insn, K->InsnLen);
    Mxcsr = EmulatorGetTestMxcsr ();
    EmulatorClearTestMxcsr ();

    Mismatch = FALSE;
    if (EFI_ERROR (Status)) {
      Mismatch = TRUE;
    } else if (K->Form == 2) {
      //
      // Memory destination: compare exactly the bytes the instruction's
      // memory form is architecturally defined to write (one for PEXTRB, two
      // for PEXTRW, four for PEXTRD/EXTRACTPS).
      //
      for (i = 0; (i < K->MemBytes) && (i < 16); i++) {
        if (mSse41KatBuf[i] != K->Out[i]) {
          Mismatch = TRUE;
        }
      }
    } else if (K->Form == 4) {
      if (gGuestCurrent->Rbx != K->OutGpr) {
        Mismatch = TRUE;
      }
    } else {
      X86GetXmm (1, Got);
      if (CompareMem (Got, (VOID *)K->Out, sizeof (Got)) != 0) {
        Mismatch = TRUE;
      }
    }
    if ((Mxcsr & 0x3F) != K->Flags) {
      Mismatch = TRUE;
    }

    if (Mismatch) {
      Failed++;
      if (Failed <= 5) {
        DEBUG ((DEBUG_ERROR,
                "[KAT]   sse41 row %lu: status=%r form=%u imm=0x%02x "
                "mxcsr=0x%05x flags=0x%02x expected 0x%02x\n",
                (UINT64)v, Status, (UINT32)K->Form, (UINT32)K->Imm,
                (UINT32)K->Mxcsr, (UINT32)(Mxcsr & 0x3F), (UINT32)K->Flags));
      }
    }
  }

  if (Failed != 0) {
    DEBUG ((DEBUG_ERROR, "[KAT]   %lu of %lu SSE4.1 rows failed\n",
            (UINT64)Failed, (UINT64)SSE41_KAT_COUNT));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO, "[KAT]   %lu SSE4.1 rows match the Bochs oracle\n",
          (UINT64)SSE41_KAT_COUNT));
  return TRUE;
}

STATIC
VOID
KatSse41RowsEntry (
  VOID
  )
{
  KAT_BEGIN ();
  if (!KatSse41Rows ()) {
    KAT_FAIL (SSE41_KAT, "%a", "row mismatch (first five above)");
    return;
  }
  KAT_PASS (SSE41_KAT);
}

//
// The V62 per-opcode high-register table: one REX.R and one REX.B register
// form for every opcode in mSse41Table[], generated from the same Bochs oracle
// as the base row.  The runner primes the high registers the row names and
// reads its result from them; the low-register aliases are left poisoned so an
// emulator that ignores a REX bit cannot pass by accident.
//
STATIC
BOOLEAN
KatSse41HighRows (
  VOID
  )
{
  UINTN       v;
  UINTN       Failed;
  EFI_STATUS  Status;

  Failed = 0;
  DEBUG ((DEBUG_INFO, "[KAT] %lu SSE4.1 high-register rows\n",
          (UINT64)SSE41_HIGH_KAT_COUNT));
  for (v = 0; v < SSE41_HIGH_KAT_COUNT; v++) {
    CONST SSE41_KAT_ROW  *K = &mSse41HighKat[v];
    UINT8                Got[16];
    UINT32               Mxcsr;
    BOOLEAN              Mismatch;

    KAT_BEGIN ();
    EmulatorSetDecodeMode (X86_DECODE_MODE_64);
    X86SetXmm (0, (UINT8 *)K->M);
    switch (K->Form) {
      case 0:                                   // two-XMM register form
        X86SetXmm (K->Reg, (UINT8 *)K->A);
        X86SetXmm (K->Rm, (UINT8 *)K->B);
        break;
      case 3:                                   // GPR source, XMM destination
        X86SetXmm (K->Reg, (UINT8 *)K->A);
        X86SetGpr64 ((X86_GPR)K->Rm, K->Gpr);
        break;
      case 4:                                   // XMM source, GPR destination
        X86SetXmm (K->Reg, (UINT8 *)K->A);
        X86SetGpr64 ((X86_GPR)K->Rm, 0);
        break;
      default:
        Failed++;
        continue;
    }

    EmulatorSetTestMxcsr (K->Mxcsr);
    Status = EmulatorEmulateStream (K->Insn, K->InsnLen);
    Mxcsr = EmulatorGetTestMxcsr ();
    EmulatorClearTestMxcsr ();

    Mismatch = FALSE;
    if (EFI_ERROR (Status)) {
      Mismatch = TRUE;
    } else if (K->Form == 4) {
      if (X86GetGpr64 ((X86_GPR)K->Rm) != K->OutGpr) {
        Mismatch = TRUE;
      }
    } else {
      X86GetXmm (K->Reg, Got);
      if (CompareMem (Got, (VOID *)K->Out, sizeof (Got)) != 0) {
        Mismatch = TRUE;
      }
    }
    if ((Mxcsr & 0x3F) != K->Flags) {
      Mismatch = TRUE;
    }

    if (Mismatch) {
      Failed++;
      if (Failed <= 5) {
        DEBUG ((DEBUG_ERROR,
                "[KAT]   sse41 high row %lu: status=%r form=%u rex=0x%02x "
                "reg=%u rm=%u\n",
                (UINT64)v, Status, (UINT32)K->Form, (UINT32)K->Rex,
                (UINT32)K->Reg, (UINT32)K->Rm));
      }
    }
  }

  if (Failed != 0) {
    DEBUG ((DEBUG_ERROR, "[KAT]   %lu of %lu SSE4.1 high-register rows failed\n",
            (UINT64)Failed, (UINT64)SSE41_HIGH_KAT_COUNT));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO, "[KAT]   %lu SSE4.1 high-register rows match the Bochs oracle\n",
          (UINT64)SSE41_HIGH_KAT_COUNT));
  return TRUE;
}

STATIC
VOID
KatSse41HighRowsEntry (
  VOID
  )
{
  KAT_BEGIN ();
  if (!KatSse41HighRows ()) {
    KAT_FAIL (SSE41_HIGH_REGS, "%a", "row mismatch (first five above)");
    return;
  }
  KAT_PASS (SSE41_HIGH_REGS);
}

//
// The advertisement story: CPUID.01H:ECX.SSE4_1 is set for every supported
// CPU, so the emulator must recognise every opcode in the SSE4.1 set it does
// not already implement elsewhere.  The table in Emulator.c is the definition
// of that set for this driver; this KAT pins its size so a future edit that
// drops an entry (or a decoder change that stops matching one) fails at boot
// instead of at #UD time in a guest.
//
// 41 = the SSE4.1 opcodes not already implemented elsewhere:
//   14 in 0F 3A + 27 in 0F 38
// plus the SSE2 PINSRW/PEXTRW pair (66 0F C4/C5), which is counted separately.
//
STATIC
VOID
KatSse41Coverage (
  VOID
  )
{
  KAT_BEGIN ();
  if (EmulatorSse41OpcodeCount () != 43) {
    KAT_FAIL (SSE41_COVERAGE,
              "table has %lu opcodes, expected 43 (41 SSE4.1 + PINSRW/PEXTRW)",
              (UINT64)EmulatorSse41OpcodeCount ());
    return;
  }
  KAT_PASS (SSE41_COVERAGE);
}

//
// Type-4 versus Type-5 alignment (V38A: MXCSR bits 16-31 are reserved; there
// is no "MM" bit, so nothing can mask the Type-4 check).
//
//   MOVNTDQA xmm, m128   16-byte alignment required, unconditionally
//   BLENDPS  xmm, m128   16-byte alignment required, unconditionally
//   PMOVSXBW xmm, m64    no alignment requirement (Type 5)
//
// All three are encoded against [rbx+1], i.e. one byte into an aligned buffer.
//
STATIC CONST UINT8  mKatInsn_MOVNTDQA_RBX1[] = { 0x66,0x0F,0x38,0x2A,0x4B,0x01 };
STATIC CONST UINT8  mKatInsn_BLENDPS_RBX1[]  = { 0x66,0x0F,0x3A,0x0C,0x4B,0x01,0xFF };
STATIC CONST UINT8  mKatInsn_PMOVSXBW_RBX1[] = { 0x66,0x0F,0x38,0x20,0x4B,0x01 };

STATIC
VOID
KatSse41AlignMovntdqa (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  SetMem (mSse41KatBuf, sizeof (mSse41KatBuf), 0x5A);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;   // [rbx+1] via the disp8
  EmulatorSetTestMxcsr (0x1F80);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_MOVNTDQA_RBX1,
                                  sizeof (mKatInsn_MOVNTDQA_RBX1));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (SSE41_ALIGN_MOVNTDQA,
              "status=%r expected EFI_DEVICE_ERROR (MOVNTDQA needs 16-byte alignment)",
              Status);
    return;
  }
  //
  // MXCSR bit 17 is reserved (V38A), so it must not mask MOVNTDQA's
  // alignment check either - the instruction still faults.
  //
  EmulatorSetTestMxcsr (0x1F80 | BIT17);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_MOVNTDQA_RBX1,
                                  sizeof (mKatInsn_MOVNTDQA_RBX1));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (SSE41_ALIGN_MOVNTDQA,
              "status=%r with MXCSR.MM=1; MOVNTDQA alignment is unconditional",
              Status);
    return;
  }
  KAT_PASS (SSE41_ALIGN_MOVNTDQA);
}

STATIC
VOID
KatSse41AlignBlendps (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  SetMem (mSse41KatBuf, sizeof (mSse41KatBuf), 0x11);
  gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;   // [rbx+1] via the disp8
  EmulatorSetTestMxcsr (0x1F80);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_BLENDPS_RBX1,
                                  sizeof (mKatInsn_BLENDPS_RBX1));
  if (Status != EFI_DEVICE_ERROR) {
    EmulatorClearTestControlState ();
    EmulatorClearTestMxcsr ();
    KAT_FAIL (SSE41_ALIGN_BLENDPS,
              "status=%r expected EFI_DEVICE_ERROR (Type 4, MXCSR.MM=0)", Status);
    return;
  }
  //
  // V38A: MXCSR bit 17 is NOT a "mask misaligned" control - bits 16-31 are
  // reserved and real hardware has no such bit.  Setting it (the KAT can, the
  // guest cannot: LDMXCSR/FXRSTOR/XRSTOR reject it) must NOT suppress the
  // Type-4 alignment fault.  Before this fix the emulator silently lost the
  // architectural #GP here.
  //
  EmulatorSetTestMxcsr (0x1F80 | BIT17);
  Status = EmulatorEmulateStream (mKatInsn_BLENDPS_RBX1,
                                  sizeof (mKatInsn_BLENDPS_RBX1));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (SSE41_ALIGN_BLENDPS,
              "status=%r with reserved MXCSR bit 17 set (Type-4 alignment "
              "fault must still be raised)", Status);
    return;
  }
  KAT_PASS (SSE41_ALIGN_BLENDPS);
}

STATIC
VOID
KatSse41AlignPmovsxbw (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Expect[16];
  UINT8       Got[16];
  UINTN       i;

  KAT_BEGIN ();
  //
  // An unaligned m64 source is architecturally legal for PMOVSXBW: build an
  // expectation independently of the emulator (sign-extend the eight bytes).
  //
  SetMem (mSse41KatBuf, sizeof (mSse41KatBuf), 0);
  for (i = 0; i < 8; i++) {
    mSse41KatBuf[1 + i] = (UINT8)(0x80 + i);
    Expect[2 * i]     = (UINT8)(0x80 + i);
    Expect[2 * i + 1] = 0xFF;                 // sign extension
  }
  gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;   // [rbx+1] via the disp8
  EmulatorSetTestMxcsr (0x1F80);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_PMOVSXBW_RBX1,
                                  sizeof (mKatInsn_PMOVSXBW_RBX1));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (SSE41_ALIGN_PMOVSXBW,
              "status=%r (PMOVSXBW's m64 operand has no alignment requirement)",
              Status);
    return;
  }
  X86GetXmm (1, Got);
  if (CompareMem (Got, Expect, sizeof (Got)) != 0) {
    KAT_FAIL (SSE41_ALIGN_PMOVSXBW,
              "sign extension mismatch: got %02x%02x%02x%02x %02x%02x%02x%02x exp %02x%02x%02x%02x %02x%02x%02x%02x",
              Got[0], Got[1], Got[2], Got[3], Got[4], Got[5], Got[6], Got[7],
              Expect[0], Expect[1], Expect[2], Expect[3],
              Expect[4], Expect[5], Expect[6], Expect[7]);
    return;
  }
  KAT_PASS (SSE41_ALIGN_PMOVSXBW);
}

//
// PEXTRW 66 0F C5 is register-only: a memory destination must stay #UD (the
// m16 form exists only in the 66 0F 3A 15 encoding, which the table also
// implements).
//
STATIC CONST UINT8  mKatInsn_PEXTRW_C5_MEM[] = { 0x66,0x0F,0xC5,0x03,0x00 };

STATIC
VOID
KatSse41PextrwC5Mem (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  gGuestCurrent->Rbx = (UINT64)(UINTN)mSse41KatBuf;
  EmulatorSetTestMxcsr (0x1F80);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_PEXTRW_C5_MEM,
                                  sizeof (mKatInsn_PEXTRW_C5_MEM));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (SSE41_PEXTRW_C5_MEM,
              "status=%r expected EFI_UNSUPPORTED (#UD: 0F C5 has no memory form)",
              Status);
    return;
  }
  KAT_PASS (SSE41_PEXTRW_C5_MEM);
}

//
// v42 (audit E): every SSE4.1 table encoding is 66-prefixed (mandatory
// prefix).  The bare 0F 38 / 0F 3A form is UNASSIGNED and must #UD; the old
// execution path matched map+opcode only, so `0F 38 29 C1` (PCMPEQQ without
// 66) was silently executed as if prefixed.  EmuSse41Matches already rejected
// it, but that classifier is only the CR0/CR4 gate - EmuSse41 is the executor.
// An unassigned encoding surfaces as EFI_UNSUPPORTED from the dispatcher (the
// #UD exit path converts that to the guest's #UD); EMULATOR_STATUS_UD is the
// separate architectural-guard fault.
//
STATIC CONST UINT8  mKatInsn_NO66_PCMPEQQ[] = { 0x0F, 0x38, 0x29, 0xC1 };

STATIC
VOID
KatSse41No66Ud (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  //
  // Set the XMM control state so a *different* #UD reason (CR0.EM /
  // CR4.OSFXSR) cannot mask the mandatory-prefix decision.
  //
  EmulatorSetTestMxcsr (0x1F80);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_NO66_PCMPEQQ,
                                  sizeof (mKatInsn_NO66_PCMPEQQ));
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  if (Status != EFI_UNSUPPORTED) {
    KAT_FAIL (SSE41_NO_66_UD,
              "status=%r expected EFI_UNSUPPORTED (bare 0F 38 is unassigned; "
              "the dispatcher turns UNSUPPORTED into #UD)", Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (SSE41_NO_66_UD,
              "rip=0x%lx advanced but #UD must not", gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (SSE41_NO_66_UD);
}

//
// An unmasked SIMD floating-point exception must fault with #XM, leave the
// destination unmodified, and still set the MXCSR flag bit.
//
// ROUNDPS xmm1, xmm2, 0x0B: truncate (imm8[1:0]=11), suppress precision
// (imm8[3]=1).  With MXCSR.PM cleared, an inexact result is unmasked - but so
// is precision suppressed by imm8[3], so use imm8=0x03 instead (truncate, no
// suppress) and 1.5 in the source: truncation is inexact.
//
STATIC CONST UINT8  mKatInsn_ROUNDPS_TRUNC[] = { 0x66,0x0F,0x3A,0x08,0xCA,0x03 };

STATIC
VOID
KatSse41FpXm (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Before[16];
  UINT8       After[16];
  UINT32      Mxcsr;
  UINTN       i;

  KAT_BEGIN ();
  for (i = 0; i < 16; i++) {
    Before[i] = (UINT8)(0x40 + i);
  }
  X86SetXmm (1, Before);
  {
    UINT8  Src[16];
    for (i = 0; i < 4; i++) {
      Src[4 * i]     = 0x00;
      Src[4 * i + 1] = 0x00;
      Src[4 * i + 2] = 0xC0;                    // 1.5f
      Src[4 * i + 3] = 0x3F;
    }
    X86SetXmm (2, Src);
  }
  //
  // All exceptions masked except precision (bit 12 clear).
  //
  EmulatorSetTestMxcsr (0x1F80 & ~BIT12);
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_ROUNDPS_TRUNC,
                                  sizeof (mKatInsn_ROUNDPS_TRUNC));
  Mxcsr = EmulatorGetTestMxcsr ();
  EmulatorClearTestControlState ();
  EmulatorClearTestMxcsr ();
  //
  // Restore CR0 so the failure reporting below cannot inherit TS.
  //
  EmulatorClearTestControlState ();

  if (Status != EMULATOR_STATUS_XM) {
    KAT_FAIL (SSE41_FP_XM,
              "status=%r expected EMULATOR_STATUS_XM (#XM, PM unmasked)", Status);
    return;
  }
  X86GetXmm (1, After);
  if (CompareMem (Before, After, sizeof (After)) != 0) {
    KAT_FAIL (SSE41_FP_XM, "%a", "destination modified on an #XM fault");
    return;
  }
  if ((Mxcsr & BIT5) == 0) {
    KAT_FAIL (SSE41_FP_XM, "MXCSR.PE not set on an #XM fault (mxcsr=0x%x)", Mxcsr);
    return;
  }
  KAT_PASS (SSE41_FP_XM);
}

//
// pinsrq/pextrq: the REX.W forms of 66 0F 3A 22 / 16.
//
//   pinsrq xmm1, rbx, 1    66 48 0F 3A 22 CB 01
//   pextrq rbx, xmm1, 1    66 48 0F 3A 16 CB 01
//
// The old EmuPinsrd/EmuPextrd decoded both as the 32-bit form, so the 64-bit
// value was truncated to its low half, packed into lane imm8[1:0] instead of
// lane imm8[0], and read back from the wrong lane.
//
STATIC CONST UINT8  mKatInsn_PINSRQ[] = { 0x66,0x48,0x0F,0x3A,0x22,0xCB,0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRQ[] = { 0x66,0x48,0x0F,0x3A,0x16,0xCB,0x01 };

STATIC
VOID
KatSse41PinsrqPextrq (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Start[16];
  UINT8       Got[16];
  UINT64      Value;
  UINTN       i;

  KAT_BEGIN ();
  for (i = 0; i < 16; i++) {
    Start[i] = (UINT8)(0xA0 + i);
  }
  X86SetXmm (1, Start);
  Value = 0x123456789ABCDEF0ull;
  gGuestCurrent->Rbx = Value;
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_PINSRQ, sizeof (mKatInsn_PINSRQ));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (SSE41_PINSRQ_PEXTRQ, "pinsrq status=%r", Status);
    return;
  }
  X86GetXmm (1, Got);
  if (CompareMem (Got, Start, 8) != 0) {
    KAT_FAIL (SSE41_PINSRQ_PEXTRQ, "%a", "pinsrq clobbered lane 0");
    return;
  }
  {
    UINT64  Lane1;
    CopyMem (&Lane1, Got + 8, 8);
    if (Lane1 != Value) {
      KAT_FAIL (SSE41_PINSRQ_PEXTRQ,
                "pinsrq lane1=0x%lx expected 0x%lx (REX.W ignored?)",
                Lane1, Value);
      return;
    }
  }
  //
  // Read it back with pextrq into RBX.  Set RBX to a canary first so a
  // 32-bit pextrd (which would zero the upper half) is visible.
  //
  gGuestCurrent->Rbx = 0xFFFFFFFFFFFFFFFFull;
  EmulatorSetTestControlState (0, CR4_OSFXSR | BIT10);
  Status = EmulatorEmulateStream (mKatInsn_PEXTRQ, sizeof (mKatInsn_PEXTRQ));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (SSE41_PINSRQ_PEXTRQ, "pextrq status=%r", Status);
    return;
  }
  if (gGuestCurrent->Rbx != Value) {
    KAT_FAIL (SSE41_PINSRQ_PEXTRQ,
              "pextrq rbx=0x%lx expected 0x%lx (REX.W ignored?)",
              gGuestCurrent->Rbx, Value);
    return;
  }
  KAT_PASS (SSE41_PINSRQ_PEXTRQ);
}

//
// V38A: MXCSR reserved bits.  MXCSR bits 31:16 are reserved (SDM Vol. 1
// 10.2.3); LDMXCSR / FXRSTOR / XRSTOR raise #GP(0) for them, and the internal
// shadow setter is the single write point that must reject them.  A reserved
// bit - in particular bit 17, which the emulator used to treat as a
// non-architectural "mask misaligned" control - must never reach the shadow:
// the resume path loads the shadow into the live MXCSR, where a bad value
// would fault in VMX root instead of in the guest.
//
STATIC
VOID
KatXsaveMxcsrReserved (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();

  Status = XsaveSetGuestMxcsr (0x1F80 | BIT17);
  if (Status != EFI_INVALID_PARAMETER) {
    KAT_FAIL (XSAVE_MXCSR_RESERVED,
              "%a: bit 17 accepted (status=%r, expected EFI_INVALID_PARAMETER)",
              "bit17", Status);
    return;
  }
  Status = XsaveSetGuestMxcsr (0x1F80 | BIT31);
  if (Status != EFI_INVALID_PARAMETER) {
    KAT_FAIL (XSAVE_MXCSR_RESERVED,
              "%a: bit 31 accepted (status=%r)", "bit31", Status);
    return;
  }
  Status = XsaveSetGuestMxcsr (0x00010000u);          // bit 16 only
  if (Status != EFI_INVALID_PARAMETER) {
    KAT_FAIL (XSAVE_MXCSR_RESERVED,
              "%a: bit 16 accepted (status=%r)", "bit16", Status);
    return;
  }
  //
  // The architectural reset value must still be accepted (in the KAT harness
  // there is no VMXON, so a no-op EFI_UNSUPPORTED is the expected success).
  //
  Status = XsaveSetGuestMxcsr (0x1F80);
  if (Status == EFI_INVALID_PARAMETER) {
    KAT_FAIL (XSAVE_MXCSR_RESERVED,
              "%a: valid 0x1F80 rejected", "valid");
    return;
  }

  KAT_PASS (XSAVE_MXCSR_RESERVED);
}

//
// V38A: the legacy-PAE PDPT gating predicate (VmxSanitizeLegacyPdptBuffer).
//
// The exit path used to clear PDPTE reserved bits at any 32-bit CR3 below
// 3.5 GiB, i.e. it rewrote four qwords of whatever page CR3 named - guest
// memory corruption whenever that page was not the current PDPT.  The fix only
// writes after the page has been decoded as a PDPT.  These cases pin the
// accept/reject table:
//
//   * the measured Windows 11 25H2 table (PDPTE0 = P|RW|A, entries 1..3
//     absent) must be accepted and its A bit cleared;
//   * an all-zero page is a legal empty PDPT but must produce no write;
//   * a data page (four small integers) must be rejected untouched;
//   * a nonzero non-present qword, PS set, reserved 62:52 set, XD without
//     EFER.NXE, and a page-directory pointer in the MMIO hole must all be
//     rejected untouched.
//
STATIC
VOID
KatVmxPdptPredicate (
  VOID
  )
{
  UINT64  T[4];
  UINT64  Before[4];
  UINT32  Cleared;
  UINTN   i;

  KAT_BEGIN ();

  //
  // (1) A real PDPT.  0x1AE023 is P|RW|A: the CPU set A when it walked this
  // table, which is exactly why VM entry then rejected the entry, and clearing
  // bits 1-2/5-8 is what makes the state re-enterable.  Result: 0x1AE001.
  //
  T[0] = 0x00000000001AE023ULL;
  T[1] = 0;
  T[2] = 0;
  T[3] = 0;
  Cleared = 0;
  if (!VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared) || (Cleared != 1) ||
      (T[0] != 0x00000000001AE001ULL) ||
      (T[1] != 0) || (T[2] != 0) || (T[3] != 0)) {
    KAT_FAIL (VMX_PDPT_PREDICATE,
              "%a: real PDPT rejected or mis-sanitized (ok=%u cleared=%u "
              "e0=0x%lx)", "real",
              (UINT32)((Cleared != 1) ? 0 : 1), (UINT32)Cleared, T[0]);
    return;
  }

  //
  // (2) An all-zero page: legal (all entries not present) and must produce no
  // write.  Accepting it is harmless precisely because Cleared == 0.
  //
  for (i = 0; i < 4; i++) {
    T[i] = 0;
  }
  Cleared = 0xFFFFFFFFu;
  if (!VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared) || (Cleared != 0)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: zero page accepted=%u cleared=%u",
              "zero", 1, (UINT32)Cleared);
    return;
  }

  //
  // (3) A data page whose qwords happen to have bit 0 set: every base is 0 or
  // out of RAM, so it must be rejected and left byte-for-byte intact.
  //
  T[0] = 0x0000000000000021ULL;
  T[1] = 0x0000000000000002ULL;
  T[2] = 0x0000000000000003ULL;
  T[3] = 0x0000000000000004ULL;
  for (i = 0; i < 4; i++) {
    Before[i] = T[i];
  }
  if (VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: data page was accepted", "data");
    return;
  }
  for (i = 0; i < 4; i++) {
    if (T[i] != Before[i]) {
      KAT_FAIL (VMX_PDPT_PREDICATE,
                "%a: rejected page was modified (entry %lu 0x%lx -> 0x%lx)",
                "data", (UINT64)i, Before[i], T[i]);
      return;
    }
  }

  //
  // (4) PS (bit 7) is reserved in a PDPTE: a set PS means this is a PDE-shaped
  // qword in a data page, not a PDPT entry.  Must be rejected, not "fixed".
  //
  T[0] = 0x00000000001AE083ULL;           // P|PS
  T[1] = 0;
  T[2] = 0;
  T[3] = 0;
  if (VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: PS-set entry was accepted", "ps");
    return;
  }

  //
  // (5) Reserved bits 62:52 set: not a PDPTE on any MAXPHYADDR.
  //
  T[0] = 0x00100000001AE001ULL;           // bit 52
  if (VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: reserved-bits entry was accepted", "rsvd");
    return;
  }
  T[0] = 0x00000000001AE001ULL;

  //
  // (6) XD (bit 63) is reserved in a legacy-PAE PDPTE even when EFER.NXE is
  // enabled: the NX function exists in PDEs/PTEs, not in the PDPTE (SDM Vol. 3A
  // Table 4-8, "bits 2:1, 8:5, and 63:MAXPHYADDR are reserved").  The old
  // predicate accepted it with NXE=1, which is the audit's second witness.
  //
  T[0] = 0x80000000001AE001ULL;
  if (VmxSanitizeLegacyPdptBuffer (T, FALSE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: XD entry accepted with NXE=0", "xd0");
    return;
  }
  if (VmxSanitizeLegacyPdptBuffer (T, TRUE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE,
              "%a: XD entry accepted with NXE=1 (a PDPTE has no NX function)",
              "xd1");
    return;
  }

  //
  // (7) A page-directory pointer in the PCI/LAPIC MMIO hole is not RAM and
  // cannot be a page table: reject.
  //
  T[0] = 0x00000000FEE00001ULL;           // LAPIC base
  if (VmxSanitizeLegacyPdptBuffer (T, TRUE, &Cleared)) {
    KAT_FAIL (VMX_PDPT_PREDICATE, "%a: MMIO pointer was accepted", "mmio");
    return;
  }

  KAT_PASS (VMX_PDPT_PREDICATE);
}

//
// V41/A: legacy-PAE CR3 is a 32-BYTE aligned PDPT base in bits 31:5, not a
// page frame.  The audit's witness: a valid PDPT at 0x1020 maps linear 0 to
// frame 0x5000, but the walker masked CR3 with the page-frame mask, looked at
// 0x1000 and returned EFI_NO_MAPPING.  These vectors put *different* PDPTs at
// 0x1000, 0x1020, 0x17E0 and 0x1FE0 in one 4 KiB page and check that each CR3
// names its own mapping - including the transition between two PDPTs that live
// in the same page (which is also the fetch cache's CR3-key question).
//
// Tables (all inside mKatPaeRam, guest-physical base 0):
//   0x0000..0x0FFF  unused
//   0x1000 PDPT_A[0] -> PD_A        (CR3 = 0x1000)
//   0x1020 PDPT_B[0] -> PD_B        (CR3 = 0x1020)   <- the audit's table
//   0x1040 PDPT_C[0] -> PD_C        (CR3 = 0x1040)   <- same page as 0x1020
//   0x17E0 PDPT_D[0] -> PD_A
//   0x1FE0 PDPT_E[0] -> PD_C
//   0x2000 PD_A: 2-MiB page @ 0x600000
//   0x3000 PD_B: 2-MiB page @ 0x800000
//   0x4000 PD_C: 2-MiB page @ 0xA00000
//
#define KAT_PAE_PDPT_A   0x1000ULL
#define KAT_PAE_PDPT_B   0x1020ULL
#define KAT_PAE_PDPT_C   0x1040ULL
#define KAT_PAE_PDPT_D   0x17E0ULL
#define KAT_PAE_PDPT_E   0x1FE0ULL
#define KAT_PAE_FRAME_A  0x600000ULL
#define KAT_PAE_FRAME_B  0x800000ULL
#define KAT_PAE_FRAME_C  0xA00000ULL

STATIC UINT8  mKatPaeRam[0x8000] __attribute__((aligned (4096)));

STATIC
VOID
KatPaeBuild (
  OUT KAT_FAKE_RAM        *Mem,
  OUT GUEST_PAGING_STATE  *State,
  IN  UINT64               Cr3
  )
{
  UINT64  *P;

  ZeroMem (mKatPaeRam, sizeof (mKatPaeRam));
  //
  // A legacy-PAE PDPTE keeps bits 2:1 and 8:5 reserved: it carries only P,
  // PWT/PCD and the table base.  Adding R/W or U/S here would make the walk
  // (correctly) fault with #PF(RSVD) - that is the point of V41/H.
  //
  *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_A) = 0x2000 | KAT_PTE_P;
  *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_B) = 0x3000 | KAT_PTE_P;
  *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_C) = 0x4000 | KAT_PTE_P;
  *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_D) = 0x2000 | KAT_PTE_P;
  *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_E) = 0x4000 | KAT_PTE_P;
  P = (UINT64 *)(mKatPaeRam + 0x2000);
  P[0] = KAT_PAE_FRAME_A | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US | KAT_PTE_PS;
  P = (UINT64 *)(mKatPaeRam + 0x3000);
  P[0] = KAT_PAE_FRAME_B | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US | KAT_PTE_PS;
  P = (UINT64 *)(mKatPaeRam + 0x4000);
  P[0] = KAT_PAE_FRAME_C | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US | KAT_PTE_PS;

  Mem->Base     = mKatPaeRam;
  Mem->PhysBase = 0;
  Mem->Size     = sizeof (mKatPaeRam);

  ZeroMem (State, sizeof (*State));
  State->Cr0 = BIT31 | BIT16;          // PG | WP
  State->Cr3 = Cr3;
  State->Cr4 = BIT5;                   // PAE
  State->Efer = 0;                     // legacy PAE, NOT IA-32e
  State->Cpl = 0;
  State->PhysicalAddressBits = 36;
}

STATIC
VOID
KatGuestMemPaeCr3 (
  VOID
  )
{
  KAT_FAKE_RAM         Mem;
  GUEST_PAGING_STATE   State;
  UINT64               Pa;
  UINT32               Pf;
  EFI_STATUS           Status;
  UINTN                i;
  struct {
    UINT64  Cr3;
    UINT64  Frame;
  } Cases[] = {
    { KAT_PAE_PDPT_A, KAT_PAE_FRAME_A },   // PDPT at the page base
    { KAT_PAE_PDPT_B, KAT_PAE_FRAME_B },   // the audit's 0x1020 witness
    { KAT_PAE_PDPT_C, KAT_PAE_FRAME_C },   // 0x1040: same page as 0x1020
    { KAT_PAE_PDPT_D, KAT_PAE_FRAME_A },   // 0x17E0
    { KAT_PAE_PDPT_E, KAT_PAE_FRAME_C },   // 0x1FE0
  };

  KAT_BEGIN ();
  for (i = 0; i < ARRAY_SIZE (Cases); i++) {
    KatPaeBuild (&Mem, &State, Cases[i].Cr3);
    Pa = 0;
    Pf = 0;
    Status = GuestMemoryWalk4Level (&State, 0, GuestMemRead,
                                      KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
    if (EFI_ERROR (Status) || (Pa != Cases[i].Frame)) {
      KAT_FAIL (GUESTMEM_PAE_CR3,
                "cr3=0x%lx status=%r pa=0x%lx expected 0x%lx (legacy PAE CR3 "
                "must use bits 31:5, not the page-frame mask)",
                Cases[i].Cr3, Status, Pa, Cases[i].Frame);
      return;
    }
  }

  //
  // The transition: two 32-byte-aligned PDPTs inside one 4 KiB page must
  // produce two DIFFERENT translations.  (The fetch cache keys CR3 with the
  // low 12 bits preserved - VMX_FETCH_PHYS_MASK is 36 bits - so it does not
  // alias them; this pins the walker half and the KAT below pins the key.)
  //
  KatPaeBuild (&Mem, &State, KAT_PAE_PDPT_B);
  Status = GuestMemoryWalk4Level (&State, 0, GuestMemRead,
                                  KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
  if (EFI_ERROR (Status) || (Pa != KAT_PAE_FRAME_B)) {
    KAT_FAIL (GUESTMEM_PAE_CR3, "transition 0x1020 status=%r pa=0x%lx", Status, Pa);
    return;
  }
  State.Cr3 = KAT_PAE_PDPT_C;
  Status = GuestMemoryWalk4Level (&State, 0, GuestMemRead,
                                  KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
  if (EFI_ERROR (Status) || (Pa != KAT_PAE_FRAME_C)) {
    KAT_FAIL (GUESTMEM_PAE_CR3,
              "transition 0x1040 status=%r pa=0x%lx (a second PDPT in the "
              "same page must translate differently)", Status, Pa);
    return;
  }

  //
  // Fetch-cache CR3 key: a fill for 0x1020 must not hit for 0x1040 even
  // though both PDPTs live in the same 4 KiB page.
  //
  {
    UINTN   Cpu = VmxGetCurrentCpuIndex ();
    UINT64  Phys = 0;

    if (Cpu >= SSE42HV_MAX_VCPU) {
      Cpu = 0;
    }
    VmxFetchCacheInit ();
    VmxFetchCacheSetUsable (TRUE);
    VmxFetchCacheFill (Cpu, KAT_PAE_PDPT_B, BIT5, 0, 0, KAT_PAE_FRAME_B);
    if (VmxFetchCacheLookup (Cpu, KAT_PAE_PDPT_B, BIT5, 0, 0, &Phys) != TRUE) {
      VmxFetchCacheSetUsable (FALSE);
      KAT_FAIL (GUESTMEM_PAE_CR3, "%a", "fetch cache did not hit its own entry");
      return;
    }
    if (VmxFetchCacheLookup (Cpu, KAT_PAE_PDPT_C, BIT5, 0, 0, &Phys) != FALSE) {
      VmxFetchCacheSetUsable (FALSE);
      KAT_FAIL (GUESTMEM_PAE_CR3,
                "fetch cache aliased CR3 0x1020 and 0x1040 (pa=0x%lx): the "
                "CR3 key must keep bits 11:5", Phys);
      return;
    }
    VmxFetchCacheSetUsable (FALSE);
  }

  KAT_PASS (GUESTMEM_PAE_CR3);
}

//
// V41/H: a legacy-PAE PDPTE has no NX function and keeps bits 8:5 reserved.
// The audit's witnesses: a present PDPTE with bit 5 (A) set was accepted, and
// bit 63 was accepted when EFER.NXE=1.  Both must fault #PF(RSVD).
//
STATIC
VOID
KatGuestMemPaePdpteRsvd (
  VOID
  )
{
  KAT_FAKE_RAM         Mem;
  GUEST_PAGING_STATE   State;
  UINT64               Pa;
  UINT32               Pf;
  EFI_STATUS           Status;
  UINTN                i;
  struct {
    UINT64  Entry;
    UINT64  Efer;
    const char *Why;
  } Cases[] = {
    { (0x3000 | KAT_PTE_P | 0x020ULL), 0,     "bit 5 (A) set" },
    { (0x3000 | KAT_PTE_P | 0x040ULL), 0,     "bit 6 (D) set" },
    { (0x3000 | KAT_PTE_P | 0x100ULL), 0,     "bit 8 (G) set" },
    { (0x8000000000300001ULL),         BIT11, "bit 63 with EFER.NXE=1" },
    { (0x8000000000300001ULL),         0,     "bit 63 with NXE=0" },
  };

  KAT_BEGIN ();
  for (i = 0; i < ARRAY_SIZE (Cases); i++) {
    KatPaeBuild (&Mem, &State, KAT_PAE_PDPT_B);
    State.Efer = Cases[i].Efer;
    *(UINT64 *)(mKatPaeRam + KAT_PAE_PDPT_B) = Cases[i].Entry;
    Pa = 0;
    Pf = 0;
    Status = GuestMemoryWalk4Level (&State, 0, GuestMemRead,
                                    KatFakeRead, KatFakeOr64, &Mem, &Pa, &Pf);
    if ((Status != EFI_NO_MAPPING) || ((Pf & PFEC_RSVD) == 0)) {
      KAT_FAIL (GUESTMEM_PAE_PDPTE_RSVD,
                "%a: status=%r pf=0x%x (a reserved PDPTE bit must #PF(RSVD))",
                Cases[i].Why, Status, Pf);
      return;
    }
  }
  KAT_PASS (GUESTMEM_PAE_PDPTE_RSVD);
}

//
// V41/B: A/D update race.  The audit's witness: a user-readable leaf mapping
// frame 0x5000 is replaced during the A-bit callback by a supervisor-only
// mapping of 0x6000; the walker returned success and physical 0x6000 to a
// CPL-3 access.  The compare-and-exchange must notice the replacement and
// restart, so the re-validated (supervisor-only) entry faults instead.
//
typedef struct {
  KAT_FAKE_RAM  Mem;
  UINT64        RaceAddr;        // physical address of the entry to replace
  UINT64        ReplaceWith;     // value installed by the "other vCPU"
  BOOLEAN       ReplaceEnabled;
  BOOLEAN       Replaced;
  UINT32        Updates;         // A/D update attempts, for the evidence line
} KAT_RACE_RAM;

STATIC
EFI_STATUS
EFIAPI
KatRaceRead (
  IN  VOID    *Context,
  IN  UINT64   PhysicalAddress,
  OUT VOID    *Buffer,
  IN  UINTN    Length
  )
{
  KAT_RACE_RAM  *R = (KAT_RACE_RAM *)Context;
  return KatFakeRead (&R->Mem, PhysicalAddress, Buffer, Length);
}

STATIC
EFI_STATUS
EFIAPI
KatRaceOr64 (
  IN  VOID     *Context,
  IN  UINT64    PhysicalAddress,
  IN  UINT64    Expected,
  IN  UINT64    Bits,
  OUT UINT64   *Observed,
  OUT BOOLEAN  *Applied
  )
{
  KAT_RACE_RAM  *R = (KAT_RACE_RAM *)Context;
  UINT64        *Slot;

  if (PhysicalAddress < R->Mem.PhysBase ||
      (PhysicalAddress - R->Mem.PhysBase) + sizeof (*Slot) > R->Mem.Size) {
    return EFI_DEVICE_ERROR;
  }
  Slot = (UINT64 *)(R->Mem.Base + (UINTN)(PhysicalAddress - R->Mem.PhysBase));
  R->Updates++;

  if (R->ReplaceEnabled && !R->Replaced &&
      (PhysicalAddress == R->RaceAddr) && (*Slot == Expected)) {
    *Slot = R->ReplaceWith;
    R->Replaced = TRUE;
    *Observed   = *Slot;
    *Applied    = FALSE;
    return EFI_SUCCESS;
  }
  if (*Slot != Expected) {
    *Observed = *Slot;
    *Applied  = FALSE;
    return EFI_SUCCESS;
  }
  *Slot     |= Bits;
  *Observed  = *Slot;
  *Applied   = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
KatGuestMemAdReplacePerms (
  VOID
  )
{
  KAT_RACE_RAM         R;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  ZeroMem (&R, sizeof (R));
  KatGuestMemSetup (&R.Mem, &State);
  State.Cpl = 3;                                  // the audit's CPL-3 access
  R.RaceAddr      = KAT_FAKE_PHYS_BASE + 0x3008;  // PT[1]
  R.ReplaceWith   = (KAT_FAKE_PHYS_BASE + 0x6000) | KAT_PTE_P | KAT_PTE_RW;
  R.ReplaceEnabled = TRUE;

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemRead,
                                    KatRaceRead, KatRaceOr64, &R, &Pa, &Pf);
  if (Status != EFI_NO_MAPPING) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_PERMS,
              "status=%r pa=0x%lx: a replacement that revoked U/S must be "
              "re-validated (the old code returned the new frame)", Status, Pa);
    return;
  }
  if ((Pf & (PFEC_PRESENT | PFEC_USER)) != (PFEC_PRESENT | PFEC_USER)) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_PERMS,
              "pf=0x%x expected present|user after the supervisor-only "
              "replacement", Pf);
    return;
  }
  if (!R.Replaced) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_PERMS, "%a", "the race never fired");
    return;
  }
  KAT_PASS (GUESTMEM_AD_REPLACE_PERMS);
}

STATIC
VOID
KatGuestMemAdReplaceP0 (
  VOID
  )
{
  KAT_RACE_RAM         R;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  ZeroMem (&R, sizeof (R));
  KatGuestMemSetup (&R.Mem, &State);
  R.RaceAddr       = KAT_FAKE_PHYS_BASE + 0x3008;
  R.ReplaceWith    = 0;                            // P = 0
  R.ReplaceEnabled = TRUE;

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemRead,
                                    KatRaceRead, KatRaceOr64, &R, &Pa, &Pf);
  if ((Status != EFI_NO_MAPPING) || ((Pf & PFEC_PRESENT) != 0)) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_P0,
              "status=%r pa=0x%lx pf=0x%x: a concurrent P=0 must fault "
              "not-present", Status, Pa, Pf);
    return;
  }
  KAT_PASS (GUESTMEM_AD_REPLACE_P0);
}

STATIC
VOID
KatGuestMemAdReplace2M (
  VOID
  )
{
  KAT_RACE_RAM         R;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  ZeroMem (&R, sizeof (R));
  KatGuestMemSetup (&R.Mem, &State);
  //
  // Replace the PDE while its A bit is being set: the entry becomes a 2-MiB
  // page mapping frame 2 MiB, so the restarted walk must translate 0x1000 to
  // 0x201000 - not to the old 4-KiB leaf's frame.
  //
  R.RaceAddr       = KAT_FAKE_PHYS_BASE + 0x2000;   // PD[0]
  R.ReplaceWith    = 0x200000ULL | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US | KAT_PTE_PS;
  R.ReplaceEnabled = TRUE;

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemRead,
                                    KatRaceRead, KatRaceOr64, &R, &Pa, &Pf);
  if (EFI_ERROR (Status) || (Pa != 0x201000ULL)) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_2M,
              "status=%r pa=0x%lx expected 0x201000 (page-size change must be "
              "re-walked, not mixed with the 4-KiB walk)", Status, Pa);
    return;
  }
  KAT_PASS (GUESTMEM_AD_REPLACE_2M);
}

STATIC
VOID
KatGuestMemAdReplaceNx (
  VOID
  )
{
  KAT_RACE_RAM         R;
  GUEST_PAGING_STATE   State;
  UINT64               Pa = 0;
  UINT32               Pf = 0;
  EFI_STATUS           Status;

  KAT_BEGIN ();
  ZeroMem (&R, sizeof (R));
  KatGuestMemSetup (&R.Mem, &State);
  State.Efer |= BIT11;                             // EFER.NXE
  R.RaceAddr       = KAT_FAKE_PHYS_BASE + 0x3008;   // PT[1]
  R.ReplaceWith    = (KAT_FAKE_PHYS_BASE + 0x5000) | KAT_PTE_P | KAT_PTE_RW |
                     KAT_PTE_US | (1ULL << 63);
  R.ReplaceEnabled = TRUE;

  Status = GuestMemoryWalk4Level (&State, 0x1000, GuestMemExecute,
                                    KatRaceRead, KatRaceOr64, &R, &Pa, &Pf);
  if ((Status != EFI_NO_MAPPING) || ((Pf & PFEC_INSTR) == 0)) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_NX,
              "status=%r pa=0x%lx pf=0x%x: an NX bit set concurrently must "
              "fault on the re-walk", Status, Pa, Pf);
    return;
  }
  KAT_PASS (GUESTMEM_AD_REPLACE_NX);
}

//
// V41/B (cross-page): the A/D race on the SECOND page of a two-page store.
// The write preflight walks both pages without A/D writes, then the commit
// loop walks page 0x1000 (writes 8 bytes), walks page 0x2000 and is told its
// leaf was replaced: it must restart and put those 8 bytes in the NEW frame,
// not in the frame the obsolete entry named and not back on page 0x1000.
//
STATIC
VOID
KatGuestMemAdReplaceXpage (
  VOID
  )
{
  KAT_RACE_RAM         R;
  GUEST_PAGING_STATE   State;
  UINT8                Data[16];
  UINT64               FaultLa = 0;
  UINT32               Pf = 0;
  UINT64               *Pt;
  UINT8                *F5000;
  UINT8                *F6000;
  UINT8                *F7000;
  EFI_STATUS           Status;
  UINTN                i;

  KAT_BEGIN ();
  ZeroMem (&R, sizeof (R));
  KatGuestMemSetup (&R.Mem, &State);
  Pt = (UINT64 *)(mKatPageRam + 0x3000);
  Pt[2] = (KAT_FAKE_PHYS_BASE + 0x7000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;
  F5000 = mKatPageRam + 0x5000;
  F6000 = mKatPageRam + 0x6000;
  F7000 = mKatPageRam + 0x7000;
  SetMem (F5000, 0x1000, 0x00);
  SetMem (F6000, 0x1000, 0x00);
  SetMem (F7000, 0x1000, 0x00);
  for (i = 0; i < sizeof (Data); i++) {
    Data[i] = (UINT8)(0x11 + i);
  }

  R.RaceAddr       = KAT_FAKE_PHYS_BASE + 0x3010;   // PT[2]
  R.ReplaceWith    = (KAT_FAKE_PHYS_BASE + 0x6000) | KAT_PTE_P | KAT_PTE_RW | KAT_PTE_US;
  R.ReplaceEnabled = TRUE;

  Status = GuestMemoryWriteLinearEx (&State, 0x1FF8, Data, sizeof (Data),
                                     KatRaceRead, KatFakeWrite, KatRaceOr64,
                                     &R, &Pf, &FaultLa);
  if (EFI_ERROR (Status)) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_XPAGE,
              "status=%r pf=0x%x fault_la=0x%lx", Status, Pf, FaultLa);
    return;
  }
  if (!R.Replaced) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_XPAGE, "%a", "the cross-page race never fired");
    return;
  }
  if (CompareMem (F5000 + 0xFF8, Data, 8) != 0) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_XPAGE,
              "%a", "the first page's 8 bytes are not in frame 0x5000");
    return;
  }
  if (CompareMem (F6000, Data + 8, 8) != 0) {
    KAT_FAIL (GUESTMEM_AD_REPLACE_XPAGE,
              "%a", "the second page's 8 bytes are not in the replacement frame "
              "0x6000 (the restarted walk must use the new entry)");
    return;
  }
  for (i = 0; i < 8; i++) {
    if (F7000[i] != 0) {
      KAT_FAIL (GUESTMEM_AD_REPLACE_XPAGE,
                "%a", "the replaced (obsolete) frame 0x7000 was written");
      return;
    }
  }
  KAT_PASS (GUESTMEM_AD_REPLACE_XPAGE);
}

//
// V41/C: the XSAVE legacy-region layout.  Two independent decisions:
//   * x87 pointer format follows the instruction's REX.W: XSAVE (no REX.W)
//     writes 32-bit FIP at 0x08, FCS 0x0C, FDP 0x10, FDS 0x14; XSAVE64 writes
//     64-bit FIP at 0x08 and FDP at 0x10.  The audit's witness: FDP
//     0x55667788 appeared at 0x0C and 0x10 was zero.
//   * XMM8..XMM15 exist only in 64-bit mode: XSAVE (no REX.W) in 64-bit mode
//     still writes 0x120..0x19F, outside 64-bit mode it writes only 0x80 bytes.
//
// The XSAVE64/XRSTOR64 arrays are declared at the top of this file (v61), so
// the XSAVEOPT KAT earlier in the file can use the same encodings.


STATIC
VOID
KatXsaveLegacyFdp (
  VOID
  )
{
  IA32_FX_BUFFER  Saved __attribute__((aligned (16)));
  IA32_FX_BUFFER  Fx __attribute__((aligned (16)));
  IA32_FX_BUFFER  Pre __attribute__((aligned (16)));
  EFI_STATUS      Status;
  UINT64          *Bv;
  UINT8           Rex;
  UINT8           Mode;
  UINT64          DirtyFip;
  UINT64          DirtyFdp;
  UINTN           Pass;
  UINTN           i;

  KAT_BEGIN ();
  //
  // The pointer-format checks must not depend on the execution mode a previous
  // KAT (or the firmware) left in the per-CPU decode slot: pin long mode for
  // the whole vector, and pin it again after the 32-bit sub-check.  V41/C.
  //
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  KatXsaveSetXcr0_3 ();
  VmxFxSave64 (&Saved);

  //
  // Install a known 64-bit FPU image: FIP = 0x12345678, FDP = 0x155667788
  // (above 4 GiB), valid MXCSR.
  //
  ZeroMem (&Fx, sizeof (Fx));
  *(UINT16 *)(Fx.Buffer + 0x00) = 0x037F;          // FCW
  *(UINT32 *)(Fx.Buffer + 0x18) = 0x1F80;          // MXCSR
  *(UINT64 *)(Fx.Buffer + 0x08) = 0x12345678ULL;   // FIP
  *(UINT64 *)(Fx.Buffer + 0x10) = 0x155667788ULL;  // FDP
  VmxFxRestore64 (&Fx);

  //
  // Prove the architecture accepted the image before the emulated instruction
  // is judged: read the live FPU back with FXSAVE64 and report a truncated
  // image as a *precondition* failure.  Without this, a 32-bit-form
  // save/restore of the live FPU (an interrupt handler, a firmware thunk)
  // between here and the XSAVE looks exactly like an XSAVE64 layout defect.
  //
  VmxFxSave64 (&Pre);
  if ((*(UINT64 *)(Pre.Buffer + 0x08) != 0x12345678ULL) ||
      (*(UINT64 *)(Pre.Buffer + 0x10) != 0x155667788ULL)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP,
              "precondition: FXSAVE64 after FXRSTOR64 reads fip=0x%lx "
              "fdp=0x%lx (expected 0x12345678/0x155667788) - the live FPU "
              "image was truncated before XSAVE64 ran",
              *(UINT64 *)(Pre.Buffer + 0x08), *(UINT64 *)(Pre.Buffer + 0x10));
    return;
  }

  //
  // (1) XSAVE (REX.W = 0): 32-bit x87 layout.
  //
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 24);
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 1;                          // RFBM = x87
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP, "XSAVE status=%r", Status);
    return;
  }
  if ((*(UINT32 *)(mKatXsaveArea + 0x08) != 0x12345678UL) ||
      (*(UINT32 *)(mKatXsaveArea + 0x10) != 0x55667788UL) ||
      (*(UINT32 *)(mKatXsaveArea + 0x0C) != 0) ||
      (*(UINT32 *)(mKatXsaveArea + 0x14) != 0)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP,
              "32-bit form: fip=0x%x fcs=0x%x fdp=0x%x fds=0x%x (expected "
              "0x12345678/0/0x55667788/0: FDP belongs at 0x10, not 0x0C)",
              *(UINT32 *)(mKatXsaveArea + 0x08), *(UINT32 *)(mKatXsaveArea + 0x0C),
              *(UINT32 *)(mKatXsaveArea + 0x10), *(UINT32 *)(mKatXsaveArea + 0x14));
    return;
  }

  //
  // (2) XSAVE64 (REX.W = 1): 64-bit x87 layout, full pointer preserved.
  //
  // Re-read the live FPU immediately before the save.  The window since the
  // FXRSTOR64 above includes the whole 32-bit-form sub-check; a firmware FPU
  // context save delivered in that window truncates FDP[63:32] and the
  // XSAVE64 result would otherwise be blamed on the emulator's layout.
  //
  VmxFxSave64 (&Pre);
  if ((*(UINT64 *)(Pre.Buffer + 0x08) != 0x12345678ULL) ||
      (*(UINT64 *)(Pre.Buffer + 0x10) != 0x155667788ULL)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP,
              "precondition before XSAVE64: FXSAVE64 reads fip=0x%lx "
              "fdp=0x%lx (expected 0x12345678/0x155667788) - the live FPU "
              "image was truncated while the test was setting up",
              *(UINT64 *)(Pre.Buffer + 0x08), *(UINT64 *)(Pre.Buffer + 0x10));
    return;
  }
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 24);
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE64_RBX, sizeof (mKatInsn_XSAVE64_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP, "XSAVE64 status=%r", Status);
    return;
  }
  EmulatorGetLastDecodeInfo (&Rex, &Mode);
  if ((*(UINT64 *)(mKatXsaveArea + 0x08) != 0x12345678ULL) ||
      (*(UINT64 *)(mKatXsaveArea + 0x10) != 0x155667788ULL)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP,
              "64-bit form: fip=0x%lx fdp=0x%lx (expected 0x12345678/"
              "0x155667788) rex=0x%02x mode=%u fcs@0x0c=0x%x fds@0x14=0x%x",
              *(UINT64 *)(mKatXsaveArea + 0x08),
              *(UINT64 *)(mKatXsaveArea + 0x10),
              (UINT32)Rex, (UINT32)Mode,
              *(UINT32 *)(mKatXsaveArea + 0x0C),
              *(UINT32 *)(mKatXsaveArea + 0x14));
    return;
  }

  //
  // (3) XMM8..XMM15: written in 64-bit mode even without REX.W.
  //
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 24);
  {
    UINT8  Pat[16];
    for (UINTN i = 0; i < 16; i++) {
      Pat[i] = (UINT8)(0x80 + i);
    }
    ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
    X86SetXmm (8, Pat);                            // after the zeroing!
    gGuestCurrent->Rax = 2;                        // RFBM = SSE
    gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
    gGuestCurrent->OrigRip = 0x1000;
    EmulatorSetTestControlState (0, CR4_OSXSAVE);
    Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
    EmulatorClearTestControlState ();
    if (EFI_ERROR (Status)) {
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP, "XSAVE(mask=2) status=%r", Status);
      return;
    }
    if (CompareMem (mKatXsaveArea + 0x120, Pat, 16) != 0) {
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP,
                "%a", "XMM8 not written in 64-bit mode with REX.W=0");
      return;
    }
  }

  //
  // (3b) 32-bit mode: XMM8..XMM15 are not part of the area at all and must not
  //      be written.  The area must be addressable with 32-bit addressing for
  //      this sub-check (a DXE image is below 4 GiB on these rigs).
  //
  if ((UINT64)(UINTN)mKatXsaveArea < 0x100000000ULL) {
    UINT8  Pat[16];

    for (UINTN i = 0; i < 16; i++) {
      Pat[i] = (UINT8)(0x80 + i);
    }
    SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
    ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 24);
    ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
    X86SetXmm (8, Pat);
    gGuestCurrent->Rax = 2;
    gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
    gGuestCurrent->OrigRip = 0x1000;
    EmulatorSetDecodeMode (X86_DECODE_MODE_32);
    EmulatorSetTestControlState (0, CR4_OSXSAVE);
    Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
    EmulatorClearTestControlState ();
    EmulatorSetDecodeMode (X86_DECODE_MODE_64);
    if (EFI_ERROR (Status)) {
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP, "32-bit-mode XSAVE status=%r", Status);
      return;
    }
    for (i = 0; i < 0x80; i++) {
      if (mKatXsaveArea[0x120 + i] != KAT_XSAVE_SENTINEL) {
        VmxFxRestore64 (&Saved);
        KAT_FAIL (XSAVE_LEGACY_FDP,
                  "%a", "XSAVE in 32-bit mode wrote XMM8..XMM15 bytes 0x120..0x19F");
        return;
      }
    }
  }

  VmxFxRestore64 (&Saved);

  //
  // (4) XRSTOR with a 32-bit-form area: FDP must come from 0x10, not 0x0C
  //     (the audit's nonzero-FCS/FDS witness).  Read the live state back.
  //
  VmxFxSave64 (&Saved);
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), 0);
  Bv = (UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  *Bv = 0x1;                                       // x87 present
  *(UINT32 *)(mKatXsaveArea + 0x00) = 0x037F;      // FCW
  *(UINT32 *)(mKatXsaveArea + 0x08) = 0xAAAAAAAAUL; // FIP
  *(UINT32 *)(mKatXsaveArea + 0x0C) = 0xBBBBUL;     // FCS (must be ignored)
  *(UINT32 *)(mKatXsaveArea + 0x10) = 0x55667788UL; // FDP
  *(UINT32 *)(mKatXsaveArea + 0x14) = 0xCCCCUL;     // FDS (must be ignored)
  *(UINT32 *)(mKatXsaveArea + 0x18) = 0x1F80;       // MXCSR
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 1;
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_RBX, sizeof (mKatInsn_XRSTOR_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP, "XRSTOR status=%r", Status);
    return;
  }
  VmxFxSave64 (&Fx);
  if ((*(UINT32 *)(Fx.Buffer + 0x08) != 0xAAAAAAAAUL) ||
      (*(UINT32 *)(Fx.Buffer + 0x10) != 0x55667788UL)) {
    VmxFxRestore64 (&Saved);
    KAT_FAIL (XSAVE_LEGACY_FDP,
              "XRSTOR 32-bit form: live fip=0x%x fdp=0x%x (expected "
              "0xAAAAAAAA/0x55667788: FDP is at 0x10, FCS/FDS are ignored)",
              *(UINT32 *)(Fx.Buffer + 0x08), *(UINT32 *)(Fx.Buffer + 0x10));
    return;
  }
  VmxFxRestore64 (&Saved);

  //
  // (5) XRSTOR64: the 64-bit form restores a full 64-bit FIP/FDP.
  //
  //     In 64-bit mode both fields hold LINEAR ADDRESSES.  Intel implements
  //     FIP as a 48-bit register that is sign-extended into the 64-bit save
  //     image and truncated on restore (the Xen xstate probe and LLDB's
  //     x86-64-fp-write test both document this), so a non-canonical pattern
  //     is not an address the architecture can hold.  Measured on an Intel
  //     i7-4790: FXRSTOR64 of FIP=0x1122334455667788 followed by FXSAVE64
  //     reads back 0x0000334455667788.  The old vector therefore asserted an
  //     artefact of the host's FXSAVE implementation, not the architecture.
  //     Bochs round-trips any 64-bit pattern, which is why this check passed there
  //     and failed on the first board.
  //
  //     Use canonical addresses above 4 GiB (bit 32 set, bits 63:47 clear):
  //     0x00000001_12345678 for FIP and 0x00000001_55667788 for FDP.  Both
  //     still exercise the upper 32 bits of their fields, but they are values
  //     the architecture can represent.  Restore the area twice, each time
  //     after installing a DIFFERENT known live image, and require the area's
  //     values on both passes: a restore that did nothing reads the dirty
  //     value back, and the result cannot depend on whatever the preceding
  //     code left in the FPU.  That two-state property is the determinism the
  //     old vector lacked.
  //
  VmxFxSave64 (&Saved);
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  for (Pass = 0; Pass < 2; Pass++) {
    //
    // Dirty, canonical, and different per pass.  The XRSTOR64 below must
    // replace every one of these fields from the area.
    //
    DirtyFip = (Pass == 0) ? 0x000000002DEADBEEULL : 0x000000003EEDFACEULL;
    DirtyFdp = (Pass == 0) ? 0x000000002CAFEBABULL : 0x00000000300DBAADULL;
    ZeroMem (&Fx, sizeof (Fx));
    *(UINT16 *)(Fx.Buffer + 0x00) = 0x037F;
    *(UINT32 *)(Fx.Buffer + 0x18) = 0x1F80;
    *(UINT64 *)(Fx.Buffer + 0x08) = DirtyFip;
    *(UINT64 *)(Fx.Buffer + 0x10) = DirtyFdp;
    VmxFxRestore64 (&Fx);
    VmxFxSave64 (&Pre);
    if ((*(UINT64 *)(Pre.Buffer + 0x08) != DirtyFip) ||
        (*(UINT64 *)(Pre.Buffer + 0x10) != DirtyFdp)) {
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP,
                "precondition (XRSTOR64 pass %u): FXSAVE64 after FXRSTOR64 "
                "reads fip=0x%lx fdp=0x%lx (expected 0x%lx/0x%lx) - the host "
                "cannot install a canonical 64-bit pointer",
                (UINT32)Pass,
                *(UINT64 *)(Pre.Buffer + 0x08), *(UINT64 *)(Pre.Buffer + 0x10),
                DirtyFip, DirtyFdp);
      return;
    }

    SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), 0);
    Bv = (UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
    *Bv = 0x1;
    *(UINT32 *)(mKatXsaveArea + 0x00) = 0x037F;
    *(UINT64 *)(mKatXsaveArea + 0x08) = 0x0000000112345678ULL;
    *(UINT64 *)(mKatXsaveArea + 0x10) = 0x0000000155667788ULL;
    *(UINT32 *)(mKatXsaveArea + 0x18) = 0x1F80;
    ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
    gGuestCurrent->Rax = 1;
    gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
    gGuestCurrent->OrigRip = 0x1000;
    EmulatorSetTestControlState (0, CR4_OSXSAVE);
    Status = EmulatorEmulateStream (mKatInsn_XRSTOR64_RBX,
                                    sizeof (mKatInsn_XRSTOR64_RBX));
    EmulatorClearTestControlState ();
    if (EFI_ERROR (Status)) {
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP, "XRSTOR64 pass %u status=%r",
                (UINT32)Pass, Status);
      return;
    }
    VmxFxSave64 (&Fx);
    if ((*(UINT64 *)(Fx.Buffer + 0x08) != 0x0000000112345678ULL) ||
        (*(UINT64 *)(Fx.Buffer + 0x10) != 0x0000000155667788ULL)) {
      UINT8  Rex = 0;
      UINT8  Mode = 0xFF;

      EmulatorGetLastDecodeInfo (&Rex, &Mode);
      VmxFxRestore64 (&Saved);
      KAT_FAIL (XSAVE_LEGACY_FDP,
                "XRSTOR64 pass %u: live fip=0x%lx fdp=0x%lx (canonical "
                "64-bit pointers above 4 GiB must round-trip; last decode "
                "rex=0x%02x mode=%u)",
                (UINT32)Pass,
                *(UINT64 *)(Fx.Buffer + 0x08),
                *(UINT64 *)(Fx.Buffer + 0x10),
                (UINT32)Rex, (UINT32)Mode);
      return;
    }
    DEBUG ((DEBUG_INFO,
            "[KAT] XSAVE_LEGACY_FDP XRSTOR64 pass %u: fip=0x%lx fdp=0x%lx\n",
            (UINT32)Pass,
            *(UINT64 *)(Fx.Buffer + 0x08),
            *(UINT64 *)(Fx.Buffer + 0x10)));
  }
  VmxFxRestore64 (&Saved);
  KAT_PASS (XSAVE_LEGACY_FDP);
}

//
// V41/D: XSAVE/XRSTOR with RFBM = 0 must access ONLY the XSAVE header.
// Native XSAVE64/XRSTOR64 with mask zero succeed with the legacy 512 bytes in
// a PROT_NONE page.  The access log is the observable form of that contract.
//
STATIC
VOID
KatXsaveMaskZeroAccess (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       i;
  UINT8       A;

  KAT_BEGIN ();
  KatXsaveSetXcr0_3 ();

  //
  // (1) XSAVE mask = 0: read+write XSTATE_BV only; no legacy access.
  //
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0;                          // RFBM = 0
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  XsaveTestAccessLogReset ();
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
  EmulatorClearTestControlState ();
  XsaveTestAccessLogStop ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_MASK_ZERO_ACCESS, "XSAVE mask=0 status=%r", Status);
    return;
  }
  for (i = 0; i < 0x200; i++) {
    if (XsaveTestAccessLogGet (i) != 0) {
      KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
                "XSAVE mask=0 touched offset 0x%lx of the legacy region",
                (UINT64)i);
      return;
    }
  }
  for (i = 0x200; i < 0x208; i++) {
    A = XsaveTestAccessLogGet (i);
    if ((A & (XSAVE_ACCESS_READ | XSAVE_ACCESS_WRITE)) !=
        (XSAVE_ACCESS_READ | XSAVE_ACCESS_WRITE)) {
      KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
                "XSAVE mask=0 did not read+write XSTATE_BV at 0x%lx (log=0x%x)",
                (UINT64)i, (UINT32)A);
      return;
    }
  }
  for (i = 0x208; i < 0x240; i++) {
    if (XsaveTestAccessLogGet (i) != 0) {
      KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
                "XSAVE mask=0 touched header offset 0x%lx (only XSTATE_BV may "
                "be written)", (UINT64)i);
      return;
    }
  }

  //
  // (2) XRSTOR mask = 0 with a valid (all-zero) header and poisoned legacy
  //     bytes: only the header may be read.  A poisoned MXCSR in the legacy
  //     region proves the region is not even validated (let alone loaded).
  //
  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  ZeroMem (mKatXsaveArea + KAT_XSAVE_BV_OFF, 24);  // XSTATE_BV + XCOMP_BV + 16..23
  *(UINT32 *)(mKatXsaveArea + 0x18) = 0xDEAD0000UL; // illegal MXCSR (poison)
  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 0;                          // restore mask = 0
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  XsaveTestAccessLogReset ();
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XRSTOR_RBX, sizeof (mKatInsn_XRSTOR_RBX));
  EmulatorClearTestControlState ();
  XsaveTestAccessLogStop ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
              "XRSTOR mask=0 status=%r (a legal mask-zero restore must not "
              "read or validate the legacy region)", Status);
    return;
  }
  for (i = 0; i < 0x200; i++) {
    if (XsaveTestAccessLogGet (i) != 0) {
      KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
                "XRSTOR mask=0 touched offset 0x%lx of the legacy region",
                (UINT64)i);
      return;
    }
  }
  for (i = 0x200; i < 0x218; i++) {
    if ((XsaveTestAccessLogGet (i) & XSAVE_ACCESS_READ) == 0) {
      KAT_FAIL (XSAVE_MASK_ZERO_ACCESS,
                "XRSTOR mask=0 did not read header byte 0x%lx (XSTATE_BV/"
                "XCOMP_BV validation)", (UINT64)i);
      return;
    }
  }

  KAT_PASS (XSAVE_MASK_ZERO_ACCESS);
}

//
// V41/E: XSAVE writes ONLY the XSTATE_BV field of the header.  The audit's
// witness: header bytes 520..575 (= XCOMP_BV and the reserved tail, offsets
// 0x208..0x23F) held 0xA5 and became 0; native preserves byte 520.  Zeroing
// that tail also hid an invalid (compacted-form) area from a later XRSTOR.
//
STATIC
VOID
KatXsaveHeaderPreserve (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      OldBv;
  UINT64      NewBv;
  UINTN       i;

  KAT_BEGIN ();
  KatXsaveSetXcr0_3 ();

  SetMem (mKatXsaveArea, sizeof (mKatXsaveArea), KAT_XSAVE_SENTINEL);
  OldBv = 0x5;                                     // bits 0 and 2 outside RFBM
  *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF) = OldBv;

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->Rax = 2;                          // RFBM = SSE
  gGuestCurrent->Rbx = (UINT64)(UINTN)mKatXsaveArea;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  Status = EmulatorEmulateStream (mKatInsn_XSAVE_RBX, sizeof (mKatInsn_XSAVE_RBX));
  EmulatorClearTestControlState ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XSAVE_HEADER_PRESERVE, "XSAVE status=%r", Status);
    return;
  }

  NewBv = *(UINT64 *)(mKatXsaveArea + KAT_XSAVE_BV_OFF);
  if (NewBv != ((OldBv & ~(UINT64)2) | 2)) {
    KAT_FAIL (XSAVE_HEADER_PRESERVE,
              "XSTATE_BV=0x%lx expected 0x%lx (unselected bits preserved, "
              "selected bit set)", NewBv, (OldBv & ~(UINT64)2) | 2);
    return;
  }
  if (*(UINT8 *)(mKatXsaveArea + 0x208) != KAT_XSAVE_SENTINEL) {
    KAT_FAIL (XSAVE_HEADER_PRESERVE,
              "XCOMP_BV byte 520 = 0x%x, expected the guest's 0x%x "
              "(XSAVE must not write it)",
              *(UINT8 *)(mKatXsaveArea + 0x208), KAT_XSAVE_SENTINEL);
    return;
  }
  for (i = 0x209; i < 0x240; i++) {
    if (*(UINT8 *)(mKatXsaveArea + i) != KAT_XSAVE_SENTINEL) {
      KAT_FAIL (XSAVE_HEADER_PRESERVE,
                "header byte 0x%lx = 0x%x, expected 0x%x (only XSTATE_BV is "
                "architecturally written)", (UINT64)i,
                *(UINT8 *)(mKatXsaveArea + i), KAT_XSAVE_SENTINEL);
      return;
    }
  }
  KAT_PASS (XSAVE_HEADER_PRESERVE);
}

//
// V41/G: a 16-bit CS with a 0x67 override uses 32-BIT effective addressing:
// mod=00 rm=000 is [eax], mod=00 rm=101 is the absolute [disp32] - NOT
// RIP-relative - and the DS base is real.  The audit's witnesses:
//   67 F3 0F B8 00              with DS.base 0x20000, EAX 0x80 -> 0x20080
//   67 F3 0F B8 05 80 00 00 00 -> 0x20080 (it returned 0x10089, RIP-relative)
//
STATIC CONST UINT8 mKatInsn_POPCNT32_16_67_00[] = { 0x67,0xF3,0x0F,0xB8,0x00 };
STATIC CONST UINT8 mKatInsn_POPCNT32_16_67_05[] = { 0x67,0xF3,0x0F,0xB8,0x05,
                                                    0x80,0x00,0x00,0x00 };

STATIC
VOID
KatDecode16Addr67 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0x000000FF;                          // popcount 8
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x80);
  gGuestCurrent->Rax = 0x80;

  Status = EmulatorEmulateStream (mKatInsn_POPCNT32_16_67_00,
                                  sizeof (mKatInsn_POPCNT32_16_67_00));
  if (EFI_ERROR (Status) || ((gGuestCurrent->Rax & 0xFFFF) != 8)) {
    EmulatorSetDecodeMode16 (FALSE);
    EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
    KAT_FAIL (DECODE_16BIT_ADDR67,
              "67 F3 0F B8 00: status=%r rax=0x%lx expected 8 (DS.base+EAX)",
              Status, gGuestCurrent->Rax);
    return;
  }

  KAT_BEGIN ();
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x80);
  gGuestCurrent->Rax = 0;                          // unused for disp32 form
  gGuestCurrent->OrigRip = 0x1000;
  Status = EmulatorEmulateStream (mKatInsn_POPCNT32_16_67_05,
                                  sizeof (mKatInsn_POPCNT32_16_67_05));
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (EFI_ERROR (Status) || ((gGuestCurrent->Rax & 0xFFFF) != 8)) {
    KAT_FAIL (DECODE_16BIT_ADDR67,
              "67 F3 0F B8 05 80 00 00 00: status=%r rax=0x%lx expected 8 "
              "(absolute [disp32] + DS.base, not RIP-relative)",
              Status, gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (DECODE_16BIT_ADDR67);
}

//
// V41/I: repeated REX prefixes are legal; only the last one is effective and
// a later legacy prefix cancels it.  F3 40 40 0F B8 C0 is POPCNT EAX,EAX.
//
STATIC CONST UINT8 mKatInsn_POPCNT_REX_REPEAT[] = { 0xF3,0x40,0x40,0x0F,0xB8,0xC0 };

STATIC
VOID
KatDecodeRepeatedRex (
  VOID
  )
{
  EFI_STATUS  Status;

  KAT_BEGIN ();
  EmulatorSetDecodeMode (X86_DECODE_MODE_64);
  gGuestCurrent->Rax = 0xF0F0F0F0F0F0F0F0ULL;
  Status = EmulatorEmulateStream (mKatInsn_POPCNT_REX_REPEAT,
                                  sizeof (mKatInsn_POPCNT_REX_REPEAT));
  if (EFI_ERROR (Status)) {
    KAT_FAIL (DECODE_REPEATED_REX,
              "status=%r: F3 40 40 0F B8 C0 is a legal POPCNT", Status);
    return;
  }
  if (gGuestCurrent->Rax != 0x10) {
    KAT_FAIL (DECODE_REPEATED_REX,
              "rax=0x%lx expected 0x10 (no REX.W: POPCNT r32 of 0xF0F0F0F0 has "
              "16 set bits)", gGuestCurrent->Rax);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000 + sizeof (mKatInsn_POPCNT_REX_REPEAT)) {
    KAT_FAIL (DECODE_REPEATED_REX, "rip=0x%lx expected 0x%lx",
              gGuestCurrent->OrigRip,
              (UINT64)(0x1000 + sizeof (mKatInsn_POPCNT_REX_REPEAT)));
    return;
  }
  KAT_PASS (DECODE_REPEATED_REX);
}

//
// v46 (audit A): the S3 park stub's port-0x92 fast-A20 bytes.  The stub runs on
// a cold AP inside the 16-bit template and cannot be single-stepped on the
// 1-CPU rig, so its correctness is pinned at the byte level here (and by a
// disassembly of the built image, see docs/V46_S3_HARDENING.md):
//
//     inb  $0x92,%al        E4 92
//     testb $0x02,%al       A8 02
//     jnz  after            75 xx      (skip the write when A20 is already on)
//     andb $0xFC,%al        24 FC      (clear FAST RESET and A20)
//     orb  $0x02,%al        0C 02      (enable A20)
//     outb %al,$0x92        E6 92
//
// The defect this pins: the old sequence was E4 92 / 0C 02 / E6 92.  On a
// chipset whose port-0x92 bit 0 is write-only and reads back 1, `orb $0x02`
// sets FAST RESET and the next I/O write resets the machine inside the stub.
//
STATIC
VOID
KatS3ParkA20Stub (
  VOID
  )
{
  extern UINT8  S3ParkStubTemplate[];
  extern UINT8  S3ParkStubTemplateEnd[];
  extern UINT8  S3ParkStubEntry64[];

  CONST UINT8  *S   = S3ParkStubTemplate;
  UINTN         Len = (UINTN)(S3ParkStubTemplateEnd - S3ParkStubTemplate);
  UINTN         CodeLen = (UINTN)(S3ParkStubEntry64 - S3ParkStubTemplate);
  UINTN         Inb = MAX_UINTN;
  UINTN         Test = MAX_UINTN;
  UINTN         And = MAX_UINTN;
  UINTN         Or = MAX_UINTN;
  UINTN         Out = MAX_UINTN;
  UINTN         i;

  //
  // The template carries its parameter block at 0x100..0x188, so the whole
  // template is longer than the code window; the CODE (through Entry64) is what
  // must fit in 0x00..0xFF, and the whole thing must fit one 0x200-byte slot.
  //
  if (Len == 0 || Len > 0x200 || CodeLen == 0 || CodeLen > 0x100) {
    KAT_FAIL (S3_PARK_A20_STUB,
              "template %lu B / code %lu B violates slot 0x200 / code-window "
              "0x100", (UINT64)Len, (UINT64)CodeLen);
    return;
  }
  for (i = 0; (i + 1) < Len; i++) {
    if ((S[i] == 0xE4) && (S[i + 1] == 0x92)) {
      Inb = i;
      break;
    }
  }
  if (Inb == MAX_UINTN) {
    KAT_FAIL (S3_PARK_A20_STUB, "%a", "no `inb $0x92,%al` in the park stub");
    return;
  }
  for (i = Inb; i < Len; i++) {
    if ((Test == MAX_UINTN) && (i + 1 < Len) && (S[i] == 0xA8) && (S[i + 1] == 0x02)) {
      Test = i;
    }
    if ((And == MAX_UINTN) && (i + 1 < Len) && (S[i] == 0x24) && (S[i + 1] == 0xFC)) {
      And = i;
    }
    if ((Or == MAX_UINTN) && (i + 1 < Len) && (S[i] == 0x0C) && (S[i + 1] == 0x02)) {
      Or = i;
    }
    if ((Out == MAX_UINTN) && (i + 1 < Len) && (S[i] == 0xE6) && (S[i + 1] == 0x92)) {
      Out = i;
    }
  }
  if ((Test == MAX_UINTN) || (And == MAX_UINTN) || (Or == MAX_UINTN) ||
      (Out == MAX_UINTN)) {
    KAT_FAIL (S3_PARK_A20_STUB,
              "port-0x92 sequence incomplete: test=%lu and=0xfc=%lu or=2=%lu "
              "out=%lu (inb at %lu)", (UINT64)Test, (UINT64)And, (UINT64)Or,
              (UINT64)Out, (UINT64)Inb);
    return;
  }
  if (!(Inb < Test) || !(Test < And) || !(And < Or) || !(Or < Out)) {
    KAT_FAIL (S3_PARK_A20_STUB,
              "port-0x92 sequence out of order: inb=%lu test=%lu and=0xfc=%lu "
              "or=2=%lu out=%lu (mask MUST precede the A20 set)",
              (UINT64)Inb, (UINT64)Test, (UINT64)And, (UINT64)Or, (UINT64)Out);
    return;
  }
  //
  // The `jnz` must follow the test (skip the write when A20 is already set).
  //
  if ((Test + 3 >= Len) || (S[Test + 2] != 0x75)) {
    KAT_FAIL (S3_PARK_A20_STUB,
              "%a", "no conditional jump after the A20-already-set test");
    return;
  }
  //
  // No early `orb $0x02` between the inb and the mask: that is the reset bug.
  //
  for (i = Inb + 2; i < And; i++) {
    if ((i + 1 < Len) && (S[i] == 0x0C) && (S[i + 1] == 0x02)) {
      KAT_FAIL (S3_PARK_A20_STUB,
                "`orb $0x02` at offset %lu precedes the 0xFC mask - the "
                "fast-reset bit would be written back", (UINT64)i);
      return;
    }
  }
  KAT_PASS (S3_PARK_A20_STUB);
}

//
// v46 (audit): MOV CR3 reserved-bit policy.  Native silicon faults with #GP(0)
// only for bits above MAXPHYADDR in IA-32e mode; CR3[4:0] are IGNORED with PAE
// (SDM Vol. 3A Table 4-7), so alignment is NOT a fault.  Pins both directions
// so a future "validate CR3" change cannot invent a fault or miss the real one.
//
STATIC
VOID
KatCr3ValuePolicy (
  VOID
  )
{
  if (!VmxCr3ValueIsLegal (0x0000000123456000ULL, TRUE, 36)) {
    KAT_FAIL (CR3_VALUE_POLICY, "%a",
              "a 64-bit CR3 below 2^36 was rejected (false #GP)");
    return;
  }
  if (VmxCr3ValueIsLegal (0x0000001000000000ULL, TRUE, 36)) {
    KAT_FAIL (CR3_VALUE_POLICY, "%a",
              "bit 36 set with MAXPHYADDR=36 was accepted (missed #GP)");
    return;
  }
  if (VmxCr3ValueIsLegal (0xFFFFFFFFFFFFF000ULL, TRUE, 36)) {
    KAT_FAIL (CR3_VALUE_POLICY, "%a",
              "all reserved bits set was accepted (missed #GP)");
    return;
  }
  //
  // SDM Table 4-7: CR3[4:0] are Ignored in PAE paging.  A misaligned value must
  // NOT be treated as a fault - that would be a new architectural deviation.
  //
  if (!VmxCr3ValueIsLegal (0x0000000123450003ULL, TRUE, 36)) {
    KAT_FAIL (CR3_VALUE_POLICY, "%a",
              "CR3[4:0] are Ignored in PAE paging (SDM Table 4-7) - not a #GP");
    return;
  }
  if (!VmxCr3ValueIsLegal (0x00000000FFF00003ULL, FALSE, 36)) {
    KAT_FAIL (CR3_VALUE_POLICY, "%a",
              "a 32-bit-mode CR3 operand was rejected (only 64-bit reserved "
              "bits can fault)");
    return;
  }
  KAT_PASS (CR3_VALUE_POLICY);
}

//
// v46 (audit): single-step DR6.BS.  Hardware sets BS on a #DB; a synthetic
// injected #DB does not, so the exit path sets it.  Pins the preserve-others
// rule (B0-B3/BD/BT must survive).
//
STATIC
VOID
KatDr6SingleStepBs (
  VOID
  )
{
  if (VmxDr6AfterSingleStep (0) != 0x4000ULL) {
    KAT_FAIL (DR6_SINGLE_STEP_BS, "dr6=0 -> 0x%lx expected 0x4000",
              VmxDr6AfterSingleStep (0));
    return;
  }
  if (VmxDr6AfterSingleStep (0x000000000000000FULL) != 0x000000000000400FULL) {
    KAT_FAIL (DR6_SINGLE_STEP_BS,
              "B0-B3 lost: 0x%lx expected 0x400f",
              VmxDr6AfterSingleStep (0x000000000000000FULL));
    return;
  }
  if (VmxDr6AfterSingleStep (0xFFFF2FF0ULL) != 0xFFFF6FF0ULL) {
    KAT_FAIL (DR6_SINGLE_STEP_BS,
              "BD/BT/other bits lost: 0x%lx expected 0xffff6ff0",
              VmxDr6AfterSingleStep (0xFFFF2FF0ULL));
    return;
  }
  KAT_PASS (DR6_SINGLE_STEP_BS);
}

//
// v46 (audit): CPUID leaf 0BH Core-level count is 1 << shift.  With a
// non-power-of-two package size the old EBX = Cpus contradicted EAX; the count
// helper must keep them consistent.  (1/2/4 are the only sizes reachable on a
// single-package Wolfdale, but the invariant is held for every size.)
//
STATIC
VOID
KatCpuidLeaf0BCoreCount (
  VOID
  )
{
  UINT32  Cpu;
  UINT32  Expect[5] = { 1, 2, 4, 4, 8 };   // for 1, 2, 3, 4, 8
  UINT32  Sizes[5]  = { 1, 2, 3, 4, 8 };
  UINT32  i;

  for (i = 0; i < 5; i++) {
    Cpu = CpuidTopologyCoreCount (Sizes[i]);
    if (Cpu != Expect[i]) {
      KAT_FAIL (CPUID_LEAF_0B_CORE_COUNT,
                "CoreCount(%u)=%u expected %u (1 << shift)",
                Sizes[i], Cpu, Expect[i]);
      return;
    }
    if (Cpu != ((UINT32)1 << CpuidTopologyCoreShift (Sizes[i]))) {
      KAT_FAIL (CPUID_LEAF_0B_CORE_COUNT,
                "CoreCount(%u) is not 1 << CoreShift(%u)", Sizes[i], Sizes[i]);
      return;
    }
  }
  KAT_PASS (CPUID_LEAF_0B_CORE_COUNT);
}

//
// v60 (CI rig): CPUID leaf 0BH sub-leaf 1 EAX is DERIVED, never 4.  The
// guest-mode self-test in DxeMain.c used to assert EAX == 4 unconditionally;
// the CI rig runs a single vCPU, the driver correctly reported shift 0, the
// check failed, and the boot cascaded into the XSAVE instruction tests and
// #UD'd before the launcher.  Pin the derivation for the three package sizes
// reachable here (1, 2 and 4 vCPUs => shift 0/1/2, EBX 1/2/4) both in the
// model helpers and in the REAL CpuidHandle output, by publishing that many
// vCPUs in gVmxContext[] for the duration of one CPUID instruction.  A
// hard-coded expectation anywhere is then a KAT failure, not a boot failure.
//
STATIC
VOID
KatCpuidTopologyShift (
  VOID
  )
{
  STATIC CONST UINT32  Sizes[3]  = { 1, 2, 4 };
  STATIC CONST UINT32  Shifts[3] = { 0, 1, 2 };
  BOOLEAN              SavedPresent[SSE42HV_MAX_VCPU];
  UINTN                i;
  UINTN                Cpu;
  UINT32               Got;

  for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
    SavedPresent[Cpu] = gVmxContext[Cpu].Present;
  }

  for (i = 0; i < 3; i++) {
    if (CpuidTopologyCoreShift (Sizes[i]) != Shifts[i]) {
      Got = CpuidTopologyCoreShift (Sizes[i]);
      KAT_FAIL (CPUID_TOPOLOGY_SHIFT,
                "CoreShift(%u)=%u expected %u", Sizes[i], Got, Shifts[i]);
      return;
    }
    if (CpuidTopologyCoreCount (Sizes[i]) != (1u << Shifts[i])) {
      Got = CpuidTopologyCoreCount (Sizes[i]);
      KAT_FAIL (CPUID_TOPOLOGY_SHIFT,
                "CoreCount(%u)=%u expected %u", Sizes[i], Got, 1u << Shifts[i]);
      return;
    }

    //
    // Publish exactly Sizes[i] vCPUs and ask the real handler.  This is what
    // a guest sees; it must agree with the helpers and with EBX == 1 << EAX,
    // or a topology consumer (hal.dll) builds a picture that contradicts the
    // MADT.  Restore the publication before any check can return.
    //
    for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
      gVmxContext[Cpu].Present = (BOOLEAN)(Cpu < Sizes[i]);
    }
    KAT_BEGIN ();
    gGuestCurrent->Rax = 0xB;
    gGuestCurrent->Rcx = 1;
    if (EFI_ERROR (CpuidHandle ())) {
      for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
        gVmxContext[Cpu].Present = SavedPresent[Cpu];
      }
      KAT_FAIL (CPUID_TOPOLOGY_SHIFT, "%a", "CPUID.0B.1 returned an error");
      return;
    }
    for (Cpu = 0; Cpu < SSE42HV_MAX_VCPU; Cpu++) {
      gVmxContext[Cpu].Present = SavedPresent[Cpu];
    }
    if ((gGuestCurrent->Rax != Shifts[i]) ||
        (gGuestCurrent->Rbx != (1u << Shifts[i])) ||
        (gGuestCurrent->Rcx != 0x201)) {
      KAT_FAIL (CPUID_TOPOLOGY_SHIFT,
                "%u vCPU(s): 0B.1 = 0x%lx/0x%lx/0x%lx, expected %u/%u/0x201",
                Sizes[i], gGuestCurrent->Rax, gGuestCurrent->Rbx,
                gGuestCurrent->Rcx, Shifts[i], 1u << Shifts[i]);
      return;
    }
  }

  KAT_PASS (CPUID_TOPOLOGY_SHIFT);
}

//
// v60 (audit N-4): every root-mode deadline is expressed in TSC ticks, and
// the ticks-per-millisecond figure is CALIBRATED at boot.  Pin the conversion
// arithmetic against a known-good reference, pin that a broken/absurd
// reference is REJECTED rather than trusted, and pin the live value's band and
// source.  The old hard-coded 3.2 GHz constant was the wrong machine for the
// 2.93 GHz target; this keeps a silently wrong calibration from shipping.
//
STATIC
VOID
KatTscCalibration (
  VOID
  )
{
  UINT64  Hz;
  UINT64  Want;

  //
  // Known-answer conversion: a 1 MHz reference over 10 ms (10,000 counts)
  // with 29,300,000 TSC ticks is exactly 2.93 GHz.
  //
  Hz = 0;
  if (!Sse42HvTscCalibFromReference (1000000, 10000, 29300000, &Hz) ||
      (Hz != 2930000000ULL)) {
    KAT_FAIL (TSC_CALIBRATION,
              "1 MHz reference / 10 ms / 29.3M ticks = %lu Hz, expected "
              "2930000000", Hz);
    return;
  }

  //
  // The ACPI PM timer's actual frequency over 1 ms: the result must land
  // within 0.1% of 2.93 GHz (the measurement is arithmetic, not a rate).
  //
  Hz   = 0;
  Want = 2930000000ULL;
  if (!Sse42HvTscCalibFromReference (SSE42HV_ACPI_PM_TIMER_HZ, 3579, 2930000,
                                     &Hz) ||
      (Hz < Want - (Want / 1000)) || (Hz > Want + (Want / 1000))) {
    KAT_FAIL (TSC_CALIBRATION,
              "PM timer 3579545 Hz / 3579 counts / 2.93M ticks = %lu Hz, "
              "expected 2.93 GHz +/- 0.1%%", Hz);
    return;
  }

  //
  // Rejections.  Each of these is a reference that must NOT be trusted:
  // zero frequency, zero window, sub-millisecond window, an absurd (2 GHz)
  // reference, a result above 10 GHz, a result below 10 MHz, and a reference
  // nearly as large as the TSC (the wrap/aliasing shape).
  //
  Hz = 0;
  if (Sse42HvTscCalibFromReference (0, 10000, 29300000, &Hz) ||
      Sse42HvTscCalibFromReference (SSE42HV_ACPI_PM_TIMER_HZ, 0, 29300000, &Hz) ||
      Sse42HvTscCalibFromReference (SSE42HV_ACPI_PM_TIMER_HZ, 100, 2930000, &Hz) ||
      Sse42HvTscCalibFromReference (2000000000ULL, 1000000, 1000000, &Hz) ||
      Sse42HvTscCalibFromReference (1000000, 10000, 100000000, &Hz) ||
      Sse42HvTscCalibFromReference (1000000, 10000, 100, &Hz) ||
      Sse42HvTscCalibFromReference (SSE42HV_ACPI_PM_TIMER_HZ, 0xFFFFFFF0ULL,
                                    1000000, &Hz)) {
    KAT_FAIL (TSC_CALIBRATION,
              "%a", "an absurd/invalid reference was accepted");
    return;
  }

  //
  // Live value: any source is fine, but the value must be in the plausible
  // CPU band, and the no-reference path must be exactly the documented
  // conservative default (never some other unverified number).
  //
  if ((mTscCalibSource > SSE42HV_TSC_SRC_PM_TIMER) ||
      (mTscTicksPerMs < SSE42HV_TSC_TICKS_PER_MS_MIN) ||
      (mTscTicksPerMs > SSE42HV_TSC_TICKS_PER_MS_MAX)) {
    KAT_FAIL (TSC_CALIBRATION,
              "live calibration source=%u ticks/ms=%lu is outside the "
              "plausible band [%lu..%lu]", mTscCalibSource, mTscTicksPerMs,
              (UINT64)SSE42HV_TSC_TICKS_PER_MS_MIN,
              (UINT64)SSE42HV_TSC_TICKS_PER_MS_MAX);
    return;
  }
  if ((mTscCalibSource == SSE42HV_TSC_SRC_CONSTANT) &&
      (mTscTicksPerMs != SSE42HV_TSC_TICKS_PER_MS_DEFAULT)) {
    KAT_FAIL (TSC_CALIBRATION,
              "constant path publishes %lu ticks/ms, expected the documented "
              "default %lu", mTscTicksPerMs,
              (UINT64)SSE42HV_TSC_TICKS_PER_MS_DEFAULT);
    return;
  }
  if (Sse42HvTscMsToTicks (10) != (10 * mTscTicksPerMs)) {
    KAT_FAIL (TSC_CALIBRATION,
              "MsToTicks(10)=%lu is not 10 * %lu",
              Sse42HvTscMsToTicks (10), mTscTicksPerMs);
    return;
  }

  KAT_PASS (TSC_CALIBRATION);
}

//
// v48 (audit F-03): the REP string-I/O predicate must forward for BOTH the
// firmware BSP thunk (GuestVm86Mode) and the S3 wake guest (WakeGuestMode).
// The old string handler tested GuestVm86Mode alone, so `rep insw` in the wake
// guest was discarded.  Pin all four combinations.
//
STATIC
VOID
KatVm86StringIoPredicate (
  VOID
  )
{
  if (!Vm86StringIoForwards (TRUE, FALSE)) {
    KAT_FAIL (VM86_STRING_IO_PREDICATE,
              "%a", "GuestVm86Mode must forward");
    return;
  }
  if (!Vm86StringIoForwards (FALSE, TRUE)) {
    KAT_FAIL (VM86_STRING_IO_PREDICATE,
              "%a", "WakeGuestMode must forward (S3 wake guest reads the disk)");
    return;
  }
  if (!Vm86StringIoForwards (TRUE, TRUE)) {
    KAT_FAIL (VM86_STRING_IO_PREDICATE,
              "%a", "both flags set must forward");
    return;
  }
  if (Vm86StringIoForwards (FALSE, FALSE)) {
    KAT_FAIL (VM86_STRING_IO_PREDICATE,
              "%a", "AP SIPI stub (neither flag) must discard, not forward");
    return;
  }
  KAT_PASS (VM86_STRING_IO_PREDICATE);
}

//
// v48 (audit F-01): root-NMI entry-info is consumed once.  Pure flag test.
//
STATIC
VOID
KatNmiEntryInfoOneShot (
  VOID
  )
{
  if (!VmxNmiOneShotSelfTest ()) {
    KAT_FAIL (NMI_ENTRY_INFO_ONE_SHOT,
              "%a", "the NMI arming was not consumed one-shot, or a handler-armed "
              "event was cleared");
    return;
  }
  KAT_PASS (NMI_ENTRY_INFO_ONE_SHOT);
}

//
// v48 (audit F-10): the arena budget must cover every per-CPU allocation plus
// the S3 park VMCS with real headroom.
//
STATIC
VOID
KatArenaBudget (
  VOID
  )
{
  if (!VmxHostArenaBudgetSelfTest ()) {
    KAT_FAIL (ARENA_BUDGET_ACCOUNTING,
              "%a", "per-CPU/infrastructure arena constants lost their headroom");
    return;
  }
  KAT_PASS (ARENA_BUDGET_ACCOUNTING);
}

//
// v52 (audit C-1): the VM86 linear-address window/aperture policy is the
// predicate that replaced the raw CPL0 dereferences.  Pin every shape:
// legitimate thunk/SIPI accesses, the 16-bit segment-limit refusal, the
// computed-into-VGA refusal, and the "segment lives in the aperture" pass for
// the VGA BIOS and the option-ROM shadow.
//
STATIC
VOID
KatVm86WindowPolicy (
  VOID
  )
{
  if (!Vm86GuestWindowOk (0xF0000, 0x0100, 6)) {
    KAT_FAIL (VM86_WINDOW_POLICY, "%a", "own CS window (0xF0000+0x100) refused");
    return;
  }
  if (!Vm86GuestWindowOk (0x0000, 0x0400, 4)) {
    KAT_FAIL (VM86_WINDOW_POLICY, "%a", "IVT (0+0x400) refused");
    return;
  }
  if (!Vm86GuestWindowOk (0xFFFF0, 0x0010, 1)) {
    KAT_FAIL (VM86_WINDOW_POLICY, "%a", "HMA 0x100000 refused");
    return;
  }
  if (!Vm86GuestWindowOk (0xC0000, 0x0010, 4)) {
    KAT_FAIL (VM86_WINDOW_POLICY, "%a", "own ROM-shadow segment refused");
    return;
  }
  if (Vm86GuestWindowOk (0x9F000, 0x1000, 4)) {
    KAT_FAIL (VM86_WINDOW_POLICY,
              "%a", "DS=0x9F00 computing into the VGA aperture was accepted");
    return;
  }
  if (!Vm86GuestWindowOk (0xA0000, 0x0100, 4)) {
    KAT_FAIL (VM86_WINDOW_POLICY,
              "%a", "a VGA data segment (base 0xA0000) was refused");
    return;
  }
  if (Vm86GuestWindowOk (0x0000, 0xA0000, 1)) {
    KAT_FAIL (VM86_WINDOW_POLICY,
              "%a", "32-bit EA 0xA0000 (VGA) was accepted");
    return;
  }
  if (Vm86GuestWindowOk (0xF0000, 0x10000, 6)) {
    KAT_FAIL (VM86_WINDOW_POLICY,
              "%a", "EA beyond the 16-bit segment limit was accepted");
    return;
  }
  if (Vm86GuestWindowOk (0, 0xFFFF, 2)) {
    KAT_FAIL (VM86_WINDOW_POLICY,
              "%a", "a 2-byte access crossing offset 0xFFFF was accepted");
    return;
  }
  if (!Vm86GuestWindowOk (0x1000, 0x0000, 6)) {
    KAT_FAIL (VM86_WINDOW_POLICY, "%a", "SIPI page 0x1000 refused");
    return;
  }
  KAT_PASS (VM86_WINDOW_POLICY);
}

//
// v52 (audit H-1): operand size comes from a 0x66 anywhere in the prefix run.
// `2E 66 9D` is o32 (32-bit POPFD) even though its first byte is the CS
// override; `2E 9D` is 16-bit.  Both prefix orders must decode identically.
//
STATIC
VOID
KatVm86PopfPrefixOrder (
  VOID
  )
{
  STATIC CONST UINT8  OvThen66[] = { 0x2E, 0x66, 0x9D };
  STATIC CONST UINT8  SsThen66[] = { 0x36, 0x66, 0x07 };
  STATIC CONST UINT8  SixThenOv[] = { 0x66, 0x2E, 0x9D };
  STATIC CONST UINT8  OvOnly[]    = { 0x2E, 0x9D };
  STATIC CONST UINT8  Rep66Out[]  = { 0xF3, 0x66, 0x6F };
  UINT8    Seg;
  BOOLEAN  Addr32;
  BOOLEAN  OpSize32;
  BOOLEAN  Rep;
  UINTN    Off;

  Off = Vm86DecodePrefixes (OvThen66, sizeof (OvThen66), &Seg, &Addr32,
                            &OpSize32, &Rep);
  if ((Off != 2) || (Seg != 0x2E) || !OpSize32) {
    KAT_FAIL (VM86_POPF_PREFIX_ORDER,
              "%a", "2E 66 9D did not decode as o32 CS: POPFD");
    return;
  }
  Off = Vm86DecodePrefixes (SsThen66, sizeof (SsThen66), &Seg, &Addr32,
                            &OpSize32, &Rep);
  if ((Off != 2) || (Seg != 0x36) || !OpSize32) {
    KAT_FAIL (VM86_POPF_PREFIX_ORDER,
              "%a", "36 66 07 did not decode as o32 SS: POP ES");
    return;
  }
  Off = Vm86DecodePrefixes (SixThenOv, sizeof (SixThenOv), &Seg, &Addr32,
                            &OpSize32, &Rep);
  if ((Off != 2) || (Seg != 0x2E) || !OpSize32) {
    KAT_FAIL (VM86_POPF_PREFIX_ORDER,
              "%a", "66 2E 9D (66 before the override) must decode the same");
    return;
  }
  Off = Vm86DecodePrefixes (OvOnly, sizeof (OvOnly), &Seg, &Addr32,
                            &OpSize32, &Rep);
  if ((Off != 1) || OpSize32) {
    KAT_FAIL (VM86_POPF_PREFIX_ORDER,
              "%a", "2E 9D must remain a 16-bit POPF");
    return;
  }
  Off = Vm86DecodePrefixes (Rep66Out, sizeof (Rep66Out), &Seg, &Addr32,
                            &OpSize32, &Rep);
  if ((Off != 2) || !Rep || !OpSize32) {
    KAT_FAIL (VM86_POPF_PREFIX_ORDER,
              "%a", "F3 66 6F must decode as rep o32 OUTSD");
    return;
  }
  KAT_PASS (VM86_POPF_PREFIX_ORDER);
}

//
// v52 (audit H-3): I/O instruction length must be decoded, never guessed.  A
// bare 6C/6E/EC/EE is one byte; E4-E7 carry an imm8; prefixes (including REX)
// extend it.  An unknown/non-I/O byte must report failure so the caller halts
// instead of skipping a made-up number of bytes.
//
STATIC
VOID
KatIoInsnLengthDecode (
  VOID
  )
{
  STATIC CONST UINT8  InImm[]  = { 0xE4, 0x60 };
  STATIC CONST UINT8  InDx[]   = { 0xEC };
  STATIC CONST UINT8  OutImm[] = { 0x66, 0xE5, 0x00, 0x00 };
  STATIC CONST UINT8  Outs[]   = { 0xF3, 0x6C };
  STATIC CONST UINT8  Prefixed[] = { 0x67, 0x66, 0x6F };
  STATIC CONST UINT8  ShortImm[] = { 0xE4 };
  STATIC CONST UINT8  NotIo[]  = { 0x90 };
  UINTN  Len;

  if (!VmxIoInsnLengthFromBytes (InImm, sizeof (InImm), &Len) || (Len != 2)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "E4 60 must be 2 bytes");
    return;
  }
  if (!VmxIoInsnLengthFromBytes (InDx, sizeof (InDx), &Len) || (Len != 1)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "EC must be 1 byte");
    return;
  }
  if (!VmxIoInsnLengthFromBytes (OutImm, sizeof (OutImm), &Len) || (Len != 3)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "66 E5 imm8 must be 3 bytes");
    return;
  }
  if (!VmxIoInsnLengthFromBytes (Outs, sizeof (Outs), &Len) || (Len != 2)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "F3 6C must be 2 bytes");
    return;
  }
  if (!VmxIoInsnLengthFromBytes (Prefixed, sizeof (Prefixed), &Len) || (Len != 3)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "67 66 6F must be 3 bytes");
    return;
  }
  if (VmxIoInsnLengthFromBytes (ShortImm, sizeof (ShortImm), &Len)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE,
              "%a", "E4 without its imm8 must not report a length");
    return;
  }
  if (VmxIoInsnLengthFromBytes (NotIo, sizeof (NotIo), &Len)) {
    KAT_FAIL (IO_INSN_LENGTH_DECODE, "%a", "0x90 is not an I/O instruction");
    return;
  }
  KAT_PASS (IO_INSN_LENGTH_DECODE);
}

//
// v52 (audit M-3): SI/DI wrap at the in-force address size.
//
STATIC
VOID
KatStringIoIndexWrap (
  VOID
  )
{
  if (StringIoStepIndex (0xFFFF, 1, 0xFFFF) != 0) {
    KAT_FAIL (STRING_IO_INDEX_WRAP, "%a", "16-bit 0xFFFF+1 must wrap to 0");
    return;
  }
  if (StringIoStepIndex (0xFFFF, 2, 0xFFFF) != 1) {
    KAT_FAIL (STRING_IO_INDEX_WRAP, "%a", "16-bit 0xFFFF+2 must wrap to 1");
    return;
  }
  if (StringIoStepIndex (0xFFFFFFFF, 4, 0xFFFFFFFF) != 3) {
    KAT_FAIL (STRING_IO_INDEX_WRAP,
              "%a", "32-bit 0xFFFFFFFF+4 must wrap to 3 (not 2^32+3)");
    return;
  }
  if (StringIoStepIndex (0xFFFFFFFFFFFFFFFFull, 1, ~(UINT64)0) != 0) {
    KAT_FAIL (STRING_IO_INDEX_WRAP, "%a", "64-bit wrap must be modulo 2^64");
    return;
  }
  if (StringIoStepIndex (0x1000, 4, 0xFFFF) != 0x1004) {
    KAT_FAIL (STRING_IO_INDEX_WRAP, "%a", "in-range step must be unchanged");
    return;
  }
  KAT_PASS (STRING_IO_INDEX_WRAP);
}

//
// v52 (audit M-6): a SIPI vector page must be conventional low RAM.  The
// measured OS vectors are 0x01 and 0x87; 0xA0+ is the VGA/ROM aperture.
//
STATIC
VOID
KatSipiVectorRange (
  VOID
  )
{
  if (!SipiVectorPageIsLowRam (0x01) || !SipiVectorPageIsLowRam (0x87) ||
      !SipiVectorPageIsLowRam (0x9F)) {
    KAT_FAIL (SIPI_VECTOR_RANGE,
              "%a", "a conventional low-RAM vector was refused");
    return;
  }
  if (SipiVectorPageIsLowRam (0xA0) || SipiVectorPageIsLowRam (0xF0) ||
      SipiVectorPageIsLowRam (0xFF)) {
    KAT_FAIL (SIPI_VECTOR_RANGE,
              "%a", "an aperture vector (0xA0000+) was accepted");
    return;
  }
  KAT_PASS (SIPI_VECTOR_RANGE);
}

//
// v52 (audit H-3b): the diagnostic/ratchet reset must clear every class of
// state the launch path relies on (per-CPU ratchets, log budgets, the
// "previous exit reason" the VM-entry dump reads).  The self-test dirties
// representative fields and runs the exact reset the launch calls.
//
STATIC
VOID
KatDiagResetSemantics (
  VOID
  )
{
  if (!VmxExitDiagnosticsResetSelfTest ()) {
    KAT_FAIL (DIAG_RESET_SEMANTICS,
              "%a", "a diagnostic/ratchet field survived VmxExitResetDiagnostics");
    return;
  }
  KAT_PASS (DIAG_RESET_SEMANTICS);
}

//
// v53 (audit F-03): enumerate every I/O form that can write PM1_CNT and prove
// that (a) the normalizer reconstructs the 16-bit register value and (b) the
// classifier reaches the same REFUSE decision for each form.
//
STATIC
VOID
KatSleepIoForms (
  VOID
  )
{
  UINT16  V;
  UINT32  C;

  //
  // 16-bit `out dx, ax` at the base: 0x2401 = SLP_TYP 1 + SLP_EN.
  //
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0xB004, 2, 0x2401, 0xB004, 0, &V) ||
      (V != 0x2401)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "16-bit OUT at PM1a_CNT base not normalized");
    return;
  }
  //
  // 32-bit `out dx, eax` at the base.
  //
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0xB004, 4, 0x00002401, 0xB004, 0, &V) ||
      (V != 0x2401)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "32-bit OUT at PM1a_CNT base not normalized");
    return;
  }
  //
  // Byte write to the HIGH byte (PM1a_CNT+1).  0x24 -> SLP_TYP 1 + SLP_EN.
  //
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0xB005, 1, 0x24, 0xB004, 0, &V) ||
      (V != 0x2400)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a",
              "byte OUT to PM1a_CNT+1 not reconstructed (the old hole)");
    return;
  }
  //
  // 32-bit access starting at the high byte: only its first byte is PM1_CNT.
  //
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0xB005, 4, 0x00000024, 0xB004, 0, &V) ||
      (V != 0x2400)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "32-bit OUT at PM1a_CNT+1 not normalized");
    return;
  }
  //
  // PM1b control register high byte (and a non-overlapping port must not be
  // mistaken for it).
  //
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0x505, 1, 0x24, 0x604, 0x504, &V) ||
      (V != 0x2400)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "PM1b_CNT high-byte write not normalized");
    return;
  }
  V = 0;
  if (!Sse42HvAcpiNormalizeSleepWrite (0x504, 1, 0x24, 0x604, 0x504, &V) ||
      (V != 0x0024)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "PM1b_CNT low-byte write not normalized");
    return;
  }
  V = 0;
  if (Sse42HvAcpiNormalizeSleepWrite (0xB000, 1, 0x24, 0xB004, 0x504, &V)) {
    KAT_FAIL (SLEEP_IO_FORMS, "%a", "non-overlapping port treated as PM1_CNT");
    return;
  }
  //
  // Every one of those forms must classify identically.  SLP_EN + an unknown
  // type on an unarmed platform that SAW \_S3 -> REFUSE.
  //
  C = Sse42HvAcpiClassifySleepWrite (0x2400, FALSE, TRUE, FALSE, 0, TRUE, 7, TRUE);
  if (C != SSE42HV_SLEEP_REFUSE) {
    KAT_FAIL (SLEEP_IO_FORMS, "high-byte SLP_EN class=%lu", (UINT64)C);
    return;
  }
  //
  // v53 (audit F-02): an UNTRUSTED scan refuses even with S3Found = FALSE.
  //
  C = Sse42HvAcpiClassifySleepWrite (0x2400, FALSE, FALSE, FALSE, 0, TRUE, 7, FALSE);
  if (C != SSE42HV_SLEEP_REFUSE) {
    KAT_FAIL (SLEEP_IO_FORMS, "untrusted scan class=%lu (forwarded)", (UINT64)C);
    return;
  }
  //
  // S5 stays the one safe forward: power off -> cold boot.
  //
  C = Sse42HvAcpiClassifySleepWrite (0x3C00, FALSE, FALSE, FALSE, 0, TRUE, 7, FALSE);
  if (C != SSE42HV_SLEEP_S5) {
    KAT_FAIL (SLEEP_IO_FORMS, "S5 under untrusted scan class=%lu", (UINT64)C);
    return;
  }
  KAT_PASS (SLEEP_IO_FORMS);
}

//
// v53 (audit F-09): all three 16-bit stubs that program port 0x92 must use the
// safe sequence: in al,0x92 / test al,2 / jnz / and al,0xFC / or al,2 /
// out 0x92,al.  The park stub was fixed in v46; the AP-start and S3-wake stubs
// still had the unsafe `inb; orb $0x02; outb` form.
//
STATIC
VOID
KatS3StubA20All (
  VOID
  )
{
  extern UINT8  S3ParkStubTemplate[];
  extern UINT8  S3ParkStubTemplateEnd[];
  extern UINT8  S3ApStartStubTemplate[];
  extern UINT8  S3ApStartStubTemplateEnd[];
  extern UINT8  S3WakeStubTemplate[];
  extern UINT8  S3WakeStubTemplateEnd[];

  struct {
    UINT8  *Start;
    UINT8  *End;
    CHAR8  *Name;
  } Stubs[3];
  UINTN  S;

  Stubs[0].Start = S3ParkStubTemplate;
  Stubs[0].End   = S3ParkStubTemplateEnd;
  Stubs[0].Name  = "park";
  Stubs[1].Start = S3ApStartStubTemplate;
  Stubs[1].End   = S3ApStartStubTemplateEnd;
  Stubs[1].Name  = "AP-start";
  Stubs[2].Start = S3WakeStubTemplate;
  Stubs[2].End   = S3WakeStubTemplateEnd;
  Stubs[2].Name  = "S3-wake";

  for (S = 0; S < 3; S++) {
    UINT8  *P = Stubs[S].Start;
    UINTN   Len = (UINTN)(Stubs[S].End - Stubs[S].Start);
    UINTN   i;
    UINTN   Inb = MAX_UINTN;

    for (i = 0; (i + 1) < Len; i++) {
      if ((P[i] == 0xE4) && (P[i + 1] == 0x92)) {
        Inb = i;
        break;
      }
    }
    if (Inb == MAX_UINTN) {
      KAT_FAIL (S3_STUB_A20_ALL, "%a stub: no in al,0x92", Stubs[S].Name);
      return;
    }
    //
    // Expected byte run after the IN: A8 02 (test al,2) ... 24 FC (and al,0xFC)
    // ... 0C 02 (or al,2) ... E6 92 (out 0x92,al).
    //
    {
      UINT8  Need[8] = { 0xA8, 0x02, 0x24, 0xFC, 0x0C, 0x02, 0xE6, 0x92 };
      UINTN  n = 0;
      UINTN  j = Inb + 2;

      while ((j < Len) && (n < ARRAY_SIZE (Need))) {
        if (P[j] == Need[n]) {
          n++;
        } else if ((n == 2) && (P[j] == 0x75)) {
          //
          // `jnz rel8` sits between the test and the and: skip its operand.
          //
          j++;
        } else if ((n == 0) && (P[j] != 0xA8)) {
          //
          // Anything else before the test means the stub does not use the
          // sequence at all.
          //
          break;
        }
        j++;
      }
      if (n != ARRAY_SIZE (Need)) {
        KAT_FAIL (S3_STUB_A20_ALL,
                  "%a stub: unsafe port-0x92 sequence (matched %lu/8 bytes)",
                  Stubs[S].Name, (UINT64)n);
        return;
      }
    }
  }
  KAT_PASS (S3_STUB_A20_ALL);
}

//
// v53 (audit F-12): a chunked VM86 REP must resume at the instruction's first
// byte, prefixes included; a finished one advances past prefixes + opcode.
//
STATIC
VOID
KatStringIoPrefixResume (
  VOID
  )
{
  if (Vm86StringIoResumeRip (0x1000, 3, 5) != 0x1000) {
    KAT_FAIL (STRING_IO_PREFIX_RESUME, "%a",
              "chunk continuation resumed past the prefixes");
    return;
  }
  if (Vm86StringIoResumeRip (0x1000, 3, 0) != 0x1004) {
    KAT_FAIL (STRING_IO_PREFIX_RESUME, "%a",
              "retirement did not skip prefixes + opcode");
    return;
  }
  KAT_PASS (STRING_IO_PREFIX_RESUME);
}

//
// v53 (audit F-11): 16-bit string index updates preserve the upper 48 bits;
// 32-bit ones zero-extend instead of preserving stale high bits.
//
STATIC
VOID
KatStringIoIndexStore (
  VOID
  )
{
  if (StringIoStoreIndex (0xDEADBEEF0000FFFFull, 0x10000, 0xFFFFull) !=
      0xDEADBEEF00000000ull) {
    KAT_FAIL (STRING_IO_INDEX_STORE, "%a", "16-bit index did not wrap in place");
    return;
  }
  if (StringIoStoreIndex (0xFFFFFFFFFFFFFFFFull, 0x100000000ull, 0xFFFFFFFFull) !=
      0x0ull) {
    KAT_FAIL (STRING_IO_INDEX_STORE, "%a", "32-bit index was not zero-extended");
    return;
  }
  KAT_PASS (STRING_IO_INDEX_STORE);
}

//
// v53 (audit F-08): the legacy-PAE wake CR3 must be 32-byte aligned and below
// 4 GiB; a 64-bit address must be rejected, not truncated by CR3.
//
STATIC
VOID
KatS3WakePdptBelow4G (
  VOID
  )
{
  if (!S3WakePdptUsable (0x00123000ull)) {
    KAT_FAIL (S3_WAKE_PDPT_BELOW_4G, "%a", "a legal low PDPT was rejected");
    return;
  }
  if (S3WakePdptUsable (0x100000000ull)) {
    KAT_FAIL (S3_WAKE_PDPT_BELOW_4G, "%a", "a >4 GiB PDPT was accepted");
    return;
  }
  if (S3WakePdptUsable (0x00123010ull)) {
    KAT_FAIL (S3_WAKE_PDPT_BELOW_4G, "%a",
              "a 16-byte-aligned (not 32-byte) CR3 was accepted");
    return;
  }
  if (S3WakePdptUsable (0xFFFFFF000ull)) {
    KAT_FAIL (S3_WAKE_PDPT_BELOW_4G, "%a",
              "a block crossing 4 GiB was accepted");
    return;
  }
  KAT_PASS (S3_WAKE_PDPT_BELOW_4G);
}

//
// v53 (audit F-13) / v56 (audit H-1): XGETBV's architectural #GP list contains
// NO CPL condition - a ring-3 XGETBV(0) succeeds and returns XCR0 (glibc and
// OpenSSL probe AVX exactly this way, and a Linux user process used to take a
// spurious #GP here).  The v53 KAT asserted the opposite and has been replaced
// by a real instruction-level test: XGETBV(0) at CPL 3 must return XCR0 and
// retire, while an invalid selector (ECX=1, XG1 not advertised) must #GP at
// CPL 3 without retiring.  XSETBV's CPL rule is separately covered by
// XSAVE_XSETBV_CPL3 and stays.
//
STATIC
VOID
KatXgetbvCpl (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Cpu;

  //
  // Establish XCR0 = 0x3 at CPL 0 (XSETBV is the ring-0 instruction).
  //
  Cpu = VmxGetCurrentCpuIndex ();
  if (Cpu >= SSE42HV_MAX_VCPU) {
    Cpu = 0;
  }
  XsaveResetCpu (Cpu);
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0x3;
  gGuestCurrent->Rcx = 0;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (0);
  Status = EmulatorEmulateStream (mKatInsn_XSETBV, sizeof (mKatInsn_XSETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (EFI_ERROR (Status) || XsaveGetGuestXcr0 () != 0x3) {
    KAT_FAIL (XGETBV_CPL, "setup XSETBV(3) status=%r xcr0=0x%lx",
              Status, XsaveGetGuestXcr0 ());
    return;
  }

  //
  // The architecture: XGETBV(0) at CPL 3 is legal.  It must return XCR0 and
  // advance RIP by 3 bytes (0F 01 D0).
  //
  KAT_BEGIN ();
  gGuestCurrent->Rax = 0;
  gGuestCurrent->Rdx = 0;
  gGuestCurrent->Rcx = 0;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (3);
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (EFI_ERROR (Status)) {
    KAT_FAIL (XGETBV_CPL,
              "ring-3 XGETBV(0) returned %r - the SDM has no CPL condition "
              "for XGETBV (only XSETBV is ring-0)", Status);
    return;
  }
  if ((gGuestCurrent->Rax != 0x3) || (gGuestCurrent->Rdx != 0)) {
    KAT_FAIL (XGETBV_CPL, "XCR0 read rax=0x%lx rdx=0x%lx, expected 0x3/0",
              gGuestCurrent->Rax, gGuestCurrent->Rdx);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1003) {
    KAT_FAIL (XGETBV_CPL, "ring-3 XGETBV advanced RIP to 0x%lx, expected 0x1003",
              gGuestCurrent->OrigRip);
    return;
  }

  //
  // ECX = 1 selects XSS, which this CPU does not advertise (XG1 = 0): #GP(0)
  // at any CPL, RIP not retired.
  //
  KAT_BEGIN ();
  gGuestCurrent->Rcx = 1;
  gGuestCurrent->OrigRip = 0x1000;
  EmulatorSetTestControlState (0, CR4_OSXSAVE);
  EmulatorSetTestCpl (3);
  Status = EmulatorEmulateStream (mKatInsn_XGETBV, sizeof (mKatInsn_XGETBV));
  EmulatorClearTestControlState ();
  EmulatorClearTestCpl ();
  if (Status != EFI_DEVICE_ERROR) {
    KAT_FAIL (XGETBV_CPL, "ECX=1 status=%r expected EFI_DEVICE_ERROR (#GP)",
              Status);
    return;
  }
  if (gGuestCurrent->OrigRip != 0x1000) {
    KAT_FAIL (XGETBV_CPL, "invalid selector advanced RIP to 0x%lx",
              gGuestCurrent->OrigRip);
    return;
  }
  KAT_PASS (XGETBV_CPL);
}

//
// v56 (audit C-3): end-to-end AES-128 key expansion through the real
// AESKEYGENASSIST instruction.  This is the test the old KAT could not be:
// the expected values are the PUBLISHED FIPS-197 Appendix A.1 round keys
// (w4..w43), not the emulator's own output.  The expansion below is the
// standard AES-NI sequence - broadcast lane 3, then XOR the key with its
// byte-shifted copies - driven by the emulated instruction for every RCON.
// A wrong lane (as v55 had: zero lanes 0/2, no RotWord/RCON in lane 1) cannot
// produce the published schedule and fails here.
//
STATIC CONST UINT8  mKatAes128Key[16] = {
  0x2B,0x7E,0x15,0x16,0x28,0xAE,0xD2,0xA6,
  0xAB,0xF7,0x15,0x88,0x09,0xCF,0x4F,0x3C,
};

STATIC CONST UINT8  mKatAes128RoundKeys[160] = {
  0xA0,0xFA,0xFE,0x17,0x88,0x54,0x2C,0xB1,
  0x23,0xA3,0x39,0x39,0x2A,0x6C,0x76,0x05,
  0xF2,0xC2,0x95,0xF2,0x7A,0x96,0xB9,0x43,
  0x59,0x35,0x80,0x7A,0x73,0x59,0xF6,0x7F,
  0x3D,0x80,0x47,0x7D,0x47,0x16,0xFE,0x3E,
  0x1E,0x23,0x7E,0x44,0x6D,0x7A,0x88,0x3B,
  0xEF,0x44,0xA5,0x41,0xA8,0x52,0x5B,0x7F,
  0xB6,0x71,0x25,0x3B,0xDB,0x0B,0xAD,0x00,
  0xD4,0xD1,0xC6,0xF8,0x7C,0x83,0x9D,0x87,
  0xCA,0xF2,0xB8,0xBC,0x11,0xF9,0x15,0xBC,
  0x6D,0x88,0xA3,0x7A,0x11,0x0B,0x3E,0xFD,
  0xDB,0xF9,0x86,0x41,0xCA,0x00,0x93,0xFD,
  0x4E,0x54,0xF7,0x0E,0x5F,0x5F,0xC9,0xF3,
  0x84,0xA6,0x4F,0xB2,0x4E,0xA6,0xDC,0x4F,
  0xEA,0xD2,0x73,0x21,0xB5,0x8D,0xBA,0xD2,
  0x31,0x2B,0xF5,0x60,0x7F,0x8D,0x29,0x2F,
  0xAC,0x77,0x66,0xF3,0x19,0xFA,0xDC,0x21,
  0x28,0xD1,0x29,0x41,0x57,0x5C,0x00,0x6E,
  0xD0,0x14,0xF9,0xA8,0xC9,0xEE,0x25,0x89,
  0xE1,0x3F,0x0C,0xC8,0xB6,0x63,0x0C,0xA6,
};

STATIC
VOID
KatAeskeygenassistExpand (
  VOID
  )
{
  UINT8       Key[16];
  UINT8       Next[16];
  UINT8       T[16];
  UINT8       Insn[6] = { 0x66, 0x0F, 0x3A, 0xDF, 0xC1, 0x01 };
  UINT8       Rcon;
  UINTN       Round;
  UINTN       i;
  EFI_STATUS  Status;

  CopyMem (Key, mKatAes128Key, sizeof (Key));
  Rcon = 1;
  for (Round = 1; Round <= 10; Round++) {
    KAT_BEGIN ();
    X86SetXmm (1, Key);
    Insn[5] = Rcon;
    Status = EmulatorEmulateStream (Insn, sizeof (Insn));
    if (EFI_ERROR (Status)) {
      KAT_FAIL (AESKEYGENASSIST_EXPAND,
                "round %lu AESKEYGENASSIST returned %r", (UINT64)Round, Status);
      return;
    }
    X86GetXmm (0, T);
    //
    // Standard AES-128 expansion: new = key ^ {key << 4} ^ {key << 8} ^
    // {key << 12}, then XOR the broadcast of lane 3 (g(last word)).
    //
    for (i = 0; i < 16; i++) {
      UINT8  Acc = Key[i];

      if (i >= 4)  { Acc ^= Key[i - 4]; }
      if (i >= 8)  { Acc ^= Key[i - 8]; }
      if (i >= 12) { Acc ^= Key[i - 12]; }
      Next[i] = (UINT8)(Acc ^ T[12 + (i & 3)]);
    }
    if (CompareMem (Next, &mKatAes128RoundKeys[(Round - 1) * 16], 16) != 0) {
      KAT_FAIL (AESKEYGENASSIST_EXPAND,
                "round %lu round key is %02x%02x%02x%02x..., FIPS-197 A.1 "
                "says %02x%02x%02x%02x... (AESKEYGENASSIST lane wiring)",
                (UINT64)Round,
                Next[0], Next[1], Next[2], Next[3],
                mKatAes128RoundKeys[(Round - 1) * 16 + 0],
                mKatAes128RoundKeys[(Round - 1) * 16 + 1],
                mKatAes128RoundKeys[(Round - 1) * 16 + 2],
                mKatAes128RoundKeys[(Round - 1) * 16 + 3]);
      return;
    }
    CopyMem (Key, Next, sizeof (Key));
    //
    // Xtime on the round constant: 1,2,4,8,10,20,40,80,1B,36.
    //
    Rcon = (UINT8)(((Rcon & 0x80) != 0) ? ((Rcon << 1) ^ 0x1B)
                                        : (Rcon << 1));
  }
  KAT_PASS (AESKEYGENASSIST_EXPAND);
}

//
// v56 (audit C-1/C-2): the operand of `IN/OUT imm8` (E4..E7) and of `INT n`
// (CD) is the byte AFTER the opcode.  Feed the exact encodings (including a
// prefix run) through the same pure offset function the two handlers use; the
// old code used offset 0 and these assertions would have failed.
//
STATIC
VOID
KatVm86Imm8OperandOffset (
  VOID
  )
{
  STATIC CONST UINT8  PortForms[] = { 0xE4, 0xE5, 0xE6, 0xE7 };
  STATIC CONST UINT8  OtherForms[] = { 0xEC, 0xED, 0xEE, 0xEF, 0xCC, 0xCE,
                                       0x9C, 0xCF, 0xF4, 0x6C, 0x6F };
  UINTN  i;

  for (i = 0; i < ARRAY_SIZE (PortForms); i++) {
    if (Vm86Imm8OperandOffset (PortForms[i]) != 1) {
      KAT_FAIL (VM86_IMM8_OPERAND_OFFSET,
                "opcode 0x%02x offset %lu, expected 1", (UINT32)PortForms[i],
                (UINT64)Vm86Imm8OperandOffset (PortForms[i]));
      return;
    }
  }
  if (Vm86Imm8OperandOffset (0xCD) != 1) {
    KAT_FAIL (VM86_IMM8_OPERAND_OFFSET, "%a",
              "INT n (0xCD) offset must be 1 (the vector byte)");
    return;
  }
  for (i = 0; i < ARRAY_SIZE (OtherForms); i++) {
    if (Vm86Imm8OperandOffset (OtherForms[i]) != 0) {
      KAT_FAIL (VM86_IMM8_OPERAND_OFFSET,
                "opcode 0x%02x must not take an imm8 operand", 
                (UINT32)OtherForms[i]);
      return;
    }
  }

  //
  // Exact byte sequences: with the opcode at index 0 (after any prefixes), the
  // port/vector must be the immediate, never the opcode.
  //
  {
    STATIC CONST struct {
      UINT8  Opcode;
      UINT8  Imm;
    } Cases[] = {
      { 0xE6, 0x70 },   // out 0x70, al  (CMOS index)
      { 0xE4, 0x60 },   // in  al, 0x60  (KBC data)
      { 0xE7, 0x80 },   // out 0x80, ax  (POST)
      { 0xE5, 0x64 },   // in  ax, 0x64  (KBC command)
      { 0xCD, 0x10 },   // int 0x10      (VGA BIOS)
      { 0xCD, 0x13 },   // int 0x13      (disk BIOS)
    };

    for (i = 0; i < ARRAY_SIZE (Cases); i++) {
      UINT8  Bytes[2];
      UINTN  Off = Vm86Imm8OperandOffset (Cases[i].Opcode);

      Bytes[0] = Cases[i].Opcode;
      Bytes[1] = Cases[i].Imm;
      if (Bytes[Off] != Cases[i].Imm) {
        KAT_FAIL (VM86_IMM8_OPERAND_OFFSET,
                  "%02x %02x decoded operand 0x%02x, expected the immediate "
                  "0x%02x (offset 0 reads the opcode)",
                  (UINT32)Bytes[0], (UINT32)Bytes[1], (UINT32)Bytes[Off],
                  (UINT32)Cases[i].Imm);
        return;
      }
    }
  }

  KAT_PASS (VM86_IMM8_OPERAND_OFFSET);
}

//
// v56 (audit "CR4/VMXE"): every launch path builds VMCS_CR4_READ_SHADOW with
// VmxGuestCr4Shadow.  Pin the two architectural rules in one place: VMXE never
// appears (it is hypervisor state forced into the real CR4 by CR4_FIXED0), and
// a guest OSXSAVE request survives in the shadow (the real field cannot hold it
// on this host).
//
STATIC
VOID
KatCr4ReadShadowVmxe (
  VOID
  )
{
  UINT64  V;

  //
  // The S3 wake guest's shape: Cr4Fixed0 | PAE | VME, i.e. VMXE set.
  //
  V = VmxGuestCr4Shadow (CR4_VMXE | BIT5 | BIT0, 0);
  if ((V & (UINT64)CR4_VMXE) != 0) {
    KAT_FAIL (CR4_READ_SHADOW_VMXE,
              "VMXE leaked into the CR4 read shadow (0x%lx) - the guest must "
              "never see that VMX is enabled", V);
    return;
  }
  if ((V & (UINT64)(BIT5 | BIT0)) != (UINT64)(BIT5 | BIT0)) {
    KAT_FAIL (CR4_READ_SHADOW_VMXE,
              "PAE/VME lost from the CR4 shadow (0x%lx)", V);
    return;
  }

  //
  // A guest that requested OSXSAVE must read it back; the real CR4's VMXE (and
  // a stray host OSXSAVE) must not survive.
  //
  V = VmxGuestCr4Shadow (CR4_VMXE | CR4_OSXSAVE, CR4_OSXSAVE);
  if (((V & (UINT64)CR4_VMXE) != 0) ||
      ((V & (UINT64)CR4_OSXSAVE) == 0)) {
    KAT_FAIL (CR4_READ_SHADOW_VMXE,
              "OSXSAVE request: shadow 0x%lx (VMXE must be 0, OSXSAVE 1)", V);
    return;
  }
  V = VmxGuestCr4Shadow (CR4_VMXE | CR4_OSXSAVE, 0);
  if (((V & (UINT64)CR4_VMXE) != 0) || ((V & (UINT64)CR4_OSXSAVE) != 0)) {
    KAT_FAIL (CR4_READ_SHADOW_VMXE,
              "no OSXSAVE request: shadow 0x%lx must have neither VMXE nor "
              "OSXSAVE", V);
    return;
  }

  KAT_PASS (CR4_READ_SHADOW_VMXE);
}

//
// v56 (audit H-3): the VM86 SIPI launch must refuse unless #GP interception is
// armed.  With the bitmap bit clear every VM86 privileged opcode vectors to the
// host's fatal #GP sink and the AP dies in VMX root.
//
STATIC
VOID
KatSipiVm86GpIntercept (
  VOID
  )
{
  if (!SipiVm86GpInterceptArmed (EXCEPTION_BITMAP_GP)) {
    KAT_FAIL (SIPI_VM86_GP_INTERCEPT, "%a",
              "a bitmap with the #GP bit was rejected");
    return;
  }
  if (!SipiVm86GpInterceptArmed (0xFFFFFFFFu)) {
    KAT_FAIL (SIPI_VM86_GP_INTERCEPT, "%a",
              "an all-ones bitmap was rejected");
    return;
  }
  if (SipiVm86GpInterceptArmed (0)) {
    KAT_FAIL (SIPI_VM86_GP_INTERCEPT,
              "%a", "a bitmap without #GP was accepted - a VM86 AP would die "
              "in VMX root");
    return;
  }
  if (SipiVm86GpInterceptArmed ((UINTN)~(UINTN)EXCEPTION_BITMAP_GP & 0xFFFF)) {
    KAT_FAIL (SIPI_VM86_GP_INTERCEPT, "%a",
              "a 16-bit bitmap without the #GP bit was accepted");
    return;
  }
  KAT_PASS (SIPI_VM86_GP_INTERCEPT);
}

//
// Top-level entry.  Runs every KAT and prints the summary.
//
// C3 (v0.25.8): returns EFI_STATUS.  EFI_SUCCESS iff every KAT passed;
// EFI_DEVICE_ERROR if one or more failed.  The caller MUST refuse to
// VMLAUNCH the guest on failure - an emulator defect would silently
// corrupt the Win11 bootloader's data path (e.g. a wrong CRC32 result
// in ntfs.sys's boot-validation code).
//
EFI_STATUS
EmulatorKAT (
  VOID
  )
{
  mKatFirstFailureName = NULL;
  mKatFirstFailureStep = 0;

  DEBUG ((DEBUG_INFO, "[KAT] === Emulator KAT harness begin ===\n"));

  KatPopcnt32_EAX_EBX_partial ();
  KatPopcnt64_RAX_RBX ();
  KatPopcnt32_zero ();
  KatPopcnt32_allset ();
  KatPopcnt16_mem_vm86 ();
  KatPopcnt32_mem_vm86_66 ();
  KatPopcnt32_ssdi_vm86 ();
  KatPopcnt64_mem_rbx ();
  KatPopcnt32_mem_abs_mode32 ();
  KatPopcnt32_mem_abs_dsbase_mode32 ();
  KatPopcnt64_rexb_r11 ();
  KatPopcntEncodings ();
  KatCrc32_byte ();
  KatCrc32_dword ();
  KatCrc32_word ();
  KatCrc32_byte_SIL_rex ();
  KatCrc32_byte_DIL_rex ();
  KatCrc32_byte_BPL_rex ();
  KatCrc32_byte_SPL_rex ();
  KatCrc32_byte_AH_norex ();
  KatCrc32_byte_CH_norex ();
  KatCrc32_byte_DH_norex ();
  KatCrc32_byte_BH_norex ();
  KatCrc32_byte_R8B ();
  KatCrc32_byte_R9B ();
  KatCrc32_byte_R10B ();
  KatCrc32_byte_R11B ();
  KatCrc32_byte_R12B ();
  KatCrc32_byte_R13B ();
  KatCrc32_byte_R14B ();
  KatCrc32_byte_R15B ();
  KatAlignPcmpeqqUnaligned ();
  KatAlignPcmpistriUnaligned ();
  KatGuard_NM_CR0_TS ();
  KatGuard_UD_CR0_EM ();
  KatGuard_UD_NO_OSFXSR ();
  KatGuard_POPCNT_TS ();
  KatGuard_CRC32_TS ();
  KatGuard_MOVBE_TS ();
  KatGuard_RDRAND_TS ();
  KatGuard_RDSEED_TS ();
  KatGuard_XSAVE_TS ();
  KatGuard_XSAVE_NO_OSXSAVE ();
  KatGuard_XGETBV_NO_OSXSAVE ();
  KatGuard_XGETBV_TS_OK ();
  //
  // The three partial-XSAVE tests build their reference image by reading the
  // LIVE FPU with FXSAVE64 and then require the emulated XSAVE to reproduce it
  // byte for byte.  A firmware timer event delivered between the reference and
  // the instruction runs firmware code that may save/restore the FPU in the
  // legacy 32-bit form and change FIP/FDP/FTW/MXCSR under the test; the test
  // would then fail for state it did not establish (the same race recorded for
  // XSAVE_LEGACY_FDP in docs/CI.md).  Mask timer events for these three calls
  // too.  They make no boot-service call, so TPL_HIGH is safe here; the
  // RDRAND/RDSEED path that calls LocateProtocol already ran above.
  //
  {
    EFI_TPL  KatOldTpl;
    BOOLEAN  KatTplRaised;

    KatTplRaised = (BOOLEAN)((gBS != NULL) && (gBS->RaiseTPL != NULL));
    KatOldTpl    = TPL_APPLICATION;
    if (KatTplRaised) {
      KatOldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
    }
    KatXsavePartialX87 ();
    KatXsavePartialSse ();
    KatXsavePartialBoth ();
    if (KatTplRaised) {
      gBS->RestoreTPL (KatOldTpl);
    }
  }
  KatXsaveXcr0Contract ();
  KatXsaveXcr0InitSurvival ();
  KatXsaveXgetbvXss ();
  KatXsaveXsetbvCpl3 ();
  KatXsaveXrstorHeaderOk ();
  KatXsaveXrstorCompacted ();
  KatXsaveXrstorCompBv ();
  KatXsaveXrstorReserved ();
  KatXsaveXrstorXstateBv ();
  KatXsaveXrstorMxcsr ();
  KatXsaveMxcsrReserved ();
  KatXsaveXrstorPartialXmm ();
  KatDecodeRedundantPrefixes ();
  KatDecodeOverlongRejected ();
  KatGuestMemAdOnSuccess ();
  KatGuestMemNoAOnFault ();
  KatGuestMemPreflightNoAd ();
  KatApicSelfIpiDecode ();
  KatApicSelfIpiRoutes ();
  KatVm86IntIretRoundTrip ();
  KatPcmpeqq ();
  KatPcmpgtq ();
  KatPtest ();
  KatPmulld ();
  KatPblendw ();
  KatPinsrd ();
  KatPinsrq ();
  KatPextrd ();
  KatPextrq ();
  KatAesenc ();
  KatAesenclast ();
  KatAesdec ();
  KatAesdeclast ();
  KatAesimc ();
  KatAeskeygenassist ();
  KatPclmulqdq_lo_lo ();
  KatPclmulqdq_lo_hi ();
  KatPclmulqdq_hi_hi ();
  KatRdrand ();
  KatRdseed ();
  KatMovbe_load32 ();
  KatMovbe_store32 ();
  //
  // v61 form coverage: the widths, memory operands and crypto m128 forms the
  // original vectors never encoded.  Every one is listed in
  // EmulatorKATForms.h and re-checked structure-wise by
  // tools/kat_form_coverage.py; the last call in this battery,
  // KatFormCoverage(), requires each of those labels to have passed here.
  //
  KatMovbeWidths ();
  KatRdrandWidths ();
  KatRdseedWidths ();
  KatRdrandRdseedFaults ();
  KatCrc32Widths ();
  //
  // v62 residuals: MOVBE in a 16-bit CS, the REX.W Mod=3 fault forms, the 67
  // address-size forms of the v61 memory operands, and the per-opcode
  // high-register forms of the instructions outside the SSE4.1 table.
  //
  KatMovbeCs16 ();
  KatXsaveRegOperandsRexW ();
  KatAddr32Forms ();
  KatHighRegsEmulated ();
  KatAesMemOps ();
  KatPclmulqdqMem ();
  KatCryptoMemAlign ();
  KatSse42MemOperands ();
  KatPinsrPextrMem ();
  KatPcmpxstrMem ();
  KatXsaveRegOperands ();
  KatHighRegsXsave ();
  KatPcmpistri ();
  KatPcmpistriWord ();
  KatPcmpistriMore ();
  KatPcmpistrm ();
  KatPcmpestri ();
  KatPcmpistri_mem_rax ();
  KatPcmpeqq_rexr_xmm8 ();
  KatPcmpeqq_mem16_vm86 ();
  KatPcmpxstrIstri ();
  KatPcmpxstrIstrm ();
  KatPcmpxstrEstri ();
  KatPcmpxstrEstrm ();
  KatPcmpxstrMode16 ();
  KatPcmpxstrPolarity1 ();
  KatPcmpxstrPolarity3 ();
  KatCpuidXsaveOsxsave ();
  KatCpuidLeaf0D ();
  KatCpuidLeaf0B ();
  KatCpuidTopologyShift ();
  KatTscCalibration ();
  KatCpuidMaxPhyaddr ();
  KatCpuGateCore2 ();
  KatCpuGateNetBurst ();
  KatCpuGateBoundaries ();
  KatMsrPassthroughCore2Platform ();
  KatMsrWriteBitmap ();
  KatMsrDeviationAllowlist ();
  KatVm86LaunchMasks ();
  KatFlightSelfTrigger ();
  KatSse41RowsEntry ();
  KatSse41HighRowsEntry ();
  KatSse41Coverage ();
  KatSse41AlignMovntdqa ();
  KatSse41AlignBlendps ();
  KatSse41AlignPmovsxbw ();
  KatSse41PextrwC5Mem ();
  KatSse41No66Ud ();
  KatSse41FpXm ();
  KatSse41PinsrqPextrq ();
  KatVmxPdptPredicate ();
  KatGuestMemPaeCr3 ();
  KatGuestMemPaePdpteRsvd ();
  KatGuestMemAdReplacePerms ();
  KatGuestMemAdReplaceP0 ();
  KatGuestMemAdReplace2M ();
  KatGuestMemAdReplaceNx ();
  KatGuestMemAdReplaceXpage ();
  //
  // XSAVE/XRSTOR operate on the LIVE x87 state and this test installs a known
  // image with FXRSTOR64 and reads it back with XSAVE64.  A timer interrupt
  // delivered in that window can run firmware code that saves/restores the FPU
  // with the legacy 32-bit FNSAVE/FRSTOR form, which truncates FDP[63:32]; the
  // read-back then reports fdp=0x55667788 instead of 0x155667788 and blames
  // the emulator's layout.  Measured on the legacy DUET rig: the same image
  // failed 2/2 under host load and passed when the window moved.
  //
  // Mask timer events for this one call.  The whole battery must stay below
  // TPL_HIGH: the RDRAND/RDSEED path calls LocateProtocol, which is not legal
  // at TPL_HIGH, so masking everything would replace a timing race with a
  // deadlock.  KatXsaveLegacyFdp itself makes no boot-service call.
  //
  {
    EFI_TPL  KatOldTpl;
    BOOLEAN  KatTplRaised;

    KatTplRaised = (BOOLEAN)((gBS != NULL) && (gBS->RaiseTPL != NULL));
    KatOldTpl    = TPL_APPLICATION;
    if (KatTplRaised) {
      KatOldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);
    }
    KatXsaveLegacyFdp ();
    //
    // XSAVEOPT/XSAVEOPT64 save and restore the LIVE x87/XMM file too, so they
    // run in the same TPL_HIGH window and with the same FXSAVE64 priming.
    //
    KatXsaveopt ();
    if (KatTplRaised) {
      gBS->RestoreTPL (KatOldTpl);
    }
  }
  KatXsaveMaskZeroAccess ();
  KatXsaveHeaderPreserve ();
  KatDecode16Addr67 ();
  KatDecodeRepeatedRex ();
  KatS3ParkA20Stub ();
  KatCr3ValuePolicy ();
  KatDr6SingleStepBs ();
  KatCpuidLeaf0BCoreCount ();
  KatVm86StringIoPredicate ();
  KatNmiEntryInfoOneShot ();
  //
  // v49 (audit 3.1, 3.2, 3.7): the silent-skip class.  These three fail the
  // launch if a failed CPUID/XSETBV ever retires, or if the ACPI scanner's
  // per-pass counters regress.
  //
  KatCpuidFailureNoRipAdvance ();
  KatXsetbvExitNoRipAdvance ();
  KatAcpiScanPerPass ();
  KatArenaBudget ();

  //
  // v50 KAT-audit additions.  Kept after KatArenaBudget() (and their KAT bodies
  // in the PCLMULQDQ block above) so a parallel audit branch touching the end
  // of this function merges without a conflict.
  //
  KatPclmulqdq_carry ();
  KatPclmulqdq_lane01 ();

  //
  // v52 audit additions: C-1, H-1, H-3, M-3, M-6.
  //
  KatVm86WindowPolicy ();
  KatVm86PopfPrefixOrder ();
  KatIoInsnLengthDecode ();
  KatStringIoIndexWrap ();
  KatSipiVectorRange ();
  KatDiagResetSemantics ();

  //
  // v53 audit additions: F-02/F-03 (sleep I/O forms + trust), F-08 (wake CR3),
  // F-09 (all A20 stubs), F-11 (string index width), F-12 (prefix resume),
  // F-13 (XGETBV CPL).
  //
  KatSleepIoForms ();
  KatS3StubA20All ();
  KatStringIoPrefixResume ();
  KatStringIoIndexStore ();
  KatS3WakePdptBelow4G ();
  KatXgetbvCpl ();

  //
  // v56 audit additions: C-3 (AES-128 expansion through the real instruction),
  // C-1/C-2 (VM86 imm8 operand offset), the four launch paths' CR4 read shadow
  // (audit-3 F-1/H-5) and the VM86 SIPI #GP-interception invariant (H-3).
  //
  KatAeskeygenassistExpand ();
  KatVm86Imm8OperandOffset ();
  KatCr4ReadShadowVmxe ();
  KatSipiVm86GpIntercept ();

  //
  // v61: the structural coverage check runs last, after every vector had its
  // chance to pass.  It is silent when an earlier KAT failed (that KAT is the
  // finding), and otherwise names the first form whose vector did not pass.
  //
  KatFormCoverage ();

  DEBUG ((SSE42HV_DEBUG_MILESTONE,
          "[KAT] === Summary: %d passed, %d failed ===\n",
          (UINT32)mKatPass, (UINT32)mKatFail));
  if (mKatFail != 0) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] *** %d EMULATOR DEFECT(S) DETECTED - refusing to launch guest ***\n",
            (UINT32)mKatFail));
    DEBUG ((DEBUG_ERROR,
            "[KAT] *** first failure: %a at check %u ***\n",
            (mKatFirstFailureName != NULL) ? mKatFirstFailureName : "?",
            (UINT32)mKatFirstFailureStep));
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

/**
  The first failing check (NULL when every check passed), its 1-based ordinal,
  the number of checks the harness ran and how many failed.  Added in v60 so
  the driver's refusal record can name the check on a board with no serial
  port; see Sse42HvRefusal.h.
**/
CONST CHAR8 *
EmulatorKatFirstFailureName (
  VOID
  )
{
  return mKatFirstFailureName;
}

UINT32
EmulatorKatFirstFailureStep (
  VOID
  )
{
  return (UINT32)mKatFirstFailureStep;
}

UINT32
EmulatorKatTotalChecks (
  VOID
  )
{
  return (UINT32)(mKatPass + mKatFail);
}

UINT32
EmulatorKatFailures (
  VOID
  )
{
  return (UINT32)mKatFail;
}
