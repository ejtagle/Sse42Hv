/** @file
  Instruction-length decoder for AMD-V (SVM) intercepts the emulator does not
  own.  See SvmDecode.h for why this cannot reuse Emulator.c's Decode().

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include "SvmDecode.h"
#include "SvmBuildFlags.h"

//
// The decoder exists only for the AMD-V bring-up paths; a shipped (release)
// profile must not carry it, exactly like Svm.c's test code.  The host-side
// verification harness compiles with -DSSE42HV_SVM_LAUNCH=1.
//
#if SSE42HV_SVM_LAUNCH

#define SVM_MODE_16  X86_DECODE_MODE_16
#define SVM_MODE_32  X86_DECODE_MODE_32
#define SVM_MODE_64  X86_DECODE_MODE_64

//
// How many immediate bytes the opcode carries.  SVM_IMM_OP resolves to 2 or 4
// from the effective operand size; SVM_IMM_MOFFS from the address size (8 in
// 64-bit mode); SVM_IMM_ENTER is imm16+imm8; SVM_IMM_FARPTR is offset+selector.
//
typedef enum {
  SVM_IMM_NONE = 0,
  SVM_IMM_8,
  SVM_IMM_16,
  SVM_IMM_OP,
  SVM_IMM_ENTER,
  SVM_IMM_MOFFS,
  SVM_IMM_FARPTR,
  SVM_IMM_MOVR      ///< B8-BF: imm16/32, or imm64 for REX.W in 64-bit mode
} SVM_IMM_KIND;

//
// Group-3 (F6/F7) carries an immediate only for /0 and /1 (TEST).  The decision
// is made after the ModR/M byte is read.
//
typedef enum {
  SVM_GROUP_NONE = 0,
  SVM_GROUP3_F6,
  SVM_GROUP3_F7
} SVM_GROUP_KIND;

typedef struct {
  BOOLEAN         HasModRm;
  SVM_IMM_KIND    Imm;
  SVM_GROUP_KIND  Group;
} SVM_OPCODE_INFO;

STATIC
EFI_STATUS
SvmFetch (
  IN     SVM_DECODE_FETCH  Fetch,
  IN     VOID             *Context,
  IN     UINT64            Rip,
  IN     UINTN             Offset,
  IN OUT SVM_DECODED_INSN *Out
  )
{
  EFI_STATUS  Status;

  //
  // Architectural limit: an encoding longer than 15 bytes is #GP(0), never an
  // instruction.  Bound the offset *before* touching memory, so a malicious or
  // corrupted stream cannot make this read past the caller's contract.
  //
  if (Offset >= SVM_DECODE_MAX_INSN_LEN) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if (Rip > (MAX_UINT64 - (UINT64)Offset)) {
    return EFI_INVALID_PARAMETER;
  }
  Status = Fetch (Context, Rip + (UINT64)Offset, &Out->Bytes[Offset]);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (Offset + 1 > Out->Length) {
    Out->Length = (UINT8)(Offset + 1);
  }
  return EFI_SUCCESS;
}

/**
  One-byte opcode map.  Returns FALSE for an opcode this decoder does not
  classify (fail closed: the caller stops the run rather than advancing RIP by
  a guess).
**/
STATIC
BOOLEAN
SvmClassifyOneByte (
  IN  UINT8            Opcode,
  IN  UINT8            Mode,
  OUT SVM_OPCODE_INFO  *Info
  )
{
  UINT8  Low;

  ZeroMem (Info, sizeof (*Info));

  //
  // 00-3F: the arithmetic/segment block.  It is regular: low 3 bits 0..3 take
  // a ModR/M, 4 takes imm8, 5 takes imm16/32, 6..7 take no operand (segment
  // push/pop and the DAA/DAS/AAA/AAS one-byte instructions).  0x0F never
  // reaches here (it was consumed as the opcode-map escape).
  //
  if (Opcode <= 0x3F) {
    Low = (UINT8)(Opcode & 7);
    if (Low <= 3) {
      Info->HasModRm = TRUE;
    } else if (Low == 4) {
      Info->Imm = SVM_IMM_8;
    } else if (Low == 5) {
      Info->Imm = SVM_IMM_OP;
    }
    return TRUE;
  }

  //
  // 40-5F: INC/DEC reg (16/32-bit; REX is consumed as a prefix in 64-bit) and
  // PUSH/POP reg.  No operands.
  //
  if ((Opcode >= 0x40) && (Opcode <= 0x5F)) {
    return TRUE;
  }

  switch (Opcode) {
    case 0x60:                                  // PUSHA/PUSHAD
    case 0x61:                                  // POPA/POPAD
      return TRUE;
    case 0x62:                                  // BOUND (EVEX in 64-bit)
      if (Mode == SVM_MODE_64) {
        return FALSE;
      }
      Info->HasModRm = TRUE;
      return TRUE;
    case 0x63:                                  // ARPL / MOVSXD
      Info->HasModRm = TRUE;
      return TRUE;
    case 0x68:
      Info->Imm = SVM_IMM_OP;
      return TRUE;
    case 0x69:
      Info->HasModRm = TRUE;
      Info->Imm = SVM_IMM_OP;
      return TRUE;
    case 0x6A:
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0x6B:
      Info->HasModRm = TRUE;
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0x6C:                                  // INSB
    case 0x6D:                                  // INSD
    case 0x6E:                                  // OUTSB
    case 0x6F:                                  // OUTSD
      return TRUE;
    case 0x9A:                                  // CALL far ptr16:16/32
      Info->Imm = SVM_IMM_FARPTR;
      return TRUE;
    case 0x9B:                                  // WAIT/FWAIT
    case 0x9C:                                  // PUSHF(D)
    case 0x9D:                                  // POPF(D)
    case 0x9E:                                  // SAHF
    case 0x9F:                                  // LAHF
      return TRUE;
    case 0xA8:
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0xA9:
      Info->Imm = SVM_IMM_OP;
      return TRUE;
    case 0xC2:                                  // RET imm16
    case 0xCA:                                  // RETF imm16
      Info->Imm = SVM_IMM_16;
      return TRUE;
    case 0xC3:                                  // RET
    case 0xCB:                                  // RETF
    case 0xCC:                                  // INT3
    case 0xCE:                                  // INTO
    case 0xCF:                                  // IRET/IRETD
      return TRUE;
    case 0xCD:                                  // INT imm8
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0xC8:                                  // ENTER imm16, imm8
      Info->Imm = SVM_IMM_ENTER;
      return TRUE;
    case 0xC9:                                  // LEAVE
      return TRUE;
    case 0xD4:                                  // AAM imm8
    case 0xD5:                                  // AAD imm8
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0xD6:                                  // SALC
    case 0xD7:                                  // XLAT
      return TRUE;
    case 0xE8:                                  // CALL rel16/32
    case 0xE9:                                  // JMP rel16/32
      Info->Imm = SVM_IMM_OP;
      return TRUE;
    case 0xEA:                                  // JMP far ptr16:16/32
      Info->Imm = SVM_IMM_FARPTR;
      return TRUE;
    case 0xEB:                                  // JMP rel8
      Info->Imm = SVM_IMM_8;
      return TRUE;
    case 0xF1:                                  // INT1/ICEBP
    case 0xF4:                                  // HLT
    case 0xF5:                                  // CMC
      return TRUE;
    case 0xF6:
      Info->HasModRm = TRUE;
      Info->Group    = SVM_GROUP3_F6;
      return TRUE;
    case 0xF7:
      Info->HasModRm = TRUE;
      Info->Group    = SVM_GROUP3_F7;
      return TRUE;
    default:
      break;
  }

  if ((Opcode >= 0x70) && (Opcode <= 0x7F)) {   // Jcc rel8
    Info->Imm = SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode >= 0x80) && (Opcode <= 0x83)) {
    Info->HasModRm = TRUE;
    Info->Imm      = (Opcode == 0x81) ? SVM_IMM_OP : SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode >= 0x84) && (Opcode <= 0x8F)) {
    Info->HasModRm = TRUE;
    return TRUE;
  }
  if ((Opcode >= 0x90) && (Opcode <= 0x99)) {   // XCHG r, eAX / CBW..CWD
    return TRUE;
  }
  if ((Opcode >= 0xA0) && (Opcode <= 0xA3)) {   // MOV moffs, eAX / eAX, moffs
    Info->Imm = SVM_IMM_MOFFS;
    return TRUE;
  }
  if ((Opcode >= 0xA4) && (Opcode <= 0xA7)) {   // MOVS/CMPS
    return TRUE;
  }
  if ((Opcode >= 0xAA) && (Opcode <= 0xAF)) {   // STOS/LODS/SCAS
    return TRUE;
  }
  if ((Opcode >= 0xB0) && (Opcode <= 0xB7)) {   // MOV r8, imm8
    Info->Imm = SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode >= 0xB8) && (Opcode <= 0xBF)) {   // MOV r, imm16/32/64
    Info->Imm = SVM_IMM_MOVR;
    return TRUE;
  }
  if ((Opcode >= 0xC0) && (Opcode <= 0xC1)) {   // Shift group, imm8
    Info->HasModRm = TRUE;
    Info->Imm      = SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode == 0xC4) || (Opcode == 0xC5)) {   // LES/LDS (VEX in 64-bit)
    if (Mode == SVM_MODE_64) {
      return FALSE;
    }
    Info->HasModRm = TRUE;
    return TRUE;
  }
  if (Opcode == 0xC6) {
    Info->HasModRm = TRUE;
    Info->Imm      = SVM_IMM_8;
    return TRUE;
  }
  if (Opcode == 0xC7) {
    Info->HasModRm = TRUE;
    Info->Imm      = SVM_IMM_OP;
    return TRUE;
  }
  if ((Opcode >= 0xD0) && (Opcode <= 0xD3)) {   // Shift group, 1 / CL
    Info->HasModRm = TRUE;
    return TRUE;
  }
  if ((Opcode >= 0xD8) && (Opcode <= 0xDF)) {   // x87 escape
    Info->HasModRm = TRUE;
    return TRUE;
  }
  if ((Opcode >= 0xE0) && (Opcode <= 0xE3)) {   // LOOP/JCXZ rel8
    Info->Imm = SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode >= 0xE4) && (Opcode <= 0xE7)) {   // IN/OUT imm8
    Info->Imm = SVM_IMM_8;
    return TRUE;
  }
  if ((Opcode >= 0xEC) && (Opcode <= 0xEF)) {   // IN/OUT DX
    return TRUE;
  }
  if ((Opcode >= 0xF8) && (Opcode <= 0xFD)) {   // CLC/STC/CLI/STI/CLD/STD
    return TRUE;
  }
  if ((Opcode == 0xFE) || (Opcode == 0xFF)) {   // INC/DEC/CALL/JMP/PUSH r/m
    Info->HasModRm = TRUE;
    return TRUE;
  }

  return FALSE;
}

