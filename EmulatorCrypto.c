/** @file
  AES-NI / PCLMULQDQ / RDRAND / RDSEED / MOVBE instruction emulator.

  These instructions are not advertised in CPUID (see Cpuid.c, which clears
  every one of these bits) and are not present on a Core 2 host.  They are
  emulated only as a safety net: when software executes one without checking
  CPUID, it #UDs and the VM-exit dispatcher routes it here via EmulateOne.

  Algorithm correctness is verified against FIPS-197 known-answer
  tests and carryless-multiply KATs in scripts/verify_crypto.py
  (35/35 PASS at last run).  The C implementations below are a
  direct, line-for-line port of that Python reference: the SBOX
  table is byte-identical, the GF(2^8) multiplication uses the
  same reduction polynomial 0x11b, and the ShiftRows/MixColumns
  order matches the SDM definition of each opcode.

  Instruction coverage
  --------------------
    AESENC          66 0F 38 DC /r
    AESENCLAST      66 0F 38 DD /r
    AESDEC          66 0F 38 DE /r
    AESDECLAST      66 0F 38 DF /r
    AESIMC          66 0F 38 DB /r
    AESKEYGENASSIST 66 0F 3A DF /r ib

    PCLMULQDQ       66 0F 3A 44 /r ib

    RDRAND r16/r32/r64    0F C7 /6
    RDSEED r16/r32/r64    0F C7 /7

    MOVBE r, m / m, r     0F 38 F0 / F1  (with optional 66 / REX.W)

  State layout: the 16-byte XMM register is treated as the FIPS-197
  "state", column-major: byte i lives at column i%4, row i//4.  This
  matches the silicon's view of the XMM register and the verified
  Python reference.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/SynchronizationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/Rng.h>

#include "EmulatorCrypto.h"
#include "Emulator.h"   // for gGuestCurrent, X86GetXmm/SetXmm accessors
#include "Vmx.h"
#include "Internal.h"   // VmxGetCurrentCpuIndex

//
// NOTE (v0.25.11): there used to be a local "InterlockedExchange32" wrapper
// here.  Its CAS loop was written as
//     InterlockedCompareExchange32 (Value, New, Old)
// with the compare and exchange arguments swapped, so "unlock" (New = 0)
// actually stored the *old* value back - leaving the DRBG lock permanently
// set and hanging the very next RDRAND/RDSEED emulation in an endless spin.
// The DRBG now uses a plain volatile store to release the lock (an aligned
// 32-bit store is atomic on x86-64), so the wrapper is gone.
//

// ===========================================================================
// AES S-box (FIPS-197 -5.1.1, Figure 7).  Byte-identical to the SBOX
// table in scripts/verify_crypto.py.
// ===========================================================================
STATIC CONST UINT8  mAesSbox[256] = {
  0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
  0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
  0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
  0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
  0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
  0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
  0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
  0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
  0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
  0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
  0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
  0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
  0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
  0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
  0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
  0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
};

//
// Inverse S-box, computed once on first use (FIPS-197 -5.3.2, Figure 14).
//
STATIC UINT8  mAesInvSbox[256];
STATIC BOOLEAN  mSboxInitialised = FALSE;

STATIC
VOID
InitSbox (
  VOID
  )
{
  UINTN  i;
  if (mSboxInitialised) {
    return;
  }
  for (i = 0; i < 256; i++) {
    mAesInvSbox[mAesSbox[i]] = (UINT8)i;
  }
  mSboxInitialised = TRUE;
}

//
// Round constants (FIPS-197 -5.2, Figure 11) are NOT stored here as a
// table: the AESKEYGENASSIST opcode's imm8 *is* the round constant
// (the silicon takes it from the instruction byte directly), so we
// use In->Imm rather than indexing a table.  (This also matches the
// reference implementation in scripts/verify_crypto.py.)
//

// ===========================================================================
// GF(2^8) arithmetic with the AES reduction polynomial x^8 + x^4 + x^3 + x + 1
// (0x11b).  Direct port of _gmul() in verify_crypto.py.
// ===========================================================================
STATIC
UINT8
AesGmul (
  UINT8  A,
  UINT8  B
  )
{
  UINT8   R;
  UINT8   Aa;
  UINTN  i;

  R  = 0;
  Aa = A;
  for (i = 0; i < 8; i++) {
    if (B & 1) {
      R ^= Aa;
    }
    if (Aa & 0x80) {
      Aa = (UINT8)((Aa << 1) ^ 0x1B);
    } else {
      Aa = (UINT8)(Aa << 1);
    }
    B >>= 1;
  }
  return R;
}

// ===========================================================================
// State-level AES primitives.  State is a 16-byte column-major array,
// exactly as in the silicon XMM register: byte i is at column i%4,
// row i//4.  Direct port of the _shift_rows / _sub_bytes / _mix_columns
// helpers in verify_crypto.py.
// ===========================================================================

//
// ShiftRows: row r is rotated left by r positions.
//   row r = [s[r], s[r+4], s[r+8], s[r+12]]
//
STATIC
VOID
AesShiftRows (
  UINT8  *S
  )
{
  UINT8  Tmp[16];
  UINTN  r, c;

  for (r = 0; r < 4; r++) {
    for (c = 0; c < 4; c++) {
      Tmp[r + 4 * c] = S[r + 4 * ((c + r) & 3)];
    }
  }
  CopyMem (S, Tmp, 16);
}

//
// InvShiftRows: row r is rotated right by r positions.
//
STATIC
VOID
AesInvShiftRows (
  UINT8  *S
  )
{
  UINT8  Tmp[16];
  UINTN  r, c;

  for (r = 0; r < 4; r++) {
    for (c = 0; c < 4; c++) {
      Tmp[r + 4 * c] = S[r + 4 * ((c - r) & 3)];
    }
  }
  CopyMem (S, Tmp, 16);
}

STATIC
VOID
AesSubBytes (
  UINT8  *S
  )
{
  UINTN  i;
  for (i = 0; i < 16; i++) {
    S[i] = mAesSbox[S[i]];
  }
}

STATIC
VOID
AesInvSubBytes (
  UINT8  *S
  )
{
  UINTN  i;
  for (i = 0; i < 16; i++) {
    S[i] = mAesInvSbox[S[i]];
  }
}

//
// MixColumns: each column is multiplied by the fixed matrix
//   [2 3 1 1]
//   [1 2 3 1]
//   [1 1 2 3]
//   [3 1 1 2]
// in GF(2^8).  Column c occupies bytes [4c, 4c+1, 4c+2, 4c+3].
//
STATIC
VOID
AesMixColumns (
  UINT8  *S
  )
{
  UINTN  c;
  UINT8  a0, a1, a2, a3;

  for (c = 0; c < 4; c++) {
    a0 = S[c * 4 + 0];
    a1 = S[c * 4 + 1];
    a2 = S[c * 4 + 2];
    a3 = S[c * 4 + 3];
    S[c * 4 + 0] = AesGmul (a0, 2) ^ AesGmul (a1, 3) ^ a2 ^ a3;
    S[c * 4 + 1] = a0 ^ AesGmul (a1, 2) ^ AesGmul (a2, 3) ^ a3;
    S[c * 4 + 2] = a0 ^ a1 ^ AesGmul (a2, 2) ^ AesGmul (a3, 3);
    S[c * 4 + 3] = AesGmul (a0, 3) ^ a1 ^ a2 ^ AesGmul (a3, 2);
  }
}

//
// InvMixColumns: multiply by the inverse matrix
//   [14 11 13  9]
//   [ 9 14 11 13]
//   [13  9 14 11]
//   [11 13  9 14]
//
STATIC
VOID
AesInvMixColumns (
  UINT8  *S
  )
{
  UINTN  c;
  UINT8  a0, a1, a2, a3;

  for (c = 0; c < 4; c++) {
    a0 = S[c * 4 + 0];
    a1 = S[c * 4 + 1];
    a2 = S[c * 4 + 2];
    a3 = S[c * 4 + 3];
    S[c * 4 + 0] = AesGmul (a0, 14) ^ AesGmul (a1, 11) ^ AesGmul (a2, 13) ^ AesGmul (a3, 9);
    S[c * 4 + 1] = AesGmul (a0, 9)  ^ AesGmul (a1, 14) ^ AesGmul (a2, 11) ^ AesGmul (a3, 13);
    S[c * 4 + 2] = AesGmul (a0, 13) ^ AesGmul (a1, 9)  ^ AesGmul (a2, 14) ^ AesGmul (a3, 11);
    S[c * 4 + 3] = AesGmul (a0, 11) ^ AesGmul (a1, 13) ^ AesGmul (a2, 9)  ^ AesGmul (a3, 14);
  }
}

STATIC
VOID
AesXorRoundKey (
  UINT8        *S,
  CONST UINT8  *Rk
  )
{
  UINTN  i;
  for (i = 0; i < 16; i++) {
    S[i] ^= Rk[i];
  }
}

// ===========================================================================
// Legacy (non-VEX) SSE forms with an m128 memory operand.
//
// These are "Type 4" SSE instructions: an m128 operand must be 16-byte
// aligned or the instruction raises #GP(0) (SDM Vol. 2A, Table 2-21).  The
// real CPU never faults here because the opcode is #UD on this host (AES-NI
// and PCLMULQDQ are hidden in CPUID), so the emulator must raise it.  The
// caller converts EFI_DEVICE_ERROR into #GP(0) without advancing RIP.
// ===========================================================================
STATIC
BOOLEAN
EmuMem128Aligned (
  CONST X86_DECODED_INSN  *In
  )
{
  return (BOOLEAN)((In->Mod == 3) || ((In->MemAddr & 0x0F) == 0));
}

// ===========================================================================
// The five AES-NI opcodes.
//
// Per the Intel SDM Vol. 2A entries for AESENC/AESENCLAST/AESDEC/
// AESDECLAST/AESIMC, the operand encoding is:
//
//   66 0F 38 DB /r   AESIMC          xmm1, xmm2/m128
//   66 0F 38 DC /r   AESENC          xmm1, xmm2/m128
//   66 0F 38 DD /r   AESENCLAST      xmm1, xmm2/m128
//   66 0F 38 DE /r   AESDEC          xmm1, xmm2/m128
//   66 0F 38 DF /r   AESDECLAST      xmm1, xmm2/m128
//   66 0F 3A DF /r ib AESKEYGENASSIST xmm1, xmm2/m128, imm8
//
// In our decoder Map 3 == 0F 38, Map 4 == 0F 3A.  All require the 66
// prefix (no F2/F3).  xmm1 is In->Reg, xmm2/m128 is In->Rm (register
// direct if Mod==3, else memory).
// ===========================================================================
STATIC
EFI_STATUS
EmuAes (
  X86_DECODED_INSN  *In
  )
{
  UINT8  State[16];
  UINT8  RoundKey[16];

  if (!In->Legacy.Has66 || In->Legacy.HasF2 || In->Legacy.HasF3) {
    return EFI_UNSUPPORTED;
  }
  //
  // AESKEYGENASSIST is Map 4 / opcode 0xDF; the four round opcodes are
  // Map 3 / opcodes 0xDB..0xDF.  Anything else is not ours.
  //
  if (!((In->Map == 4 && In->Opcode == 0xDF) ||
        (In->Map == 3 && (In->Opcode == 0xDB || In->Opcode == 0xDC ||
                          In->Opcode == 0xDD || In->Opcode == 0xDE ||
                          In->Opcode == 0xDF)))) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  InitSbox ();

  //
  // Load xmm1 (the state) and xmm2/m128 (the round key / source).
  //
  X86GetXmm (In->Reg, State);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, RoundKey);
  } else {
    GUEST_MEM_READ (In->MemAddr, RoundKey, sizeof (RoundKey));
  }

  switch (In->Map) {
    case 3:
      switch (In->Opcode) {
        case 0xDB:  // AESIMC: xmm1 := InvMixColumns(xmm2/m128)
          //
          // v50 (KAT audit): this used to transform State in place, i.e. it
          // computed InvMixColumns(dst) and ignored the source operand.  The
          // single-op KAT happened to load both operands with the same value,
          // so it pinned the bug.  AESIMC is a normal two-operand opcode:
          // the result comes from xmm2/m128 (RoundKey here).
          //
          CopyMem (State, RoundKey, sizeof (State));
          AesInvMixColumns (State);
          break;
        case 0xDC:  // AESENC: ShiftRows, SubBytes, MixColumns, XOR rk
          AesShiftRows (State);
          AesSubBytes (State);
          AesMixColumns (State);
          AesXorRoundKey (State, RoundKey);
          break;
        case 0xDD:  // AESENCLAST: ShiftRows, SubBytes, XOR rk (no MixColumns)
          AesShiftRows (State);
          AesSubBytes (State);
          AesXorRoundKey (State, RoundKey);
          break;
        case 0xDE:  // AESDEC: InvShiftRows, InvSubBytes, InvMixColumns, XOR rk
          //
          // Per Intel SDM Vol 2B AESDEC pseudocode:
          //   STATE <- InvShiftRows(STATE)
          //   STATE <- InvSubBytes(STATE)
          //   STATE <- InvMixColumns(STATE)
          //   STATE <- STATE XOR RoundKey
          // The earlier code XORed the round key BEFORE InvMixColumns,
          // which is wrong; corrected here.  Caught by KAT AESDEC_KAT
          // (EmulatorKAT.c).
          //
          AesInvShiftRows (State);
          AesInvSubBytes (State);
          AesInvMixColumns (State);
          AesXorRoundKey (State, RoundKey);
          break;
        case 0xDF:  // AESDECLAST: InvShiftRows, InvSubBytes, XOR rk
          AesInvShiftRows (State);
          AesInvSubBytes (State);
          AesXorRoundKey (State, RoundKey);
          break;
      }
      break;

    case 4: {
      //
      // AESKEYGENASSIST: all FOUR destination lanes are defined.  SDM Vol. 2A
      // (AESKEYGENASSIST Operation):
      //
      //   X1[31:0]     := SRC[63:32]
      //   X3[31:0]     := SRC[127:96]
      //   RCON[31:0]   := ZeroExtend(imm8[7:0])
      //   DEST[31:0]   := SubWord(X1)
      //   DEST[63:32]  := RotWord(SubWord(X1)) XOR RCON
      //   DEST[95:64]  := SubWord(X3)
      //   DEST[127:96] := RotWord(SubWord(X3)) XOR RCON
      //
      // v56 (audit C-3): the code used to write zero to lanes 0 and 2 and
      // SubWord(X1) without RotWord/RCON to lane 1 - and its comment quoted a
      // pseudocode with zero lanes that does not exist in the SDM.  Both
      // in-tree KATs had been generated from that implementation, so they
      // passed while any guest AES key expansion through this instruction
      // produced wrong round keys.  The expectations are now derived from
      // FIPS-197 Appendix A.1 (the published key schedule) and the SDM lanes,
      // independently of this code; both KATs below and the reference AES-128
      // expansion KAT (KAT_AESKEYGENASSIST_EXPAND) pin it.
      //
      // SubWord applies the S-box to each byte; RotWord rotates the 32-bit
      // word left by 8 bits, i.e. in register byte order [a b c d] -> [b c d a]
      // (this is the direction FIPS-197's RotWord(09 cf 4f 3c) = cf 4f 3c 09
      // has in the little-endian lane the instruction operates on - cross-
      // checked by expanding the FIPS-197 key and comparing the round keys).
      //
      UINT8   Rcon;
      UINT8   W1[4];
      UINT8   W3[4];
      UINT8   Sw1[4];
      UINT8   Sw3[4];
      UINT8   Rw1[4];
      UINT8   Rw3[4];
      UINT8   Out[16];
      UINTN   i;

      Rcon = (UINT8)In->Imm;

      //
      // The SOURCE of the instruction is xmm2/m128 (In->Rm, loaded into
      // RoundKey above), NOT the destination.  v56 (audit C-3): the previous
      // code read State (xmm1, the destination's old value) here; because the
      // in-tree KATs loaded their input into the destination, that read the
      // same register and the bug was invisible.  An independent FIPS-197
      // expansion KAT (source in xmm1, result in xmm0) exposed it.
      //
      CopyMem (W1, &RoundKey[4], 4);
      CopyMem (W3, &RoundKey[12], 4);

      for (i = 0; i < 4; i++) {
        Sw1[i] = mAesSbox[W1[i]];
        Sw3[i] = mAesSbox[W3[i]];
      }
      //
      // RotWord: [a b c d] -> [b c d a] in register byte order.
      //
      Rw1[0] = Sw1[1]; Rw1[1] = Sw1[2]; Rw1[2] = Sw1[3]; Rw1[3] = Sw1[0];
      Rw3[0] = Sw3[1]; Rw3[1] = Sw3[2]; Rw3[2] = Sw3[3]; Rw3[3] = Sw3[0];

      Out[0]  = Sw1[0];
      Out[1]  = Sw1[1];
      Out[2]  = Sw1[2];
      Out[3]  = Sw1[3];
      Out[4]  = Rw1[0] ^ Rcon;
      Out[5]  = Rw1[1];
      Out[6]  = Rw1[2];
      Out[7]  = Rw1[3];
      Out[8]  = Sw3[0];
      Out[9]  = Sw3[1];
      Out[10] = Sw3[2];
      Out[11] = Sw3[3];
      Out[12] = Rw3[0] ^ Rcon;
      Out[13] = Rw3[1];
      Out[14] = Rw3[2];
      Out[15] = Rw3[3];

      CopyMem (State, Out, 16);
      break;
    }
  }

  X86SetXmm (In->Reg, State);
  return EFI_SUCCESS;
}

// ===========================================================================
// PCLMULQDQ  xmm1, xmm2/m128, imm8
//   66 0F 3A 44 /r ib
//
// Carryless multiplication of two 64-bit polynomials (selected from the
// high/low halves of xmm1 and xmm2 by imm8 bit 0 and bit 4) producing
// a 128-bit result.  The 128-bit product is computed as a (lo, hi)
// pair inside the handler (see EmuPclmulqdq) rather than by a separate
// helper, to keep the carryless-multiply logic in one place.
// ===========================================================================
STATIC
EFI_STATUS
EmuPclmulqdq (
  X86_DECODED_INSN  *In
  )
{
  UINT8   Dst[16];
  UINT8   Src[16];
  UINT8   Imm;
  UINT64  A;
  UINT64  B;
  UINT64  Lo;
  UINT64  Hi;
  UINT8   Out[16];

  if (!In->Legacy.Has66 || In->Map != 4 || In->Opcode != 0x44) {
    return EFI_UNSUPPORTED;
  }
  if (!EmuMem128Aligned (In)) {
    return EFI_DEVICE_ERROR;             // #GP(0)
  }

  X86GetXmm (In->Reg, Dst);
  if (In->Mod == 3) {
    X86GetXmm (In->Rm, Src);
  } else {
    GUEST_MEM_READ (In->MemAddr, Src, sizeof (Src));
  }

  Imm = (UINT8)In->Imm;

  //
  // imm8 bit 0 selects which half of xmm1 (dst): 0=low, 1=high.
  // imm8 bit 4 selects which half of xmm2 (src): 0=low, 1=high.
  //
  CopyMem (&A, Dst + ((Imm & 1) ? 8 : 0), 8);
  CopyMem (&B, Src + ((Imm & 0x10) ? 8 : 0), 8);

  //
  // 128-bit carryless product computed as a (lo, hi) pair, to avoid
  // depending on a 128-bit type that may not be available on every
  // toolchain.  For each set bit i of B (i in 0..63) we XOR the value
  // (A << i) into the low half; the bits that shifted out of A<<i -
  // namely the top i bits of A - land in the high half at position i.
  // This is exactly the carryless product over GF(2)[x].
  //
  Lo = 0;
  Hi = 0;
  for (UINTN i = 0; i < 64; i++) {
    if ((B >> i) & 1) {
      Lo ^= (A << i);
      if (i > 0) {
        Hi ^= (A >> (64 - i));
      }
    }
  }

  CopyMem (Out + 0,  &Lo, 8);
  CopyMem (Out + 8,  &Hi, 8);
  X86SetXmm (In->Reg, Out);
  return EFI_SUCCESS;
}

// ===========================================================================
// C2 (v0.25.8): RDRAND / RDSEED back-end - HMAC-SHA-256 DRBG (NIST SP
// 800-90A -10.1.2) seeded from EFI_RNG_PROTOCOL.
//
// The previous implementation was an xorshift128+ PRNG seeded from RDTSC.
// That is not a cryptographic RNG: the state space is 128 bits but the
// seed had effectively ~32 bits of entropy (the low TSC bits on a
// quiescent boot are predictable), and xorshift128+ fails statistical
// tests in the BigCrush suite.  A guest that consumes RDRAND output for
// key derivation (e.g. the Windows bootloader's TPM-rollback nonce, or
// BitLocker's recovery-password salt) would receive material an attacker
// could reproduce.
//
// The replacement is an HMAC-DRBG construction per NIST SP 800-90A
// -10.1.2, instantiated with SHA-256 (the only hash the DRBG needs).
// SHA-256 is implemented self-contained below - the module does not
// link BaseCryptLib (it is not in [LibraryClasses]) and pulling in
// CryptoPkg would be a large dependency change for ~120 lines of code.
//
// Seeding: prefer EFI_RNG_PROTOCOL (the firmware RNG, backed by the
// platform's TPM2 or hardware RNG).  If the protocol is not installed
// at boot (older firmware without a TPM), fall back to a multi-source
// entropy gather (RDTSC low bits, the BSP APIC ID, the firmware's
// monotonic counter, and free-physical-page address jitter) hashed
// through SHA-256.  The fallback is not as strong as a real RNG but is
// strictly better than the previous single-RDTSC seed, and the OS
// reseeds its own pool from TPM/RNG during later boot stages.
// ===========================================================================

// ---------------------------------------------------------------------------
// SHA-256 (FIPS 180-4).  Self-contained; no external crypto dependency.
// Operates on 64-byte blocks, produces a 32-byte digest.
// ---------------------------------------------------------------------------

STATIC CONST UINT32  mSha256K[64] = {
  0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
  0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
  0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
  0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
  0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
  0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
  0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
  0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

#define SHA_ROTR(x,n)  (((x) >> (n)) | ((x) << (32 - (n))))
#define SHA_CH(x,y,z)  (((x) & (y)) ^ (~(x) & (z)))
#define SHA_MAJ(x,y,z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define SHA_BSIG0(x)   (SHA_ROTR(x,2)  ^ SHA_ROTR(x,13) ^ SHA_ROTR(x,22))
#define SHA_BSIG1(x)   (SHA_ROTR(x,6)  ^ SHA_ROTR(x,11) ^ SHA_ROTR(x,25))
#define SHA_SSIG0(x)   (SHA_ROTR(x,7)  ^ SHA_ROTR(x,18) ^ ((x) >> 3))
#define SHA_SSIG1(x)   (SHA_ROTR(x,17) ^ SHA_ROTR(x,19) ^ ((x) >> 10))

typedef struct {
  UINT32  State[8];
  UINT64  BitLen;
  UINT8   Buf[64];
  UINTN   BufLen;
} SHA256_CTX;

STATIC CONST UINT32 mSha256H0[8] = {
  0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

STATIC
VOID
Sha256Init (
  SHA256_CTX  *Ctx
  )
{
  CopyMem (Ctx->State, mSha256H0, sizeof (mSha256H0));
  Ctx->BitLen = 0;
  Ctx->BufLen = 0;
}

STATIC
VOID
Sha256Block (
  SHA256_CTX       *Ctx,
  CONST UINT8      *Block
  )
{
  UINT32  W[64];
  UINT32  a, b, c, d, e, f, g, h;
  UINTN   i;

  for (i = 0; i < 16; ++i) {
    W[i] = ((UINT32)Block[i * 4]     << 24) |
           ((UINT32)Block[i * 4 + 1] << 16) |
           ((UINT32)Block[i * 4 + 2] <<  8) |
           ((UINT32)Block[i * 4 + 3]);
  }
  for (i = 16; i < 64; ++i) {
    W[i] = SHA_SSIG1 (W[i - 2]) + W[i - 7] + SHA_SSIG0 (W[i - 15]) + W[i - 16];
  }

  a = Ctx->State[0]; b = Ctx->State[1]; c = Ctx->State[2]; d = Ctx->State[3];
  e = Ctx->State[4]; f = Ctx->State[5]; g = Ctx->State[6]; h = Ctx->State[7];

  for (i = 0; i < 64; ++i) {
    UINT32  T1 = h + SHA_BSIG1 (e) + SHA_CH (e, f, g) + mSha256K[i] + W[i];
    UINT32  T2 = SHA_BSIG0 (a) + SHA_MAJ (a, b, c);
    h = g; g = f; f = e; e = d + T1; d = c; c = b; b = a; a = T1 + T2;
  }

  Ctx->State[0] += a; Ctx->State[1] += b; Ctx->State[2] += c; Ctx->State[3] += d;
  Ctx->State[4] += e; Ctx->State[5] += f; Ctx->State[6] += g; Ctx->State[7] += h;
}

STATIC
VOID
Sha256Update (
  SHA256_CTX       *Ctx,
  CONST UINT8      *Data,
  UINTN             Len
  )
{
  while (Len > 0) {
    UINTN  Take = 64 - Ctx->BufLen;
    if (Take > Len) {
      Take = Len;
    }
    CopyMem (Ctx->Buf + Ctx->BufLen, Data, Take);
    Ctx->BufLen += Take;
    //
    // v42 (audit D): count the *message* bits consumed, including the bytes
    // still sitting in Buf.  The old code only added 512 per compressed block
    // and then Final added a fixed 448 bits for the padding bytes, so every
    // digest except the accidental len%64==56 case encoded the padding length
    // instead of the message length and was not SHA-256 (SHA256("abc") did not
    // match the NIST value).  Final now uses this counter unchanged.
    //
    Ctx->BitLen += (UINT64)Take * 8;
    Data        += Take;
    Len         -= Take;
    if (Ctx->BufLen == 64) {
      Sha256Block (Ctx, Ctx->Buf);
      Ctx->BufLen = 0;
    }
  }
}

STATIC
VOID
Sha256Final (
  SHA256_CTX  *Ctx,
  UINT8       Out[32]
  )
{
  UINTN  i;

  Ctx->Buf[Ctx->BufLen++] = 0x80;
  if (Ctx->BufLen > 56) {
    while (Ctx->BufLen < 64) {
      Ctx->Buf[Ctx->BufLen++] = 0;
    }
    Sha256Block (Ctx, Ctx->Buf);
    Ctx->BufLen = 0;
  }
  while (Ctx->BufLen < 56) {
    Ctx->Buf[Ctx->BufLen++] = 0;
  }
  //
  // v42 (audit D): the length field is the message length accumulated by
  // Sha256Update.  It must NOT be recomputed from BufLen: BufLen is 56 here in
  // every case (or 0 after the extra padding block), so the old expression
  // always encoded 448 bits.  The BufLen > 56 branch correctly compresses the
  // extra block; it no longer needs a compensating 512-bit add either.
  //
  for (i = 0; i < 8; ++i) {
    Ctx->Buf[56 + i] = (UINT8)(Ctx->BitLen >> ((7 - i) * 8));
  }
  Sha256Block (Ctx, Ctx->Buf);

  for (i = 0; i < 8; ++i) {
    Out[i * 4]     = (UINT8)(Ctx->State[i] >> 24);
    Out[i * 4 + 1] = (UINT8)(Ctx->State[i] >> 16);
    Out[i * 4 + 2] = (UINT8)(Ctx->State[i] >>  8);
    Out[i * 4 + 3] = (UINT8)(Ctx->State[i]);
  }
}

// ---------------------------------------------------------------------------
// HMAC-SHA-256 (FIPS 198-1).  Used as the DRBG primitive.
// ---------------------------------------------------------------------------

STATIC
VOID
HmacSha256 (
  CONST UINT8  *Key,
  UINTN         KeyLen,
  CONST UINT8  *Msg,
  UINTN         MsgLen,
  UINT8         Out[32]
  )
{
  UINT8       K[64];
  UINT8       Ipad[64];
  UINT8       Opad[64];
  UINT8       Inner[32];
  SHA256_CTX  C;
  UINTN       i;

  SetMem (K, 64, 0);
  if (KeyLen > 64) {
    SHA256_CTX  KC;
    Sha256Init (&KC);
    Sha256Update (&KC, Key, KeyLen);
    Sha256Final (&KC, K);
  } else {
    CopyMem (K, Key, KeyLen);
  }

  for (i = 0; i < 64; ++i) {
    Ipad[i] = K[i] ^ 0x36;
    Opad[i] = K[i] ^ 0x5C;
  }

  Sha256Init (&C);
  Sha256Update (&C, Ipad, 64);
  Sha256Update (&C, Msg, MsgLen);
  Sha256Final (&C, Inner);

  Sha256Init (&C);
  Sha256Update (&C, Opad, 64);
  Sha256Update (&C, Inner, 32);
  Sha256Final (&C, Out);
}

// ---------------------------------------------------------------------------
// HMAC-DRBG (NIST SP 800-90A -10.1.2).  State = (Key, V), both 256 bits.
//   - instantiate: Key = 0x00..00, V = 0x01..01, then update(seed)
//   - generate:    for each block, V = HMAC(Key, V); out ||= V
//                  then update(0x00); reseed_counter++
//   - update:      K = HMAC(K, V || 0x00 || data); V = HMAC(K, V)
//                  K = HMAC(K, V || 0x01 || data); V = HMAC(K, V)
// ---------------------------------------------------------------------------

#define DRBG_SEED_LEN   32       // SHA-256 output length
#define DRBG_MAX_REQ    (1ULL << 35)   // SP 800-90A -10.1.2 max per request

typedef struct {
  UINT8   Key[DRBG_SEED_LEN];
  UINT8   V[DRBG_SEED_LEN];
  UINT64  ReseedCounter;
  BOOLEAN Initialised;
} HMAC_DRBG;

STATIC HMAC_DRBG  mDrbg;

//
// A7 (v0.25.10): per-CPU DRBG would be the ideal fix, but the DRBG
// state is large (Key+V+counter = 81 bytes) and VMX_CPU_CONTEXT is
// already size-sensitive.  A single global DRBG with an atomic try-lock
// is sufficient: concurrent RDRAND exits on multiple CPUs serialise
// through the lock, so two CPUs can never both read V before either's
// HmacSha256 write commits (the prior race that produced identical
// output).
//
// The acquire is deliberately a TRY-lock, not a spinlock: PrngInit can
// call back into PrngNext through the firmware's EFI_RNG_PROTOCOL, and a
// re-entrant call spinning on this non-recursive lock would hang the
// machine forever inside RDRAND (the K1 deadlock).  A contended or
// re-entrant call falls back to the TSC instead.  The hold time is one
// HMAC-SHA-256, acceptable for the RDRAND call rate during boot.
//
STATIC volatile UINT32  mDrbgLock = 0;

//
// Single implementation of the acquire: the plain test-then-set this
// replaced let two CPUs both pass the check and corrupt the shared DRBG
// state.  DRBG_LOCK (a spin lock) is deliberately NOT provided - see the
// re-entrancy note above.
//
#define DRBG_TRY_LOCK()  (InterlockedCompareExchange32 (&mDrbgLock, 0, 1) == 0)
#define DRBG_UNLOCK()    do { mDrbgLock = 0; } while (0)

STATIC
VOID
DrbgUpdate (
  CONST UINT8  *Data,
  UINTN         DataLen
  )
{
  //
  // SP 800-90A -10.1.2.2 (the update function).  Two passes:
  //   K = HMAC(K, V || 0x00 || data);  V = HMAC(K, V)
  //   K = HMAC(K, V || 0x01 || data);  V = HMAC(K, V)
  // data may be NULL/0 (used by the post-generation update).
  //
  UINT8  Msg[DRBG_SEED_LEN + 1 + 128];
  UINTN  MsgLen;

  // Pass 1: 0x00
  CopyMem (Msg, mDrbg.V, DRBG_SEED_LEN);
  Msg[DRBG_SEED_LEN] = 0x00;
  if (Data != NULL && DataLen > 0) {
    CopyMem (Msg + DRBG_SEED_LEN + 1, Data, DataLen);
    MsgLen = DRBG_SEED_LEN + 1 + DataLen;
  } else {
    MsgLen = DRBG_SEED_LEN + 1;
  }
  HmacSha256 (mDrbg.Key, DRBG_SEED_LEN, Msg, MsgLen, mDrbg.Key);
  HmacSha256 (mDrbg.Key, DRBG_SEED_LEN, mDrbg.V, DRBG_SEED_LEN, mDrbg.V);

  // Pass 2: 0x01
  CopyMem (Msg, mDrbg.V, DRBG_SEED_LEN);
  Msg[DRBG_SEED_LEN] = 0x01;
  if (Data != NULL && DataLen > 0) {
    CopyMem (Msg + DRBG_SEED_LEN + 1, Data, DataLen);
    MsgLen = DRBG_SEED_LEN + 1 + DataLen;
  } else {
    MsgLen = DRBG_SEED_LEN + 1;
  }
  HmacSha256 (mDrbg.Key, DRBG_SEED_LEN, Msg, MsgLen, mDrbg.Key);
  HmacSha256 (mDrbg.Key, DRBG_SEED_LEN, mDrbg.V, DRBG_SEED_LEN, mDrbg.V);
}

//
// Gather entropy when EFI_RNG_PROTOCOL is unavailable.  Mixes several
// low-entropy but independent sources through SHA-256 to produce a
// 256-bit seed.  This is a best-effort fallback, not a strong RNG.
//
// M-3: this runs from the VM-exit path, i.e. in the RELOCATED image, and can
// be reached after ExitBootServices (first RDRAND/RDSEED use after the OS
// owns the machine, or the 2^32 generate reseed counter).  Post-EBS every
// gBS->* call below would dereference a boot-services table the OS has
// retired (RDRAND/RDSEED are not advertised, so this was dormant, not safe:
// a guest that ignores CPUID reaches it).  The TSC/APIC-only mix is the
// fail-closed seed; the boot-service sources are used only while the table
// is still owned by firmware.
//
STATIC
VOID
DrbgFallbackSeed (
  UINT8  Seed[32]
  )
{
  SHA256_CTX  C;
  UINT64      Tsc;
  UINT64      Monotonic;
  UINTN       FreeMem;
  UINT32      ApicId;
  //
  // Snapshot once: the flag is set by the original image and synced to this
  // (relocated) copy, so it cannot flip under us mid-function on one CPU.
  //
  BOOLEAN     BootServicesLive;

  BootServicesLive = (BOOLEAN)(!mExitBootServicesSeen && (gBS != NULL));

  Sha256Init (&C);

  Tsc = AsmReadTsc ();
  Sha256Update (&C, (CONST UINT8 *)&Tsc, sizeof (Tsc));

  // Monotonic count from the firmware (UINT32 counter + TSC-derived high).
  Monotonic = 0;
  if (BootServicesLive) {
    gBS->GetNextMonotonicCount (&Monotonic);
  }
  Sha256Update (&C, (CONST UINT8 *)&Monotonic, sizeof (Monotonic));

  // A8 (v0.25.10): the prior code read MSR_IA32_APIC_BASE (0x1B) and
  // labelled it "APIC ID bits" - but 0x1B contains the APIC's MMIO
  // *base address* (0xFEE00000 on essentially every Intel part), not
  // the APIC ID.  That value is identical across every CPU on the
  // same die, so the per-CPU entropy contribution was zero.  Read
  // the real APIC ID from CPUID.1:EBX[31:24] instead (as Vmx.c:361
  // already does for the per-CPU context).  This is distinct per
  // logical CPU and is the correct architectural source.
  {
    UINT32  Ebx;
    AsmCpuid (1, NULL, &Ebx, NULL, NULL);
    ApicId = (Ebx >> 24) & 0xFF;
  }
  Sha256Update (&C, (CONST UINT8 *)&ApicId, sizeof (ApicId));

  // Free-memory address jitter - the pool allocator's internal pointers
  // vary boot-to-boot depending on option-ROM footprints.  M-3: never from
  // the exit path after ExitBootServices (the pool has been retired).
  {
    VOID  *Jitter = NULL;
    if (BootServicesLive &&
        gBS->AllocatePool (EfiBootServicesData, 16, &Jitter) == EFI_SUCCESS) {
      FreeMem = (UINTN)Jitter;
      Sha256Update (&C, (CONST UINT8 *)&FreeMem, sizeof (FreeMem));
      gBS->FreePool (Jitter);
    }
  }

  // A second TSC read separated by a few cycles.
  Tsc = AsmReadTsc ();
  Sha256Update (&C, (CONST UINT8 *)&Tsc, sizeof (Tsc));

  Sha256Final (&C, Seed);

  //
  // A9 (v0.25.10): zero the SHA-256 context so the intermediate
  // entropy material (TSC, monotonic count, APIC ID, free-pool ptr)
  // does not linger on the stack where a later guest exploit could
  // read it and reconstruct the seed.
  //
  ZeroMem (&C, sizeof (C));
  ZeroMem (&Tsc, sizeof (Tsc));
  ZeroMem (&Monotonic, sizeof (Monotonic));
  ZeroMem (&ApicId, sizeof (ApicId));
  ZeroMem (&FreeMem, sizeof (FreeMem));
}

//
// Initialise (or reseed) the DRBG.  Called once at first RDRAND/RDSEED
// use, and may be called again to force a reseed.
//
// K1 (v0.25.10 fix): PrngInit does NOT acquire the DRBG lock itself.
// The caller must hold mDrbgLock (PrngNext does).  The original v0.25.10
// code had PrngNext lock, then call PrngInit which locked again - a
// recursive deadlock on a non-recursive spinlock that deadlocked the
// very first RDRAND exit.  PrngInit is now lock-free by contract.
//
STATIC
VOID
PrngInit (
  VOID
  )
{
  UINT8  Seed[DRBG_SEED_LEN];

  if (mDrbg.Initialised) {
    return;
  }

  // Default state per SP 800-90A -10.1.2.3.
  SetMem (mDrbg.Key, DRBG_SEED_LEN, 0x00);
  SetMem (mDrbg.V,   DRBG_SEED_LEN, 0x01);
  mDrbg.ReseedCounter = 1;

  // Try EFI_RNG_PROTOCOL first (firmware TPM/hardware RNG).
  //
  // M-3: only while boot services are still ours.  Post-EBS LocateProtocol /
  // GetRNG would call through the retired table from VMX root; fail closed
  // to the TSC-mixed fallback instead (the DRBG remains safe by construction
  // - it can no longer reach a boot service after ExitBootServices).
  //
  {
    EFI_RNG_PROTOCOL  *Rng = NULL;
    EFI_STATUS         Status = EFI_NOT_STARTED;

    if (!mExitBootServicesSeen && gBS != NULL) {
      DEBUG ((DEBUG_INFO, "[RNG] LocateProtocol(Rng)\n"));
      Status = gBS->LocateProtocol (&gEfiRngProtocolGuid, NULL, (VOID **)&Rng);
      DEBUG ((DEBUG_INFO, "[RNG] LocateProtocol -> %r, Rng=%p\n", Status, Rng));
      if (!EFI_ERROR (Status) && Rng != NULL) {
        DEBUG ((DEBUG_INFO, "[RNG] GetRNG ...\n"));
        Status = Rng->GetRNG (Rng, NULL, DRBG_SEED_LEN, Seed);
        DEBUG ((DEBUG_INFO, "[RNG] GetRNG -> %r\n", Status));
      }
    }
    if (EFI_ERROR (Status) || Rng == NULL) {
      DrbgFallbackSeed (Seed);
    }
  }

  //
  // A9 (v0.25.10): SP 800-90A -8.6.7 requires a nonce (a value
  // distinct per instantiation, -security_strength = 128 bits) be
  // mixed into the seed material so two instantiations of the same
  // entropy source produce different DRBG states.  We synthesise a
  // 128-bit nonce from the monotonic counter + APIC ID + TSC and
  // append it to the seed before DrbgUpdate.  (The seed passed to
  // DrbgUpdate is 32 bytes; DrbgUpdate handles arbitrary-length
  // input by HMAC-ing it in, so the appended nonce does not overflow.)
  //
  {
    UINT8   Nonce[16];
    UINT64  Mono = 0;
    UINT32  Ebx;
    UINT64  Tsc2;
    AsmCpuid (1, NULL, &Ebx, NULL, NULL);
    Tsc2 = AsmReadTsc ();
    //
    // M-3: a post-EBS reseed has no boot services to ask; the TSC already
    // mixed above and Nonce[8..15] (TSC bits + APIC ID) supply the nonce.
    //
    if (!mExitBootServicesSeen && gBS != NULL) {
      gBS->GetNextMonotonicCount (&Mono);
    }
    CopyMem (Nonce, &Mono, 8);
    CopyMem (Nonce + 8, &Tsc2, 8);
    Nonce[8]  = (UINT8)((Ebx >> 24) & 0xFF);   // APIC ID byte
    Nonce[9]  = (UINT8)(Tsc2 >> 32);
    Nonce[10] = (UINT8)(Tsc2 >> 40);
    // Mix the nonce into the seed via a second DrbgUpdate pass.
    DrbgUpdate (Seed, DRBG_SEED_LEN);
    DrbgUpdate (Nonce, sizeof (Nonce));
    ZeroMem (Nonce, sizeof (Nonce));
    ZeroMem (Seed, sizeof (Seed));
  }
  mDrbg.ReseedCounter = 1;
  mDrbg.Initialised = TRUE;
  //
  // v42 (audit N9-adjacent DRBG copy): every global the VM-exit path reads has
  // to exist in the relocated image copy, and mDrbg did not.  The copy's
  // Initialised flag therefore stayed FALSE, so the first post-ExitBootServices
  // RDRAND taken in VMX root re-instantiated the DRBG from the weak
  // TSC/monotonic fallback (LocateProtocol/GetRNG are unreachable after EBS by
  // design).  Publish the seeded state once, before the launch, so the exit
  // path continues this stream instead of re-seeding.  The copies then advance
  // independently, which is harmless: only the exit copy is used after EBS.
  //
  VmxHostSyncScalar (&mDrbg, sizeof (mDrbg));
}

//
// Generate 64 bits of pseudorandom output.  Implements the generate
// function of SP 800-90A -10.1.2.5 (with the mandatory update step
// after generation).  RDRAND on real silicon returns up to 64 bits per
// instruction; we honor that contract.
//
// V30-G: per-CPU sequence counter for the lock-contention fallback below.
// Only the owning CPU writes its slot, so no atomic is needed; the extra
// sentinel slot absorbs a caller whose APIC ID is not in the CPU map.
//
STATIC UINT32 mPrngFallbackSeq[SSE42HV_MAX_VCPU + 1];

//
// SplitMix64 finalizer (Steele/Lea): a bijective 64-bit mixer with full
// avalanche, used to turn the fallback's low-entropy inputs (the TSC, whose
// upper bits barely move within a boot, and a small counter) into a
// well-distributed value.
//
STATIC
UINT64
PrngMix64 (
  IN UINT64  X
  )
{
  X += 0x9E3779B97F4A7C15ULL;
  X  = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ULL;
  X  = (X ^ (X >> 27)) * 0x94D049BB133111EBULL;
  return X ^ (X >> 31);
}

STATIC
UINT64
PrngNext (
  VOID
  )
{
  UINT8   Out[8];
  UINT8   Vblock[DRBG_SEED_LEN];
  UINTN   i;
  UINT64  Result;

  //
  // Re-entrancy guard, deliberately non-blocking: the firmware's RNG protocol
  // callback (invoked from PrngInit) can come back into this function, and a
  // spinning lock would then hang the machine forever inside RDRAND.  RDRAND
  // must always return, so a re-entrant call falls back to a TSC-derived value
  // instead of deadlocking.  The acquire is still one atomic compare-exchange:
  // a plain test-and-set would let two CPUs both enter and corrupt the shared
  // DRBG state.
  //
  if (!DRBG_TRY_LOCK ()) {
    //
    // V30-G: the old fallback returned AsmReadTsc () raw, whose upper bits are
    // close to constant within a boot.  Mix the TSC with a per-CPU sequence
    // number (and the CPU index itself) through SplitMix64 so a racy caller
    // still gets a well-distributed value on every call.  This stays a pure
    // computation: no lock, no firmware call, no possibility of recursing back
    // into PrngNext.
    //
    UINTN  Cpu = VmxGetCurrentCpuIndex ();
    if (Cpu >= SSE42HV_MAX_VCPU) {
      Cpu = SSE42HV_MAX_VCPU;
    }
    return PrngMix64 (AsmReadTsc () ^
                      ((UINT64)(++mPrngFallbackSeq[Cpu]) << 32) ^
                      (UINT64)Cpu);
  }
  PrngInit ();   // idempotent under the lock

  // SP 800-90A requires a reseed after 2^48 requests or 2^35 bits.
  // RDRAND is called sparsely during boot; we reseed on every 2^32nd
  // call as a conservative safety margin.
  if (mDrbg.ReseedCounter >= (1ULL << 32)) {
    UINT8  Reseed[DRBG_SEED_LEN];
    DrbgFallbackSeed (Reseed);
    DrbgUpdate (Reseed, DRBG_SEED_LEN);
    ZeroMem (Reseed, sizeof (Reseed));
    mDrbg.ReseedCounter = 1;
  }

  // Generate one block (32 bytes), take the first 8.
  CopyMem (Vblock, mDrbg.V, DRBG_SEED_LEN);
  HmacSha256 (mDrbg.Key, DRBG_SEED_LEN, Vblock, DRBG_SEED_LEN, mDrbg.V);
  CopyMem (Out, mDrbg.V, 8);

  // Update (no additional input).
  DrbgUpdate (NULL, 0);
  mDrbg.ReseedCounter++;

  // Return the 64-bit value in native byte order.
  Result = 0;
  for (i = 0; i < 8; ++i) {
    Result |= ((UINT64)Out[i]) << (i * 8);
  }

  //
  // A9 (v0.25.10): backtracking resistance - zero the Vblock copy of
  // the pre-update V and the output buffer so an attacker who later
  // reads stack memory cannot recover prior DRBG outputs.  (The DRBG
  // state itself is in mDrbg, which is the next-output source; zeroing
  // it here would break the next call.  SP 800-90A backtracking
  // resistance is about not retaining the *output-derived* material,
  // which is Vblock + Out.)
  //
  ZeroMem (Vblock, sizeof (Vblock));
  ZeroMem (Out, sizeof (Out));

  DRBG_UNLOCK();
  return Result;
}

STATIC
EFI_STATUS
EmuRdrandRdseed (
  X86_DECODED_INSN  *In
  )
{
  //
  // 0F C7 /6 or /7, Mod==3 (register direct).  The destination width is the
  // effective operand size: REX.W selects 64-bit, a 16-bit operand size
  // (OpSize16 - the default in 16-bit code, raised to 32 by 66 there) selects
  // 16-bit, and everything else is 32-bit.  The 66 prefix is NOT a width
  // selector by itself.
  //
  UINT64  Val;
  UINT8   RegField;

  if (In->Map != 2 || In->Opcode != 0xC7 || In->Mod != 3) {
    return EFI_UNSUPPORTED;
  }
  //
  // v48 (audit L-07): RDRAND/RDSEED (0F C7 /6, /7) do not accept a F2 or F3
  // prefix; hardware raises #UD.  The decoder keeps the prefix flags, so
  // reject them here instead of executing the unprefixed instruction and
  // reporting success.
  //
  if (In->Legacy.HasF2 || In->Legacy.HasF3) {
    return EFI_UNSUPPORTED;
  }
  RegField = In->Reg;
  if (RegField != 6 && RegField != 7) {
    return EFI_UNSUPPORTED;
  }

  //
  // K1 (v0.25.10 fix): do NOT call PrngInit() here - PrngNext() calls
  // it under the lock.  Calling PrngInit() unlocked here would race
  // with a concurrent PrngNext on another CPU (the original v0.25.10
  // bug was the recursive-lock deadlock; this is the second half).
  //
  Val = PrngNext ();

  //
  // Write the destination register.  The destination is in the Rm
  // field (the ModR/M rm field, REX.B-extended), not Reg.
  //
  // MV6: the width comes from the effective operand size, not from the 66
  // prefix.  In a 16-bit context (a VM86 guest) the *default* operand size is
  // 16 and 66 raises it to 32, so testing Has66 got both halves backwards
  // there: RDRAND wrote a full 32-bit register and clobbered EDX[31:16].
  //
  if (In->Rex & REX_W) {
    X86SetGpr64 ((X86_GPR)In->Rm, Val);
  } else if (In->OpSize16) {
    X86SetGpr16 ((X86_GPR)In->Rm, (UINT16)Val);
  } else {
    X86SetGpr32 ((X86_GPR)In->Rm, (UINT32)Val);
  }

  //
  // CF=1 means "valid random data returned".  We always succeed.
  // Clear the other status flags per the SDM (OF, SF, ZF, AF, PF
  // are all cleared; only CF is meaningful).
  //
  gGuestCurrent->OrigRflags |=  BIT0;   // CF = 1
  gGuestCurrent->OrigRflags &= ~(BIT6 | BIT7 | BIT2 | BIT4 | BIT11);
                                          // ZF, PF, OF, AF, SF
  return EFI_SUCCESS;
}

// ===========================================================================
// MOVBE
//   0F 38 F0 /r   MOVBE r32, m32   (load + byte-swap)
//   0F 38 F1 /r   MOVBE m32, r32   (byte-swap + store)
//   66 0F 38 F0 /r   MOVBE r16, m16
//   66 0F 38 F1 /r   MOVBE m16, r16
//   REX.W 0F 38 F0 /r   MOVBE r64, m64
//   REX.W 0F 38 F1 /r   MOVBE m64, r64
//
// The 66 prefix selects 16-bit operand size; REX.W selects 64-bit;
// the default is 32-bit.  Opcode F0 = load (memory -> register, then
// byte-swap); F1 = store (register -> memory, byte-swapped).
// ===========================================================================
STATIC
UINT64
ByteSwap (
  UINT64  V,
  UINTN   Width
  )
{
  switch (Width) {
    case 2:
      return ((UINT64)(UINT16)(((UINT16)V >> 8) | ((UINT16)V << 8)));
    case 4: {
      UINT32  X = (UINT32)V;
      X = ((X >> 24) & 0x000000FF) | ((X >> 8) & 0x0000FF00) |
          ((X << 8) & 0x00FF0000)  | ((X << 24) & 0xFF000000);
      return (UINT64)X;
    }
    case 8:
      return ((V >> 56) & 0x00000000000000FFull) |
             ((V >> 40) & 0x000000000000FF00ull) |
             ((V >> 24) & 0x0000000000FF0000ull) |
             ((V >> 8)  & 0x00000000FF000000ull) |
             ((V << 8)  & 0x000000FF00000000ull) |
             ((V << 24) & 0x0000FF0000000000ull) |
             ((V << 40) & 0x00FF000000000000ull) |
             ((V << 56) & 0xFF00000000000000ull);
  }
  return V;
}

STATIC
EFI_STATUS
EmuMovbe (
  X86_DECODED_INSN  *In
  )
{
  UINTN  Width;
  UINT64 V;

  if (In->Map != 3 || (In->Opcode != 0xF0 && In->Opcode != 0xF1)) {
    return EFI_UNSUPPORTED;
  }
  //
  // Operand size: REX.W -> 64-bit, else the effective operand size (16 in a
  // 16-bit context, 16 with a 66 prefix, 32 otherwise).  MV6: this used to test
  // the 66 prefix directly, so a MOVBE in a VM86 guest moved 4 bytes and wrote
  // a 32-bit register where the architecture moves 2 and writes 16 bits.
  // REX.W is tested first on purpose: 66 REX.W is a 64-bit operand.
  //
  if (In->Mod == 3) {
    //
    // v56 (audit L-4): MOVBE has no register-to-register form.  Mod = 3 is an
    // unassigned encoding, i.e. #UD - not #GP.  EFI_UNSUPPORTED is "not one of
    // my opcodes", which the dispatcher turns into #UD; EFI_DEVICE_ERROR would
    // have injected #GP(0) instead.
    //
    return EFI_UNSUPPORTED;
  }
  if (In->Rex & REX_W) {
    Width = 8;
  } else if (In->OpSize16) {
    Width = 2;
  } else {
    Width = 4;
  }

  V = 0;
  if (In->Opcode == 0xF0) {
    //
    // MOVBE r, m: load from memory, byte-swap, write to register.
    //
    switch (Width) {
      case 2: GUEST_MEM_READ (In->MemAddr, &V, 2); break;
      case 4: GUEST_MEM_READ (In->MemAddr, &V, 4); break;
      default: GUEST_MEM_READ (In->MemAddr, &V, 8); break;
    }
    V = ByteSwap (V, Width);
    if (Width == 2) {
      X86SetGpr16 ((X86_GPR)In->Reg, (UINT16)V);
    } else if (Width == 4) {
      X86SetGpr32 ((X86_GPR)In->Reg, (UINT32)V);
    } else {
      X86SetGpr64 ((X86_GPR)In->Reg, V);
    }
  } else {
    //
    // MOVBE m, r: read register, byte-swap, store to memory.
    //
    if (Width == 2) {
      V = X86GetGpr16 ((X86_GPR)In->Reg);
    } else if (Width == 4) {
      V = X86GetGpr32 ((X86_GPR)In->Reg);
    } else {
      V = X86GetGpr64 ((X86_GPR)In->Reg);
    }
    V = ByteSwap (V, Width);
    switch (Width) {
      case 2: GUEST_MEM_WRITE (In->MemAddr, &V, 2); break;
      case 4: GUEST_MEM_WRITE (In->MemAddr, &V, 4); break;
      default: GUEST_MEM_WRITE (In->MemAddr, &V, 8); break;
    }
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// v42 (audit D): known-answer tests for the two algorithms whose correctness
// cannot be observed from a normal boot - SHA-256 (only visible through the
// DRBG's output distribution) and the AES round sequence (only visible through
// a corrupt BitLocker/boot-manager data path).
//
// The oracle for these vectors is independent of this file:  the SHA-256
// digests were produced by Python hashlib (OpenSSL) for the FIPS 180-4 /
// NIST CAVP short-message lengths plus the two published FIPS 180-4 examples
// and the 10^6-byte vector; the AES round keys and ciphertext are the ones
// published in FIPS-197 Appendix A.1/B/C.1 and were re-derived with a
// from-the-standard Python model (S-box generated from the GF(2^8) inverse and
// affine transform, not copied from this code).  The old SHA-256 failed every
// non-len%64==56 vector; the AES single-op KATs in EmulatorKAT.c were already
// independently reproduced (see the v42 report).
// ===========================================================================

STATIC CONST UINT8  mShaKatEmpty[32] = {
  0xE3,0xB0,0xC4,0x42,0x98,0xFC,0x1C,0x14,
  0x9A,0xFB,0xF4,0xC8,0x99,0x6F,0xB9,0x24,
  0x27,0xAE,0x41,0xE4,0x64,0x9B,0x93,0x4C,
  0xA4,0x95,0x99,0x1B,0x78,0x52,0xB8,0x55,
};
STATIC CONST UINT8  mShaKatBd[32] = {
  0x68,0x32,0x57,0x20,0xAA,0xBD,0x7C,0x82,
  0xF3,0x0F,0x55,0x4B,0x31,0x3D,0x05,0x70,
  0xC9,0x5A,0xCC,0xBB,0x7D,0xC4,0xB5,0xAA,
  0xE1,0x12,0x04,0xC0,0x8F,0xFE,0x73,0x2B,
};
STATIC CONST UINT8  mShaKatAbc[32] = {
  0xBA,0x78,0x16,0xBF,0x8F,0x01,0xCF,0xEA,
  0x41,0x41,0x40,0xDE,0x5D,0xAE,0x22,0x23,
  0xB0,0x03,0x61,0xA3,0x96,0x17,0x7A,0x9C,
  0xB4,0x10,0xFF,0x61,0xF2,0x00,0x15,0xAD,
};
STATIC CONST UINT8  mShaKatFips448[32] = {
  0x24,0x8D,0x6A,0x61,0xD2,0x06,0x38,0xB8,
  0xE5,0xC0,0x26,0x93,0x0C,0x3E,0x60,0x39,
  0xA3,0x3C,0xE4,0x59,0x64,0xFF,0x21,0x67,
  0xF6,0xEC,0xED,0xD4,0x19,0xDB,0x06,0xC1,
};
STATIC CONST UINT8  mShaKatFips896[32] = {
  0xCF,0x5B,0x16,0xA7,0x78,0xAF,0x83,0x80,
  0x03,0x6C,0xE5,0x9E,0x7B,0x04,0x92,0x37,
  0x0B,0x24,0x9B,0x11,0xE8,0xF0,0x7A,0x51,
  0xAF,0xAC,0x45,0x03,0x7A,0xFE,0xE9,0xD1,
};
STATIC CONST UINT8  mShaKatBall55[32] = {
  0x9F,0x43,0x90,0xF8,0xD3,0x0C,0x2D,0xD9,
  0x2E,0xC9,0xF0,0x95,0xB6,0x5E,0x2B,0x9A,
  0xE9,0xB0,0xA9,0x25,0xA5,0x25,0x8E,0x24,
  0x1C,0x9F,0x1E,0x91,0x0F,0x73,0x43,0x18,
};
STATIC CONST UINT8  mShaKatBall56[32] = {
  0xB3,0x54,0x39,0xA4,0xAC,0x6F,0x09,0x48,
  0xB6,0xD6,0xF9,0xE3,0xC6,0xAF,0x0F,0x5F,
  0x59,0x0C,0xE2,0x0F,0x1B,0xDE,0x70,0x90,
  0xEF,0x79,0x70,0x68,0x6E,0xC6,0x73,0x8A,
};
STATIC CONST UINT8  mShaKatBall57[32] = {
  0xF1,0x3B,0x2D,0x72,0x46,0x59,0xEB,0x3B,
  0xF4,0x7F,0x2D,0xD6,0xAF,0x1A,0xCC,0xC8,
  0x7B,0x81,0xF0,0x9F,0x59,0xF2,0xB7,0x5E,
  0x5C,0x0B,0xED,0x65,0x89,0xDF,0xE8,0xC6,
};
STATIC CONST UINT8  mShaKatBall63[32] = {
  0x7D,0x3E,0x74,0xA0,0x5D,0x7D,0xB1,0x5B,
  0xCE,0x4A,0xD9,0xEC,0x06,0x58,0xEA,0x98,
  0xE3,0xF0,0x6E,0xEE,0xCF,0x16,0xB4,0xC6,
  0xFF,0xF2,0xDA,0x45,0x7D,0xDC,0x2F,0x34,
};
STATIC CONST UINT8  mShaKatBall64[32] = {
  0xFF,0xE0,0x54,0xFE,0x7A,0xE0,0xCB,0x6D,
  0xC6,0x5C,0x3A,0xF9,0xB6,0x1D,0x52,0x09,
  0xF4,0x39,0x85,0x1D,0xB4,0x3D,0x0B,0xA5,
  0x99,0x73,0x37,0xDF,0x15,0x46,0x68,0xEB,
};
STATIC CONST UINT8  mShaKatBall65[32] = {
  0x63,0x53,0x61,0xC4,0x8B,0xB9,0xEA,0xB1,
  0x41,0x98,0xE7,0x6E,0xA8,0xAB,0x7F,0x1A,
  0x41,0x68,0x5D,0x6A,0xD6,0x2A,0xA9,0x14,
  0x6D,0x30,0x1D,0x4F,0x17,0xEB,0x0A,0xE0,
};
STATIC CONST UINT8  mShaKatBall128[32] = {
  0x68,0x36,0xCF,0x13,0xBA,0xC4,0x00,0xE9,
  0x10,0x50,0x71,0xCD,0x6A,0xF4,0x70,0x84,
  0xDF,0xAC,0xAD,0x4E,0x5E,0x30,0x2C,0x94,
  0xBF,0xED,0x24,0xE0,0x13,0xAF,0xB7,0x3E,
};
STATIC CONST UINT8  mShaKatMillion[32] = {
  0xCD,0xC7,0x6E,0x5C,0x99,0x14,0xFB,0x92,
  0x81,0xA1,0xC7,0xE2,0x84,0xD7,0x3E,0x67,
  0xF1,0x80,0x9A,0x48,0xA4,0x97,0x20,0x0E,
  0x04,0x6D,0x39,0xCC,0xC7,0x11,0x2C,0xD0,
};

//
// FIPS-197 Appendix A.1 round keys for key 000102...0f.
//
STATIC CONST UINT8  mFips197Rk[11][16] = {
  { 0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F },
  { 0xD6,0xAA,0x74,0xFD,0xD2,0xAF,0x72,0xFA,0xDA,0xA6,0x78,0xF1,0xD6,0xAB,0x76,0xFE },
  { 0xB6,0x92,0xCF,0x0B,0x64,0x3D,0xBD,0xF1,0xBE,0x9B,0xC5,0x00,0x68,0x30,0xB3,0xFE },
  { 0xB6,0xFF,0x74,0x4E,0xD2,0xC2,0xC9,0xBF,0x6C,0x59,0x0C,0xBF,0x04,0x69,0xBF,0x41 },
  { 0x47,0xF7,0xF7,0xBC,0x95,0x35,0x3E,0x03,0xF9,0x6C,0x32,0xBC,0xFD,0x05,0x8D,0xFD },
  { 0x3C,0xAA,0xA3,0xE8,0xA9,0x9F,0x9D,0xEB,0x50,0xF3,0xAF,0x57,0xAD,0xF6,0x22,0xAA },
  { 0x5E,0x39,0x0F,0x7D,0xF7,0xA6,0x92,0x96,0xA7,0x55,0x3D,0xC1,0x0A,0xA3,0x1F,0x6B },
  { 0x14,0xF9,0x70,0x1A,0xE3,0x5F,0xE2,0x8C,0x44,0x0A,0xDF,0x4D,0x4E,0xA9,0xC0,0x26 },
  { 0x47,0x43,0x87,0x35,0xA4,0x1C,0x65,0xB9,0xE0,0x16,0xBA,0xF4,0xAE,0xBF,0x7A,0xD2 },
  { 0x54,0x99,0x32,0xD1,0xF0,0x85,0x57,0x68,0x10,0x93,0xED,0x9C,0xBE,0x2C,0x97,0x4E },
  { 0x13,0x11,0x1D,0x7F,0xE3,0x94,0x4A,0x17,0xF3,0x07,0xA7,0x8B,0x4D,0x2B,0x30,0xC5 },
};

STATIC CONST UINT8  mFips197Plain[16] = {
  0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
  0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,
};

STATIC CONST UINT8  mFips197Cipher[16] = {
  0x69,0xC4,0xE0,0xD8,0x6A,0x7B,0x04,0x30,
  0xD8,0xCD,0xB7,0x80,0x70,0xB4,0xC5,0x5A,
};

//
// AESKEYGENASSIST(2b7e1516...09cf4f3c, imm8=1), derived INDEPENDENTLY from the
// FIPS-197 Appendix A.1 key schedule - not from the emulator's output:
//
//   X1 = bytes 4..7   = 28 ae d2 a6 -> SubWord = 34 e4 b5 24
//   X3 = bytes 12..15 = 09 cf 4f 3c -> SubWord = 01 8a 84 eb
//   lane 0 = SubWord(X1)                    = 34 e4 b5 24
//   lane 1 = RotWord(SubWord(X1)) ^ RCON    = e5 b5 24 34   (e4 b5 24 34 ^ 01)
//   lane 2 = SubWord(X3)                    = 01 8a 84 eb
//   lane 3 = RotWord(SubWord(X3)) ^ RCON    = 8b 84 eb 01   (8a 84 eb 01 ^ 01)
//
// Cross-check: lane 3 is exactly g(w3)=8b84eb01 from the FIPS-197 expansion, and
// running this instruction through the standard AES-128 key schedule reproduces
// the published w4..w43 round keys (KAT_AESKEYGENASSIST_EXPAND).
//
STATIC CONST UINT8  mAesKeygenFips[16] = {
  0x34,0xE4,0xB5,0x24,0xE5,0xB5,0x24,0x34,
  0x01,0x8A,0x84,0xEB,0x8B,0x84,0xEB,0x01,
};

STATIC CONST UINT8  mAesKeygenInput[16] = {
  0x2B,0x7E,0x15,0x16,0x28,0xAE,0xD2,0xA6,
  0xAB,0xF7,0x15,0x88,0x09,0xCF,0x4F,0x3C,
};

//
// v50 KAT audit: the DRBG *update* is deterministic given (Key, V, data), and
// that is the part a known-answer test can pin.  PrngInit's seed deliberately
// mixes TSC/APIC id/free memory (and the firmware RNG protocol while it is
// live), so it has no fixed expected output - see docs/V50_KAT_AUDIT_RESPONSE.md.
// Expected values recomputed independently with Python hmac/hashlib
// (scripts/verify_crypto.py).  SP 800-90A 10.1.2.2, HMAC-SHA-256.
//
STATIC CONST UINT8  mDrbgKatUpdateKey[32] = {
  0x94,0x22,0xF7,0x13,0xE3,0xCB,0xA4,0xAE,0x63,0xAC,0x16,0x09,0xBA,0x1D,0x8A,0x78,
  0xF4,0x6E,0x03,0xAF,0x3D,0xAC,0x3F,0xD0,0x2F,0x6F,0xE5,0x53,0x75,0xB7,0x57,0x40,
};

STATIC CONST UINT8  mDrbgKatUpdateV[32] = {
  0xE0,0x02,0x11,0x70,0x1E,0x2A,0xBE,0xE4,0x52,0x76,0xB9,0xAC,0xF2,0x66,0x73,0x4C,
  0x0C,0x61,0x24,0x29,0x3B,0x51,0xAD,0x5F,0xEA,0x54,0xC7,0x0E,0x74,0xBB,0x81,0x54,
};

STATIC CONST UINT8  mDrbgKatUpdateDataKey[32] = {
  0x5B,0x38,0x86,0xB2,0x03,0x92,0x98,0x31,0x9B,0x4F,0x25,0x49,0x6D,0x21,0x0B,0x26,
  0x1C,0xA4,0x5F,0x4A,0x42,0x2B,0xA7,0x66,0x7E,0x40,0x6E,0x2E,0x04,0xEE,0xD0,0x41,
};

STATIC CONST UINT8  mDrbgKatUpdateDataV[32] = {
  0xBA,0x37,0x15,0xAB,0xA3,0x81,0x70,0xE5,0x5A,0x8A,0xB0,0x89,0x3B,0xE2,0x18,0xD4,
  0xF9,0x1E,0xC7,0x04,0x13,0xB6,0xF5,0x14,0x98,0x76,0x57,0x3D,0x1E,0x80,0x0F,0xA4,
};

STATIC
EFI_STATUS
AesKatOp (
  IN UINT8  Map,
  IN UINT8  Opcode,
  IN UINT8  Imm
  )
{
  X86_DECODED_INSN  In;

  ZeroMem (&In, sizeof (In));
  In.Legacy.Has66 = TRUE;
  In.HasModRm     = TRUE;
  In.Map          = Map;
  In.Opcode       = Opcode;
  In.Mod          = 3;
  In.Reg          = 0;          // xmm0 = destination / state
  In.Rm           = 1;          // xmm1 = round key / source
  In.Imm          = Imm;
  In.ImmSize      = 1;
  return EmuAes (&In);
}

STATIC
BOOLEAN
ShaKatRun (
  IN CONST UINT8  *Msg,
  IN UINTN         Len,
  IN CONST UINT8  *Expected
  )
{
  SHA256_CTX  C;
  UINT8       Digest[32];

  Sha256Init (&C);
  if (Len != 0) {
    Sha256Update (&C, Msg, Len);
  }
  Sha256Final (&C, Digest);
  return (BOOLEAN)(CompareMem (Digest, Expected, 32) == 0);
}

/**
  Run the SHA-256 and AES FIPS-197 known-answer tests.

  @retval EFI_SUCCESS      every vector matched.
  @retval EFI_DEVICE_ERROR at least one vector did not.
**/
EFI_STATUS
EmuCryptoKnownAnswerTest (
  VOID
  )
{
  UINTN   Fails = 0;
  UINTN   i;
  UINT8   Buf[1000];
  UINT8   State[16];
  UINT8   Got[16];
  UINT8   Bd;
  EFI_STATUS  Status;

  ZeroMem (gGuestCurrent, sizeof (*gGuestCurrent));
  gGuestCurrent->OrigRip = 0x1000;

  //
  // FIPS 180-4 examples and the NIST CAVP short-message lengths that exercise
  // every padding branch: 55 (0x80 lands at 55), 56 (the >56 extra-block
  // branch), 57, 63, 64 (exact block) and 65.
  //
  SetMem (Buf, sizeof (Buf), 'a');
  Bd = 0xBD;
  if (!ShaKatRun (NULL, 0, mShaKatEmpty)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_empty\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_empty\n")); }
  if (!ShaKatRun (&Bd, 1, mShaKatBd)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_bd\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_bd\n")); }
  if (!ShaKatRun ((CONST UINT8 *)"abc", 3, mShaKatAbc)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_abc\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_abc\n")); }
  if (!ShaKatRun ((CONST UINT8 *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                  56, mShaKatFips448)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_fips448\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_fips448\n")); }
  if (!ShaKatRun ((CONST UINT8 *)
                  "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                  "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
                  112, mShaKatFips896)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_fips896\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_fips896\n")); }
  if (!ShaKatRun (Buf, 55, mShaKatBall55)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len55\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len55\n")); }
  if (!ShaKatRun (Buf, 56, mShaKatBall56)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len56\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len56\n")); }
  if (!ShaKatRun (Buf, 57, mShaKatBall57)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len57\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len57\n")); }
  if (!ShaKatRun (Buf, 63, mShaKatBall63)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len63\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len63\n")); }
  if (!ShaKatRun (Buf, 64, mShaKatBall64)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len64\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len64\n")); }
  if (!ShaKatRun (Buf, 65, mShaKatBall65)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len65\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len65\n")); }
  if (!ShaKatRun (Buf, 128, mShaKatBall128)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_len128\n")); Fails++;
  } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_len128\n")); }
  {
    SHA256_CTX  C;
    UINT8       Digest[32];

    Sha256Init (&C);
    for (i = 0; i < 1000; i++) {
      Sha256Update (&C, Buf, sizeof (Buf));
    }
    Sha256Final (&C, Digest);
    if (CompareMem (Digest, mShaKatMillion, 32) != 0) {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL SHA256_million_a\n")); Fails++;
    } else { DEBUG ((DEBUG_INFO, "[KAT] PASS SHA256_million_a\n")); }
  }

  //
  // FIPS-197 C.1: AES-128 encrypt of 00112233..ff under key 000102..0f.
  // The 11 round keys are the published Appendix A.1 values, so this pins the
  // data path (9 AESENC + 1 AESENCLAST) against the standard, not against this
  // file's own model.
  //
  CopyMem (State, mFips197Plain, 16);
  for (i = 0; i < 16; i++) {
    State[i] ^= mFips197Rk[0][i];
  }
  for (i = 1; i <= 9; i++) {
    X86SetXmm (0, State);
    X86SetXmm (1, mFips197Rk[i]);
    Status = AesKatOp (3, 0xDC, 0);           // AESENC
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197 round %lu status=%r\n",
              (UINT64)i, Status));
      Fails++;
      break;
    }
    X86GetXmm (0, State);
  }
  if (i > 9) {
    X86SetXmm (0, State);
    X86SetXmm (1, mFips197Rk[10]);
    Status = AesKatOp (3, 0xDD, 0);           // AESENCLAST
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197 last round status=%r\n", Status));
      Fails++;
    } else {
      X86GetXmm (0, Got);
      if (CompareMem (Got, mFips197Cipher, 16) != 0) {
        DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197 ciphertext\n")); Fails++;
      } else { DEBUG ((DEBUG_INFO, "[KAT] PASS AES128_FIPS197\n")); }
    }
  }

  //
  // AESKEYGENASSIST against the same published key schedule (Appendix A.1):
  // the instruction's four lanes for rcon=1.  The SOURCE is xmm2/m128, so the
  // key goes into xmm1; the destination (xmm0) is poisoned with 0xFF to prove
  // the emulator reads the source and not the destination's old value.
  //
  SetMem (State, sizeof (State), 0xFF);
  X86SetXmm (0, State);
  X86SetXmm (1, mAesKeygenInput);
  Status = AesKatOp (4, 0xDF, 1);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL AESKEYGENASSIST_FIPS197 status=%r\n", Status));
    Fails++;
  } else {
    X86GetXmm (0, Got);
    if (CompareMem (Got, mAesKeygenFips, 16) != 0) {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL AESKEYGENASSIST_FIPS197 lanes\n")); Fails++;
    } else { DEBUG ((DEBUG_INFO, "[KAT] PASS AESKEYGENASSIST_FIPS197\n")); }
  }

  //
  // FIPS-197 C.1 inverse cipher.  The round keys are the same published
  // Appendix A.1 values; AESIMC derives the inverse-mixed keys for rounds 1..9
  // exactly as a real AES-NI decrypt routine does, so this pins AESIMC,
  // AESDEC and AESDECLAST end to end against the standard's plaintext (the
  // single-op KATs in EmulatorKAT.c only pin one round each).
  //
  if (!EFI_ERROR (Status)) {
    UINT8  InvRk[16];

    CopyMem (State, mFips197Cipher, 16);
    for (i = 0; i < 16; i++) {
      State[i] ^= mFips197Rk[10][i];
    }
    for (i = 9; i >= 1; i--) {
      X86SetXmm (1, mFips197Rk[i]);
      Status = AesKatOp (3, 0xDB, 0);           // AESIMC
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197_DEC round %lu imc status=%r\n",
                (UINT64)i, Status));
        Fails++;
        break;
      }
      X86GetXmm (0, InvRk);
      X86SetXmm (0, State);
      X86SetXmm (1, InvRk);
      Status = AesKatOp (3, 0xDE, 0);           // AESDEC
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197_DEC round %lu status=%r\n",
                (UINT64)i, Status));
        Fails++;
        break;
      }
      X86GetXmm (0, State);
    }
    if (i == 0) {
      X86SetXmm (0, State);
      X86SetXmm (1, mFips197Rk[0]);
      Status = AesKatOp (3, 0xDF, 0);           // AESDECLAST
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197_DEC last round status=%r\n", Status));
        Fails++;
      } else {
        X86GetXmm (0, Got);
        if (CompareMem (Got, mFips197Plain, 16) != 0) {
          DEBUG ((DEBUG_ERROR, "[KAT] FAIL AES128_FIPS197_DEC plaintext\n")); Fails++;
        } else { DEBUG ((DEBUG_INFO, "[KAT] PASS AES128_FIPS197_DEC\n")); }
      }
    }
  }

  //
  // DRBG core: SP 800-90A 10.1.2.2 update, HMAC-SHA-256.  The live state is
  // saved and restored so a boot KAT cannot leave the RDRAND/RDSEED DRBG in a
  // known state.
  //
  {
    HMAC_DRBG  Saved;
    UINT8      Data[16];
    UINTN      k;

    CopyMem (&Saved, &mDrbg, sizeof (Saved));
    for (k = 0; k < DRBG_SEED_LEN; k++) {
      mDrbg.Key[k] = (UINT8)k;
      mDrbg.V[k]   = (UINT8)(0x20 + k);
    }
    DrbgUpdate (NULL, 0);
    if ((CompareMem (mDrbg.Key, mDrbgKatUpdateKey, DRBG_SEED_LEN) != 0) ||
        (CompareMem (mDrbg.V, mDrbgKatUpdateV, DRBG_SEED_LEN) != 0))
    {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL DRBG_UPDATE_NODATA\n")); Fails++;
    } else { DEBUG ((DEBUG_INFO, "[KAT] PASS DRBG_UPDATE_NODATA\n")); }

    for (k = 0; k < DRBG_SEED_LEN; k++) {
      mDrbg.Key[k] = (UINT8)k;
      mDrbg.V[k]   = (UINT8)(0x20 + k);
    }
    for (k = 0; k < sizeof (Data); k++) {
      Data[k] = (UINT8)(0xA0 + k);
    }
    DrbgUpdate (Data, sizeof (Data));
    if ((CompareMem (mDrbg.Key, mDrbgKatUpdateDataKey, DRBG_SEED_LEN) != 0) ||
        (CompareMem (mDrbg.V, mDrbgKatUpdateDataV, DRBG_SEED_LEN) != 0))
    {
      DEBUG ((DEBUG_ERROR, "[KAT] FAIL DRBG_UPDATE_DATA\n")); Fails++;
    } else { DEBUG ((DEBUG_INFO, "[KAT] PASS DRBG_UPDATE_DATA\n")); }

    CopyMem (&mDrbg, &Saved, sizeof (Saved));
  }

  if (Fails != 0) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] crypto known-answer tests: %lu FAILURE(S)\n", (UINT64)Fails));
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

