/** @file
  ACPI sleep-state handling: guarantee the OS never resumes execution
  without the hypervisor running.

  The hypervisor emulates CPU features the OS depends on (AES-NI,
  SSE4.2, PCLMULQDQ, RDRAND, ...).  If the OS ever resumes on bare
  metal, the first emulated instruction in the restored image #UDs and
  the machine crashes.  Sleep-state resume paths:

    S4 (hibernate) / S5 (soft off) / Windows "Fast Startup" shutdown
        Full power loss -> next start is a COLD BOOT: the firmware
        re-runs DXE, Sse42Hv re-loads and re-launches before the OS
        loader runs.  SAFE by construction.

    Reboot / triple-fault / crash
        Full POST -> same cold-boot path.  SAFE.

    S1 (power-on suspend)
        CPU context is architecturally preserved; execution continues
        exactly where it stopped - inside VMX non-root.  The
        hypervisor survives in place.  SAFE.

    S3 (suspend to RAM)
        Power to RAM is kept, but the CPU resets.  The firmware runs
        ONLY its S3 boot script (a PEI-phase replay of recorded
        opcodes) and jumps to the OS wake vector.  DXE does NOT
        re-run: Sse42Hv is NOT re-loaded and the OS wakes on BARE
        METAL.  CRASH - the one gap.

  This module PARSES the sleep-state objects (\_S3 / \_S5 SLP_TYP
  values, FADT PM1a_CNT port) at driver entry, and applies the S3
  POLICY at ReadyToBoot:

    * S3 DISARMED (no boot-script dispatch hook, v0.18.0 fallback): the
      \_S3 advertisement is removed from the DSDT/SSDTs (a 4-byte AML
      NameSeg rename plus a table-checksum fix), so no ACPI-compliant OS
      is ever offered S3 - "Sleep" falls back to the safe S4/S5
      cold-boot paths - and HandleIoInstruction refuses S3-typed writes.

    * S3 ARMED (S3Resume.c registered the dispatch hook): \_S3 is KEPT -
      suspend to RAM works, and the hypervisor re-arms itself during the
      S3 resume before control returns to the OS.

  The policy is applied at ReadyToBoot (the last point where the ACPI
  tables are still firmware-owned and un-parsed by the OS) because the
  armed state is only final after the S3 setup completes at driver
  entry - long after the entry-time parse.

  Timing: the parse runs at driver entry before VmxHostPrepare (so the
  I/O bitmaps arm for the FADT port), retried at ReadyToBoot if the
  ACPI tables were not installed yet.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Guid/Acpi.h>

#include "Internal.h"

//
// ---------------------------------------------------------------------------
// ACPI structure offsets (byte arithmetic; the codebase does not use the
// MdePkg ACPI headers and the flat legacy fields below are stable across
// every FADT revision, unlike the X_* GAS fields that moved at ACPI 5.1).
// ---------------------------------------------------------------------------
//
#define ACPI_HDR_SIG_OFF        0x00    // 4-byte signature
#define ACPI_HDR_LEN_OFF        0x04    // UINT32 table length
#define ACPI_HDR_CHECKSUM_OFF   0x09    // UINT8 checksum
#define ACPI_HDR_SIZE           36

#define RSDP_REVISION_OFF       0x0F
#define RSDP_RSDT_ADDR_OFF      0x10    // UINT32 (rev 1+)
#define RSDP_XSDT_ADDR_OFF      0x18    // UINT64 (rev 2+)

#define FADT_DSDT_OFF           0x28    // UINT32, flat (all revisions)
#define FADT_DSDT_MIN_LEN       0x2C
#define FADT_PM1A_CNT_OFF       0x40    // UINT32, flat (all revisions)
#define FADT_PM1A_CNT_MIN_LEN   0x44
#define FADT_PM1B_CNT_OFF       0x44    // UINT32, flat (all revisions)
#define FADT_PM1B_CNT_MIN_LEN   0x48
#define FADT_X_DSDT_OFF         0x8C    // UINT64 (ACPI 2.0+)
#define FADT_X_DSDT_MIN_LEN     0x94
#define FADT_X_PM1A_CNT_OFF     0xAC    // 12-byte GAS (ACPI 4.0+)
#define FADT_X_PM1B_CNT_OFF     0xB8    // 12-byte GAS (ACPI 4.0+)
#define FADT_PM_TMR_BLK_OFF     0x4C    // UINT32, flat (all revisions)
#define FADT_PM_TMR_MIN_LEN     0x50
#define FADT_PM_TMR_LEN_OFF     0x5B    // UINT8 counter width in bytes (ACPI 2.0+)
#define FADT_PM_TMR_LEN_MIN_LEN 0x5C
#define FADT_X_PM_TMR_BLK_OFF   0xD0    // 12-byte GAS (ACPI 4.0+)
#define FADT_X_PM_TMR_MIN_LEN   0xDC
#define FADT_GAS_IO_SPACE       1       // GAS AddressSpaceId: system I/O

//
// AML opcodes used by the scanner come from the transitive
// MdePkg/Include/IndustryStandard/AcpiAml.h (via <Guid/Acpi.h>):
// AML_NAME_OP (0x08), AML_METHOD_OP (0x14), AML_PACKAGE_OP (0x12),
// AML_BYTE_PREFIX (0x0A), AML_WORD_PREFIX (0x0B), AML_ZERO_OP (0x00),
// AML_ONE_OP (0x01).
//

//
// Cap on the tables we collect (DSDT + SSDTs).  Real firmware carries
// well under 30 static tables; overflow is counted and logged.
//
#define ACPI_MAX_TABLES         32

//
// Forward declaration.  Sse42HvAcpiGetSleepPort is defined further down in
// this file, but Sse42HvAcpiPublishToContext calls it earlier.  Without this
// prototype the compiler infers an implicit `int()` declaration, which then
// conflicts with the real `UINT16(void)` signature at definition time.
//
UINT16
Sse42HvAcpiGetSleepPort (
  VOID
  );

//
// Scan results, shared between the table walker and the unit test.
//
typedef struct {
  UINTN    S3Found;          ///< \_S3 definitions seen by THIS pass (NameOp + MethodOp)
  UINTN    S3Method;         ///< \_S3 Method definitions whose SLP_TYP is not a literal Package
  UINTN    RenamedS3;        ///< \_S3 definitions renamed by THIS pass (0 when Rename=FALSE)
  BOOLEAN  S3TypValid;
  UINT8    S3Typ;
  BOOLEAN  S5TypValid;
  UINT8    S5Typ;
} ACPI_SLEEP_SCAN;

//
// Learned state.  gSse42HvSleepPort is exported for VmxInitCpuContext
// (I/O bitmap arming); the SLP_TYP values are published per CPU into
// gVmxContext[] (the structure VmxHostSyncState copies into the
// relocated image the VM-exit path runs from).
//
UINT16  gSse42HvSleepPort = 0;

STATIC BOOLEAN  mSleepScanDone = FALSE;
//
// v53 (audit F-02): "the scan finished" and "the scan is trustworthy" are two
// different states.  mSleepScanDone means the walker ran to completion (so the
// deferred retry must not run again); mSleepScanTrusted means the walker could
// actually PROVE the sleep picture: an FADT was read, its DSDT was sane, and a
// PM1a_CNT port was learned.  While the state is untrusted the classifier
// refuses every SLP_EN write (fail closed) and DxeMain refuses to launch (or
// fail-stops a late discovery) rather than pretending S3 is disabled.
//
STATIC BOOLEAN  mSleepScanTrusted = FALSE;
STATIC BOOLEAN  mFadtSeen  = FALSE;
STATIC BOOLEAN  mDsdtSeen  = FALSE;
STATIC UINT16   mPm1bPort  = 0;
STATIC UINTN    mTablesScanned = 0;
STATIC UINTN    mS3FoundTotal  = 0;
STATIC UINTN    mS3RenamedTotal = 0;
STATIC UINT8    mS3SlpTyp      = 0;
STATIC BOOLEAN  mS3SlpTypValid = FALSE;
STATIC UINT8    mS5SlpTyp      = 0;
STATIC BOOLEAN  mS5SlpTypValid = FALSE;

//
// The DSDT/SSDT pointers found by the entry scan, re-scanned by the
// ReadyToBoot policy pass (the rename only happens when S3 is unarmed).
//
STATIC UINT8  *mTables[ACPI_MAX_TABLES];
STATIC UINTN   mTableCount = 0;

//
// v49 (audit 3.6/3.7): the rename gate is a PARAMETER of ScanSleepAml, not a
// module global.  The old mRenameS3 global was set TRUE by the self-test and
// restored only on its success path, so a failed self-test silently turned
// the entry-time parse into an immediate rename; and the policy pass compared
// its per-pass renamed count against a boot-wide found count.  A caller now
// says exactly what the pass is for (parse-only FALSE, rename TRUE), which
// also makes every pass's S3Found/RenamedS3 counters self-consistent.
//

// ---------------------------------------------------------------------------
// Small helpers: little-endian reads and signature/GUID compares.
// ---------------------------------------------------------------------------

STATIC
UINT32
Rd32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] | ((UINT32)P[1] << 8) |
         ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24);
}

STATIC
UINT64
Rd64 (
  IN CONST UINT8  *P
  )
{
  return (UINT64)Rd32 (P) | ((UINT64)Rd32 (P + 4) << 32);
}

STATIC
BOOLEAN
SigIs (
  IN CONST UINT8        *Table,
  IN CONST CHAR8        *Sig    // exactly 4 chars
  )
{
  return Table[0] == (UINT8)Sig[0] && Table[1] == (UINT8)Sig[1] &&
         Table[2] == (UINT8)Sig[2] && Table[3] == (UINT8)Sig[3];
}

STATIC
BOOLEAN
GuidMatches (
  IN CONST EFI_GUID  *A,
  IN CONST EFI_GUID  *B
  )
{
  return CompareMem (A, B, sizeof (EFI_GUID)) == 0;
}

//
// v42 (audit H): validate the table checksum as well as the length.  A table
// pointer taken from the RSDT/XSDT/FADT is firmware-supplied data; without the
// checksum a stale or half-built table is scanned and, worse, the \_S3 rename
// below is applied to memory that is not a valid table (then "repaired" with a
// checksum over the corrupted bytes).  The checksum byte makes all bytes of the
// table sum to zero (ACPI 6.x 5.2.6).  Tables are validated again immediately
// before the rename write.
//
STATIC
BOOLEAN
TableChecksumOk (
  IN CONST UINT8  *Table,
  IN UINT32        Len
  )
{
  UINT8   Sum = 0;
  UINT32  i;

  for (i = 0; i < Len; i++) {
    Sum = (UINT8)(Sum + Table[i]);
  }
  return (BOOLEAN)(Sum == 0);
}

STATIC
BOOLEAN
TableSane (
  IN CONST UINT8  *Table
  )
{
  UINT32  Len;

  if (Table == NULL) {
    return FALSE;
  }
  Len = Rd32 (Table + ACPI_HDR_LEN_OFF);
  if (Len < ACPI_HDR_SIZE || Len > 0x00100000) {
    return FALSE;
  }
  if (!TableChecksumOk (Table, Len)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ACPI scan: table %c%c%c%c len=0x%x has a bad checksum - "
            "ignored\n",
            Table[0], Table[1], Table[2], Table[3], Len));
    return FALSE;
  }
  return TRUE;
}

// ---------------------------------------------------------------------------
// AML scanning.
// ---------------------------------------------------------------------------

//
// Number of bytes occupied by the AML PkgLength encoding at Aml[Pos]
// (SDM 20.2.4: lead byte < 0x40 -> 1 byte total, 0x40..0x7F -> 2,
// 0x80..0xBF -> 3, else 4).
//
STATIC
UINTN
AmlPkgLengthBytes (
  IN CONST UINT8  *Aml,
  IN UINTN         Pos,
  IN UINTN         Len
  )
{
  if (Pos >= Len) {
    return 0;
  }
  if (Aml[Pos] < 0x40) {
    return 1;
  }
  if (Aml[Pos] < 0x80) {
    return 2;
  }
  if (Aml[Pos] < 0xC0) {
    return 3;
  }
  return 4;
}

//
// Consume one plain AML integer at Aml[*Pos] (ZeroOp / OneOp /
// ByteConst / WordConst).  Returns FALSE at the first element that is
// not a plain integer.  \_Sx packages hold small SLP_TYP values, so
// these four encodings cover everything real firmware emits.
//
STATIC
BOOLEAN
AmlNextInteger (
  IN CONST UINT8   *Aml,
  IN UINTN          Len,
  IN OUT UINTN     *Pos,
  OUT UINT8        *Value
  )
{
  if (*Pos >= Len) {
    return FALSE;
  }

  if (Aml[*Pos] == AML_ZERO_OP) {
    *Value = 0;
    *Pos += 1;
    return TRUE;
  }
  if (Aml[*Pos] == AML_ONE_OP) {
    *Value = 1;
    *Pos += 1;
    return TRUE;
  }
  if (Aml[*Pos] == AML_BYTE_PREFIX && (*Pos + 1) < Len) {
    *Value = Aml[*Pos + 1];
    *Pos += 2;
    return TRUE;
  }
  if (Aml[*Pos] == AML_WORD_PREFIX && (*Pos + 2) < Len) {
    *Value = Aml[*Pos + 1];          // low byte is the SLP_TYP
    *Pos += 3;
    return TRUE;
  }
  return FALSE;
}

//
// Parse the SLP_TYP out of a Name(\_Sx, Package(...)) definition whose
// NameSeg ends at NameSegEnd.  Layout: PkgOp, PkgLength, NumElements,
// then elements; the FIRST element is the PM1a SLP_TYP (SDM 16.4.3.2).
// Returns FALSE if the object is not a package with a plain leading
// integer.
//
STATIC
BOOLEAN
ParseSxPackageTyp (
  IN CONST UINT8   *Aml,
  IN UINTN          Len,
  IN UINTN          NameSegEnd,
  OUT UINT8        *SlpTyp
  )
{
  UINTN  Pos;
  UINTN  PkgBytes;
  UINT8  Value;

  if (NameSegEnd >= Len || Aml[NameSegEnd] != AML_PACKAGE_OP) {
    return FALSE;
  }
  Pos = NameSegEnd + 1;
  PkgBytes = AmlPkgLengthBytes (Aml, Pos, Len);
  if (PkgBytes == 0) {
    return FALSE;
  }
  Pos += PkgBytes;                    // skip the PkgLength
  Pos += 1;                           // skip the NumElements byte
  if (!AmlNextInteger (Aml, Len, &Pos, &Value)) {
    return FALSE;
  }
  *SlpTyp = Value;
  return TRUE;
}

//
// Scan one DSDT/SSDT body for \_S3 / \_S5 definitions:
//
//   Name(_S3, Package(...))      08 5F 53 33 5F <pkg>
//   Name(\_S3, Package(...))     08 5C 5F 53 33 5F <pkg>   <- real DSDTs
//   Method(_S3, ...) {...}       14 <pkg-len> 5F 53 33 5F <flags> ...
//   Method(\_S3, ...) {...}      14 <pkg-len> 5C 5F 53 33 5F <flags> ...
//
// \_S3 definitions are RENAMED to the inert user name ZZS3 (4-byte
// NameSeg rewrite) so \_S3 no longer exists in the namespace the OS
// builds and S3 is not offered.  \_S5 is left intact (its resume is a
// cold boot, safe).  Both packages' SLP_TYP values are parsed.
//
// v46 (audit C clarification): the rename covers BOTH forms - Name(_S3,...)
// and Method(_S3,...) - because SleepAmlNameSegIsDefinition matches the
// MethodOp (plus its 1..3-byte PkgLength) as well; the entry-time self-test
// below pins all four forms and asserts no "_S3_" NameSeg survives.  What the
// rename does NOT rewrite is a *reference* to \_S3 elsewhere in the table (an
// occurrence without a preceding NameOp/MethodOp).  That is deliberate: only
// definitions are advertisement, and rewriting code references would corrupt
// control methods.  A Method(_S3) whose SLP_TYP is computed at runtime is
// renamed as well, but its VALUE can never be learned statically - see
// Out->S3Method and the classifier's S3Found input.
//
// The rename is idempotent (renamed bytes no longer match "_S3_") and
// every rename is logged so field debugging can correlate it.
//
//
// Is the "_Sx_" NameSeg starting at SegOffset the NAME of a Name()/Method()
// definition?  Both the plain and the ROOT-PREFIXED NameString forms count:
//
//   Name(_S3, ...)      08 5F 53 33 5F ...
//   Name(\_S3, ...)     08 5C 5F 53 33 5F ...   <- how every real DSDT does it
//   Method(_S3, ...)    14 <PkgLength> 5F 53 33 5F ...
//   Method(\_S3, ...)   14 <PkgLength> 5C 5F 53 33 5F ...
//
// The previous test looked for 0x08/0x14 *immediately* before the NameSeg and
// so missed every root-scoped definition - the 0x5C root character sat in
// between.  \_S3 was therefore reported "not found", the disarmed policy never
// renamed it, and the OS kept being offered a suspend the hypervisor was not
// armed for.  PkgLength is 1..3 bytes for any realistic (_S3) method body; the
// 4-byte encoding needs a body >= 16 MiB and is left alone, exactly as before.
//
STATIC
BOOLEAN
SleepAmlNameSegIsDefinition (
  IN CONST UINT8  *Table,
  IN UINTN         SegOffset
  )
{
  UINTN    Before;
  BOOLEAN  RootPrefix;
  UINTN    k;

  if (SegOffset == 0) {
    return FALSE;
  }
  RootPrefix = (BOOLEAN)(Table[SegOffset - 1] == AML_ROOT_CHAR);
  if (SegOffset < (RootPrefix ? 2u : 1u)) {
    return FALSE;
  }
  Before = SegOffset - (RootPrefix ? 2u : 1u);
  if (Table[Before] == AML_NAME_OP) {
    return TRUE;                             // Name(_Sx) / Name(\_Sx)
  }
  for (k = 1; k <= 3; k++) {
    if (Before < k) {
      break;
    }
    if (Table[Before - k] == AML_METHOD_OP) {
      return TRUE;                           // Method, 1..3-byte PkgLength
    }
  }
  return FALSE;
}

//
// Is the definition whose NameSeg starts at SegOffset a Method(_Sx) rather than
// a Name(_Sx)?  A Method body is evaluated at runtime, so its SLP_TYP cannot be
// learned by this parser; the scanner counts and the caller logs those so the
// "we saw \_S3 but never learned its SLP_TYP" case is explicit rather than a
// silent S3TypValid=FALSE.  (v46 audit C.)
//
STATIC
BOOLEAN
SleepAmlDefinitionIsMethod (
  IN CONST UINT8  *Table,
  IN UINTN         SegOffset
  )
{
  UINTN    Before;
  BOOLEAN  RootPrefix;
  UINTN    k;

  if (SegOffset == 0) {
    return FALSE;
  }
  RootPrefix = (BOOLEAN)(Table[SegOffset - 1] == AML_ROOT_CHAR);
  if (SegOffset < (RootPrefix ? 2u : 1u)) {
    return FALSE;
  }
  Before = SegOffset - (RootPrefix ? 2u : 1u);
  if (Table[Before] == AML_NAME_OP) {
    return FALSE;
  }
  for (k = 1; k <= 3; k++) {
    if (Before < k) {
      break;
    }
    if (Table[Before - k] == AML_METHOD_OP) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
VOID
ScanSleepAml (
  IN OUT UINT8             *Table,
  IN UINTN                  TableLen,
  IN BOOLEAN                Rename,
  OUT    ACPI_SLEEP_SCAN   *Out
  )
{
  UINTN  i;

  for (i = ACPI_HDR_SIZE; (i + 4) <= TableLen; i++) {
    if (Table[i] != '_' || Table[i + 1] != 'S' || Table[i + 3] != '_' ||
        (Table[i + 2] != '3' && Table[i + 2] != '5')) {
      continue;
    }

    //
    // Classify: is this a \_Sx DEFINITION (NameOp / MethodOp), or a
    // random occurrence of the 4 bytes inside a data Buffer?  Only
    // definitions are touched.
    //
    {
      BOOLEAN  IsDef;

      IsDef = SleepAmlNameSegIsDefinition (Table, i);

      if (IsDef) {
        BOOLEAN  TypValid;
        UINT8    Typ;

        TypValid = ParseSxPackageTyp (Table, TableLen, i + 4, &Typ);
        if (Table[i + 2] == '3') {
          Out->S3Found++;
          if (TypValid) {
            Out->S3Typ      = Typ;
            Out->S3TypValid = TRUE;
          } else if (SleepAmlDefinitionIsMethod (Table, i)) {
            //
            // A Method(_S3) is renamed (the definition path above handles
            // MethodOp too), but its body is evaluated at runtime, so no
            // static parser can learn the SLP_TYP it computes.  Count it so
            // the caller can say so explicitly instead of leaving S3TypValid
            // FALSE with no explanation - and so an ARMED platform knows why
            // every SLP_EN write now classifies as REFUSE.
            //
            Out->S3Method++;
          }
          //
          // The rename: "_S3_" -> "ZZS3".  'ZZS3' is a valid user
          // NameSeg with no ACPI-defined meaning; nothing evaluates
          // it, and nothing in firmware references \_S3 by name.
          // Gated on the caller's Rename flag: the entry scan only
          // PARSES (the S3 policy - keep \_S3 when the dispatch hook
          // is armed, remove it when not - is decided at ReadyToBoot).
          //
          if (Rename) {
            Table[i]     = 'Z';
            Table[i + 1] = 'Z';
            Table[i + 2] = 'S';
            Table[i + 3] = '3';
            Out->RenamedS3++;
          }
        } else {
          if (TypValid) {
            Out->S5Typ      = Typ;
            Out->S5TypValid = TRUE;
          }
        }
      }
    }
  }
}

//
// Recompute an ACPI table checksum: the sum of ALL bytes of the table
// (checksum byte zeroed) must be 0 mod 256.
//
STATIC
VOID
AcpiFixChecksum (
  IN OUT UINT8  *Table
  )
{
  UINT32  Len;
  UINTN   Sum;
  UINT32  i;

  Len = Rd32 (Table + ACPI_HDR_LEN_OFF);
  if (Len < ACPI_HDR_SIZE || Len > 0x00100000) {
    return;
  }

  Table[ACPI_HDR_CHECKSUM_OFF] = 0;
  Sum = 0;
  for (i = 0; i < Len; i++) {
    Sum += Table[i];
  }
  Table[ACPI_HDR_CHECKSUM_OFF] = (UINT8)(0x100 - (Sum & 0xFF));
}

// ---------------------------------------------------------------------------
// Table walk.
// ---------------------------------------------------------------------------

/**
  Is this pointer the base of a real RSDP?  Only the signature is checked here;
  the caller's own validation (revision, size, checksums) follows.

  The signature test is what tells the two config-table entries apart on OVMF:
  its ACPI 2.0 entry carries a VendorTable pointer of RSDP+0x14 (the length
  field), not RSDP - measured - so a reader that trusts the 2.0 entry walks
  into the middle of the RSDP and every subsequent check fails.
**/
BOOLEAN
RsdpSignatureOk (
  IN UINT8  *Rsdp
  )
{
  if (Rsdp == NULL) {
    return FALSE;
  }
  return (BOOLEAN)(Rsdp[0] == 'R' && Rsdp[1] == 'S' && Rsdp[2] == 'D' &&
                   Rsdp[3] == ' ' && Rsdp[4] == 'P' && Rsdp[5] == 'T' &&
                   Rsdp[6] == 'R' && Rsdp[7] == ' ');
}