/**
  Two-byte (0F) opcode map.  Covers the intercept class (CPUID, MSR, INVD,
  WBINVD, group 7 incl. INVLPG, CR/DR moves, RDTSC(P)/RDPMC, PAUSE via F3 90 is
  one-byte, HLT/IRET one-byte) plus the common register/SSE/misc encodings.
  Unknown opcodes fail closed.
**/
STATIC
BOOLEAN
SvmClassifyTwoByte (
  IN  UINT8            Opcode,
  OUT SVM_OPCODE_INFO  *Info
  )
{
  ZeroMem (Info, sizeof (*Info));

  //
  // No ModR/M, no immediate: SYSCALL/SYSRET, CLTS, INVD, WBINVD, UD2, FEMMS,
  // WRMSR/RDTSC/RDMSR/RDPMC/GETSEC, EMMS, PUSH/POP FS/GS, CPUID, RSM and
  // BSWAP.  This is exactly the set a VMM meets as a plain instruction
  // intercept with nothing to decode beyond the opcode.
  //
  switch (Opcode) {
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09:
    case 0x0B: case 0x0E:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x37:
    case 0x77:
    case 0xA0: case 0xA1: case 0xA2:
    case 0xA8: case 0xA9: case 0xAA:
      return TRUE;
    case 0x0F:                        // 3DNow!: ModR/M + imm8 suffix
      Info->HasModRm = TRUE;
      Info->Imm      = SVM_IMM_8;
      return TRUE;
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0xA4: case 0xA5: case 0xAC: case 0xAD:
    case 0xBA: case 0xC2: case 0xC4: case 0xC5: case 0xC6:
      Info->HasModRm = TRUE;
      Info->Imm      = SVM_IMM_8;
      return TRUE;
    default:
      break;
  }

  if ((Opcode >= 0x80) && (Opcode <= 0x8F)) {   // Jcc rel16/32
    Info->Imm = SVM_IMM_OP;
    return TRUE;
  }
  if ((Opcode >= 0xC8) && (Opcode <= 0xCF)) {   // BSWAP
    return TRUE;
  }

  //
  // ModR/M, no immediate.  This covers MOV CR/DR (0F 20-23), CMOVcc (40-4F),
  // the SSE/MMX block (10-2F, 50-6F, 74-7F, D0-FF), SETcc (90-9F), BT/BTS/BTR/
  // BTC, SHLD/SHRD register forms, IMUL, CMPXCHG, MOVZX/MOVSX, POPCNT, group 9
  // and the group opcodes 0F 00-03 / 0F 0D / 0F 18-1F / 0F 28-2F.
  //
  if ((Opcode <= 0x03) ||
      (Opcode == 0x0D) ||
      ((Opcode >= 0x10) && (Opcode <= 0x2F)) ||
      ((Opcode >= 0x40) && (Opcode <= 0x6F)) ||
      ((Opcode >= 0x74) && (Opcode <= 0x7F)) ||
      ((Opcode >= 0x90) && (Opcode <= 0x9F)) ||
      (Opcode == 0xA3) || (Opcode == 0xAB) || (Opcode == 0xAE) ||
      (Opcode == 0xAF) ||
      ((Opcode >= 0xB0) && (Opcode <= 0xBF)) ||
      (Opcode == 0xC0) || (Opcode == 0xC1) || (Opcode == 0xC7) ||
      ((Opcode >= 0xD0) && (Opcode <= 0xFF))) {
    Info->HasModRm = TRUE;
    return TRUE;
  }

  return FALSE;
}