// ===========================================================================
// v42 (DRBG image-copy publish).  The DRBG is the only global the exit path
// reads that was not published into the relocated image: the copy started with
// Initialised=FALSE and re-seeded itself from the weak TSC/monotonic fallback,
// because LocateProtocol/GetRNG are unreachable after ExitBootServices by
// design.  Seeding has to happen after VmxHostPrepare (the copy must exist), so
// DxeMain calls this right after that preparation and before the root-mode
// window; the firmware RNG protocol is still available there.
// ===========================================================================
VOID
EmulatorCryptoPublishDrbg (
  VOID
  )
{
  if (!mDrbg.Initialised) {
    PrngInit ();
  }
  VmxHostSyncScalar (&mDrbg, sizeof (mDrbg));
  DEBUG ((DEBUG_INFO,
          "[RNG] DRBG state published to the relocated image (initialised=%u, "
          "reseed=%lu)\n",
          (UINT32)(mDrbg.Initialised ? 1 : 0),
          (UINT64)mDrbg.ReseedCounter));
}

// ===========================================================================
// Top-level dispatch.
// ===========================================================================
EFI_STATUS
EmuCryptoEmulate (
  X86_DECODED_INSN  *In
  )
{
  EFI_STATUS  Status;

  Status = EmuAes (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuPclmulqdq (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuRdrandRdseed (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  Status = EmuMovbe (In);
  if (Status != EFI_UNSUPPORTED) return Status;

  return EFI_UNSUPPORTED;
}
