/** @file
  Compile-time selection of the x86-64 calling convention for hand-written
  assembly.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0

  WHY THIS FILE EXISTS
  ====================
  EDK II preprocesses every .S file with the C preprocessor and then assembles
  it with the toolchain's assembler.  A function declared without EFIAPI uses
  the *compiler's default* integer calling convention, and that default is not
  the same everywhere:

      argument     MS x64 (MSVC, clang-cl, MinGW)   System V AMD64 (GCC/clang, ELF)
      ----------   -------------------------------   ---------------------------------
      arg 1        RCX                               RDI
      arg 2        RDX                               RSI
      arg 3        R8                                RDX
      arg 4        R9                                RCX
      return       RAX                               RAX
      volatile     RAX,RCX,RDX,R8-R11                RAX,RCX,RDX,RSI,RDI,R8-R11
      callee-save  RBX,RBP,RSI,RDI,R12-R15           RBX,RBP,R12-R15
      red zone     none                              128 bytes below RSP

  Before this header the two variants of the VMX intrinsics were selected by
  a hand-maintained list of Windows-ish macros in each file:
  `_WIN32 || _MSC_VER || __MINGW32__ || _M_X64 || _M_AMD64`.  That list is
  easy to get wrong (a toolchain that defines none of it silently compiled the
  SysV body; a toolchain that defines several could, in principle, satisfy
  both guards and emit both bodies), and it said nothing about clang-cl, which
  defines both MSVC-style and GNU-style macros.  The v0.22.2/v52 audit (L-7)
  found the other half of the failure mode: a body that reads the SysV
  argument register while the file is the MS variant.  Both are compile-clean
  and fail at run time.

  This header is the single place that decides the ABI.  Each .S includes it,
  asserts which variant it is, and documents the register table above in its
  own prologue.  An unknown toolchain hits #error instead of silently
  emitting the wrong convention.
**/

#ifndef SSE42HV_VMX_ASM_ABI_H_
#define SSE42HV_VMX_ASM_ABI_H_

#define SSE42HV_ASM_ABI_MS    1
#define SSE42HV_ASM_ABI_SYSV  2

//
// Order matters and is deliberate:
//
//   1. _MSC_VER first.  MSVC defines it; clang-cl defines _MSC_VER *and*
//      clang/GNU-style macros.  clang-cl's default x64 convention is
//      Microsoft x64, so _MSC_VER must win before __GNUC__ is considered.
//   2. __GNUC__ next.  This covers GCC and clang in GNU mode.  A GNU compiler
//      that targets Windows (_WIN32, e.g. MinGW or clang's *-windows-gnu
//      target) also uses Microsoft x64; a GNU compiler targeting ELF uses
//      System V.  _WIN32 decides between them.
//   3. Anything else is an unknown toolchain: fail loudly.
//
// To support a new toolchain, add an explicit branch here - do not add a
// Windows-ish macro to a list in a .S file.
//
#if defined(_MSC_VER)
#  define SSE42HV_ASM_ABI       SSE42HV_ASM_ABI_MS
#  define SSE42HV_ASM_ABI_NAME  "MS x64 (MSVC / clang-cl)"
#elif defined(__GNUC__)
#  if defined(_WIN32)
#    define SSE42HV_ASM_ABI     SSE42HV_ASM_ABI_MS
#    define SSE42HV_ASM_ABI_NAME "MS x64 (GNU compiler, Windows target)"
#  else
#    define SSE42HV_ASM_ABI     SSE42HV_ASM_ABI_SYSV
#    define SSE42HV_ASM_ABI_NAME "System V AMD64 (GNU compiler, ELF target)"
#  endif
#else
#  error "Unknown x86-64 toolchain: cannot choose MS x64 vs System V AMD64 for hand-written assembly. Add an explicit branch to VmxAsmAbi.h."
#endif

//
// EDK II's EFIAPI is __attribute__((ms_abi)) for GCC and clang and the only
// x64 convention for MSVC, so a function declared EFIAPI is entered with the
// Microsoft x64 registers on every supported toolchain.  The assembly that
// calls EFIAPI functions (VmxExitAsm.S, harness/BootProtocolAsm.S) therefore
// needs no per-ABI variant - but only while those callees stay EFIAPI.
//
#define SSE42HV_ASM_EFIAPI_IS_MS  1

#endif // SSE42HV_VMX_ASM_ABI_H_
