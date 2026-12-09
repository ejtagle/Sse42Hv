/** @file
  Instruction-length decoder for AMD-V (SVM) #VMEXITs the emulator does not own.

  Why this exists and why it is separate from Emulator.c:

  An *emulated* instruction brings its own length: EmulatorEmulateStream()
  advances gGuestCurrent->OrigRip by X86_DECODED_INSN.Length.  The decoder is
  only needed for intercepts the emulator does not emulate - CR/DR accesses, MSR
  accesses, INVD/WBINVD, INVLPG, CPUID when not overlaid, I/O, HLT, IRET - where
  the VMM must advance RIP itself.  On a K8 there is no NRIP and no decode
  assist (CPUID.8000000AH:EDX bits 3 and 7 are 0), so the bytes must be fetched
  and decoded by software.

  The emulator's Decode() cannot be reused for this: it is static, it fills an
  X86_DECODED_INSN, and it assumes every instruction has a ModR/M byte (it is an
  operand decoder for the SSE4.x/POPCNT/CRC32/XSAVE subset, not a length
  decoder).  CPUID (0F A2), WRMSR (0F 30), INVD (0F 08) and PAUSE (F3 90) have
  no ModR/M, so feeding them to it would mis-length them.  This module therefore
  implements the architectural length rules itself and shares only the public
  execution-mode constants (X86_DECODE_MODE_*).

  Scope is deliberate and fail-closed: every opcode this file cannot classify
  returns EFI_UNSUPPORTED so the caller stops the run and names the encoding
  instead of advancing RIP by a guess.  Covered today:

    - legacy prefixes: 66 67 F0 F2 F3 2E 36 3E 26 64 65; REX 40-4F in 64-bit
    - one-byte opcode map in full (16/32/64-bit addressing, ModR/M, SIB,
      displacements, immediate sizes, ENTER, far pointers, MOFFS)
    - two-byte (0F) map: the intercept class plus the common register/MOV-CR/DR/
      group/CMOVcc/SSE/misc opcodes
    - three-byte 0F 38 / 0F 3A maps
    - VEX/EVEX (C4/C5/62 in 64-bit mode) and unknown opcodes: EFI_UNSUPPORTED

  Every byte is fetched through a caller-supplied callback.  The SVM backend
  supplies one that walks the *guest's own* page tables (SvmReadGuestLinear in
  Svm.c); the self-test supplies a flat buffer.  The decoder bounds the
  instruction to the architectural 15 bytes: a fetch past byte 15 returns
  EFI_BAD_BUFFER_SIZE, which the caller maps to #GP(0).

  Copyright (c) 2026, Eduardo Jose Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __SSE42HV_SVM_DECODE_H__
#define __SSE42HV_SVM_DECODE_H__

#include <Uefi.h>
#include "X86.h"

#define SVM_DECODE_MAX_INSN_LEN  15

/**
  Fetch one byte of the instruction stream at a guest linear address.

  @param[in]  Context        Caller context (a flat buffer or a VMCB wrapper).
  @param[in]  LinearAddress  Guest linear address of the byte.
  @param[out] Byte           The byte.

  @retval EFI_SUCCESS        The byte was read.
  @retval EFI_NO_MAPPING     The guest's page tables do not translate it
                             (the caller turns this into #PF with its own CR2).
  @retval EFI_INVALID_PARAMETER  The address is not canonical / is reserved.
  @retval others             A physical-access failure.
**/
typedef
EFI_STATUS
(EFIAPI *SVM_DECODE_FETCH)(
  IN  VOID    *Context,
  IN  UINT64   LinearAddress,
  OUT UINT8   *Byte
  );

typedef struct {
  UINT8   Bytes[SVM_DECODE_MAX_INSN_LEN];
  UINT8   Length;       ///< total length including prefixes
  UINT8   PrefixBytes;
  BOOLEAN HasModRm;
  UINT8   ModRm;
  UINT8   Map;          ///< 1 = one-byte, 2 = 0F, 3 = 0F 38, 4 = 0F 3A
  UINT8   Opcode;
  UINT8   DispSize;
  UINT8   ImmSize;
} SVM_DECODED_INSN;

/**
  Decode the length of one instruction.

  @param[in]  Mode     X86_DECODE_MODE_16 / _32 / _64 (the guest CS.L/CS.D
                       answer, exactly as EmulatorSetDecodeMode receives it).
  @param[in]  Fetch    Byte-fetch callback (guest paging or synthetic).
  @param[in]  Context  Callback context.
  @param[in]  Rip      Guest linear address of the instruction's first byte.
  @param[out] Out      Length and the bytes actually read.

  @retval EFI_SUCCESS        Out->Length is valid (1..15).
  @retval EFI_UNSUPPORTED    The encoding is outside this decoder's scope.
  @retval EFI_BAD_BUFFER_SIZE  The encoding exceeds 15 bytes (architectural
                             #GP(0); the caller injects it).
  @retval EFI_NO_MAPPING / EFI_INVALID_PARAMETER / others  From Fetch.
**/
EFI_STATUS
SvmDecodeInstructionLength (
  IN  UINT8              Mode,
  IN  SVM_DECODE_FETCH   Fetch,
  IN  VOID              *Context,
  IN  UINT64             Rip,
  OUT SVM_DECODED_INSN  *Out
  );

#endif // __SSE42HV_SVM_DECODE_H__