STATIC
EFI_STATUS
SvmAdvance (
  IN     SVM_DECODE_FETCH  Fetch,
  IN     VOID             *Context,
  IN     UINT64            Rip,
  IN OUT UINTN            *Position,
  IN     UINTN             Count,
  IN OUT SVM_DECODED_INSN *Out
  )
{
  EFI_STATUS  Status;
  UINTN       i;

  //
  // Fetch each byte even though only the length is needed: the bytes are part
  // of the instruction, and a stream that ends (or faults) inside the
  // immediate/displacement is a faulting instruction fetch, not a shorter one.
  //
  for (i = 0; i < Count; i++) {
    Status = SvmFetch (Fetch, Context, Rip, *Position, Out);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    (*Position)++;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
SvmDecodeInstructionLength (
  IN  UINT8              Mode,
  IN  SVM_DECODE_FETCH   Fetch,
  IN  VOID              *Context,
  IN  UINT64             Rip,
  OUT SVM_DECODED_INSN  *Out
  )
{
  SVM_OPCODE_INFO  Info;
  EFI_STATUS       Status;
  UINTN            Pos;
  UINT8            Byte;
  UINT8            Map;
  UINT8            Opcode;
  UINT8            ModRm;
  UINT8            Mod;
  UINT8            Rm;
  UINT8            DispSize;
  UINTN            ImmSize;
  BOOLEAN          Has66;
  BOOLEAN          Has67;
  BOOLEAN          RexW;
  BOOLEAN          OpSize16;
  BOOLEAN          Addr16;
  BOOLEAN          Addr64;

  if ((Fetch == NULL) || (Out == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Out, sizeof (*Out));
  if ((Mode != SVM_MODE_16) && (Mode != SVM_MODE_32)) {
    Mode = SVM_MODE_64;
  }

  Has66  = FALSE;
  Has67  = FALSE;
  RexW   = FALSE;
  Pos    = 0;
  Byte   = 0;

  //
  // Legacy prefixes and REX, in architectural order.  Any number of legacy
  // prefixes is legal while the whole instruction fits in 15 bytes; the SvmFetch
  // bound turns an overlong prefix run into EFI_BAD_BUFFER_SIZE (#GP(0)).
  //
  for (;;) {
    Status = SvmFetch (Fetch, Context, Rip, Pos, Out);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Byte = Out->Bytes[Pos];
    Pos++;
    switch (Byte) {
      case 0x66:
        Has66 = TRUE;
        RexW  = FALSE;
        continue;
      case 0x67:
        Has67 = TRUE;
        RexW  = FALSE;
        continue;
      case 0xF0:                // LOCK
      case 0xF2:                // REPNE
      case 0xF3:                // REP
      case 0x26:                // ES
      case 0x2E:                // CS
      case 0x36:                // SS
      case 0x3E:                // DS
      case 0x64:                // FS
      case 0x65:                // GS
        RexW = FALSE;
        continue;
      default:
        //
        // REX exists only in 64-bit mode; in 16/32-bit mode 40-4F are INC/DEC
        // and must reach the opcode path.  A legacy prefix after a REX makes
        // that REX ineffective, which is why every prefix case above clears
        // RexW.
        //
        if ((Mode == SVM_MODE_64) && ((Byte & 0xF0) == 0x40)) {
          RexW = (BOOLEAN)((Byte & 0x08) != 0);
          continue;
        }
        break;
    }
    break;
  }
  Out->PrefixBytes = (UINT8)(Pos - 1);

  Map    = 1;
  Opcode = Byte;
  if (Opcode == 0x0F) {
    Status = SvmFetch (Fetch, Context, Rip, Pos, Out);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Opcode = Out->Bytes[Pos];
    Pos++;
    if ((Opcode == 0x38) || (Opcode == 0x3A)) {
      Map = (Opcode == 0x38) ? 3 : 4;
      Status = SvmFetch (Fetch, Context, Rip, Pos, Out);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Opcode = Out->Bytes[Pos];
      Pos++;
    } else {
      Map = 2;
    }
  }
  Out->Map    = Map;
  Out->Opcode = Opcode;

  if (Map == 1) {
    if (!SvmClassifyOneByte (Opcode, Mode, &Info)) {
      return EFI_UNSUPPORTED;
    }
  } else if (Map == 2) {
    if (!SvmClassifyTwoByte (Opcode, &Info)) {
      return EFI_UNSUPPORTED;
    }
  } else {
    ZeroMem (&Info, sizeof (Info));
    Info.HasModRm = TRUE;
    Info.Imm      = (Map == 4) ? SVM_IMM_8 : SVM_IMM_NONE;
  }

  //
  // Effective operand and address sizes, in architectural order: the mode
  // default, then 66/67, then REX.W (64-bit only, and only when the REX was not
  // invalidated by a later legacy prefix).
  //
  OpSize16 = (BOOLEAN)((Mode == SVM_MODE_16) ? (Has66 == FALSE) : (Has66 != FALSE));
  if (RexW) {
    OpSize16 = FALSE;
  }
  if (Mode == SVM_MODE_64) {
    Addr64 = (BOOLEAN)(Has67 == FALSE);
    Addr16 = FALSE;
  } else if (Mode == SVM_MODE_32) {
    Addr64 = FALSE;
    Addr16 = (BOOLEAN)(Has67 != FALSE);
  } else {
    Addr64 = FALSE;
    Addr16 = (BOOLEAN)(Has67 == FALSE);
  }

  DispSize = 0;
  if (Info.HasModRm) {
    Status = SvmFetch (Fetch, Context, Rip, Pos, Out);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    ModRm = Out->Bytes[Pos];
    Pos++;
    Out->HasModRm = TRUE;
    Out->ModRm    = ModRm;
    Mod           = (UINT8)((ModRm >> 6) & 3);
    Rm            = (UINT8)(ModRm & 7);

    if (Mod != 3) {
      if (Addr16) {
        if (Mod == 0) {
          DispSize = (Rm == 6) ? 2 : 0;
        } else if (Mod == 1) {
          DispSize = 1;
        } else {
          DispSize = 2;
        }
      } else {
        UINT8 Base = Rm;
        if (Rm == 4) {                     // SIB
          Status = SvmFetch (Fetch, Context, Rip, Pos, Out);
          if (EFI_ERROR (Status)) {
            return Status;
          }
          Base = (UINT8)(Out->Bytes[Pos] & 7);
          Pos++;
        }
        if (Mod == 0) {
          //
          // [disp32]: mod=00 rm=101, or a SIB base of 101.  In 64-bit mode the
          // no-SIB form is RIP-relative, but its displacement is still 4 bytes.
          //
          DispSize = (Base == 5) ? 4 : 0;
        } else if (Mod == 1) {
          DispSize = 1;
        } else {
          DispSize = 4;
        }
      }
    }
  }
  Out->DispSize = DispSize;

  ImmSize = 0;
  switch (Info.Imm) {
    case SVM_IMM_NONE:   ImmSize = 0; break;
    case SVM_IMM_8:      ImmSize = 1; break;
    case SVM_IMM_16:     ImmSize = 2; break;
    case SVM_IMM_OP:     ImmSize = OpSize16 ? 2 : 4; break;
    case SVM_IMM_ENTER:  ImmSize = 3; break;
    case SVM_IMM_MOFFS:  ImmSize = Addr64 ? 8 : (Addr16 ? 2 : 4); break;
    case SVM_IMM_FARPTR: ImmSize = 2 + (OpSize16 ? 2 : 4); break;
    //
    // B8-BF: the only encoding whose immediate widens to 64 bits, and only for
    // REX.W in 64-bit mode (MOV r64, imm64).  Everything else with REX.W keeps
    // a 32-bit immediate (sign-extended by the instruction).
    //
    case SVM_IMM_MOVR:
      ImmSize = ((Mode == SVM_MODE_64) && RexW) ? 8 : (OpSize16 ? 2 : 4);
      break;
    default:             ImmSize = 0; break;
  }
  //
  // Group 3: F6 /0,/1 TEST r/m8, imm8; F7 /0,/1 TEST r/m16/32, imm16/32.
  // The register field is 3 bits - REX.R does not extend a group opcode.
  //
  if (Info.Group == SVM_GROUP3_F6) {
    if (((Out->ModRm >> 3) & 7) <= 1) {
      ImmSize = 1;
    }
  } else if (Info.Group == SVM_GROUP3_F7) {
    if (((Out->ModRm >> 3) & 7) <= 1) {
      ImmSize = OpSize16 ? 2 : 4;
    }
  }
  Out->ImmSize = (UINT8)ImmSize;

  Status = SvmAdvance (Fetch, Context, Rip, &Pos, DispSize + ImmSize, Out);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (Pos > SVM_DECODE_MAX_INSN_LEN) {
    return EFI_BAD_BUFFER_SIZE;
  }

  //
  // Out->Length was maintained by SvmFetch as the highest byte touched; that is
  // exactly the instruction length because every byte of the encoding was
  // fetched above.
  //
  if ((Out->Length == 0) || (Out->Length > SVM_DECODE_MAX_INSN_LEN)) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

#endif // SSE42HV_SVM_LAUNCH
