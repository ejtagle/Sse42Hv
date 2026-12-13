/** @file
  One boot fact shared by the driver and the boot menu: the CPUID.01H:ECX a
  guest of this hypervisor actually reads.

  Why this exists.  The [D] page runs before any guest exists, so the only
  CPUID word it can read itself is the HOST's; a reader who saw that word next
  to the driver's policy vocabulary had no way to tell which was which, and one
  investigation was spent on exactly that confusion.  The driver computes the
  guest word in one place (CpuidGuestEcx, Cpuid.c, the same function the exit
  handler calls) and publishes it here, as a volatile UEFI variable.  The page
  then prints the measured guest word, and says "not published yet" when the
  driver has not fixed the platform, instead of inventing a value.

  The record is volatile on purpose: it is a boot-scoped fact, not a setting,
  so it never reaches flash, and a reset clears it.  A SetVariable failure is
  not fatal: the page degrades to the explicit "not published" wording.

  SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef SSE42HV_CPUID_EVIDENCE_H_
#define SSE42HV_CPUID_EVIDENCE_H_

#include <Uefi.h>

//
// 'S42C' - the record crossed a variable boundary; a consumer must reject
// anything else rather than print it as a CPUID word.
//
#define SSE42HV_CPUID1_EVIDENCE_SIGNATURE   SIGNATURE_32 ('S', '4', '2', 'C')
#define SSE42HV_CPUID1_EVIDENCE_VARIABLE    L"Sse42HvGuestCpuid1"

//
// The record is fixed-width and self-describing.  Reserved must be 0; it is
// there so a future field can be added without changing the size a consumer
// already validates.
//
typedef struct {
  UINT32  Signature;
  UINT32  GuestEcx;     ///< CpuidGuestEcx(host, guest CR4 view)
  UINT32  HostEcx;      ///< the host CPUID.01H:ECX it started from
  UINT32  Reserved;
} SSE42HV_CPUID1_EVIDENCE;

//
// The variable's namespace.  Not the package GUID: a variable name is a
// separate namespace from protocols and PCDs, and keeping them distinct makes
// a GetVariable with the wrong GUID fail instead of silently reading a record
// that is not this one.
//
#define SSE42HV_CPUID1_EVIDENCE_GUID \
  { 0x5e1f9a30, 0x8c42, 0x4b77, { 0x9d, 0x2a, 0x63, 0x14, 0x8f, 0x05, 0xc1, 0x27 } }

#endif // SSE42HV_CPUID_EVIDENCE_H_
