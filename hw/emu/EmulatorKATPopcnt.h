/** @file
  Per-encoding known-answer table for POPCNT (F3 0F B8 /r).

  The table lists every encoding of POPCNT that the emulator claims to
  support (plus the encodings it must refuse), one row per encoding, and
  is replayed at boot by KatPopcntEncodings() in EmulatorKAT.c through the
  real decoder and the real instruction semantics.  A mismatch is a KAT
  failure, and EmulatorKAT() refuses to launch the guest on any failure.

  Why a table and not one targeted test per corner: the claim this driver
  makes is per *encoding*, not per mnemonic.  A row carries the complete
  instruction bytes (prefixes included), the synthetic machine state, the
  exact post-state (full destination GPR and full RFLAGS) and the expected
  fault, so a decoder change that drops a prefix, a width or an addressing
  form fails at boot instead of silently miscounting in the guest.

  The expected values are derived independently of the emulator: the
  set-bit counts are plain integer popcounts (see docs/EMULATED_POPCNT.md,
  which records the operand patterns and the arithmetic), and the
  instruction bytes are checked with an independent disassembler.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef EMULATOR_KAT_POPCNT_H_
#define EMULATOR_KAT_POPCNT_H_

#define POPCNT_KAT_COUNT  17

//
// How the runner must place the memory operand of a row.
//
#define POPCNT_KAT_ADDR_REG     0   // register source, no memory operand
#define POPCNT_KAT_ADDR_RBX     1   // [rbx], RBX = address of buffer A
#define POPCNT_KAT_ADDR_FS      2   // fs:[disp32], FS.base = A, GS.base = B
#define POPCNT_KAT_ADDR_GS      3   // gs:[disp32], FS.base = A, GS.base = B
#define POPCNT_KAT_ADDR_67_FS   4   // 67 fs:[disp32], FS.base = A - disp
//
// Expected fault.  POPCNT's only fault for these encodings is #UD (no F3,
// or the LOCK prefix, which POPCNT does not allow).  The dispatcher turns
// EFI_UNSUPPORTED from the emulator into #UD, so the runner requires that
// status plus "the instruction did not retire".
//
#define POPCNT_KAT_FAULT_NONE   0
#define POPCNT_KAT_FAULT_UD     1

//
// No GPR source (the source is the memory operand).
//
#define POPCNT_KAT_NO_SRC_REG   0xFF

//
// Starting RFLAGS is deliberately non-zero: CF, PF, AF, ZF, SF, OF, IF and
// DF are all set, so "cleared by POPCNT" is distinguishable from "never
// touched", and the non-arithmetic flags (IF, DF) are pinned as preserved.
// POPCNT leaves bit 1 (the always-one reserved bit) set.
//
#define POPCNT_KAT_INIT_RFLAGS  0x0000000000000ED7ULL
#define POPCNT_KAT_RFLAGS_NONZERO 0x0000000000000602ULL // ZF=0 after a non-zero count
#define POPCNT_KAT_RFLAGS_ZERO    0x0000000000000642ULL // ZF=1 after a zero count

//
// A row is the complete test: encoding, setup and expected post-state.
//
typedef struct {
  CONST CHAR8  *Name;
  UINT8         Insn[12];
  UINT8         InsnLen;
  UINT8         AddrKind;         // POPCNT_KAT_ADDR_*
  UINT8         DstReg;           // X86_GPR written by ModR/M.reg (+REX.R)
  UINT8         SrcReg;           // X86_GPR read from ModR/M.rm, or NO_SRC_REG
  UINT64        SrcValue;         // value loaded into SrcReg
  UINT64        DstInit;          // value in DstReg before the instruction
  UINT64        ExpectedDst;      // full expected value of DstReg afterwards
  UINT64        InitRflags;
  UINT64        ExpectedRflags;   // full RFLAGS value afterwards
  UINT8         ExpectedFault;    // POPCNT_KAT_FAULT_*
} POPCNT_KAT_ROW;

//
// Byte-level evidence for the source patterns (all counts are plain
// integer popcounts; docs/EMULATED_POPCNT.md records the derivation):
//
//   buffer A = 0F 00 0F 0F FF FF FF FF 00...00
//     16-bit read 0x000F             ->  4 set bits
//     32-bit read 0x0F0F000F         -> 12 set bits
//     64-bit read 0xFFFFFFFF0F0F000F -> 44 set bits
//   buffer B = 03 00 00 00 FF FF FF FF 00...00
//     16/32-bit read 0x00000003      ->  2 set bits
//     64-bit read 0xFFFFFFFF00000003 -> 34 set bits
//
// The 16/32/64-bit counts therefore all differ for buffer A, so a wrong
// operand width changes the result; FS.base and GS.base point at different
// buffers (A and B), so an ignored or swapped override changes it too.
//
STATIC CONST POPCNT_KAT_ROW  mPopcntKat[POPCNT_KAT_COUNT] = {
  //
  // The basic dispatch, kept from the original KAT: F3 0F B8 /r, r32, reg.
  // The source has 32 set bits, so an r64 misdecode would return 0x20.
  //
  { "POPCNT_R32_RR",
    { 0xF3,0x0F,0xB8,0xC3 }, 4, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x10ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // REX.W selects the 64-bit count.  Same source: 32 set bits, not 16.
  //
  { "POPCNT_R64_RR",
    { 0xF3,0x48,0x0F,0xB8,0xC3 }, 5, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x20ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 66 selects the 16-bit form: count only the low 16 source bits (0x000F
  // -> 4) and preserve the destination's upper 48 bits.  A 32-bit decode
  // would count 20 and zero the upper half (0x14); a 64-bit decode would
  // count 52.
  //
  { "POPCNT_R16_RR",
    { 0x66,0xF3,0x0F,0xB8,0xC3 }, 5, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xFFFFFFFFFFFF000FULL, 0xA5A5A5A512345678ULL,
    0xA5A5A5A512340004ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 32-bit memory read of buffer A: 12 set bits.  A 16-bit read would see
  // 4 and a 64-bit read would see 44.
  //
  { "POPCNT_R32_MEM",
    { 0xF3,0x0F,0xB8,0x03 }, 4, POPCNT_KAT_ADDR_RBX,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x0CULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 64-bit memory read of buffer A: 44 set bits.
  //
  { "POPCNT_R64_MEM",
    { 0xF3,0x48,0x0F,0xB8,0x03 }, 5, POPCNT_KAT_ADDR_RBX,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x2CULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 16-bit memory read of buffer A: 4 set bits, destination upper half kept.
  //
  { "POPCNT_R16_MEM",
    { 0x66,0xF3,0x0F,0xB8,0x03 }, 5, POPCNT_KAT_ADDR_RBX,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xA5A5A5A512345678ULL,
    0xA5A5A5A512340004ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 66 and REX.W together: REX.W wins (SDM: REX.W overrides the 66 operand
  // size), so this is the 64-bit form and counts 32 bits, not 4.
  //
  { "POPCNT_R64_RR_66_REXW",
    { 0x66,0xF3,0x48,0x0F,0xB8,0xC3 }, 6, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x20ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // FS override.  The disp32 is 0x80000000 (sign-extended in long mode);
  // FS.base is A + 0x80000000, so the effective address is exactly A.
  // Ignoring the override would read 0xFFFFFFFF80000000 (unmapped); using
  // GS.base instead would read buffer B and return 2 instead of 12.
  //
  { "POPCNT_R32_FS",
    { 0xF3,0x64,0x0F,0xB8,0x04,0x25,0x00,0x00,0x00,0x80 }, 10,
    POPCNT_KAT_ADDR_FS,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x0CULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // GS override - the Windows kernel's real per-CPU case.  GS.base points
  // at buffer B (2 set bits); FS.base still points at A, so an
  // FS-for-GS mix-up returns 12.
  //
  { "POPCNT_R32_GS",
    { 0xF3,0x65,0x0F,0xB8,0x04,0x25,0x00,0x00,0x00,0x80 }, 10,
    POPCNT_KAT_ADDR_GS,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x02ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // 67 (32-bit address size) must zero-extend the effective offset before
  // the segment base is added.  With FS.base = A - 0x80000000 the correct
  // (zero-extended) address is A; ignoring 67 sign-extends the same disp32
  // and reads A - 2^32, which is not buffer A.
  //
  { "POPCNT_R32_67_FS",
    { 0xF3,0x67,0x64,0x0F,0xB8,0x04,0x25,0x00,0x00,0x00,0x80 }, 11,
    POPCNT_KAT_ADDR_67_FS,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x0CULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // Two REX prefixes are legal; only the last is effective.  No REX.W, so
  // this is POPCNT EAX,EAX and counts 16 bits of the 32-bit source.
  //
  { "POPCNT_R32_REX_REPEAT",
    { 0xF3,0x40,0x40,0x0F,0xB8,0xC0 }, 6, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RAX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x10ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // Repeated mandatory F3: legacy prefixes may repeat and are redundant
  // (SDM Vol. 2A 2.3.1), so this executes exactly like the basic form.
  //
  { "POPCNT_R32_F3_REPEAT",
    { 0xF3,0xF3,0x0F,0xB8,0xC3 }, 5, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x10ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // REX.R extends the destination to R8 (a register the source never
  // touches), so a decoder that drops REX.R writes RAX and fails.
  //
  { "POPCNT_R32_REXR",
    { 0xF3,0x44,0x0F,0xB8,0xC3 }, 5, POPCNT_KAT_ADDR_REG,
    REG_R8, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0x10ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // REX.W + GS override: the 64-bit form of the kernel's real case.  Reads
  // 8 bytes of buffer B (34 set bits), not the 32-bit form (2).
  //
  { "POPCNT_R64_GS",
    { 0xF3,0x65,0x48,0x0F,0xB8,0x04,0x25,0x00,0x00,0x00,0x80 }, 11,
    POPCNT_KAT_ADDR_GS,
    REG_RAX, POPCNT_KAT_NO_SRC_REG, 0, 0xDEADBEEFDEADBEEFULL,
    0x22ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_NONZERO,
    POPCNT_KAT_FAULT_NONE },

  //
  // No F3: 0F B8 is unassigned without the mandatory prefix, so this must
  // raise #UD and must not retire (RIP and the destination stay untouched).
  //
  { "POPCNT_UD_NO_F3",
    { 0x0F,0xB8,0xC3 }, 3, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0xDEADBEEFDEADBEEFULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_INIT_RFLAGS,
    POPCNT_KAT_FAULT_UD },

  //
  // LOCK is not allowed on POPCNT; the encoding must raise #UD, not execute
  // locked.  (The decoder does not consume F0 as a prefix at all, so this
  // also pins the refusal path and RIP not advancing.)
  //
  { "POPCNT_UD_LOCK",
    { 0xF0,0xF3,0x0F,0xB8,0xC3 }, 5, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0xF0F0F0F0F0F0F0F0ULL, 0xDEADBEEFDEADBEEFULL,
    0xDEADBEEFDEADBEEFULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_INIT_RFLAGS,
    POPCNT_KAT_FAULT_UD },

  //
  // Zero count: the destination becomes 0 and ZF is set, while CF/PF/AF/SF/OF
  // are still cleared.  This is the only row whose expected ZF differs.
  //
  { "POPCNT_R32_ZERO",
    { 0xF3,0x0F,0xB8,0xC3 }, 4, POPCNT_KAT_ADDR_REG,
    REG_RAX, REG_RBX, 0, 0xDEADBEEFDEADBEEFULL,
    0x0ULL, POPCNT_KAT_INIT_RFLAGS, POPCNT_KAT_RFLAGS_ZERO,
    POPCNT_KAT_FAULT_NONE },
};

#endif // EMULATOR_KAT_POPCNT_H_