STATIC
UINT8 *
FindRsdp (
  VOID
  )
{
  UINTN  i;
  UINT8  *Acpi10 = NULL;
  UINT8  *Acpi20 = NULL;

  if (gST == NULL || gST->ConfigurationTable == NULL) {
    return NULL;
  }

  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (Acpi10 == NULL &&
        GuidMatches (&gST->ConfigurationTable[i].VendorGuid,
                     &gEfiAcpi10TableGuid)) {
      Acpi10 = (UINT8 *)gST->ConfigurationTable[i].VendorTable;
    } else if (Acpi20 == NULL &&
               GuidMatches (&gST->ConfigurationTable[i].VendorGuid,
                            &gEfiAcpi20TableGuid)) {
      Acpi20 = (UINT8 *)gST->ConfigurationTable[i].VendorTable;
    }
  }

  //
  // Prefer the ACPI 1.0 entry, exactly as MadtFindRsdp() does.  OVMF publishes
  // the ACPI 2.0 entry with its VendorTable offset to RSDP+0x14, so reading
  // the RSDT/XSDT from that entry mis-parses the table; the ACPI 1.0 entry
  // points at the real RSDP base.
  //
  // MV4: this used to prefer the 2.0 entry, which on OVMF meant the signature
  // check below failed at entry *and* at ReadyToBoot - the scan reported
  // "deferred" twice, set mSleepScanDone with nothing learned, and an armed
  // wake chain then let the guest's own S3 write reach the chipset without
  // S3WakeChainPublish(), the one scenario this module exists to prevent.
  //
  if (RsdpSignatureOk (Acpi10)) {
    return Acpi10;
  }
  //
  // Fall back to the 2.0 entry only if it really is an RSDP: firmware that
  // publishes a valid 2.0 entry but no 1.0 entry (or a dead 1.0 entry) must
  // still work.
  //
  if (RsdpSignatureOk (Acpi20)) {
    return Acpi20;
  }

  if (Acpi10 != NULL || Acpi20 != NULL) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ACPI: config table has no valid RSDP (ACPI1.0=%p ACPI2.0=%p) "
            "- sleep scan will defer\n", Acpi10, Acpi20));
  }
  return NULL;
}

