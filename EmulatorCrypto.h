/** @file
  AES-NI, PCLMULQDQ, RDRAND, RDSEED, MOVBE instruction emulator for
  the SSE4.2 hypervisor.

  These are deliberately NOT advertised in CPUID (see CpuidGuestEcx()
  in Cpuid.c) and are not present on the Core 2 host.  When the guest
  executes one of them, it #UDs and the VM-exit dispatcher routes it
  here via EmulatorEmulate / EmulateOne.

  Algorithm correctness is verified against FIPS-197 known-answer
  tests and a carryless-multiply KAT in scripts/verify_crypto.py
  (35/35 PASS as of last run).  The C implementations below are a
  direct port of that Python reference.

  Instruction coverage
  -------------------
    AESENC          66 0F 38 DC /r
    AESENCLAST      66 0F 38 DD /r
    AESDEC          66 0F 38 DE /r
    AESDECLAST      66 0F 38 DF /r
    AESIMC          66 0F 38 DB /r
    AESKEYGENASSIST 66 0F 3A DF /r ib

    PCLMULQDQ       66 0F 3A 44 /r ib

    RDRAND r16/r32/r64    0F C7 /6
    RDSEED r16/r32/r64    0F C7 /7

    MOVBE r, m      / r, m / m, r   0F 38 F0 / F1  (with optional 66 / REX.W)

  Each handler returns EFI_SUCCESS if it emulated the instruction,
  EFI_UNSUPPORTED if the decoded instruction is not one it handles
  (so the dispatcher can fall through to the next handler), or
  EFI_DEVICE_ERROR for an illegal-operand case.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#ifndef __EMULATOR_CRYPTO_H__
#define __EMULATOR_CRYPTO_H__

#include <Uefi.h>
#include "X86.h"

//
// Top-level dispatch entry.  Tries each crypto/RNG instruction in
// turn; returns EFI_UNSUPPORTED if In is not one of them.
//
EFI_STATUS
EmuCryptoEmulate (
  X86_DECODED_INSN  *In
  );

//
// v42 (audit D): SHA-256 (FIPS 180-4 / NIST CAVP short-message lengths) and
// AES (FIPS-197 Appendix A.1/C.1) known-answer tests.  Returns EFI_DEVICE_ERROR
// if any vector fails; the caller refuses to launch the guest.
//
EFI_STATUS
EmuCryptoKnownAnswerTest (
  VOID
  );

/**
  v42: seed the HMAC-DRBG (if not already initialised) and publish its state
  into the relocated image copy, so the post-ExitBootServices emulated
  RDRAND/RDSEED stream continues a properly seeded DRBG instead of
  re-instantiating from the weak fallback.  Must be called after
  VmxHostPrepare (the copy has to exist) and before the root-mode window.
**/
VOID
EmulatorCryptoPublishDrbg (
  VOID
  );

#endif // __EMULATOR_CRYPTO_H__
