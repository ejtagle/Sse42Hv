/** @file
  x86 instruction decoding helpers used by the SSE4.2 emulator.

  We only decode the small subset of x86-64 needed to recognise an
  SSE4.1 / SSE4.2 instruction and locate its operands:

    - legacy prefixes: 66, F2, F3
    - REX prefix (0x40..0x4F) and its W/R/X/B bits
    - ModR/M byte: mod, reg, rm
    - SIB byte: scale, index, base
    - one-byte and two-byte displacements
    - immediate bytes (imm8 / imm16 / imm32)
    - the 0F, 0F 38, 0F 3A opcode maps entries we care about

  We deliberately do not implement VEX/EVEX prefixes (SSE4.2 is the
  target; AVX is out of scope - and Windows 11's loader does not emit
  AVX before checking XCR0).

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __X86_H__
#define __X86_H__

#include <Uefi.h>

//
// Decoder execution mode (V32/B1).  Derived from CS.L/CS.D at every exit that
// needs a decode; stored per CPU.  See X86_DECODED_INSN.Mode16/Mode32.
//
#define X86_DECODE_MODE_64   0
#define X86_DECODE_MODE_16   1
#define X86_DECODE_MODE_32   2

//
// GPR index -> 64-bit register access.  Indexed by the 4-bit code that
// appears in ModR/M.reg, REX.R-extended ModR/M.reg, and REX.B-extended
// ModR/M.rm (in the "register direct" case).  We need both the 32-bit
// and 64-bit forms; the emulator picks the form by REX.W.
//
typedef enum {
  REG_RAX, REG_RCX, REG_RDX, REG_RBX,
  REG_RSP, REG_RBP, REG_RSI, REG_RDI,
  REG_R8,  REG_R9,  REG_R10, REG_R11,
  REG_R12, REG_R13, REG_R14, REG_R15
} X86_GPR;

//
// XMM register index.  Same 0..15 numerical range but lives in the SSE
// register file.  We store the XMM register state as a 16-byte array
// per register; the index is identical to the ModR/M.reg / rm field.
//
#define XMM_COUNT  16

//
// REX bits.
//
#define REX_W   BIT3   // 0x08
#define REX_R   BIT2   // 0x04
#define REX_X   BIT1   // 0x02
#define REX_B   BIT0   // 0x01
#define REX_PREFIX_MASK 0xF0
#define REX_PREFIX_BASE 0x40

//
// Legacy prefix set.
//
// SegmentOverride records the LAST segment-override prefix seen in the
// legacy prefix group (the SDM says only one takes effect; if multiple
// are present, the last one wins).  Encoding: 0 = none (default DS:
// for most operands, SS: for RBP/RSP-based operands, per the SDM's
// default-segment rules); 1=ES, 2=CS, 3=SS, 4=DS, 5=FS, 6=GS.
//
// In 64-bit long mode only FS and GS have non-zero segment bases
// (CS/DS/ES/SS bases are forced to 0 by the architecture), so
// DecodeMemOperand() only adds the base for the FS (0x64) and GS
// (0x65) cases.  The other overrides are still recorded so a future
// 16/32-bit guest path can honour them, but in this long-mode-only
// hypervisor they are effectively no-ops on the address.
//
typedef enum {
  X86_SEG_DEFAULT = 0,   // DS for most, SS for [rbp]/[rsp] - handled by caller
  X86_SEG_ES      = 1,
  X86_SEG_CS      = 2,
  X86_SEG_SS      = 3,
  X86_SEG_DS      = 4,
  X86_SEG_FS      = 5,
  X86_SEG_GS      = 6,
} X86_SEGMENT_OVERRIDE;

typedef struct {
  BOOLEAN                Has66;
  BOOLEAN                HasF2;
  BOOLEAN                HasF3;
  BOOLEAN                HasAddrSize67;       // 0x67 address-size override seen
  X86_SEGMENT_OVERRIDE   Segment;             // last segment override (0x26/2E/36/3E/64/65)
} X86_LEGACY_PREFIXES;

//
// Decoded instruction.  Enough to dispatch the SSE4.2 instructions
// we emulate.
//
typedef struct {
  X86_LEGACY_PREFIXES  Legacy;
  UINT8                 Rex;        // 0 if no REX, else 0x40..0x4F

  //
  // Opcode map.  One-byte / two-byte (0F) / three-byte (0F 38, 0F 3A).
  //
  UINT8                 Map;        // 1, 2, 3 (38), or 4 (3A)
  UINT8                 Opcode;     // primary opcode byte

  //
  // ModR/M and SIB - present if the instruction uses them, which all
  // SSE4.2 ones do.
  //
  BOOLEAN               HasModRm;
  UINT8                 ModRm;
  UINT8                 Mod;       // (ModRm >> 6) & 3
  UINT8                 Reg;       // (ModRm >> 3) & 7   (+ REX.R << 3)
  UINT8                 Rm;        // (ModRm >> 0) & 7   (+ REX.B << 3)

  BOOLEAN               HasSib;
  UINT8                 Sib;
  UINT8                 Scale;     // (Sib >> 6) & 3
  UINT8                 Index;     // (Sib >> 3) & 7   (+ REX.X << 3)
  UINT8                 Base;      // (Sib >> 0) & 7   (+ REX.B << 3)

  //
  // Displacement: 0, 1, or 4 bytes; sign-extended to 64 bits.
  //
  UINT8                 DispSize;  // 0, 1, 4 (8 if REX.W && special-case)
  INT64                 Disp;

  //
  // Effective linear address of the memory operand, if any.
  //
  BOOLEAN               IsMem;
  UINT64                MemAddr;

  //
  // Execution-mode size resolution (v0.25.11, three modes in V32/B1).  The
  // decoder must distinguish LONG mode (CS.L=1), 32-bit protected/compat mode
  // (CS.L=0, CS.D=1) and 16-bit mode (CS.L=0, CS.D=0):
  //   * long mode: default operand 32 / address 64; 66 -> 16, 67 -> 32;
  //     mod=00 rm=101 is RIP-relative; REX exists;
  //   * 32-bit mode: default operand 32 / address 32; 66 -> 16, 67 -> 16-bit
  //     addressing; mod=00 rm=101 is an ABSOLUTE [disp32] (NOT RIP-relative);
  //     no REX (0x40..0x4F are INC/DEC opcodes); addresses/registers truncate
  //     to 32 bits;
  //   * 16-bit mode: default operand/address 16; 66/67 raise them to 32.
  // Without the middle mode, 32-bit compatibility code was decoded as long
  // mode: its absolute [disp32] global references became RIP-relative and the
  // effective address was wrong (the audit's 1.6).
  //
  BOOLEAN               Mode16;   // decoded in a 16-bit (non-long) context
  BOOLEAN               Mode32;   // decoded in a 32-bit (compat) context
  BOOLEAN               Addr16;   // 16-bit effective addressing
  BOOLEAN               Addr32;   // 32-bit effective addressing (not long)
  BOOLEAN               OpSize16; // 16-bit operand size after prefix/Rex.W


  //
  // Immediate.  imm8 for SSE4.2 compare/blend/extract ops.
  //
  UINT8                 ImmSize;   // 0, 1, 2, 4
  UINT64                Imm;

  //
  // Total length of the instruction in bytes, including prefixes.
  //
  UINT8                 Length;

  //
  // The first 16 bytes of the instruction stream as fetched from guest
  // RIP.  We re-parse from this buffer; the caller is responsible for
  // having read it out of guest memory.
  //
  UINT8                 Bytes[16];
} X86_DECODED_INSN;

//
// Register accessors.  These are implemented in Emulator.c because they
// need to reach into the saved guest GPR / XMM state stored on the host
// stack by the VM-exit trampoline.
//
UINT64
X86GetGpr64 (
  X86_GPR  Reg
  );

UINT32
X86GetGpr32 (
  X86_GPR  Reg
  );

UINT16
X86GetGpr16 (
  X86_GPR  Reg
  );

UINT8
X86GetGpr8 (
  X86_GPR  Reg,
  BOOLEAN  IsHighByte
  );

VOID
X86SetGpr64 (
  X86_GPR  Reg,
  UINT64   Value
  );

VOID
X86SetGpr32 (
  X86_GPR  Reg,
  UINT32   Value
  );

VOID
X86SetGpr16 (
  X86_GPR  Reg,
  UINT16   Value
  );

VOID
X86SetGpr8 (
  X86_GPR  Reg,
  BOOLEAN  IsHighByte,
  UINT8    Value
  );

VOID
X86GetXmm (
  UINT8   Index,
  UINT8   *Out16    // must point to 16 bytes
  );

VOID
X86SetXmm (
  UINT8           Index,
  CONST UINT8     *In16    // must point to 16 bytes
  );

#endif // __X86_H__