//
// Set or clear the I/O-bitmap trap bit for one port.  Semantics (SDM
// 25.6.4, identical to the MSR bitmaps): a bit SET to 1 makes accesses
// to that port cause a VM exit; a bit CLEARED to 0 passes through.
// Ports 0x0000-0x7FFF live in bitmap A, 0x8000-0xFFFF in bitmap B;
// bit N of a bitmap is byte N>>3, bit N&7, with the in-bitmap index
// Port&0x7FFF.  (OVMF/QEMU places PM1a_CNT at 0xB004 - inside bitmap
// B - so both ranges must be handled.)  Exported: VmxInitCpuContext
// arms the bitmaps at bring-up, the ReadyToBoot re-arm re-points them.
//
VOID
Sse42HvIoBitmapSetTrap (
  IN UINT8    *BitmapA,
  IN UINT8    *BitmapB,
  IN UINT16    Port,
  IN BOOLEAN   Trap        // TRUE = set bit (trap), FALSE = clear bit (pass)
  )
{
  UINT8  *Bm;
  UINTN   Byte;
  UINTN   Bit;

  if (Port >= 0x8000) {
    Bm = BitmapB;
  } else {
    Bm = BitmapA;
  }
  Byte = (Port & 0x7FFF) >> 3;
  Bit  = Port & 7;
  if (Trap) {
    Bm[Byte] |= (UINT8)(1u << Bit);
  } else {
    Bm[Byte] &= (UINT8)~(1u << Bit);
  }
}

//
// Write the learned sleep-state fields into one per-CPU context.
// Called only from PublishSleepState (below), i.e. only after a scan that
// actually learned something.  When the entry-time scan defers, the
// contexts stay as VmxInitializeForCpuInner zeroed them, so Pm1aCntPort is
// still 0 ("unknown/deferred" - see Sse42HvAcpiResolveSleepPort) even
// though VmxInitCpuContext armed the I/O bitmaps with the PCD fallback.
//
VOID
Sse42HvAcpiPublishToContext (
  VMX_CPU_CONTEXT  *Ctx
  )
{
  Ctx->Pm1aCntPort   = Sse42HvAcpiGetSleepPort ();
  Ctx->Pm1bCntPort   = mPm1bPort;
  Ctx->SleepTrusted  = mSleepScanTrusted;
  Ctx->S3SlpTyp      = mS3SlpTyp;
  Ctx->S3SlpTypValid = mS3SlpTypValid;
  Ctx->S3Found       = (BOOLEAN)(mS3FoundTotal != 0);
  Ctx->S5SlpTyp      = mS5SlpTyp;
  Ctx->S5SlpTypValid = mS5SlpTypValid;
}

//
// Publish the learned sleep state into every CPU slot of gVmxContext,
// in BOTH image instances.  Pre-launch only the original exists (the
// copy is identity); post-launch the copy is what the VM-exit path
// reads, and only these five fields are pushed to it - never the SIPI
// state machine the copy owns.
//
STATIC
VOID
PublishSleepState (
  IN UINT16  Port
  )
{
  UINTN             i;
  VMX_CPU_CONTEXT   *CopyCtx;

  for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
    Sse42HvAcpiPublishToContext (&gVmxContext[i]);
  }

  CopyCtx = (VMX_CPU_CONTEXT *)VmxHostCopyOf ((VOID *)gVmxContext);
  if (CopyCtx != (VMX_CPU_CONTEXT *)gVmxContext) {
    //
    // Port is Sse42HvAcpiGetSleepPort(), i.e. the port the bitmaps are
    // armed with (the PCD fallback included), so the copy sees the same
    // value as the original array above.  It can be 0 only when the PCD
    // default is 0 too - still "unknown / nothing armed", never a fake
    // "unarmed" sentinel (see Sse42HvAcpiResolveSleepPort).
    //
    for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
      CopyCtx[i].Pm1aCntPort   = Port;
      CopyCtx[i].Pm1bCntPort   = mPm1bPort;
      CopyCtx[i].SleepTrusted  = mSleepScanTrusted;
      CopyCtx[i].S3SlpTyp      = mS3SlpTyp;
      CopyCtx[i].S3SlpTypValid = mS3SlpTypValid;
      CopyCtx[i].S3Found       = (BOOLEAN)(mS3FoundTotal != 0);
      CopyCtx[i].S5SlpTyp      = mS5SlpTyp;
      CopyCtx[i].S5SlpTypValid = mS5SlpTypValid;
    }
  }
}

