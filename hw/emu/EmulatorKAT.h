/** @file
  Known-answer test vectors for the SSE4.2 hypervisor emulator.

  The individual instruction streams and expected values here are maintained by
  hand (one entry per named corner).  The bulk differential table lives in
  EmulatorKATPcmpxstr.h, which IS generated - see scripts/pcmpxstr_diff.cc
  (--emit-kat).  Never hand-edit that file.

  Each KAT entry has: a name, the instruction byte stream, a
  C statement that sets up gGuestCurrent + XMM registers, and a
  description of what the post-emulation state should be.  The
  C harness (EmulatorKAT.c) drives each one through
  EmulatorEmulateStream() and prints PASS/FAIL.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __EMULATOR_KAT_H__
#define __EMULATOR_KAT_H__

// Total number of KAT entries.
//
// v50 (KAT audit): this said 53 while the enum ended at id 50 (51 ids) - a
// stale macro, harmless only because nothing iterates the enum.  The two new
// carry-lane PCLMULQDQ KATs below fill the gap, so the macro and the enum now
// agree at 53 ids; EmulatorKAT.c carries a STATIC_ASSERT that keeps them from
// drifting again.
#define EMULATOR_KAT_COUNT 63

// Each entry: { name, insn_len, insn_bytes, setup_c, verify_desc }
typedef struct {
  CONST CHAR8  *Name;
  UINT8         InsnLen;
  CONST UINT8  *Insn;
  CONST CHAR8  *VerifyDesc;
} EMULATOR_KAT_ENTRY;

// Note: the setup_c fragments are too rich for a static table
// (they reference XMM register contents, immediate values, etc.).
// So instead of a data table, we emit a single switch statement
// in EmulatorKAT.c that handles each entry by name.  This header
// just enumerates the names so both sides agree.

typedef enum {
  EmuKat_POPCNT32_EAX_EBX = 0,
  EmuKat_POPCNT64_RAX_RBX = 1,
  EmuKat_POPCNT32_EAX_EBX_zero = 2,
  EmuKat_POPCNT32_EAX_EBX_allset = 3,
  EmuKat_CRC32_byte_A = 4,
  EmuKat_CRC32_dword = 5,
  EmuKat_PCMPEQQ_eq_lane0_neq_lane1 = 6,
  EmuKat_PCMPGTQ_signed = 7,
  EmuKat_PTEST_partial_overlap = 8,
  EmuKat_PMULLD_basic = 9,
  EmuKat_PBLENDW_imm55 = 10,
  EmuKat_PINSRD_lane1 = 11,
  EmuKat_PEXTRD_lane2 = 12,
  EmuKat_AESENC_KAT = 13,
  EmuKat_AESENCLAST_KAT = 14,
  EmuKat_AESDEC_KAT = 15,
  EmuKat_AESDECLAST_KAT = 16,
  EmuKat_AESIMC_KAT = 17,
  EmuKat_AESKEYGENASSIST_rcon01 = 18,
  EmuKat_PCLMULQDQ_lo_lo = 19,
  EmuKat_PCLMULQDQ_lo_hi = 20,
  EmuKat_PCLMULQDQ_hi_hi = 21,
  EmuKat_RDRAND_EAX_behavioral = 22,
  EmuKat_RDSEED_EAX_behavioral = 23,
  EmuKat_MOVBE_load32 = 24,
  EmuKat_MOVBE_store32 = 25,
  EmuKat_PCMPISTRI_equal_any = 26,
  EmuKat_PCMPISTRM_equal_any = 27,
  EmuKat_CRC32_word = 28,
  EmuKat_PCMPESTRI_equal_any = 29,
  EmuKat_POPCNT64_MEM_RBX = 30,
  EmuKat_POPCNT64_REXB_R11 = 31,
  EmuKat_PCMPISTRI_MEM_RAX = 32,
  EmuKat_PCMPEQQ_REXR_XMM8 = 33,
  EmuKat_PCMPEQQ_MEM16_VM86 = 34,
  //
  // CRC32 r32, r/m8 byte-register decoding: any REX prefix selects
  // SPL/BPL/SIL/DIL; only a REX-less encoding selects AH/CH/DH/BH.  Before
  // this, the code tested REX.B instead of "REX present", so `CRC32 R8D, SIL`
  // read DH (and DIL/BPL/SPL read BH/CH/AH).
  //
  EmuKat_CRC32_byte_SIL_rex = 35,
  EmuKat_CRC32_byte_DIL_rex = 36,
  EmuKat_CRC32_byte_BPL_rex = 37,
  EmuKat_CRC32_byte_SPL_rex = 38,
  EmuKat_CRC32_byte_AH_norex = 39,
  EmuKat_CRC32_byte_CH_norex = 40,
  EmuKat_CRC32_byte_DH_norex = 41,
  EmuKat_CRC32_byte_BH_norex = 42,
  //
  // Architectural XMM guards: CR0.EM=1 / CR4.OSFXSR=0 -> #UD, CR0.TS=1 ->
  // #NM, and the GPR-only instructions must keep working with TS set.
  //
  EmuKat_GUARD_NM_CR0_TS = 43,
  EmuKat_GUARD_UD_CR0_EM = 44,
  EmuKat_GUARD_UD_NO_OSFXSR = 45,
  EmuKat_GUARD_POPCNT_TS = 46,
  EmuKat_GUARD_CRC32_TS = 47,
  EmuKat_GUARD_MOVBE_TS = 48,
  EmuKat_GUARD_RDRAND_TS = 49,
  EmuKat_GUARD_RDSEED_TS = 50,
  //
  // v50: the original three PCLMULQDQ KATs only multiplied 2*3 = 6 in the four
  // lane combinations, so they never exercised the 64x64->128 carry/shift
  // plumbing or the imm8[0] lane select with a full 128-bit product.  These
  // two add a dense operands vector and the missing lo*hi lane pair.
  //
  EmuKat_PCLMULQDQ_carry = 51,
  EmuKat_PCLMULQDQ_lane01 = 52,
  //
  // v52 audit: C-1/H-1/H-3/M-3/M-6 pure-helper pins.  These are the decisions
  // that used to be raw host dereferences or first-byte guesses; the KAT makes
  // a regression a boot failure instead of a root fault or a guest triple
  // fault.
  //
  EmuKat_VM86_WINDOW_POLICY = 53,
  EmuKat_VM86_POPF_PREFIX_ORDER = 54,
  EmuKat_IO_INSN_LENGTH_DECODE = 55,
  EmuKat_STRING_IO_INDEX_WRAP = 56,
  EmuKat_SIPI_VECTOR_RANGE = 57,
  EmuKat_DIAG_RESET_SEMANTICS = 58,
  //
  // v56 audit: C-1/C-2 operand offset, C-3 AESKEYGENASSIST lanes (end-to-end
  // FIPS-197 expansion), the four launch paths' CR4 read shadow, and the VM86
  // SIPI #GP-interception invariant.  (The fetch-cache CR3 key the audit
  // flagged as L-3 is already pinned by GUESTMEM_PAE_CR3 - and the claim itself
  // is wrong: 0xFFFFFFFFF is a 36-bit mask, so it keeps bits 11:0.)
  //
  EmuKat_AESKEYGENASSIST_EXPAND = 59,
  EmuKat_VM86_IMM8_OPERAND_OFFSET = 60,
  EmuKat_CR4_READ_SHADOW_VMXE = 61,
  EmuKat_SIPI_VM86_GP_INTERCEPT = 62,
} EMULATOR_KAT_ID;

// Instruction byte streams (one per KAT).
STATIC CONST UINT8  mKatInsn_POPCNT32_EAX_EBX[] = { 0xF3, 0x0F, 0xB8, 0xC3 };
STATIC CONST UINT8  mKatInsn_POPCNT64_RAX_RBX[] = { 0xF3, 0x48, 0x0F, 0xB8, 0xC3 };
STATIC CONST UINT8  mKatInsn_POPCNT32_EAX_EBX_zero[] = { 0xF3, 0x0F, 0xB8, 0xC3 };
STATIC CONST UINT8  mKatInsn_POPCNT32_EAX_EBX_allset[] = { 0xF3, 0x0F, 0xB8, 0xC3 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_A[] = { 0xF2, 0x0F, 0x38, 0xF0, 0xC3 };
STATIC CONST UINT8  mKatInsn_CRC32_dword[] = { 0xF2, 0x0F, 0x38, 0xF1, 0xC3 };
STATIC CONST UINT8  mKatInsn_PCMPEQQ_eq_lane0_neq_lane1[] = { 0x66, 0x0F, 0x38, 0x29, 0xC1 };
STATIC CONST UINT8  mKatInsn_PCMPGTQ_signed[] = { 0x66, 0x0F, 0x38, 0x37, 0xC1 };
STATIC CONST UINT8  mKatInsn_PTEST_partial_overlap[] = { 0x66, 0x0F, 0x38, 0x17, 0xC1 };
STATIC CONST UINT8  mKatInsn_PMULLD_basic[] = { 0x66, 0x0F, 0x38, 0x40, 0xC1 };
STATIC CONST UINT8  mKatInsn_PBLENDW_imm55[] = { 0x66, 0x0F, 0x3A, 0x0E, 0xC1, 0x55 };
STATIC CONST UINT8  mKatInsn_PINSRD_lane1[] = { 0x66, 0x0F, 0x3A, 0x22, 0xC0, 0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRD_lane2[] = { 0x66, 0x0F, 0x3A, 0x16, 0xC0, 0x02 };
//
// V31 (C-4): the 64-bit REX.W forms.  These used to decode as the 32-bit forms,
// so the upper half of the inserted value was dropped and pextrq zero-extended
// a 32-bit destination - silently wrong results in a CI-era hash path, with no
// #UD and no #GP.
//
// pinsrq xmm0, rax, 1  ==  66 REX.W 0F 3A 22 /r ib, ModRM C0 (xmm0 <- rax)
//
STATIC CONST UINT8  mKatInsn_PINSRQ_lane1[] = { 0x66, 0x48, 0x0F, 0x3A, 0x22, 0xC0, 0x01 };
STATIC CONST UINT8  mKatInsn_PEXTRQ_lane1[] = { 0x66, 0x48, 0x0F, 0x3A, 0x16, 0xC0, 0x01 };
STATIC CONST UINT8  mKatInsn_AESENC_KAT[] = { 0x66, 0x0F, 0x38, 0xDC, 0xC1 };
STATIC CONST UINT8  mKatInsn_AESENCLAST_KAT[] = { 0x66, 0x0F, 0x38, 0xDD, 0xC1 };
STATIC CONST UINT8  mKatInsn_AESDEC_KAT[] = { 0x66, 0x0F, 0x38, 0xDE, 0xC1 };
STATIC CONST UINT8  mKatInsn_AESDECLAST_KAT[] = { 0x66, 0x0F, 0x38, 0xDF, 0xC1 };
STATIC CONST UINT8  mKatInsn_AESIMC_KAT[] = { 0x66, 0x0F, 0x38, 0xDB, 0xC1 };
STATIC CONST UINT8  mKatInsn_AESKEYGENASSIST_rcon01[] = { 0x66, 0x0F, 0x3A, 0xDF, 0xC1, 0x01 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_lo_lo[] = { 0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x00 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_lo_hi[] = { 0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x10 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_hi_hi[] = { 0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x11 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_carry[] = { 0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x00 };
STATIC CONST UINT8  mKatInsn_PCLMULQDQ_lane01[] = { 0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x01 };
STATIC CONST UINT8  mKatInsn_RDRAND_EAX_behavioral[] = { 0x0F, 0xC7, 0xF0 };
STATIC CONST UINT8  mKatInsn_RDSEED_EAX_behavioral[] = { 0x0F, 0xC7, 0xF8 };
STATIC CONST UINT8  mKatInsn_MOVBE_load32[] = { 0x0F, 0x38, 0xF0, 0x03 };
STATIC CONST UINT8  mKatInsn_MOVBE_store32[] = { 0x0F, 0x38, 0xF1, 0x03 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_equal_any[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x00 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_eqany[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x03 };

// imm8=0x07: word (bit0), signed (bit1=1), ranges (bits3:2=01), positive.
// 0x05 would be *unsigned* words - imm8[1]=0 means unsigned per the SDM.
STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_ranges_signed[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x07 };

// imm8=0x06: byte (bit0=0), signed (bit1=1), ranges
STATIC CONST UINT8  mKatInsn_PCMPISTRI_byte_ranges_signed[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x06 };

// imm8=0x06: byte, signed, ranges whose interval crosses the sign boundary:
// A={-16,+16} matches B={-1,+15} when signed, nothing when unsigned.
STATIC CONST UINT8  mKatInsn_PCMPISTRI_byte_ranges_signboundary[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x06 };

// imm8=0x03: word (bit0), signed (bit1), equal any (bits3:2=00), positive.
// Both operands hold 8 non-null word lanes, so ZF and SF must be clear.
STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_full_len[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x03 };

// imm8=0x03: word, signed, equal any, no match: ECX must be 8 (word lanes).
STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_nomatch_idx[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x03 };

// imm8=0x0D: word, unsigned, equal ordered (bit0=1 word, bit1=0 unsigned,
// bits3:2=11).  The old comment said 0x0C, which is the byte form.
STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_eqordered[] = { 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x0D };
STATIC CONST UINT8  mKatInsn_PCMPISTRM_equal_any[] = { 0x66, 0x0F, 0x3A, 0x62, 0xC1, 0x20 };
//
// CRC32 r32, r/m16 - F2 66 0F 38 F1 /r.  The 0x66 operand-size prefix
// selects the 16-bit source.  ModR/M 0xC3 = EBX (reg=0=EAX dst, rm=3=EBX src).
// Exercises the Has66 branch added to EmuCrc32 in v0.24.1.
//
STATIC CONST UINT8  mKatInsn_CRC32_word[] = { 0xF2, 0x66, 0x0F, 0x38, 0xF1, 0xC3 };

//
// CRC32 r32, r/m8 - the REX-no-bits prefix 0x40 must still select the
// SPL/BPL/SIL/DIL byte registers (ModR/M mod=11, reg=0=EAX destination).
// The byte value comes from the low byte of RSP/RBP/RSI/RDI, NOT from the
// AH/CH/DH/BH byte that the same rm field names without REX.
//
STATIC CONST UINT8  mKatInsn_CRC32_byte_SIL_rex[] = { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC6 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_DIL_rex[] = { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC7 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_BPL_rex[] = { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC5 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_SPL_rex[] = { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC4 };
//
// The REX-less AH/CH/DH/BH forms: same ModR/M bytes, no REX prefix at all.
//
STATIC CONST UINT8  mKatInsn_CRC32_byte_AH_norex[] = { 0xF2, 0x0F, 0x38, 0xF0, 0xC4 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_CH_norex[] = { 0xF2, 0x0F, 0x38, 0xF0, 0xC5 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_DH_norex[] = { 0xF2, 0x0F, 0x38, 0xF0, 0xC6 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_BH_norex[] = { 0xF2, 0x0F, 0x38, 0xF0, 0xC7 };

//
// CRC32 r32, R8B..R15B: REX.B extends the rm field to registers 8..15, and the
// decoder stores that extension in In->Rm bit 3.  The pre-V29 emulator masked
// it back off (`In->Rm & 7`) and therefore read AL/CL/DL/BL instead of the
// low byte of R8..R15 - a silent wrong CRC for the byte-register forms of the
// high registers.  REX = 0x41 (B only); ModR/M C0..C7 = mod=11, reg=0 (EAX),
// rm=0..7 (R8..R15).
//
STATIC CONST UINT8  mKatInsn_CRC32_byte_R8B[]  = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC0 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R9B[]  = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC1 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R10B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC2 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R11B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC3 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R12B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC4 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R13B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC5 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R14B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC6 };
STATIC CONST UINT8  mKatInsn_CRC32_byte_R15B[] = { 0xF2, 0x41, 0x0F, 0x38, 0xF0, 0xC7 };

//
// PCMPESTRI xmm1, xmm2, imm8 - 66 0F 3A 61 /r ib.  The explicit-length
// variant: lengths come from EAX (len A) and EDX (len B).
// ModR/M 0xCA = (mod=11, reg=1=xmm1=A, rm=2=xmm2=B).  imm8=0x00 selects
// byte form, unsigned, equal-any aggregation, positive polarity, index
// output.  Equal-any sets bit j of IntRes1 when B[j] (the SOURCE) appears in A:
// A="hello", B="world" -> B[1]='o' is the first char of B present in A ->
// bit1 set -> LSB = 1 -> ECX = 1.
//
STATIC CONST UINT8  mKatInsn_PCMPESTRI_equal_any[] = { 0x66, 0x0F, 0x3A, 0x61, 0xCA, 0x00 };

//
// Memory-operand and high-register forms (LV15).  Every VEC KAT above uses
// mod=11 and registers 0..3 only, so an addressing or REX bug was invisible to
// the harness:
//
//   POPCNT64_MEM_RBX    F3 REX.W 0F B8 /r  with ModR/M 0x03 = POPCNT RAX, [RBX]
//   POPCNT64_REXB_R11   F3 REX.W|B 0F B8 /r with ModR/M 0xC3 = POPCNT RAX, R11
//   PCMPISTRI_MEM_RAX   66 0F 3A 63 /r ib with ModR/M 0x00 = xmm0 vs [RAX]
//   PCMPEQQ_REXR_XMM8   66 REX.R 0F 38 29 /r with ModR/M 0xC1 = PCMPEQQ XMM8, XMM1
//   PCMPEQQ_MEM16_VM86  66 0F 38 29 /r with ModR/M 0x07, decoded in 16-bit mode
//                       as PCMPEQQ XMM0, [BX] (segment base applied)
//
STATIC CONST UINT8  mKatInsn_POPCNT64_MEM_RBX[]   = { 0xF3, 0x48, 0x0F, 0xB8, 0x03 };
STATIC CONST UINT8  mKatInsn_POPCNT64_REXB_R11[]  = { 0xF3, 0x49, 0x0F, 0xB8, 0xC3 };
STATIC CONST UINT8  mKatInsn_PCMPISTRI_MEM_RAX[]  = { 0x66, 0x0F, 0x3A, 0x63, 0x00, 0x00 };
STATIC CONST UINT8  mKatInsn_PCMPEQQ_REXR_XMM8[]  = { 0x66, 0x44, 0x0F, 0x38, 0x29, 0xC1 };
STATIC CONST UINT8  mKatInsn_PCMPEQQ_MEM16_VM86[] = { 0x66, 0x0F, 0x38, 0x29, 0x07 };

#endif // __EMULATOR_KAT_H__