/**
  Scan the firmware's DSDT/SSDTs, remove the \_S3 advertisement, learn
  the SLP_TYP values and the PM1a_CNT port.  Idempotent; if the ACPI
  tables are not installed yet (RSDP absent or zero DSDT/SSDTs found)
  it leaves the retry flag clear so Sse42HvAcpiLateUpdate can run it
  again at ReadyToBoot.
**/
VOID
Sse42HvAcpiScanAndPatch (
  VOID
  )
{
  UINT8             *Rsdp;
  UINT8             *Sdt;
  UINTN              EntrySize;
  UINTN              EntryCount;
  UINTN              EntryIdx;
  UINT32             SdtLen;
  UINT8             **Tables = mTables;   // module-static: reused by the
                                         // ReadyToBoot policy pass
  UINTN              NumTables;
  UINTN              i;
  UINT16             LearnedPort;
  ACPI_SLEEP_SCAN    Scan;
  UINTN              TotalRenamed;

  if (mSleepScanDone) {
    return;
  }

  NumTables   = 0;
  LearnedPort = 0;
  TotalRenamed = 0;
  DEBUG ((DEBUG_INFO, "[Sse42Hv] ACPI scan phase: entry\n"));
  Rsdp = FindRsdp ();
  if (Rsdp == NULL ||
      Rsdp[0] != 'R' || Rsdp[1] != 'S' || Rsdp[2] != 'D' || Rsdp[3] != ' ' ||
      Rsdp[4] != 'P' || Rsdp[5] != 'T' || Rsdp[6] != 'R' || Rsdp[7] != ' ') {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ACPI sleep scan: RSDP not in the UEFI config table "
            "yet (deferred)\n"));
    return;
  }

  if (Rsdp[RSDP_REVISION_OFF] >= 2 && Rd64 (Rsdp + RSDP_XSDT_ADDR_OFF) != 0) {
    Sdt       = (UINT8 *)(UINTN)Rd64 (Rsdp + RSDP_XSDT_ADDR_OFF);
    EntrySize = 8;
  } else if (Rd32 (Rsdp + RSDP_RSDT_ADDR_OFF) != 0) {
    Sdt       = (UINT8 *)(UINTN)Rd32 (Rsdp + RSDP_RSDT_ADDR_OFF);
    EntrySize = 4;
  } else {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ACPI sleep scan: RSDP has no SDT pointer\n"));
    //
    // v53 (audit F-02): do NOT mark the scan complete here.  This is the
    // entry-time phase on firmware whose ACPI tables are installed later; the
    // ReadyToBoot retry must still run.  If it also fails, LateUpdate marks the
    // scan done and the sleep state stays UNTRUSTED (fail closed).
    //
    return;
  }

  if (!TableSane (Sdt) ||
      !SigIs (Sdt, EntrySize == 8 ? "XSDT" : "RSDT")) {
    DEBUG ((DEBUG_WARN, "[Sse42Hv] ACPI sleep scan: XSDT/RSDT invalid\n"));
    return;
  }

  DEBUG ((DEBUG_INFO, "[Sse42Hv] ACPI scan phase: SDT ok, len=0x%x\n", (UINT64)Rd32 (Sdt + ACPI_HDR_LEN_OFF)));
  SdtLen     = Rd32 (Sdt + ACPI_HDR_LEN_OFF);
  EntryCount = (SdtLen - ACPI_HDR_SIZE) / EntrySize;
  if (EntryCount > 128) {
    EntryCount = 128;
  }

  for (EntryIdx = 0; EntryIdx < EntryCount; EntryIdx++) {
    UINT8   *Tbl;
    UINT32   Len;

    if (EntrySize == 8) {
      Tbl = (UINT8 *)(UINTN)Rd64 (Sdt + ACPI_HDR_SIZE + EntryIdx * 8);
    } else {
      Tbl = (UINT8 *)(UINTN)Rd32 (Sdt + ACPI_HDR_SIZE + EntryIdx * 4);
    }
    DEBUG ((DEBUG_INFO, "[Sse42Hv] ACPI scan phase: entry %lu\n", (UINT64)EntryIdx));
    if (!TableSane (Tbl)) {
      continue;
    }
    Len = Rd32 (Tbl + ACPI_HDR_LEN_OFF);

    if (SigIs (Tbl, "FACP")) {
      //
      // FADT: PM1a/PM1b_CNT ports (flat fields are stable across revisions;
      // the ACPI 4.0+ GAS forms are the fallback when the flat address is 0)
      // and the DSDT pointer.
      //
      mFadtSeen = TRUE;
      if (LearnedPort == 0 && Len >= FADT_PM1A_CNT_MIN_LEN) {
        UINT32  FlatPort;

        FlatPort = Rd32 (Tbl + FADT_PM1A_CNT_OFF);
        if (FlatPort != 0 && FlatPort <= 0xFFFF) {
          LearnedPort = (UINT16)FlatPort;
        }
      }
      //
      // v53 (audit F-03): same for PM1b.  A write to PM1b_CNT with SLP_EN is
      // an architectural suspend too, so it must be trapped and classified
      // exactly like PM1a.
      //
      if (mPm1bPort == 0 && Len >= FADT_PM1B_CNT_MIN_LEN) {
        UINT32  FlatPortB;

        FlatPortB = Rd32 (Tbl + FADT_PM1B_CNT_OFF);
        if (FlatPortB != 0 && FlatPortB <= 0xFFFF) {
          mPm1bPort = (UINT16)FlatPortB;
        }
      }
      //
      // Extended (GAS) addresses: ACPI 4.0+ firmware may report the control
      // register only here (flat field 0).  Accept only system-I/O space with
      // a 16-bit-representable address; PM1_CNT is a 2-byte I/O register.
      //
      if (LearnedPort == 0 && Len >= FADT_X_PM1A_CNT_OFF + 12) {
        UINT8   Space = Tbl[FADT_X_PM1A_CNT_OFF];
        UINT64  Addr  = Rd64 (Tbl + FADT_X_PM1A_CNT_OFF + 4);

        if (Space == FADT_GAS_IO_SPACE && Addr != 0 && Addr <= 0xFFFF) {
          LearnedPort = (UINT16)Addr;
        }
      }
      if (mPm1bPort == 0 && Len >= FADT_X_PM1B_CNT_OFF + 12) {
        UINT8   Space = Tbl[FADT_X_PM1B_CNT_OFF];
        UINT64  Addr  = Rd64 (Tbl + FADT_X_PM1B_CNT_OFF + 4);

        if (Space == FADT_GAS_IO_SPACE && Addr != 0 && Addr <= 0xFFFF) {
          mPm1bPort = (UINT16)Addr;
        }
      }
      if (NumTables < ACPI_MAX_TABLES && Len >= FADT_DSDT_MIN_LEN) {
        UINT8  *Dsdt;
        UINT64  DsdtPhys = Rd32 (Tbl + FADT_DSDT_OFF);

        //
        // ACPI 2.0+: when the 32-bit DSDT field cannot represent the address
        // it is 0 and X_DSDT carries the real one.
        //
        if (DsdtPhys == 0 && Len >= FADT_X_DSDT_MIN_LEN) {
          DsdtPhys = Rd64 (Tbl + FADT_X_DSDT_OFF);
        }
        Dsdt = (UINT8 *)(UINTN)DsdtPhys;
        if (Dsdt != NULL && TableSane (Dsdt) && SigIs (Dsdt, "DSDT")) {
          mDsdtSeen = TRUE;
          Tables[NumTables++] = Dsdt;
        } else {
          DEBUG ((DEBUG_ERROR,
                  "[Sse42Hv] ACPI: FADT names DSDT 0x%lx but it is missing or "
                  "not a sane DSDT - the \\_S3 picture cannot be trusted\n",
                  (UINT64)DsdtPhys));
        }
      }
    } else if (SigIs (Tbl, "SSDT")) {
      if (NumTables < ACPI_MAX_TABLES) {
        Tables[NumTables++] = Tbl;
      }
    }
  }

  for (i = 0; i < NumTables; i++) {
    //
    // v42 (audit H): re-validate immediately before the rename write.  The
    // table was checksum-valid when collected, but the write below is the one
    // operation that could corrupt firmware memory, so the proof must be
    // re-established at the point of use (the length is re-read here, not
    // trusted from the earlier pass).
    //
    {
      UINT32  Relen = Rd32 (Tables[i] + ACPI_HDR_LEN_OFF);

      if (Relen < ACPI_HDR_SIZE || Relen > 0x00100000 ||
          !TableChecksumOk (Tables[i], Relen)) {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] ACPI: refusing to patch %a at 0x%lx - length/checksum "
                "no longer valid\n",
                SigIs (Tables[i], "DSDT") ? "DSDT" : "SSDT",
                (UINT64)(UINTN)Tables[i]));
        continue;
      }
    }
    ZeroMem (&Scan, sizeof (Scan));
    ScanSleepAml (Tables[i], Rd32 (Tables[i] + ACPI_HDR_LEN_OFF), FALSE, &Scan);

    if (Scan.S3Method != 0) {
      //
      // We can rename the definition (removing S3 from an unarmed platform)
      // but we cannot learn the SLP_TYP: the Method body computes it at
      // runtime.  Say so - otherwise S3TypValid=FALSE with \_S3 found=1 is
      // indistinguishable from a parser failure, and on an armed platform
      // every SLP_EN write will (correctly) classify as REFUSE.
      //
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] ACPI: %lu Method(_S3) definition(s) in the %a - the "
              "SLP_TYP is computed at runtime and cannot be learned statically; "
              "the definition is renamed when S3 is unarmed, and an armed "
              "platform refuses every SLP_EN write whose type matches neither "
              "learned value\n",
              (UINT64)Scan.S3Method,
              SigIs (Tables[i], "DSDT") ? "DSDT" : "SSDT"));
    }

    mS3FoundTotal  += Scan.S3Found;
    TotalRenamed   += Scan.RenamedS3;
    if (Scan.S3TypValid) {
      mS3SlpTyp      = Scan.S3Typ;
      mS3SlpTypValid = TRUE;
    }
    if (Scan.S5TypValid) {
      mS5SlpTyp      = Scan.S5Typ;
      mS5SlpTypValid = TRUE;
    }

    if (Scan.RenamedS3 != 0) {
      AcpiFixChecksum (Tables[i]);
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] ACPI: renamed %lu _S3 definition(s) in the %a at "
              "0x%lx\n",
              (UINT64)Scan.RenamedS3,
              SigIs (Tables[i], "DSDT") ? "DSDT" : "SSDT",
              (UINT64)(UINTN)Tables[i]));
    }
  }

  mTablesScanned  = NumTables;
  mTableCount     = NumTables;
  mS3RenamedTotal = TotalRenamed;
  if (LearnedPort != 0) {
    gSse42HvSleepPort = LearnedPort;
  }

  //
  // v53 (audit F-02): the state is trustworthy only when the walk actually saw
  // the pieces the S3 policy is built on: a FADT, a sane DSDT, and a PM1a_CNT
  // port.  Anything less means the classifier must refuse every SLP_EN write
  // and the launch gate must refuse to pretend S3 is disabled.
  //
  mSleepScanTrusted = (BOOLEAN)(mFadtSeen && mDsdtSeen && (LearnedPort != 0));
  if (!mSleepScanTrusted) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI sleep scan: state is NOT TRUSTWORTHY (FADT=%u "
            "DSDT=%u PM1a=%u) - every sleep-enable write is refused until a "
            "later scan proves otherwise\n",
            (UINT32)(mFadtSeen ? 1 : 0), (UINT32)(mDsdtSeen ? 1 : 0),
            (UINT32)(LearnedPort != 0 ? 1 : 0)));
  }

  //
  // Done: the walker ran to completion against a sane XSDT/RSDT.  (The earlier
  // RSDP-missing / bad-SDT paths return WITHOUT setting this, so the
  // ReadyToBoot retry still runs.)
  //
  mSleepScanDone = TRUE;

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI sleep-state scan: %lu DSDT/SSDT table(s), "
          "_S3 found=%lu (policy applied at ReadyToBoot), PM1a_CNT "
          "port=0x%x PM1b_CNT port=0x%x trusted=%u, S3 SLP_TYP=%u%a S5 "
          "SLP_TYP=%u%a\n",
          (UINT64)NumTables,
          (UINT64)mS3FoundTotal,
          (UINT32)Sse42HvAcpiGetSleepPort (),
          (UINT32)mPm1bPort,
          (UINT32)(mSleepScanTrusted ? 1 : 0),
          (UINT32)mS3SlpTyp, mS3SlpTypValid ? "" : "?",
          (UINT32)mS5SlpTyp, mS5SlpTypValid ? "" : "?"));

  PublishSleepState (Sse42HvAcpiGetSleepPort ());
}

/**
  Apply the S3 ACPI policy at ReadyToBoot, once the armed state is
  final.  Armed (S3Resume.c registered the boot-script dispatch hook):
  \_S3 is KEPT - suspend to RAM is safe, the hypervisor re-arms during
  the resume.  Unarmed: \_S3 is removed (rename + checksum fix) so no
  OS is ever offered the one sleep state whose resume path skips the
  hypervisor, and HandleIoInstruction refuses S3-typed writes.
**/
VOID
Sse42HvAcpiApplyS3Policy (
  IN BOOLEAN  KeepS3
  )
{
  ACPI_SLEEP_SCAN  Scan;
  UINTN            TotalRenamed;
  UINTN            TotalFoundThisPass;
  UINTN            i;

  if (mTableCount == 0) {
    //
    // v53 (audit F-02): FAIL CLOSED, but this is also the NORMAL entry-time
    // state on firmware whose ACPI tables are installed later.  Keep the state
    // untrusted (the classifier refuses every SLP_EN write) and WARN here; the
    // ReadyToBoot pass re-runs this and is the one that must be loud if the
    // tables are still absent then (DxeMain turns that into a launch refusal /
    // fail-closed halt).
    //
    mSleepScanTrusted = FALSE;
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] ACPI S3 policy: no ACPI tables recorded yet - cannot "
            "remove \\_S3 or prove it absent; the sleep state stays UNTRUSTED "
            "until a later scan sees the tables\n"));
    return;
  }

  if (KeepS3) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ACPI S3 policy: ARMED - \\_S3 KEPT (suspend to RAM "
            "works; the hypervisor re-arms during the S3 resume before "
            "control returns to the OS)\n"));
    return;
  }

  //
  // Unarmed: rename every \_S3 definition in the recorded tables.
  //
  TotalRenamed       = 0;
  TotalFoundThisPass = 0;
  for (i = 0; i < mTableCount; i++) {
    //
    // v56 (audit M-3): this is the ONLY pass that writes to ACPI memory.  The
    // v42-H comment promised the table was re-validated "immediately before the
    // rename write", but the re-validation at :955-975 belongs to the
    // parse-only entry scan (Rename = FALSE); this pass passed the recorded
    // length straight to the scanner and then wrote `Z` bytes through it.  A
    // table corrupted between the entry scan and ReadyToBoot (bit flip,
    // SMM-induced) would have produced writes over a wild length.  Re-establish
    // the proof here, at the point of use: if the table no longer checks out,
    // skip it, mark the whole sleep state untrusted (so every SLP_EN write is
    // refused) and say so.
    //
    {
      UINT32  Relen = Rd32 (mTables[i] + ACPI_HDR_LEN_OFF);

      if (Relen < ACPI_HDR_SIZE || Relen > 0x00100000 ||
          !TableChecksumOk (mTables[i], Relen)) {
        mSleepScanTrusted = FALSE;
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] ACPI S3 policy: refusing to patch the recorded "
                "table at 0x%lx - its length/checksum is no longer valid; the "
                "sleep state is UNTRUSTED and every SLP_EN write is refused\n",
                (UINT64)(UINTN)mTables[i]));
        continue;
      }
    }
    ZeroMem (&Scan, sizeof (Scan));
    ScanSleepAml (mTables[i], Rd32 (mTables[i] + ACPI_HDR_LEN_OFF), TRUE, &Scan);
    TotalFoundThisPass += Scan.S3Found;
    TotalRenamed       += Scan.RenamedS3;
    if (Scan.RenamedS3 != 0) {
      AcpiFixChecksum (mTables[i]);
    }
  }

  mS3RenamedTotal = TotalRenamed;
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI S3 policy: UNARMED - \\_S3 REMOVED (%lu "
          "definition(s) renamed): S3 resume would wake the OS without "
          "the hypervisor, so it is not offered; S3-typed writes are "
          "refused\n", (UINT64)TotalRenamed));

  //
  // v49 (audit 3.7): compare like with like.  mS3FoundTotal accumulates the
  // whole boot (the entry-time parse-only scan plus any deferred retry), while
  // TotalRenamed counts this policy pass only; the old comparison therefore
  // fired spuriously as soon as the entry scan had renamed anything (the
  // self-test leak) or the policy was applied after an earlier rename, and
  // never proved what it claimed.  Within a renaming pass every definition
  // the scanner sees is renamed, so this is a real invariant: a future path
  // that finds an _S3 definition and deliberately does not rename it fails
  // the boot diagnostic instead of silently advertising S3.
  //
  if (TotalFoundThisPass > TotalRenamed) {
    mSleepScanTrusted = FALSE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI: %lu _S3 definition(s) found but only %lu "
            "renamed in this policy pass - S3 may still be advertised; the "
            "sleep state is UNTRUSTED and every SLP_EN write is refused "
            "(disable S3 in BIOS setup)\n",
            (UINT64)TotalFoundThisPass, (UINT64)TotalRenamed));
  }
}

/**
  Resolve a per-CPU Pm1aCntPort capture into the port the I/O bitmaps
  really trap.  A field value of 0 means "not known yet", NOT "not
  armed": VmxInitCpuContext arms the bitmaps through
  Sse42HvAcpiGetSleepPort(), which falls back to the PCD port while the
  FADT has not been parsed, and a context that was zeroed by
  VmxInitializeForCpuInner is never published when the entry-time ACPI
  scan defers to ReadyToBoot.  A 0 field therefore resolves to exactly
  the PCD fallback the arming used; only a 0 PCD means nothing was
  armed, and the 0 stays 0 then.

  @param[in]  ContextPort  The CPU's Pm1aCntPort field (0 = unknown).
  @return The I/O port PM1a_CNT is trapped on, or 0 if none was armed.
**/
UINT16
Sse42HvAcpiResolveSleepPort (
  IN UINT16  ContextPort
  )
{
  if (ContextPort != 0) {
    return ContextPort;
  }

  return FixedPcdGet16 (PcdSse42HvPm1aCntPort);
}

/**
  Classify one OUT to the trapped PM1a_CNT port.

  v42 (audit I): the SLP_EN refusal net used to cover only "S3-armed platform
  whose \_S3 SLP_TYP never parsed".  A platform that DID parse \_S3 but received
  a write whose SLP_TYP matches neither the learned S3 nor the learned S5 value
  fell through to the generic pass-through with SLP_EN still set - a genuine
  suspend forwarded to the chipset with the hypervisor armed, i.e. the exact
  bare-metal-resume crash this module exists to prevent.  On an S3-armed
  platform every SLP_EN write must be either the learned S3 (handled) or the
  learned S5 (power off, forward) - anything else is dropped.

  S5 stays the only forwarded power-loss case.  On an unarmed platform the
  legacy pass-through is preserved ONLY when no \_S3 exists at all: if the scan
  saw a \_S3 definition (even a Method(_S3) whose SLP_TYP it could not learn,
  or one it could not rename), an SLP_EN write whose type matches neither
  learned value could suspend a machine the hypervisor is not armed for, so it
  is refused too.  v46 (audit C): this closes the "found \_S3, S3TypValid =
  FALSE, every write falls through" gap.

  @param[in] Value16        The value written to PM1a_CNT.
  @param[in] S3Armed        TRUE if the S3 wake chain / boot script is armed.
  @param[in] S3Found        TRUE if ANY \_S3 definition was seen by the scan.
  @param[in] S3SlpTypValid  TRUE if \_S3's SLP_TYP was parsed.
  @param[in] S3SlpTyp       The learned \_S3 SLP_TYP.
  @param[in] S5SlpTypValid  TRUE if \_S5 was parsed.
  @param[in] S5SlpTyp       The learned \_S5 SLP_TYP.
  @param[in] Trusted        v53 (audit F-02): TRUE only when the scan is proven
                            complete (FADT + DSDT + PM1a port).  While FALSE no
                            SLP_EN write may be forwarded: "no \_S3 was found"
                            is then indistinguishable from "the scan never saw
                            the table that defines it".

  @return SSE42HV_SLEEP_NONE (forward), _SLEEP_S3, _SLEEP_S5 or _SLEEP_REFUSE.
**/
UINT32
Sse42HvAcpiClassifySleepWrite (
  IN UINT16   Value16,
  IN BOOLEAN  S3Armed,
  IN BOOLEAN  S3Found,
  IN BOOLEAN  S3SlpTypValid,
  IN UINT8    S3SlpTyp,
  IN BOOLEAN  S5SlpTypValid,
  IN UINT8    S5SlpTyp,
  IN BOOLEAN  Trusted
  )
{
  UINT16   SlpTypField;
  BOOLEAN  SlpEn;

  SlpTypField = (UINT16)((Value16 >> 10) & 0x7);
  SlpEn       = (BOOLEAN)((Value16 & BIT13) != 0);

  if (!SlpEn) {
    //
    // An ordinary PM1 write (or a sleep-type write without SLP_EN): never a
    // sleep request, always forwarded.
    //
    return SSE42HV_SLEEP_NONE;
  }
  if (S3SlpTypValid && (SlpTypField == S3SlpTyp)) {
    return SSE42HV_SLEEP_S3;
  }
  if (S5SlpTypValid && (SlpTypField == S5SlpTyp)) {
    return SSE42HV_SLEEP_S5;
  }
  if (!Trusted || S3Armed || S3Found) {
    //
    // Armed: any unknown SLP_EN would suspend with VMX armed and resume on
    // bare metal.  Unarmed but \_S3 was seen: the platform still advertises
    // (or could still be asked for) the one sleep state whose resume skips the
    // hypervisor - a Method(_S3) whose value we could not learn, or a
    // definition the rename could not reach.  v53: and UNTRUSTED means the
    // scan never proved what the firmware offers, so an unknown SLP_EN could
    // be exactly the S3 this module exists to refuse.
    //
    return SSE42HV_SLEEP_REFUSE;
  }
  return SSE42HV_SLEEP_NONE;
}

/**
  v42 (audit I) KAT for Sse42HvAcpiClassifySleepWrite.

  The dangerous case is the one the old inline logic missed: S3 armed, \_S3
  parsed, and a write whose SLP_TYP matches neither learned value.  It must be
  REFUSE (drop), not NONE (forward with SLP_EN set).  S5 stays the only
  forwarded power-loss case.

  @retval TRUE  every decision matches the policy table.
**/
BOOLEAN
Sse42HvAcpiSleepClassifySelfTest (
  VOID
  )
{
  UINT16  S3Write  = (UINT16)((5u << 10) | BIT13);   // learned S3 type + SLP_EN
  UINT16  S5Write  = (UINT16)((7u << 10) | BIT13);   // learned S5 type + SLP_EN
  UINT16  BadWrite = (UINT16)((3u << 10) | BIT13);   // neither learned type
  UINT16  NoEn     = (UINT16)((5u << 10));           // SLP_EN clear

  if (Sse42HvAcpiClassifySleepWrite (S3Write, TRUE, TRUE, TRUE, 5, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_S3) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_S3_ARMED\n"));
    return FALSE;
  }
  if (Sse42HvAcpiClassifySleepWrite (S5Write, TRUE, TRUE, TRUE, 5, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_S5) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_S5_ARMED\n"));
    return FALSE;
  }
  //
  // The audit-I defect: this used to fall through to the chipset.
  //
  if (Sse42HvAcpiClassifySleepWrite (BadWrite, TRUE, TRUE, TRUE, 5, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_REFUSE) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL SLP_TYP_UNKNOWN_ARMED (would suspend with VMX armed)\n"));
    return FALSE;
  }
  //
  // The original M-7 case: armed, \_S3 never parsed.
  //
  if (Sse42HvAcpiClassifySleepWrite (S3Write, TRUE, TRUE, FALSE, 0, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_REFUSE) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_UNPARSED_ARMED\n"));
    return FALSE;
  }
  //
  // S5 is still recognised when \_S3 was never parsed...
  //
  if (Sse42HvAcpiClassifySleepWrite (S5Write, TRUE, TRUE, FALSE, 0, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_S5) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_S5_WITHOUT_S3\n"));
    return FALSE;
  }
  //
  // ...but an unparseable \_S5 cannot be forwarded on an armed platform.
  //
  if (Sse42HvAcpiClassifySleepWrite (BadWrite, TRUE, TRUE, TRUE, 5, FALSE, 0, TRUE) !=
      SSE42HV_SLEEP_REFUSE) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_UNKNOWN_WITHOUT_S5\n"));
    return FALSE;
  }
  //
  // No SLP_EN is never a sleep request.
  //
  if (Sse42HvAcpiClassifySleepWrite (NoEn, TRUE, TRUE, TRUE, 5, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_NONE) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_NO_SLP_EN\n"));
    return FALSE;
  }
  //
  // v46 (audit C): an UNARMED platform that saw \_S3 (S3Found) but could not
  // learn its SLP_TYP - the Method(_S3) case, or a definition the rename could
  // not reach - must REFUSE an unknown SLP_EN write.  The old classifier
  // returned NONE here and the write reached the chipset: a real suspend on a
  // platform whose hypervisor is not armed for it.
  //
  if (Sse42HvAcpiClassifySleepWrite (BadWrite, FALSE, TRUE, FALSE, 0, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_REFUSE) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL SLP_TYP_UNARMED_FOUND (\\_S3 seen but unknown SLP_TYP "
            "forwarded to the chipset)\n"));
    return FALSE;
  }
  //
  // Pass-through remains only when NO \_S3 exists at all: a platform that never
  // offered the sleep state has nothing this guard protects.
  //
  if (Sse42HvAcpiClassifySleepWrite (BadWrite, FALSE, FALSE, FALSE, 0, TRUE, 7, TRUE) !=
      SSE42HV_SLEEP_NONE) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL SLP_TYP_UNARMED_NO_S3\n"));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[KAT] PASS SLP_TYP classification (S3/S5/refuse/forward/found-unarmed)\n"));
  return TRUE;
}

/**
  ReadyToBoot retry.  If the entry-time scan deferred (no ACPI tables
  yet), run it now - the tables are certainly installed before BDS
  launches the OS loader - and re-arm the I/O bitmaps if the port
  learned now differs from the one they were armed with at launch.
**/
VOID
Sse42HvAcpiLateUpdate (
  VOID
  )
{
  UINT16  ArmedPortA;
  UINT16  ArmedPortB;
  UINT16  NewPortA;
  UINT16  NewPortB;
  UINTN   i;

  if (mSleepScanDone) {
    return;
  }

  //
  // Capture BEFORE the rescan.  Resolve the PM1a field because 0 in the context
  // means "not known yet", not "not armed": when the entry-time scan deferred,
  // the scan never published the (still zeroed) field even though
  // VmxInitCpuContext had armed the I/O bitmaps with the PCD fallback port.
  // Using the raw 0 here made the "port changed" test below false, so the bitmap
  // kept trapping the PCD default and the firmware's real PM1a_CNT port stayed
  // UNTRAPPED - an S3 write then reached the chipset without S3PerformArmedSleep,
  // bypassing the whole S3 policy (no AP park, no VMXOFF, no refusal path).
  //
  ArmedPortA = Sse42HvAcpiResolveSleepPort (gVmxContext[0].Pm1aCntPort);
  ArmedPortB = gVmxContext[0].Pm1bCntPort;      // 0 = not learned, not armed

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI sleep scan deferred to ReadyToBoot - retrying\n"));
  Sse42HvAcpiScanAndPatch ();

  if (!mSleepScanDone) {
    mSleepScanDone    = TRUE;
    mSleepScanTrusted = FALSE;
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI sleep scan: no DSDT/SSDT even at ReadyToBoot - "
            "cannot remove or prove absent _S3 (firmware without ACPI tables?); "
            "the sleep state is UNTRUSTED (fail closed)\n"));
    return;
  }

  NewPortA = Sse42HvAcpiGetSleepPort ();
  NewPortB = Sse42HvAcpiGetSleepPortB ();
  //
  // ArmedPortA was resolved above, so it is 0 only when the PCD default is
  // 0 too - i.e. the launch arming trapped nothing at all.  The newly
  // learned port must still be trapped in that case, hence the "changed"
  // test does not require ArmedPortA != 0 (it only skips the un-trap half).
  //
  // v53 (audit F-03): PM1b is re-armed the same way.  Its "not armed" value is
  // 0 (there is no PCD fallback for PM1b), so there is no 0xFFFF-style un-trap
  // to skip there.
  //
  if ((NewPortA != 0 && NewPortA != ArmedPortA) ||
      (NewPortB != 0 && NewPortB != ArmedPortB)) {
    //
    // The bitmaps were armed at launch with the then-known ports (the PCD
    // default if the FADT was not installed).  Re-arm: restore pass-through on
    // the old ports, trap on the new ones.  The bitmap memory lives in the
    // reserved host block - the same physical pages every VMCS points at - so
    // this takes effect on the next VM-entry I/O check without touching the
    // VMCS.
    //
    for (i = 0; i < SSE42HV_MAX_VCPU; i++) {
      UINT8  *BitmapA;
      UINT8  *BitmapB;

      BitmapA = gVmxContext[i].IoBitmapA;
      BitmapB = gVmxContext[i].IoBitmapB;
      if (BitmapA == NULL || BitmapB == NULL) {
        continue;
      }
      //
      // 0 means "nothing was armed" (a 0 PCD) and 0xFFFF is the "not
      // armed" sentinel: neither has a PM1a_CNT+1 counterpart, and
      // clearing bit (port + 1) for them would touch an unrelated port
      // (0x0000) through the 16-bit wrap.
      //
      if (ArmedPortA != 0) {
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, ArmedPortA, FALSE);
        if (ArmedPortA != 0xFFFF) {
          Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, (UINT16)(ArmedPortA + 1), FALSE);
        }
      }
      if (ArmedPortB != 0 && ArmedPortB != 0xFFFF) {
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, ArmedPortB, FALSE);
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, (UINT16)(ArmedPortB + 1), FALSE);
      }
      Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, NewPortA, TRUE);
      if (NewPortA != 0xFFFF) {
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, (UINT16)(NewPortA + 1), TRUE);
      }
      if (NewPortB != 0 && NewPortB != 0xFFFF) {
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, NewPortB, TRUE);
        Sse42HvIoBitmapSetTrap (BitmapA, BitmapB, (UINT16)(NewPortB + 1), TRUE);
      }
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ACPI late scan re-armed PM1a_CNT trap 0x%x -> 0x%x, "
            "PM1b_CNT 0x%x -> 0x%x\n",
            (UINT32)ArmedPortA, (UINT32)NewPortA,
            (UINT32)ArmedPortB, (UINT32)NewPortB));
  }
}

/**
  Effective PM1a_CNT port: the FADT value when the scan learned one,
  the PCD default otherwise.  Used by VmxInitCpuContext when arming
  the I/O bitmaps.
**/
UINT16
Sse42HvAcpiGetSleepPort (
  VOID
  )
{
  if (gSse42HvSleepPort != 0) {
    return gSse42HvSleepPort;
  }
  return FixedPcdGet16 (PcdSse42HvPm1aCntPort);
}

/**
  Effective PM1b_CNT port, or 0 when the FADT does not describe one.  PM1b is
  optional in the FADT, so unlike PM1a there is no PCD fallback: a 0 here means
  "no PM1b control register", which is the architectural meaning of a 0 flat
  field (ACPI 6.x 4.8.3.2.1).
**/
UINT16
Sse42HvAcpiGetSleepPortB (
  VOID
  )
{
  return mPm1bPort;
}

/**
  v53 (audit F-02): TRUE only when the sleep picture is proven: a FADT and its
  DSDT were read, a PM1a_CNT port was learned, and the S3 policy pass had no
  definition it could not rename.  While FALSE, the classifier refuses every
  SLP_EN write and the launch gate treats the machine as unsafe.
**/
BOOLEAN
Sse42HvAcpiSleepStateTrusted (
  VOID
  )
{
  return mSleepScanTrusted;
}

/**
  v53 (audit F-03): normalize ANY access that overlaps a PM1_CNT register into
  the 16-bit register value, so one classifier sees every architectural form:

    * 8-bit write to PM1_CNT     -> low byte
    * 8-bit write to PM1_CNT + 1 -> high byte (carries SLP_TYP and SLP_EN)
    * 16-bit / 32-bit write at the base -> low 16 bits
    * an access starting before the base and overlapping it (the I/O bitmap
      traps only base/base+1, but a 4-byte access at base-1 still exits if the
      guest uses one)

  @param[in]  Port    I/O port of the access.
  @param[in]  Size    Operand size in bytes (1, 2 or 4).
  @param[in]  Value   Value the guest wrote, little-endian at Port.
  @param[in]  Pm1a    PM1a_CNT port (0 = none).
  @param[in]  Pm1b    PM1b_CNT port (0 = none).
  @param[out] Value16 Reconstructed value of the 2-byte PM1_CNT register.

  @retval TRUE   the access overlaps a PM1_CNT register.
  @retval FALSE  it does not (forward it untouched).
**/
BOOLEAN
Sse42HvAcpiNormalizeSleepWrite (
  IN  UINT16  Port,
  IN  UINT8   Size,
  IN  UINT64  Value,
  IN  UINT16  Pm1a,
  IN  UINT16  Pm1b,
  OUT UINT16  *Value16
  )
{
  UINT16  Bases[2];
  UINTN   BaseIdx;
  UINTN   ByteIdx;
  BOOLEAN Matched = FALSE;

  if (Value16 == NULL) {
    return FALSE;
  }
  *Value16 = 0;

  Bases[0] = Pm1a;
  Bases[1] = Pm1b;
  for (BaseIdx = 0; BaseIdx < 2; BaseIdx++) {
    UINT16  Base = Bases[BaseIdx];

    if (Base == 0) {
      continue;
    }
    for (ByteIdx = 0; ByteIdx < Size; ByteIdx++) {
      UINT16  AccessPort = (UINT16)(Port + ByteIdx);
      UINT8   Byte       = (UINT8)(Value >> (8 * ByteIdx));

      if (AccessPort == Base) {
        *Value16 = (UINT16)((*Value16 & 0xFF00u) | Byte);
        Matched = TRUE;
      } else if (AccessPort == (UINT16)(Base + 1)) {
        *Value16 = (UINT16)((*Value16 & 0x00FFu) | ((UINT16)Byte << 8));
        Matched = TRUE;
      }
    }
  }
  return Matched;
}

// ---------------------------------------------------------------------------
// Unit test: a synthetic DSDT exercised through the exact scanner the
// live tables go through.  Verified: both _S3 forms renamed (NameOp +
// MethodOp), _S5 untouched and parsed, SLP_TYP values extracted from
// both integer encodings (ByteConst and ZeroOp), checksum repair, and
// idempotence.
// ---------------------------------------------------------------------------

#define TEST_DSDT_LEN  92

STATIC CONST UINT8  mTestDsdt[TEST_DSDT_LEN] = {
  //
  // Header (36 bytes).
  //
  'D','S','D','T',  TEST_DSDT_LEN,0,0,0,  2, 0,
  'Z','A','I','Z','A','I',
  'S','S','E','4','2','H','V','0',
  1,0,0,0,  'Z','A','I','Z',  1,0,0,0,
  //
  // Name(_S3, Package(2){1, 1})  - plain NameString, SLP_TYP 1 via ByteConsts.
  //
  0x08, '_','S','3','_',  0x12, 0x05, 0x02, 0x0A, 0x01, 0x0A, 0x01,
  //
  // Name(_S5, Package(2){Zero, Zero})  - SLP_TYP 0 via ZeroOps.
  //
  0x08, '_','S','5','_',  0x12, 0x03, 0x02, 0x00, 0x00,
  //
  // Method(_S3, 0, ...) { }  - plain NameString, 1-byte PkgLength.
  //
  0x14, 0x05, '_','S','3','_', 0x00,
  //
  // Name(\_S3, Package(2){1, 1})  - ROOT-PREFIXED NameString
  // (08 5C 5F 53 33 5F).  This is the encoding a real DSDT uses; it must be
  // found, parsed and renamed exactly like the plain form.
  //
  0x08, 0x5C, '_','S','3','_',  0x12, 0x05, 0x02, 0x0A, 0x01, 0x0A, 0x01,
  //
  // Method(\_S3, 0, ...) { }  - ROOT-PREFIXED NameString, 1-byte PkgLength.
  //
  0x14, 0x05, 0x5C, '_','S','3','_', 0x00,
  //
  // Padding to TEST_DSDT_LEN.
  //
  0,0,0,0,0,0
};

BOOLEAN
Sse42HvAcpiSelfTest (
  VOID
  )
{
  UINT8             Buf[TEST_DSDT_LEN];
  ACPI_SLEEP_SCAN   Scan;
  UINTN             Sum;
  UINTN             i;

  CopyMem (Buf, mTestDsdt, sizeof (Buf));

  //
  // v49 (audit 3.6): the scan's behaviour is selected per call, so the test
  // needs no module-level gate and cannot leak state on an early return.  Pass
  // 1 renames (the product's unarmed policy); pass 2 parses the already
  // renamed buffer and proves idempotence with the same call shape the entry
  // scan uses.
  //

  //
  // Pass 1: all FOUR _S3 definitions found and renamed - the two plain
  // Name()/Method() forms and the two root-prefixed forms every real DSDT
  // uses.  SLP_TYP parsed from both integer encodings.
  //
  ZeroMem (&Scan, sizeof (Scan));
  ScanSleepAml (Buf, sizeof (Buf), TRUE, &Scan);

  if (Scan.S3Found != 4 || Scan.RenamedS3 != 4 ||
      !Scan.S3TypValid || Scan.S3Typ != 1 ||
      !Scan.S5TypValid || Scan.S5Typ != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI _S3-removal self-test FAIL: found=%lu "
            "renamed=%lu s3=%u%a s5=%u%a\n",
            (UINT64)Scan.S3Found, (UINT64)Scan.RenamedS3,
            (UINT32)Scan.S3Typ, Scan.S3TypValid ? "" : "?",
            (UINT32)Scan.S5Typ, Scan.S5TypValid ? "" : "?"));
    return FALSE;
  }

  //
  // No _S3 NameSeg may survive anywhere in the table; the _S5 NameSeg must be
  // untouched (exactly one).  A byte-offset check was used when the test had
  // two hard-coded definitions; this form also covers the root-prefixed ones.
  //
  {
    UINTN  S3Left = 0;
    UINTN  S5Left = 0;

    for (i = ACPI_HDR_SIZE; (i + 4) <= sizeof (Buf); i++) {
      if (CompareMem (Buf + i, "_S3_", 4) == 0) {
        S3Left++;
      }
      if (CompareMem (Buf + i, "_S5_", 4) == 0) {
        S5Left++;
      }
    }
    if (S3Left != 0 || S5Left != 1) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] ACPI _S3-removal self-test FAIL: rename bytes "
              "(s3 name segs left=%lu, s5 name segs=%lu)\n",
              (UINT64)S3Left, (UINT64)S5Left));
      return FALSE;
    }
  }

  //
  // Checksum repair: the whole table must now sum to 0 mod 256.
  //
  AcpiFixChecksum (Buf);
  Sum = 0;
  for (i = 0; i < sizeof (Buf); i++) {
    Sum += Buf[i];
  }
  if ((Sum & 0xFF) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI _S3-removal self-test FAIL: checksum 0x%x\n",
            (UINT32)(Sum & 0xFF)));
    return FALSE;
  }

  //
  // Pass 2 (idempotence): nothing left to rename; _S5 still parses.  This is a
  // parse-only pass on the same buffer, exactly like the entry-time scan after
  // a policy rename.
  //
  ZeroMem (&Scan, sizeof (Scan));
  ScanSleepAml (Buf, sizeof (Buf), FALSE, &Scan);
  if (Scan.S3Found != 0 || Scan.RenamedS3 != 0 ||
      !Scan.S5TypValid || Scan.S5Typ != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI _S3-removal self-test FAIL: not idempotent\n"));
    return FALSE;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI _S3-removal self-test OK (renamed=4 [plain+root], "
          "s3typ=1, s5typ=0, checksum ok, idempotent; live scan: tables=%lu "
          "found=%lu renamed=%lu)\n",
          (UINT64)mTablesScanned, (UINT64)mS3FoundTotal,
          (UINT64)mS3RenamedTotal));
  return TRUE;
}

/**
  v49 (audit 3.7): boot KAT for the scanner's per-pass accounting.

  The policy pass compares its own S3Found with its own RenamedS3.  That is
  only meaningful if S3Found counts definitions seen in THIS call, not a
  boot-wide accumulator: the old code compared mS3FoundTotal (whole boot,
  including the parse-only entry scan) with the policy pass's renamed count,
  which both fired spuriously after any earlier rename and could never detect
  the case it named.

  Uses the same synthetic DSDT as the scanner self-test, so it exercises the
  real parser and the real rename branch: pass 1 must see and rename all four
  definitions; pass 2 must see none (the renamed NameSegs no longer match).
  A regression to a global found counter would make pass 2 report 4.

  @retval TRUE  every per-pass counter is self-consistent.
  @retval FALSE at least one pass reported the wrong counts.
**/
BOOLEAN
Sse42HvAcpiScanAccountingSelfTest (
  VOID
  )
{
  UINT8            Buf[TEST_DSDT_LEN];
  ACPI_SLEEP_SCAN  Scan1;
  ACPI_SLEEP_SCAN  Scan2;

  CopyMem (Buf, mTestDsdt, sizeof (Buf));

  ZeroMem (&Scan1, sizeof (Scan1));
  ScanSleepAml (Buf, sizeof (Buf), TRUE, &Scan1);
  if (Scan1.S3Found != 4 || Scan1.RenamedS3 != 4) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI per-pass accounting KAT FAIL: rename pass "
            "found=%lu renamed=%lu (expected 4/4)\n",
            (UINT64)Scan1.S3Found, (UINT64)Scan1.RenamedS3));
    return FALSE;
  }

  ZeroMem (&Scan2, sizeof (Scan2));
  ScanSleepAml (Buf, sizeof (Buf), TRUE, &Scan2);
  if (Scan2.S3Found != 0 || Scan2.RenamedS3 != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI per-pass accounting KAT FAIL: second rename pass "
            "found=%lu renamed=%lu (expected 0/0 - counters must be per pass; "
            "_S3 advertising may survive)\n",
            (UINT64)Scan2.S3Found, (UINT64)Scan2.RenamedS3));
    return FALSE;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI per-pass accounting KAT PASS (pass1 4/4, pass2 0/0)\n"));
  return TRUE;
}

// ===========================================================================
// TSC calibration (v60, audit N-4)
//
// The root-mode busy-wait budgets (AP teardown, S3 park, ICR handshakes) are
// expressed in TSC ticks.  The ticks-per-millisecond figure used to be the
// hard-coded 3.2 GHz constant, which is the wrong machine for the 2.93 GHz
// Wolfdale target (every nominal 10 ms phase ran 10.9 ms) and, on any part
// FASTER than 3.2 GHz, would have run the same teardown deadlines short - the
// unsafe direction.  It is now measured against a known-good reference:
//
//   1. the ACPI PM timer (FADT PM_TMR_BLK), whose 3.579545 MHz frequency the
//      ACPI specification fixes and whose port this file already parses for
//      the sleep-state policy;
//   2. CPUID.15H (core crystal clock * EBX/EAX), then CPUID.16H (base MHz);
//   3. the top of the band (5 GHz) as the default: over-waits for every part
//      inside the band (the old 3.2 GHz constant did so only below 3.2 GHz).
//
// A measured rate outside 0.5..5 GHz is treated as a broken reference, not as
// a CPU: the emulator's virtual TSC advances at its instruction rate (~MHz),
// so a rig keeps the conservative default instead of shrinking every deadline
// by three orders of magnitude.  The selected value and path are logged.
//
// The value must be readable after ExitBootServices (S3Resume.c's park and
// wake paths, which run from the relocated image in EfiReservedMemory), so it
// is a runtime variable mirrored by Sse42HvTscPublish() - never a #define and
// never boot-services memory.
// ===========================================================================

UINT64  mTscTicksPerMs  = SSE42HV_TSC_TICKS_PER_MS_DEFAULT;
UINT32  mTscCalibSource = SSE42HV_TSC_SRC_CONSTANT;

//
// TRUE once the selected path has been logged.  Without it the conservative
// default is silent: the first calibration computes exactly the values the
// globals were initialised with, so "nothing changed" would skip the log and
// the boot would never say that no reference was usable.
//
STATIC BOOLEAN  mTscCalibLogged = FALSE;

STATIC
CONST CHAR8 *
TscCalibSourceName (
  IN UINT32  Source
  )
{
  switch (Source) {
    case SSE42HV_TSC_SRC_PM_TIMER: return "ACPI PM timer";
    case SSE42HV_TSC_SRC_CPUID15:  return "CPUID.15H crystal";
    case SSE42HV_TSC_SRC_CPUID16:  return "CPUID.16H base MHz";
    default:                       return "conservative 5 GHz default";
  }
}

STATIC
BOOLEAN
TscHzPlausible (
  IN UINT64  Hz
  )
{
  return (BOOLEAN)(Hz >= (SSE42HV_TSC_TICKS_PER_MS_MIN * 1000ULL) &&
                   Hz <= (SSE42HV_TSC_TICKS_PER_MS_MAX * 1000ULL));
}

/**
  Pure conversion + sanity check shared by the PM-timer path and the KAT.

  TscHz = TscTicks * ReferenceHz / ReferenceTicks, computed without overflow.
  Rejected (FALSE, *TscHz untouched):
    * a zero reference frequency / zero window / zero TSC delta;
    * a window shorter than 1 ms (port-read and interrupt jitter dominates);
    * a reference wider than 32 bits (cannot occur: PM_TMR is <= 32 bits and
      the CPUID.15H/16H fields are 32-bit; guarding it keeps the multiply
      below from wrapping);
    * a reference faster than 100 MHz (no supported crystal is; bounds the
      remainder product);
    * an implied TSC rate outside the plausible CPU band, which is how a
      stuck/aliased/wrong reference is REJECTED instead of trusted.
**/
BOOLEAN
Sse42HvTscCalibFromReference (
  IN  UINT64  ReferenceHz,
  IN  UINT64  ReferenceTicks,
  IN  UINT64  TscTicks,
  OUT UINT64  *TscHz
  )
{
  UINT64  MaxRatio;
  UINT64  Hz;

  if ((TscHz == NULL) || (ReferenceHz == 0) || (ReferenceTicks == 0) ||
      (TscTicks == 0)) {
    return FALSE;
  }
  if (ReferenceHz > 100000000ULL) {
    return FALSE;
  }
  if (ReferenceTicks > 0xFFFFFFFFULL) {
    return FALSE;
  }
  if (ReferenceTicks < (ReferenceHz / 1000)) {
    return FALSE;
  }
  //
  // Reject an impossible ratio BEFORE multiplying, so a corrupted reference
  // cannot overflow its way into the band.
  //
  MaxRatio = (SSE42HV_TSC_TICKS_PER_MS_MAX * 1000ULL) / ReferenceHz;
  if (MaxRatio == 0) {
    MaxRatio = 1;
  }
  if ((TscTicks / ReferenceTicks) > MaxRatio) {
    return FALSE;
  }

  Hz = ((TscTicks / ReferenceTicks) * ReferenceHz) +
       (((TscTicks % ReferenceTicks) * ReferenceHz) / ReferenceTicks);
  if (!TscHzPlausible (Hz)) {
    return FALSE;
  }
  *TscHz = Hz;
  return TRUE;
}

UINT64
Sse42HvTscMsToTicks (
  IN UINT64  Milliseconds
  )
{
  return Milliseconds * mTscTicksPerMs;
}

VOID
Sse42HvTscPublish (
  VOID
  )
{
  VmxHostSyncScalar (&mTscTicksPerMs, sizeof (mTscTicksPerMs));
  VmxHostSyncScalar (&mTscCalibSource, sizeof (mTscCalibSource));
}

/**
  TRUE when mTscTicksPerMs came from a real reference (ACPI PM timer, CPUID.15H
  or CPUID.16H), not from the conservative band-top default.  Callers that
  need a real wall-clock wait (the SVM AP park) use the TSC only when this is
  TRUE: the emulator's virtual TSC is rejected by the band and keeps its fixed
  pause budget.
**/
BOOLEAN
Sse42HvTscIsCalibrated (
  VOID
  )
{
  return (BOOLEAN)(mTscCalibSource != SSE42HV_TSC_SRC_CONSTANT);
}

//
// Find the FADT's PM timer block.  Same RSDT/XSDT walk as the sleep scan, kept
// separate because the calibration also runs before that scan has ever been
// called (and must not depend on its state).  Returns the 16-bit I/O port and
// the counter width in bytes (1..4, default 4), or 0 when the FADT does not
// describe a usable system-I/O PM timer.
//
STATIC
UINT16
AcpiFindPmTimerPort (
  OUT UINT8  *Width
  )
{
  UINT8   *Rsdp;
  UINT8   *Sdt;
  UINTN    EntrySize;
  UINTN    EntryCount;
  UINTN    EntryIdx;
  UINT32   Len;

  if (Width == NULL) {
    return 0;
  }
  *Width = 4;

  Rsdp = FindRsdp ();
  if ((Rsdp == NULL) || !SigIs (Rsdp, "RSD PTR ")) {
    return 0;
  }
  if ((Rsdp[RSDP_REVISION_OFF] >= 2) && (Rd64 (Rsdp + RSDP_XSDT_ADDR_OFF) != 0)) {
    Sdt       = (UINT8 *)(UINTN)Rd64 (Rsdp + RSDP_XSDT_ADDR_OFF);
    EntrySize = 8;
  } else if (Rd32 (Rsdp + RSDP_RSDT_ADDR_OFF) != 0) {
    Sdt       = (UINT8 *)(UINTN)Rd32 (Rsdp + RSDP_RSDT_ADDR_OFF);
    EntrySize = 4;
  } else {
    return 0;
  }
  if (!TableSane (Sdt) || !SigIs (Sdt, EntrySize == 8 ? "XSDT" : "RSDT")) {
    return 0;
  }

  Len        = Rd32 (Sdt + ACPI_HDR_LEN_OFF);
  EntryCount = (UINTN)((Len - ACPI_HDR_SIZE) / EntrySize);
  if (EntryCount > 128) {
    EntryCount = 128;
  }
  for (EntryIdx = 0; EntryIdx < EntryCount; EntryIdx++) {
    UINT8  *Tbl;
    UINT32  TblLen;

    Tbl = (UINT8 *)(UINTN)(EntrySize == 8
                             ? Rd64 (Sdt + ACPI_HDR_SIZE + EntryIdx * 8)
                             : Rd32 (Sdt + ACPI_HDR_SIZE + EntryIdx * 4));
    if (!TableSane (Tbl) || !SigIs (Tbl, "FACP")) {
      continue;
    }
    TblLen = Rd32 (Tbl + ACPI_HDR_LEN_OFF);
    if (TblLen >= FADT_PM_TMR_LEN_MIN_LEN) {
      UINT8  W = Tbl[FADT_PM_TMR_LEN_OFF];
      if ((W >= 1) && (W <= 4)) {
        *Width = W;
      }
    }
    if (TblLen >= FADT_PM_TMR_MIN_LEN) {
      UINT32  Flat = Rd32 (Tbl + FADT_PM_TMR_BLK_OFF);
      if ((Flat != 0) && (Flat <= 0xFFFF)) {
        return (UINT16)Flat;
      }
    }
    if (TblLen >= FADT_X_PM_TMR_MIN_LEN) {
      UINT8   Space = Tbl[FADT_X_PM_TMR_BLK_OFF];
      UINT64  Addr  = Rd64 (Tbl + FADT_X_PM_TMR_BLK_OFF + 4);
      if ((Space == FADT_GAS_IO_SPACE) && (Addr != 0) && (Addr <= 0xFFFF)) {
        return (UINT16)Addr;
      }
    }
    return 0;
  }
  return 0;
}

//
// Measure the TSC over a PM-timer window.  The window is 5 ms of PM ticks:
// short enough that a broken counter cannot stall the boot, long enough that
// one or two port-read jitter counts are only ~0.01% of the measurement.
//
STATIC
BOOLEAN
TscMeasureWithPmTimer (
  IN  UINT16  Port,
  IN  UINT8   Width,
  OUT UINT64  *TscHz
  )
{
  UINT64  Mask;
  UINT64  WindowTicks;
  UINT64  PmStart;
  UINT64  PmNow;
  UINT64  PmDelta;
  UINT64  StartTsc;
  UINT64  EndTsc;
  UINTN   Spin;
  UINTN   MaxSpin;

  if ((Width == 0) || (Width > 4)) {
    Width = 4;
  }
  Mask        = (Width >= 4) ? 0xFFFFFFFFULL : ((1ULL << (Width * 8)) - 1);
  WindowTicks = SSE42HV_ACPI_PM_TIMER_HZ / 200;      // 5 ms
  MaxSpin     = 2000000;

  PmStart  = (UINT64)IoRead32 (Port) & Mask;
  StartTsc = AsmReadTsc ();
  for (Spin = 0; Spin < MaxSpin; Spin++) {
    PmNow = (UINT64)IoRead32 (Port) & Mask;
    if (((PmNow - PmStart) & Mask) >= WindowTicks) {
      break;
    }
    //
    // A counter that has not moved at all after 100k reads is stuck; do not
    // burn the whole cap on a port that is not the PM timer.
    //
    if ((Spin == 100000) && (PmNow == PmStart)) {
      break;
    }
    CpuPause ();
  }
  EndTsc  = AsmReadTsc ();
  PmNow   = (UINT64)IoRead32 (Port) & Mask;
  PmDelta = (PmNow - PmStart) & Mask;

  if ((Spin >= MaxSpin) || (PmDelta < WindowTicks)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] TSC: ACPI PM timer at port 0x%x did not advance %lu "
            "ticks in the measurement window - reference rejected\n",
            (UINT32)Port, (UINT64)WindowTicks));
    return FALSE;
  }
  if (PmDelta > (Mask >> 1)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] TSC: ACPI PM timer wrapped during the measurement "
            "(delta=0x%lx) - reference rejected\n", PmDelta));
    return FALSE;
  }
  if (!Sse42HvTscCalibFromReference (SSE42HV_ACPI_PM_TIMER_HZ, PmDelta,
                                     EndTsc - StartTsc, TscHz)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] TSC: ACPI PM timer measurement (dPm=%lu dTsc=%lu) "
            "implies an implausible TSC rate - reference rejected\n",
            PmDelta, EndTsc - StartTsc));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] TSC: ACPI PM timer port 0x%x width %u: dPm=%lu dTsc=%lu "
          "-> %lu Hz\n", (UINT32)Port, (UINT32)Width, PmDelta,
          EndTsc - StartTsc, *TscHz));
  return TRUE;
}

VOID
Sse42HvTscCalibrate (
  VOID
  )
{
  UINT64  Hz;
  UINT64  TicksPerMs;
  UINT32  Source;
  UINT16  PmPort;
  UINT8   PmWidth;
  UINT32  Eax;
  UINT32  Ebx;
  UINT32  Ecx;
  UINT32  Edx;

  Hz         = 0;
  TicksPerMs = SSE42HV_TSC_TICKS_PER_MS_DEFAULT;
  Source     = SSE42HV_TSC_SRC_CONSTANT;

  //
  // 1. ACPI PM timer.
  //
  PmPort = AcpiFindPmTimerPort (&PmWidth);
  if (PmPort != 0) {
    if (TscMeasureWithPmTimer (PmPort, PmWidth, &Hz)) {
      Source = SSE42HV_TSC_SRC_PM_TIMER;
    }
  }

  //
  // 2. CPUID.15H: TSC Hz = crystal Hz * EBX / EAX.  EBX/EAX is the
  //    TSC/crystal ratio; both zero mean "not enumerated".
  //
  if (Source == SSE42HV_TSC_SRC_CONSTANT) {
    AsmCpuid (0x15, &Eax, &Ebx, &Ecx, &Edx);
    if ((Eax != 0) && (Ebx != 0) && (Ecx != 0) && (Ebx <= 1000)) {
      Hz = ((UINT64)Ecx * Ebx) / Eax;
      if (TscHzPlausible (Hz)) {
        Source = SSE42HV_TSC_SRC_CPUID15;
      } else {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] TSC: CPUID.15H (crystal %u Hz, ratio %u/%u) -> %lu "
                "Hz is outside the plausible band - rejected\n",
                Ecx, Ebx, Eax, Hz));
        Hz = 0;
      }
    }
  }

  //
  // 3. CPUID.16H: base frequency in MHz (the conservative choice: an OS sees
  //    BASE MHz, and this part's TSC advances at the base frequency).
  //
  if (Source == SSE42HV_TSC_SRC_CONSTANT) {
    AsmCpuid (0x16, &Eax, &Ebx, &Ecx, &Edx);
    if ((Eax != 0) && (Eax <= 100000)) {
      Hz = (UINT64)Eax * 1000000ULL;
      if (TscHzPlausible (Hz)) {
        Source = SSE42HV_TSC_SRC_CPUID16;
      } else {
        DEBUG ((DEBUG_ERROR,
                "[Sse42Hv] TSC: CPUID.16H base frequency %u MHz is outside "
                "the plausible band - rejected\n", Eax));
        Hz = 0;
      }
    }
  }

  if (Source == SSE42HV_TSC_SRC_CONSTANT) {
    TicksPerMs = SSE42HV_TSC_TICKS_PER_MS_DEFAULT;
  } else {
    TicksPerMs = (Hz + 500) / 1000;      // round to the nearest tick
  }

  if ((TicksPerMs == mTscTicksPerMs) && (Source == mTscCalibSource) &&
      mTscCalibLogged) {
    return;
  }

  mTscTicksPerMs  = TicksPerMs;
  mTscCalibSource = Source;
  mTscCalibLogged = TRUE;

  if (Source == SSE42HV_TSC_SRC_CONSTANT) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] TSC: no usable reference (no ACPI PM timer, no "
            "CPUID.15H/16H) - keeping the conservative 5 GHz default "
            "(top of the band, %lu ticks/ms): every teardown wait over-runs "
            "for any part inside the band, which is the safe direction\n",
            TicksPerMs));
  } else {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] TSC calibrated: %lu Hz = %lu ticks/ms via %a\n",
            Hz, TicksPerMs, TscCalibSourceName (Source)));
  }
}
