/** @file
  Force the OS onto the virtualized x2APIC by rewriting the MADT.

  Windows chooses its APIC programming model from the MADT: a "Processor Local
  APIC" structure (type 0) makes it drive the MMIO LAPIC at 0xFEE00000, a
  "Processor Local x2APIC" structure (type 9) makes it use the MSR interface.
  On this platform the hardware LAPIC is xAPIC-only, so the guest must never be
  pointed at it: the hypervisor virtualizes the x2APIC MSR range (Apic.c) and
  this module removes every reason for the OS to touch the physical LAPIC.

  Transformations:
    * type 0  Processor Local APIC      -> type 9  Processor Local x2APIC
    * type 4  Local APIC NMI            -> type 10 Local x2APIC NMI
    * type 5  Local APIC Address Override -> dropped (it describes the MMIO APIC)
    * everything else (IOAPIC, interrupt source overrides, ...) is preserved.

  The rewritten table is larger than the original, so it is rebuilt into ACPI
  NVS memory and the XSDT/RSDT entry is repointed at it; both checksums are
  recomputed.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/

#include "Internal.h"
#include "Apic.h"
#include "MadtX2Apic.h"

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

//
// V38A (audit P2-5): the rewrite MUTATES the firmware's ACPI tables in place -
// an in-place XSDT/RSDT entry repoint, recomputed checksums, a new
// EfiACPIReclaimMemory allocation and an in-place FADT flags change.  A defect
// on a board this was never validated on yields an unbootable machine with no
// firmware fallback, so it is no longer the default: it arms ONLY in the
// x2APIC-only platform profile (PcdSse42HvForceX2ApicPlatform), which is the
// one profile that actually needs it to remove the IO-APIC / advertise type-9
// entries.  The default xAPIC profile leaves the firmware tables untouched.
//
// MADT_REWRITE_TEST is a compile-time debug override: 1 forces the rewrite on
// even without the profile.  Keep it 0 in the tree; a test build can pass
// -DMADT_REWRITE_TEST=1.  (The old value was 1, i.e. the dangerous path was
// compiled in and taken on every boot.)
//
#ifndef MADT_REWRITE_TEST
#define MADT_REWRITE_TEST  0   // 0 = x2APIC profile only (shipped), 1 = force on
#endif
#define MADT_SIG            0x43495041u   /* "APIC" little-endian */
#define FADT_SIG            0x50434146u   /* "FACP" little-endian */
#define FADT_FLAGS_OFF      0x70u         /* FADT flags: flat field, all revisions */
#define FADT_FLAGS_MIN_LEN  0x74u
#define FADT_APIC_PHYSICAL  0x00080000u   /* ACPI_FADT_APIC_PHYSICAL = FADT flags bit 19 */
#define RSDP_SIG_0          0x52          /* 'R' */
#define ACPI_HDR_SIZE       36u
#define ACPI_HDR_CHECKSUM   9u            /* checksum byte in every SDT header */
#define MADT_HDR_EXTRA      8u            /* local APIC address + flags */
#define MADT_ENTRY_START    (ACPI_HDR_SIZE + MADT_HDR_EXTRA)
//
// v56 (audit F-8): one cap for every RSDT/XSDT walker (the locate pass and the
// evidence dump used 128 and 32 respectively).
//
#define ACPI_MAX_SDT_ENTRIES 128u

#define MADT_TYPE_LAPIC     0u
#define MADT_TYPE_IOAPIC    1u
#define MADT_TYPE_NMI_SRC   4u
#define MADT_TYPE_LAPIC_OVR 5u
#define MADT_TYPE_LX2APIC   9u
#define MADT_TYPE_LX2APIC_NMI 10u

#define MADT_LAPIC_LEN      8u
#define MADT_LX2APIC_LEN    16u
#define MADT_LAPIC_NMI_LEN  6u
#define MADT_LX2APIC_NMI_LEN 12u

/**
  Compute the value that belongs in an ACPI table's checksum byte: the byte
  that makes the 8-bit sum over the table length zero.

  The checksum byte itself (header offset 9) is EXCLUDED from the sum.  Every
  caller runs this against a table that still carries the previous checksum
  (the rebuilt MADT copies 36 header bytes, old checksum included; the
  RSDT/XSDT keeps its own), and including it made the new checksum depend on
  the old value: new = 0x100 - (rest + old) stored at offset 9 leaves the
  table summing to -old, not 0.  Measured in the guest as
  "Incorrect checksum in table [APIC] - 0xE7, should be 0x32".
**/
STATIC
UINT8
AcpiChecksum (
  IN CONST UINT8  *Table,
  IN UINTN         Length
  )
{
  UINT8  Sum = 0;
  UINTN  i;

  for (i = 0; i < Length; i++) {
    if (i == ACPI_HDR_CHECKSUM) {
      continue;
    }
    Sum = (UINT8)(Sum + Table[i]);
  }
  return (UINT8)(0x100 - Sum);
}

/**
  Log the checksum proof for one mutated table.

  @param[in] Tag     Table name for the log line.
  @param[in] Table   Table base.
  @param[in] Length  Length the checksum covers (the table's own length).
**/
STATIC
VOID
AcpiLogChecksum (
  IN CONST CHAR8  *Tag,
  IN CONST UINT8  *Table,
  IN UINTN         Length
  )
{
  UINT8  Sum = 0;
  UINTN  i;

  for (i = 0; i < Length; i++) {
    Sum = (UINT8)(Sum + Table[i]);
  }
  if (Sum == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ACPI checksum: %a len=0x%lx stored=0x%02x sum=0x00\n",
            Tag, (UINT64)Length, (UINT32)Table[ACPI_HDR_CHECKSUM]));
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] ACPI checksum: %a len=0x%lx stored=0x%02x sum=0x%02x "
            "(NON-ZERO - the OS will warn about this table)\n",
            Tag, (UINT64)Length, (UINT32)Table[ACPI_HDR_CHECKSUM], (UINT32)Sum));
  }
}

/**
  Sanity + checksum of an ACPI table pointer taken from the RSDT/XSDT.

  v42 (audit H): the locate loop used to dereference every entry's signature
  before any bound was known, and never checked the table's checksum.  A stale
  XSDT slot pointing at a shorter object, or a table the firmware left
  half-built, was then read past its end.  Length first, then the checksum, then
  the signature.
**/
STATIC
BOOLEAN
AcpiTableSane (
  IN CONST UINT8  *Table
  )
{
  UINT32  Len;

  if (Table == NULL) {
    return FALSE;
  }
  Len = *(UINT32 *)(Table + 4);
  if ((Len < ACPI_HDR_SIZE) || (Len > 0x00100000u)) {
    return FALSE;
  }
  return (BOOLEAN)(AcpiChecksum (Table, Len) == Table[ACPI_HDR_CHECKSUM]);
}

STATIC
UINT8 *
MadtFindRsdp (
  VOID
  )
{
  UINTN  i;
  if (gST == NULL || gST->ConfigurationTable == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT: no config table (gST=%p ct=%p)\n",
            (VOID *)gST, gST != NULL ? (VOID *)gST->ConfigurationTable : NULL));
    return NULL;
  }
  //
  // Prefer the ACPI 1.0 RSDP: OVMF publishes the ACPI 2.0 entry with its
  // VendorTable offset to RSDP+0x14 (the length field), not the RSDP base, so
  // reading the RSDT/XSDT from that entry mis-parses the table.  The ACPI 1.0
  // entry points at the real RSDP base (same pointer the harness's FindRsdp
  // hands to the kernel).
  //
  // NV3e: validate the signature before trusting either entry.  This loop used
  // to return the 1.0 entry unconditionally, so a firmware whose 1.0 entry was
  // garbage (or pointed into the middle of an RSDP, like OVMF's 2.0 entry)
  // made AcpiLocateTable read a bogus RSDT/XSDT address.  AcpiSleep's FindRsdp
  // already checks the signature; this now reuses the same predicate.
  //
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi10TableGuid)) {
      if (RsdpSignatureOk ((UINT8 *)gST->ConfigurationTable[i].VendorTable)) {
        return (UINT8 *)gST->ConfigurationTable[i].VendorTable;
      }
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] MADT: ACPI 1.0 config entry is not an RSDP, "
              "trying the ACPI 2.0 entry\n"));
    }
  }
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid)) {
      if (RsdpSignatureOk ((UINT8 *)gST->ConfigurationTable[i].VendorTable)) {
        return (UINT8 *)gST->ConfigurationTable[i].VendorTable;
      }
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] MADT: ACPI 2.0 config entry is not an RSDP\n"));
    }
  }
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT: RSDP GUID not in config table (%lu entries)\n",
          (UINT64)gST->NumberOfTableEntries));
  return NULL;
}

//
// Classic RSDP scan: "RSD PTR " on a 16-byte boundary inside the BIOS area,
// with a valid ACPI 1.0 checksum over its first 20 bytes.  Returns the RSDP
// BASE (never a matched ACPI table) so the caller can parse its XSDT/RSDT
// pointer; the old fallback returned the RSDP itself as if it were the table.
//
STATIC
UINT8 *
MadtScanBiosRsdp (
  VOID
  )
{
  UINTN   Addr;
  UINT8  *P;
  UINT8   Sum;
  UINTN   k;

  for (Addr = 0xE0000; Addr < 0x100000; Addr += 16) {
    P = (UINT8 *)Addr;
    if (P[0] != (UINT8)'R' || P[1] != (UINT8)'S' || P[2] != (UINT8)'D' ||
        P[3] != (UINT8)' ' || P[4] != (UINT8)'P' || P[5] != (UINT8)'T' ||
        P[6] != (UINT8)'R' || P[7] != (UINT8)' ') {
      continue;
    }
    Sum = 0;
    for (k = 0; k < 20; k++) {
      Sum = (UINT8)(Sum + P[k]);
    }
    if (Sum == 0) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] MADT locate: RSDP found by scan at 0x%lx\n",
              (UINT64)Addr));
      return P;
    }
  }
  return NULL;
}

/**
  Locate the MADT and the XSDT/RSDT slot that points at it.

  @param[out] Sdt         SDT that contains the MADT pointer.
  @param[out] SlotOffset  Byte offset of the pointer inside Sdt.
  @param[out] EntrySize   8 for XSDT, 4 for RSDT.
**/
STATIC
UINT8 *
AcpiLocateTable (
  IN  UINT32  Signature,
  OUT UINT8   **Sdt,
  OUT UINTN    *SlotOffset,
  OUT UINTN    *EntrySize
  )
{
  UINT8  *Rsdp;
  UINT8  *Table;
  UINTN   Offset;
  UINTN   Size;
  UINTN   Count;
  UINTN   i;

  Rsdp = MadtFindRsdp ();
  if (Rsdp == NULL) {
    return NULL;
  }

  //
  // Two passes at most: the first parses the config-table RSDP.  If that RSDP
  // carries neither an XSDT nor an RSDT pointer, pass 1 scans the BIOS area for
  // another checksum-valid RSDP and pass 2 parses THAT one.  The previous code
  // returned the scanned RSDP as if it were the target table, which left
  // *Sdt/*SlotOffset uninitialized and made every caller treat the RSDP as a
  // FADT/MADT.
  //
  Table = NULL;
  for (UINTN Pass = 0; Pass < 2; Pass++) {
    if (Rsdp[15] >= 2 && *(UINT64 *)(Rsdp + 24) != 0) {
      Table      = (UINT8 *)(UINTN)*(UINT64 *)(Rsdp + 24);
      Offset     = 36;
      Size       = 8;
      *EntrySize = 8;
      break;
    }
    if (*(UINT32 *)(Rsdp + 16) != 0) {
      Table      = (UINT8 *)(UINTN)*(UINT32 *)(Rsdp + 16);
      Offset     = 36;
      Size       = 4;
      *EntrySize = 4;
      break;
    }
    if (Pass != 0) {
      return NULL;
    }
    Rsdp = MadtScanBiosRsdp ();
    if (Rsdp == NULL) {
      return NULL;
    }
  }
  if (Table == NULL) {
    return NULL;
  }
  //
  // A table shorter than its own header cannot be walked: the subtraction
  // below would underflow into a huge entry count and walk unrelated memory.
  // Same bound (and the same 1 MiB sanity cap) as S3Resume.c's FADT walk.
  //
  if ((*(UINT32 *)(Table + 4) < ACPI_HDR_SIZE) ||
      (*(UINT32 *)(Table + 4) > 0x00100000u)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT locate: SDT length 0x%lx is implausible - refusing "
            "to walk the RSDT/XSDT\n", (UINT64)*(UINT32 *)(Table + 4)));
    return NULL;
  }
  //
  // v42 (audit H): the walker itself must be a valid RSDT/XSDT: right
  // signature, and a checksum that covers the length we just bounded.  The
  // old code only bounded the length.
  //
  if (!AcpiTableSane (Table) ||
      !(((*(UINT32 *)Table == 0x54445352u) && (Size == 4)) ||   /* RSDT */
        ((*(UINT32 *)Table == 0x54445358u) && (Size == 8)))) {  /* XSDT */
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT locate: SDT at %p is not a checksum-valid "
            "RSDT/XSDT - refusing to walk it\n", Table));
    return NULL;
  }
  Count = (*(UINT32 *)(Table + 4) - ACPI_HDR_SIZE) / Size;
  if (Count > ACPI_MAX_SDT_ENTRIES) {
    Count = ACPI_MAX_SDT_ENTRIES;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] MADT locate: rsdp=%p sdt=%p entries=%lu size=%lu\n",
          Rsdp, Table, (UINT64)Count, (UINT64)Size));
  for (i = 0; i < Count; i++) {
    UINT8 *T = (Size == 8)
                 ? (UINT8 *)(UINTN)*(UINT64 *)(Table + Offset + i * 8)
                 : (UINT8 *)(UINTN)*(UINT32 *)(Table + Offset + i * 4);
    if (!AcpiTableSane (T)) {
      continue;
    }
    if (*(UINT32 *)T == Signature) {
      *Sdt        = Table;
      *SlotOffset = Offset + i * Size;
      return T;
    }
  }
  return NULL;
}

/**
  One bounded dump of the ACPI surface the OS will inherit.

  This is the evidence line for the platform/no-IOMMU contract: list every
  table the RSDP's RSDT/XSDT points at, then summarise the two tables that
  decide the APIC model (MADT) and the destination-mode claim (FADT), and
  state explicitly whether a DMA remapping table (DMAR, VT-d) or an AMD IOMMU
  table (IVRS) is published.  If no such table is present, a Windows HAL that
  still requires interrupt remapping can only be reacting to the APIC model
  (MADT type-9 + IA32_APIC_BASE[10]), not to an advertised IOMMU.
**/
STATIC
VOID
AcpiDumpSurface (
  VOID
  )
{
  UINT8    *Rsdp;
  UINT8    *Sdt;
  UINTN     Offset;
  UINTN     Size;
  UINTN     Count;
  UINTN     i;
  UINT32    Sig;
  UINT32    Len;
  UINT8    *T;
  BOOLEAN   HaveDmar = FALSE;
  BOOLEAN   HaveIvrs = FALSE;
  CHAR8     SigName[5];
  UINTN     Type0 = 0;
  UINTN     Type9 = 0;
  UINTN     TypeIoApic = 0;
  UINTN     TypeNmi = 0;

  Rsdp = MadtFindRsdp ();
  if (Rsdp == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] ACPI surface: no RSDP in the config table\n"));
    return;
  }
  if (Rsdp[15] >= 2 && *(UINT64 *)(Rsdp + 24) != 0) {
    Sdt    = (UINT8 *)(UINTN)*(UINT64 *)(Rsdp + 24);
    Offset = 36;
    Size   = 8;
  } else if (*(UINT32 *)(Rsdp + 16) != 0) {
    Sdt    = (UINT8 *)(UINTN)*(UINT32 *)(Rsdp + 16);
    Offset = 36;
    Size   = 4;
  } else {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] ACPI surface: RSDP has no SDT pointer\n"));
    return;
  }
  if (*(UINT32 *)(Sdt + 4) < ACPI_HDR_SIZE) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] ACPI surface: SDT length 0x%lx is implausible\n",
            (UINT64)*(UINT32 *)(Sdt + 4)));
    return;
  }
  Count = (*(UINT32 *)(Sdt + 4) - ACPI_HDR_SIZE) / Size;
  //
  // v56 (audit F-8): the locate walk and this dump must walk the same set of
  // root tables.  The locate cap was 128 and the dump cap 32, so tables 33..128
  // were found by the driver but invisible in its own evidence line.
  //
  if (Count > ACPI_MAX_SDT_ENTRIES) {
    Count = ACPI_MAX_SDT_ENTRIES;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI surface: rsdp=%p %a=%p entries=%lu\n",
          Rsdp, (Size == 8) ? "XSDT" : "RSDT", Sdt, (UINT64)Count));
  for (i = 0; i < Count; i++) {
    T = (Size == 8)
          ? (UINT8 *)(UINTN)*(UINT64 *)(Sdt + Offset + i * 8)
          : (UINT8 *)(UINTN)*(UINT32 *)(Sdt + Offset + i * 4);
    if (T == NULL) {
      continue;
    }
    Sig   = *(UINT32 *)T;
    Len   = *(UINT32 *)(T + 4);
    SigName[0] = (CHAR8)( Sig        & 0xFF);
    SigName[1] = (CHAR8)((Sig >>  8) & 0xFF);
    SigName[2] = (CHAR8)((Sig >> 16) & 0xFF);
    SigName[3] = (CHAR8)((Sig >> 24) & 0xFF);
    SigName[4] = 0;
    DEBUG ((DEBUG_INFO, "[Sse42Hv] ACPI surface: [%lu] %a @ %p len=0x%lx\n",
            (UINT64)i, SigName, T, (UINT64)Len));
    if (Sig == 0x52414D44u) {   // "DMAR" (VT-d)
      HaveDmar = TRUE;
    }
    if (Sig == 0x53525649u) {   // "IVRS" (AMD IOMMU)
      HaveIvrs = TRUE;
    }
    if (Sig == MADT_SIG && Len > MADT_ENTRY_START && Len <= 0x10000) {
      UINTN  Src = MADT_ENTRY_START;

      while (Src + 2 <= Len) {
        UINT8  Type = T[Src];
        UINTN  E    = T[Src + 1];

        if (E < 2 || Src + E > Len) {
          break;
        }
        if (Type == MADT_TYPE_LAPIC) {
          Type0++;
        } else if (Type == MADT_TYPE_LX2APIC) {
          Type9++;
        } else if (Type == MADT_TYPE_IOAPIC) {
          TypeIoApic++;
        } else if (Type == MADT_TYPE_NMI_SRC || Type == MADT_TYPE_LX2APIC_NMI) {
          TypeNmi++;
        }
        Src += E;
      }
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] ACPI surface: MADT type0=%lu type9=%lu ioapic=%lu nmi=%lu "
              "lapic_base=0x%x flags=0x%x\n",
              (UINT64)Type0, (UINT64)Type9, (UINT64)TypeIoApic, (UINT64)TypeNmi,
              (UINT32)*(UINT32 *)(T + ACPI_HDR_SIZE),
              (UINT32)*(UINT32 *)(T + ACPI_HDR_SIZE + 4)));
    }
    if (Sig == FADT_SIG && Len >= FADT_FLAGS_MIN_LEN) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] ACPI surface: FADT rev=%u flags=0x%x apic_physical=%u "
              "apic_cluster=%u\n",
              (UINT32)T[8], (UINT32)*(UINT32 *)(T + FADT_FLAGS_OFF),
              (UINT32)((*(UINT32 *)(T + FADT_FLAGS_OFF) & FADT_APIC_PHYSICAL) != 0),
              (UINT32)((*(UINT32 *)(T + FADT_FLAGS_OFF) & 0x00040000u) != 0)));
    }
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ACPI surface: DMA remapping tables: DMAR=%a IVRS=%a "
          "(this platform has no IOMMU)\n",
          HaveDmar ? "PRESENT" : "absent",
          HaveIvrs ? "PRESENT" : "absent"));
}

/**
  Should this type-0 Local APIC entry be advertised to the guest?

  Only processors the firmware exposed through EFI_MP_SERVICES are kept: those
  are exactly the CPUs the driver can virtualize (see VmxIsApicIdPresent).  A
  processor the firmware does not expose - Clover/SeaBIOS reports one logical
  CPU on a two-vCPU machine - must not be advertised.  A guest that sees it
  sends INIT-SIPI to a CPU that was never VMXON'd; the real AP then executes
  the guest's trampoline on bare metal and triple-faults, which Bochs reports
  as "exception(): 3rd (13) exception with no resolution" and then resets the
  machine.

  ForceBsp is the defensive fallback for a firmware table whose APIC IDs do
  not match the MP CPU map at all: keep the first type-0 entry so the guest
  still has exactly one (x2)APIC to boot on.  In practice the BSP is always in
  the map, so this never fires.
**/
STATIC
BOOLEAN
MadtLapicKept (
  IN UINT8    ApicId,
  IN UINTN    Src,
  IN UINTN    FirstLapic,
  IN BOOLEAN  ForceBsp
  )
{
  if (VmxIsApicIdPresent (ApicId)) {
    return TRUE;
  }
  return (BOOLEAN)(ForceBsp && (Src == FirstLapic));
}

/**
  Is the ACPI processor UID referenced by a type-4 Local APIC NMI entry one of
  the processors we are still advertising?  0xFF is the wildcard ("all
  processors").  Dropping a processor but keeping its NMI entry would leave a
  dangling reference in the rewritten MADT.
**/
STATIC
BOOLEAN
MadtUidAdvertised (
  IN UINT8    Uid,
  IN UINT8    *Madt,
  IN UINTN    OldLen,
  IN UINTN    FirstLapic,
  IN BOOLEAN  ForceBsp
  )
{
  UINTN  Src;

  if (Uid == 0xFF) {
    return TRUE;
  }
  Src = MADT_ENTRY_START;
  while (Src + 2 <= OldLen) {
    UINT8  Type = Madt[Src];
    UINTN  Len  = Madt[Src + 1];

    if (Len < 2 || Src + Len > OldLen) {
      break;
    }
    if (Type == MADT_TYPE_LAPIC && Len >= MADT_LAPIC_LEN &&
        MadtLapicKept (Madt[Src + 3], Src, FirstLapic, ForceBsp) &&
        (Madt[Src + 2] == Uid)) {
      return TRUE;
    }
    Src += Len;
  }
  return FALSE;
}

/**
  Tell the OS that the local APIC uses physical destination mode.

  Linux picks its x2APIC driver from the FADT flag ACPI_FADT_APIC_PHYSICAL:
  with it clear it installs the *cluster* x2APIC driver, whose IPIs carry a
  32-bit logical destination bitmap, not the physical APIC ID this
  hypervisor forwards to the real xAPIC ICR.  With it set it installs
  "physical x2apic", which is exactly what the forwarding path implements
  (ICR bits 63:32 = physical APIC ID -> xAPIC ICR high byte).

  The FADT is found through the same RSDT/XSDT as the MADT and patched in
  place (one flag bit + header checksum).  No-op when it is already set.
**/
STATIC
VOID
AcpiClaimPhysicalApic (
  VOID
  )
{
  UINT8   *Sdt;
  UINTN    SlotOffset;
  UINTN    EntrySize;
  UINT8   *Fadt;
  UINT32   Len;
  UINT32   Flags;

  Fadt = AcpiLocateTable (FADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Fadt == NULL) {
    DEBUG ((DEBUG_INFO, "[Sse42Hv] FADT not found - cannot claim physical APIC mode\n"));
    return;
  }
  Len = *(UINT32 *)(Fadt + 4);
  if (Len < FADT_FLAGS_MIN_LEN) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] FADT length 0x%lx too short for the flags field\n",
            (UINT64)Len));
    return;
  }
  //
  // v42 (audit H): never mutate a table whose own checksum does not validate.
  // The write fixes the checksum afterwards, so a bad input checksum would be
  // silently blessed and the OS would trust a table we could not read
  // correctly in the first place.
  //
  if (AcpiChecksum (Fadt, Len) != Fadt[ACPI_HDR_CHECKSUM]) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] FADT checksum invalid (0x%02x) - refusing to patch the "
            "APIC destination-mode flag\n", (UINT32)Fadt[ACPI_HDR_CHECKSUM]));
    return;
  }
  Flags = *(UINT32 *)(Fadt + FADT_FLAGS_OFF);
  if ((Flags & FADT_APIC_PHYSICAL) != 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] FADT already claims physical APIC destination mode\n"));
    return;
  }
  *(UINT32 *)(Fadt + FADT_FLAGS_OFF) = Flags | FADT_APIC_PHYSICAL;
  Fadt[ACPI_HDR_CHECKSUM] = AcpiChecksum (Fadt, Len);
  AcpiLogChecksum ("FADT", Fadt, Len);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] FADT: APIC_PHYSICAL claimed (flags 0x%x -> 0x%x, rev %u)\n",
          Flags, Flags | FADT_APIC_PHYSICAL, (UINT32)Fadt[8]));
}

/**
  Rewrite the MADT so that only x2APIC structures are advertised.

  @param[out] Converted  Number of type-0 entries converted to type 9.
  @param[out] NewMadt    Address of the replacement MADT (may be unchanged).

  @retval EFI_SUCCESS   MADT already x2APIC-only, or rewritten successfully.
  @retval EFI_NOT_FOUND No MADT.
**/
EFI_STATUS
Sse42HvMadtExposeX2Apic (
  OUT UINT32  *Converted,
  OUT UINT8  **NewMadt
  )
{
  if (Converted != NULL) {
    *Converted = 0;
  }
  if (NewMadt != NULL) {
    *NewMadt = NULL;
  }

  //
  // The OS must also learn that this APIC is in physical destination mode.
  // In the x2APIC profile the x2APIC ICR forwarding translates the physical
  // APIC ID in bits 63:32 to the xAPIC ICR high byte, so cluster-mode logical
  // IPIs (the default when the flag is clear) would not be translated.  In
  // the xAPIC profile the flag selects Linux's physical-destination IO-APIC
  // routing instead of the cluster/logical model, which is what this
  // hypervisor's real-LAPIC passthrough actually implements; leaving it clear
  // was measured to lose the ATA IRQ14 on the Clover rig ("ata1: lost
  // interrupt").  It is the platform's destination-mode claim for BOTH
  // profiles, so it must be applied even when the MADT needs no rewrite.
  //
  // v56 (audit F-10): this call used to sit below the xAPIC-profile early
  // return, so the claim never ran in the shipped default profile - exactly
  // contradicting the paragraph above.  It is now applied first, before the
  // profile gate, for both profiles.
  //
  AcpiClaimPhysicalApic ();

  // V38A (P2-5): the firmware-table rewrite is OFF in the shipped xAPIC
  // profile and ON only where it is required (the x2APIC-only platform).
  // MADT_REWRITE_TEST=1 is the explicit debug override for a bring-up build.
  //
  if (!FeaturePcdGet (PcdSse42HvForceX2ApicPlatform)) {
#if MADT_REWRITE_TEST
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT-REWRITE: ARMED profile=xapic force=MADT_REWRITE_TEST\n"));
#else
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT-REWRITE: OFF profile=xapic (firmware ACPI tables "
            "left in place; FADT APIC_PHYSICAL claim already applied)\n"));
    return EFI_UNSUPPORTED;
#endif
  } else {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT-REWRITE: ARMED profile=x2apic linux_drop_ioapic=%u\n",
            (UINT32)(FeaturePcdGet (PcdSse42HvLinuxDropIoApic) ? 1 : 0)));
  }
  UINT8  *Sdt;
  UINTN   SlotOffset;
  UINTN   EntrySize;
  UINT8  *Madt;
  UINT8  *NewTable;
  UINTN   OldLen;
  UINTN   NewLen;
  UINTN   Src;
  UINTN   Dst;
  UINT32  Type9Count = 0;
  UINT32  ConvertedCount = 0;
  UINT32  KeptCount = 0;
  UINT32  KeptOtherCount = 0;
  UINT32  DroppedCount = 0;
  UINTN   FirstLapic = (UINTN)-1;
  UINTN   LapicSeen;
  UINTN   LapicKept;
  UINTN   LapicDropped;
  UINTN   NmiDropped = 0;
  BOOLEAN ForceBsp;
  BOOLEAN KeepDisabledIoApic;
  BOOLEAN X2ApicOnly;
  BOOLEAN X2Apic;

  if (Converted != NULL) {
    *Converted = 0;
  }
  if (NewMadt != NULL) {
    *NewMadt = NULL;
  }

  //
  // Evidence: what the OS will actually see.  Bounded (<= ACPI_MAX_SDT_ENTRIES,
  // the same cap as AcpiLocateTable) and called at most twice (driver entry +
  // ReadyToBoot).
  //
  AcpiDumpSurface ();

  X2Apic = ApicX2ApicPlatformLocked ();
  if (!X2Apic) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] ACPI: xAPIC platform profile (PcdSse42HvForceX2ApicPlatform=FALSE) "
            "- the MADT keeps the firmware's APIC model\n"));
  }

  //
  // v56 (audit F-10): the FADT APIC_PHYSICAL claim is applied above, before the
  // profile gate, so it covers this profile too (see the comment there).
  //

  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT not found - cannot force x2APIC\n"));
    return EFI_NOT_FOUND;
  }
  OldLen = *(UINT32 *)(Madt + 4);
  DEBUG ((DEBUG_INFO, "[Sse42Hv] MADT found=%p len=0x%lx\n", Madt, (UINT64)OldLen));
  if (OldLen <= MADT_ENTRY_START || OldLen > 0x10000) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT length 0x%lx is implausible\n", (UINT64)OldLen));
    return EFI_DEVICE_ERROR;
  }
  //
  // v42 (audit H): the rewrite copies this table entry-by-entry and republishes
  // it with a freshly computed checksum.  If the source checksum is already
  // wrong, the entry walk may be following a stale length; refuse to rewrite
  // and leave the firmware table in place (the profile then stays xAPIC, which
  // is safe) instead of laundering a broken table into a valid-looking one.
  //
  if (AcpiChecksum (Madt, OldLen) != Madt[ACPI_HDR_CHECKSUM]) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT checksum invalid (0x%02x) - refusing to rewrite "
            "the table\n", (UINT32)Madt[ACPI_HDR_CHECKSUM]));
    return EFI_DEVICE_ERROR;
  }
  if (NewMadt != NULL) {
    *NewMadt = Madt;
  }

  //
  // First pass: count what has to change, and how many of the firmware's
  // processors this driver can actually virtualize.
  //
  LapicSeen    = 0;
  LapicKept    = 0;
  LapicDropped = 0;
  Src = MADT_ENTRY_START;
  while (Src + 2 <= OldLen) {
    UINT8  Type = Madt[Src];
    UINTN  Len  = Madt[Src + 1];
    if (Len < 2 || Src + Len > OldLen) {
      break;
    }
    if (Type == MADT_TYPE_LAPIC && Len >= MADT_LAPIC_LEN) {
      LapicSeen++;
      if (FirstLapic == (UINTN)-1) {
        FirstLapic = Src;
      }
      if (VmxIsApicIdPresent (Madt[Src + 3])) {
        LapicKept++;
      } else {
        LapicDropped++;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] MADT: drop local APIC id 0x%x (uid 0x%x) - not in the MP CPU map\n",
                (UINT32)Madt[Src + 3], (UINT32)Madt[Src + 2]));
      }
    } else if (Type == MADT_TYPE_LX2APIC) {
      Type9Count++;
    }
    Src += Len;
  }

  //
  // MV5: "no type-0 entries" means the table has already been converted (this
  // function converts them in place on the first call), not that there is
  // nothing left to do.  DxeMain calls this twice: at entry, when the platform
  // is not locked yet and the IO-APIC entry is deliberately kept, and again at
  // ReadyToBoot, after ApicLockX2ApicPlatform().  The second call is the one
  // that applies the locked-mode IO-APIC policy - and it is exactly the call
  // that used to return here, leaving the policy unapplied.
  //
  // The policy is now OS-dependent:
  //   * Default (PcdSse42HvLinuxDropIoApic = FALSE): KEEP the IO-APIC.  Windows
  //     supports x2APIC physical + IO-APIC without interrupt remapping when all
  //     APIC IDs are < 255 (true here) and FADT.APIC_PHYSICAL is set (we set
  //     it), and it needs the IO-APIC for the ACPI SCI, IRQ0/8 and legacy SATA.
  //     Dropping it makes Windows bugcheck HAL_INITIALIZATION_FAILED /
  //     ACPI_BIOS_ERROR.
  //   * Opt-in (PcdSse42HvLinuxDropIoApic = TRUE): drop it for Linux 6.10,
  //     which BUG_ONs in setup_IO_APIC() on the x2APIC+IO-APIC pair without
  //     interrupt remapping.
  //
  // So: with the platform locked, fall through and run the locked-mode IO-APIC
  // pass even though there is nothing to convert.  While it is unlocked there
  // is genuinely nothing to do, which keeps the firmware pass unchanged.
  //
  X2ApicOnly = (BOOLEAN)(LapicSeen == 0);
  if (X2ApicOnly) {
    BOOLEAN  HaveIoApic = FALSE;

    if (!ApicX2ApicPlatformLocked ()) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT: no type-0 local APIC entries (%lu type-9 already) "
              "- nothing to do\n", (UINT64)Type9Count));
      return EFI_SUCCESS;
    }
    Src = MADT_ENTRY_START;
    while (Src + 2 <= OldLen) {
      UINT8  Type = Madt[Src];
      UINTN  Len  = Madt[Src + 1];
      if (Len < 2 || Src + Len > OldLen) {
        break;
      }
      if (Type == MADT_TYPE_IOAPIC) {
        HaveIoApic = TRUE;
        break;
      }
      Src += Len;
    }
    if (!HaveIoApic) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT: x2APIC-only table (%lu type-9), no IO-APIC entry "
              "- nothing to do\n", (UINT64)Type9Count));
      return EFI_SUCCESS;
    }
    if (!FeaturePcdGet (PcdSse42HvLinuxDropIoApic)) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT: x2APIC-only table (%lu type-9) keeps the IO-APIC "
              "(Windows-compatible default; set PcdSse42HvLinuxDropIoApic for "
              "the Linux workaround)\n", (UINT64)Type9Count));
      return EFI_SUCCESS;
    }
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] MADT: x2APIC-only table (%lu type-9) but the platform is "
            "locked - applying the Linux-only IO-APIC drop policy\n",
            (UINT64)Type9Count));
  }

  //
  // Fallback: if the MP CPU map matches none of the firmware's APIC IDs the
  // table is unusable as-is, but advertising no processor at all is worse.
  // Keep exactly one entry so the guest still has a BSP (and still gets the
  // x2APIC MSR interface instead of the MMIO APIC).
  //
  ForceBsp = (BOOLEAN)(!X2ApicOnly && (LapicKept == 0));
  if (ForceBsp) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT: none of %lu local APIC entries is in the MP CPU map - "
            "advertising the first one only\n", (UINT64)LapicSeen));
    LapicKept    = 1;
    LapicDropped = (LapicSeen > 0) ? (LapicSeen - 1) : 0;
  } else if (LapicDropped != 0) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] MADT: advertising %lu of %lu local APIC entries (%lu not virtualized)\n",
            (UINT64)LapicKept, (UINT64)LapicSeen, (UINT64)LapicDropped));
  }

  //
  // A BIOS that also publishes an INTEL MP TABLE advertises the same
  // IO-APIC there, and Linux parses that table when acpi_ioapic is clear
  // (mpparse_get_smp_config: "if (acpi_lapic && acpi_ioapic) return;").
  // The MP table lives in ROM and cannot be patched, so in that case keep
  // one ACPI IO-APIC entry with address 0: mp_register_ioapic rejects it
  // (no IO-APIC registered, so setup_IO_APIC stays a no-op) but the MADT
  // still sets acpi_ioapic=1, which makes Linux skip the MP-table fallback.
  //
  KeepDisabledIoApic = (BOOLEAN)(FeaturePcdGet (PcdSse42HvLinuxDropIoApic)
                                  && ApicX2ApicPlatformLocked ()
                                  && Sse42HvMpTableHasIoApic ());

  //
  // Size the replacement table.
  //
  NewLen = MADT_ENTRY_START;
  Src = MADT_ENTRY_START;
  while (Src + 2 <= OldLen) {
    UINT8  Type = Madt[Src];
    UINTN  Len  = Madt[Src + 1];
    if (Len < 2 || Src + Len > OldLen) {
      break;
    }
    if (Type == MADT_TYPE_LAPIC && Len >= MADT_LAPIC_LEN) {
      if (MadtLapicKept (Madt[Src + 3], Src, FirstLapic, ForceBsp)) {
        NewLen += X2Apic ? MADT_LX2APIC_LEN : MADT_LAPIC_LEN;
      }
    } else if (Type == MADT_TYPE_NMI_SRC && Len >= MADT_LAPIC_NMI_LEN) {
      if (X2ApicOnly ||
          MadtUidAdvertised (Madt[Src + 2], Madt, OldLen, FirstLapic, ForceBsp)) {
        NewLen += X2Apic ? MADT_LX2APIC_NMI_LEN : Len;
      }
    } else if (Type == MADT_TYPE_IOAPIC) {
      //
      // Locked-mode IO-APIC policy (see the block above the sizing pass).
      //
      // Default: keep the real entry - Windows needs the IO-APIC, and x2APIC
      // physical + IO-APIC without interrupt remapping is a combination it
      // supports on this platform (all APIC IDs < 255, FADT.APIC_PHYSICAL
      // claimed).  Linux 6.10 cannot combine the two, so its workaround is an
      // explicit PCD:
      //
      // Linux-only mode (PcdSse42HvLinuxDropIoApic): do not advertise the
      // IO-APIC.  Linux's vector domain refuses to parent it because
      // apic_id_valid(32768) is true (apic->max_apic_id stays UINT_MAX when
      // x2apic_set_max_apicid() is not called) and setup_IO_APIC() BUG_ONs on
      // the failed domain creation.  The IOAPIC entry is kept whenever x2APIC
      // is NOT locked (the firmware run, and loaders such as Clover that never
      // reach ReadyToBoot), so only the locked OS handoff sees this mode.
      //
      if (X2Apic &&
          FeaturePcdGet (PcdSse42HvLinuxDropIoApic)) {
        if (KeepDisabledIoApic) {
          NewLen += Len;      // emit it again with address 0 (see below)
        } else {
          DroppedCount++;
          DEBUG ((DEBUG_INFO,
                  "[Sse42Hv] MADT: drop IO-APIC id 0x%x (Linux-only x2APIC policy)\n",
                  (UINT32)Madt[Src + 2]));
        }
      } else {
        NewLen += Len;
      }
    } else if (Type == MADT_TYPE_LAPIC_OVR) {
      //
      // The override describes the MMIO local-APIC address.  It is only
      // redundant once every local APIC entry is a type-9 x2APIC entry (the
      // x2APIC interface is MSR-based); in xAPIC mode the guest still needs
      // the firmware's real local-APIC address.
      //
      if (X2Apic) {
        /* dropped */
      } else {
        NewLen += Len;
      }
    } else {
      NewLen += Len;
    }
    Src += Len;
  }

  //
  // ACPI NVS, not boot-services memory: this table becomes the MADT the OS
  // consumes, and boot-services pages are free for the OS to reuse after
  // ExitBootServices.  AllocatePages() from MemoryAllocationLib always returns
  // EfiBootServicesData, so go to the boot service directly for the type.
  //
  {
    EFI_PHYSICAL_ADDRESS  NewTablePhys = 0xFFFFFFFF;
    EFI_STATUS            AllocStatus;

    AllocStatus = gBS->AllocatePages (
                         AllocateMaxAddress,
                         EfiACPIReclaimMemory,
                         EFI_SIZE_TO_PAGES (NewLen + 16),
                         &NewTablePhys
                         );
    if (EFI_ERROR (AllocStatus)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] MADT: ACPI reclaim allocation failed (%r) for %u bytes\n",
              AllocStatus, (UINT32)NewLen));
      return AllocStatus;
    }
    NewTable = (UINT8 *)(UINTN)NewTablePhys;
  }
  if (NewTable == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT: out of memory for the rewrite\n"));
    return EFI_OUT_OF_RESOURCES;
  }
  ZeroMem (NewTable, NewLen + 16);
  CopyMem (NewTable, Madt, MADT_ENTRY_START);       // header + LAPIC addr/flags

  //
  // Second pass: emit the converted entries.
  //
  Dst = MADT_ENTRY_START;
  Src = MADT_ENTRY_START;
  while (Src + 2 <= OldLen) {
    UINT8  Type = Madt[Src];
    UINTN  Len  = Madt[Src + 1];
    if (Len < 2 || Src + Len > OldLen) {
      break;
    }
    if (Type == MADT_TYPE_LAPIC && Len >= MADT_LAPIC_LEN) {
      if (!MadtLapicKept (Madt[Src + 3], Src, FirstLapic, ForceBsp)) {
        //
        // Not a processor this driver virtualized: do not advertise it.  A
        // guest that tried to start it would INIT-SIPI a CPU that never
        // entered VMX (see the header comment and MadtLapicKept).
        //
        Src += Len;
        continue;
      }
      //
      // Type 0 layout: type, len, ACPI Processor ID(1), APIC ID(1), flags(4).
      // Type 9 layout (ACPI 6.x Table 5.29): type, len, reserved(2),
      //                x2APIC ID(4) @4, flags(4) @8, ACPI Processor UID(4) @12.
      //
      if (X2Apic) {
        NewTable[Dst + 0] = MADT_TYPE_LX2APIC;
        NewTable[Dst + 1] = MADT_LX2APIC_LEN;
        NewTable[Dst + 2] = 0;
        NewTable[Dst + 3] = 0;
        //
        // The source is a type-0 Local APIC record: ACPI processor ID @2,
        // APIC ID @3, flags (dword) @4.  Zero-extend the two one-byte IDs
        // into the 32-bit x2APIC ID and UID fields.
        //
        *(UINT32 *)(NewTable + Dst + 4)  = Madt[Src + 3];              // x2APIC ID
        *(UINT32 *)(NewTable + Dst + 8)  = *(UINT32 *)(Madt + Src + 4); // Flags
        *(UINT32 *)(NewTable + Dst + 12) = Madt[Src + 2];              // ACPI Processor UID
        ConvertedCount++;
        Dst += MADT_LX2APIC_LEN;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] MADT: advertise local APIC id 0x%x (uid 0x%x) as x2APIC\n",
                (UINT32)Madt[Src + 3], (UINT32)Madt[Src + 2]));
      } else {
        //
        // xAPIC profile: keep the firmware's type-0 entry verbatim, only
        // truncating the processor list to the CPUs this driver virtualized.
        //
        CopyMem (NewTable + Dst, Madt + Src, MADT_LAPIC_LEN);
        KeptCount++;
        Dst += MADT_LAPIC_LEN;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] MADT: advertise local APIC id 0x%x (uid 0x%x) in xAPIC mode\n",
                (UINT32)Madt[Src + 3], (UINT32)Madt[Src + 2]));
      }
    } else if (Type == MADT_TYPE_NMI_SRC && Len >= MADT_LAPIC_NMI_LEN) {
      if (!X2ApicOnly &&
          !MadtUidAdvertised (Madt[Src + 2], Madt, OldLen, FirstLapic, ForceBsp)) {
        NmiDropped++;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] MADT: drop local APIC NMI for uid 0x%x - its processor is not advertised\n",
                (UINT32)Madt[Src + 2]));
        Src += Len;
        continue;
      }
      if (X2Apic) {
        //
        // Type 4: type, len, ACPI Processor ID(1), flags(2), LINT#(1).
        // Type 10 layout (ACPI 6.x): type, len, reserved(2), ACPI Processor
        // UID(4) @4, flags(2) @8, LINT#(1) @10, reserved(1) @11.
        //
        NewTable[Dst + 0] = MADT_TYPE_LX2APIC_NMI;
        NewTable[Dst + 1] = MADT_LX2APIC_NMI_LEN;
        NewTable[Dst + 2] = 0;   // Reserved
        NewTable[Dst + 3] = 0;   // Reserved
        //
        // Source is a type-4 Local APIC NMI: ACPI processor ID @2,
        // flags(2) @3, LINT# @5.  A type-4 wildcard UID 0xFF becomes the
        // 32-bit wildcard 0xFFFFFFFF in type 10.
        //
        *(UINT32 *)(NewTable + Dst + 4) =
          (Madt[Src + 2] == 0xFF) ? 0xFFFFFFFFU : (UINT32)Madt[Src + 2]; // Uid
        *(UINT16 *)(NewTable + Dst + 8) = *(UINT16 *)(Madt + Src + 3);   // Flags
        NewTable[Dst + 10] = Madt[Src + 5];                              // Lint
        NewTable[Dst + 11] = 0;                                          // Reserved
        ConvertedCount++;
        Dst += MADT_LX2APIC_NMI_LEN;
      } else {
        CopyMem (NewTable + Dst, Madt + Src, Len);
        KeptCount++;
        Dst += Len;
      }
    } else if (Type == MADT_TYPE_IOAPIC && X2Apic
               && FeaturePcdGet (PcdSse42HvLinuxDropIoApic)) {
      if (KeepDisabledIoApic) {
        //
        // Disabled placeholder: same id, address 0 and GSI base 0.
        // mp_register_ioapic() rejects a zero address, so no IO-APIC is
        // registered, but acpi_parse_madt_ioapic_entries() still counts the
        // entry and sets acpi_ioapic=1 - which is what suppresses the MP
        // table fallback that would otherwise re-add the ROM's IO-APIC.
        // Linux-only path: the default keeps the real entry (Windows needs it).
        //
        CopyMem (NewTable + Dst, Madt + Src, Len);
        *(UINT32 *)(NewTable + Dst + 4) = 0;    // IO-APIC address
        *(UINT32 *)(NewTable + Dst + 8) = 0;    // GSI base
        KeptOtherCount++;
        DEBUG ((DEBUG_INFO,
                "[Sse42Hv] MADT: keep IO-APIC id 0x%x as a disabled entry "
                "(address 0) so the ROM MP-table fallback stays suppressed\n",
                (UINT32)Madt[Src + 2]));
        Dst += Len;
      }
      /* else: dropped (and counted) in the sizing pass - see there for why. */
    } else if (Type == MADT_TYPE_LAPIC_OVR) {
      if (X2Apic) {
        DroppedCount++;
      } else {
        CopyMem (NewTable + Dst, Madt + Src, Len);
        KeptOtherCount++;
        Dst += Len;
      }
    } else {
      CopyMem (NewTable + Dst, Madt + Src, Len);
      KeptOtherCount++;
      Dst += Len;
    }
    Src += Len;
  }

  *(UINT32 *)(NewTable + 4) = (UINT32)Dst;
  NewTable[ACPI_HDR_CHECKSUM] = AcpiChecksum (NewTable, Dst);
  AcpiLogChecksum ("MADT", NewTable, Dst);

  //
  // Repoint the XSDT/RSDT at the replacement and fix that checksum too.
  //
  if (EntrySize == 8) {
    *(UINT64 *)(Sdt + SlotOffset) = (UINT64)(UINTN)NewTable;
  } else {
    *(UINT32 *)(Sdt + SlotOffset) = (UINT32)(UINTN)NewTable;
  }
  {
    UINT32  SdtLen = *(UINT32 *)(Sdt + 4);
    if (SdtLen >= ACPI_HDR_SIZE && SdtLen <= 0x10000) {
      Sdt[ACPI_HDR_CHECKSUM] = AcpiChecksum (Sdt, SdtLen);
      AcpiLogChecksum ((EntrySize == 8) ? "XSDT" : "RSDT", Sdt, SdtLen);
    }
  }

  if (NewMadt != NULL) {
    *NewMadt = NewTable;
  }
  if (Converted != NULL) {
    *Converted = ConvertedCount;
  }
    //
    // Self-check on the table we just built, so a mismatch with the later
    // Sse42HvMadtVerify (which re-locates through the XSDT) is unambiguous:
    // any difference points at the repoint, not at the conversion.
    //
    {
      UINTN  Walk   = MADT_ENTRY_START;
      UINTN  Built9 = 0;
      UINTN  Built0 = 0;

      while (Walk + 2 <= Dst) {
        UINTN  E = NewTable[Walk + 1];
        if (E < 2 || Walk + E > Dst) {
          break;
        }
        if (NewTable[Walk] == MADT_TYPE_LX2APIC) {
          Built9++;
        } else if (NewTable[Walk] == MADT_TYPE_LAPIC) {
          Built0++;
        }
        Walk += E;
      }
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT built: %lu type-9, %lu type-0, length 0x%lx\n",
              (UINT64)Built9, (UINT64)Built0, (UINT64)Dst));
    }
    if (X2Apic) {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT rewritten (x2APIC profile): %lu entries converted "
              "(type-0 APIC -> type-9, type-4 NMI -> type-10), %lu entries kept "
              "unchanged (IO-APIC/legacy), %lu local APIC "
              "entries dropped (not virtualized), %lu LAPIC NMIs dropped, %lu "
              "LAPIC-address override dropped, new length 0x%lx\n",
              (UINT64)ConvertedCount, (UINT64)KeptOtherCount,
              (UINT64)LapicDropped, (UINT64)NmiDropped,
              (UINT64)DroppedCount, (UINT64)Dst));
    } else {
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT rewritten (xAPIC profile): %lu processor/NMI "
              "entries kept (type-0 APIC + type-4 NMI), %lu other entries kept "
              "(IO-APIC/override/legacy), %lu local APIC "
              "entries dropped (not virtualized), %lu LAPIC NMIs dropped, "
              "new length 0x%lx\n",
              (UINT64)KeptCount, (UINT64)KeptOtherCount,
              (UINT64)LapicDropped, (UINT64)NmiDropped,
              (UINT64)Dst));
    }
    return EFI_SUCCESS;
}

/**
  Verify the rewrite: the table must advertise at least one processor.  In the
  x2APIC profile every processor entry must additionally be a type-9 x2APIC
  entry; in the default xAPIC profile the firmware's type-0 entries are kept.
**/
EFI_STATUS
Sse42HvMadtVerify (
  OUT UINT32  *Type9,
  OUT UINT32  *Type0
  )
{
  UINT8  *Sdt;
  UINTN   SlotOffset;
  UINTN   EntrySize;
  UINT8  *Madt;
  UINTN   Len;
  UINTN   Src;

  *Type9 = 0;
  *Type0 = 0;
  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    return EFI_NOT_FOUND;
  }
  Len = *(UINT32 *)(Madt + 4);
  if (Len <= MADT_ENTRY_START || Len > 0x10000) {
    return EFI_DEVICE_ERROR;
  }
  Src = MADT_ENTRY_START;
  while (Src + 2 <= Len) {
    UINT8  Type = Madt[Src];
    UINTN  E    = Madt[Src + 1];
    if (E < 2 || Src + E > Len) {
      break;
    }
    if (Type == MADT_TYPE_LX2APIC) {
      (*Type9)++;
    } else if (Type == MADT_TYPE_LAPIC) {
      (*Type0)++;
    }
    Src += E;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] MADT verify: %lu local x2APIC entries, %lu local APIC entries\n",
          (UINT64)*Type9, (UINT64)*Type0));
  return (ApicX2ApicPlatformLocked ()
            ? (*Type0 == 0 && *Type9 > 0)
            : ((*Type0 + *Type9) > 0))
           ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/**
  Decode one MADT processor structure.

  Both processor structure types are accepted:
    type 0 "Processor Local APIC"  (8 bytes): APIC ID @3, flags @4 (bit 0
                                              = Enabled);
    type 9 "Processor Local x2APIC" (16 bytes): x2APIC ID @4, flags @8 (bit 0
                                              = Enabled), ACPI Processor UID @12.
  The type-9 layout is fixed by ACPI 6.x Table 5.29.  v53 corrected the fields
  (the pre-v53 code had UID and x2APIC ID swapped): reading the UID as the
  x2APIC ID targets the wrong CPU on firmware whose UID differs from its APIC
  ID.  The emitter writes the corrected layout too.

  @param[in]  Entry      Pointer to the structure.
  @param[in]  Remaining  Bytes available from Entry to the end of the MADT.
  @param[out] ApicId     Receives the local APIC ID / x2APIC ID.
  @param[out] Enabled    Receives the Enabled flag (bit 0 of the flags dword).

  @retval TRUE   Entry is a well-formed type-0/type-9 processor structure.
  @retval FALSE  Not a processor structure, or truncated.
**/
BOOLEAN
Sse42HvMadtProcessorEntry (
  IN  CONST UINT8  *Entry,
  IN  UINTN         Remaining,
  OUT UINT32       *ApicId,
  OUT BOOLEAN      *Enabled
  )
{
  UINT8  Type;
  UINT8  Len;

  if ((Entry == NULL) || (Remaining < 2) || (ApicId == NULL) || (Enabled == NULL)) {
    return FALSE;
  }
  Type = Entry[0];
  Len  = Entry[1];
  if ((Len < 2) || ((UINTN)Len > Remaining)) {
    return FALSE;
  }

  if (Type == MADT_TYPE_LAPIC) {
    if (Len < MADT_LAPIC_LEN) {
      return FALSE;
    }
    *ApicId  = Entry[3];
    *Enabled = (BOOLEAN)((Entry[4] & 0x01) != 0);
    return TRUE;
  }
  if (Type == MADT_TYPE_LX2APIC) {
    if (Len < MADT_LX2APIC_LEN) {
      return FALSE;
    }
    //
    // v53: ACPI 6.x Table 5.29 (and ACPICA's ACPI_MADT_LOCAL_X2APIC):
    //   +2 Reserved, +4 X2APIC ID, +8 Flags, +12 ACPI Processor UID.
    // The pre-v53 code had UID and X2APIC ID swapped (+8 / +12), which only
    // worked on firmware whose UID happens to equal its APIC ID.
    //
    *ApicId  = *(UINT32 *)(Entry + 4);       // x2APIC ID
    *Enabled = (BOOLEAN)((*(UINT32 *)(Entry + 8) & 0x01) != 0);
    return TRUE;
  }
  return FALSE;
}

/**
  v42 (audit F) KAT: synthetic type-0 and type-9 processor records.

  The type-9 UID and x2APIC ID are deliberately different (7 vs 0x22) so a
  reader that takes the wrong field fails.  A second record swaps them so a
  future "fix" that simply adds 8 to the *other* field is caught too.  Also
  checks the flags dword at +8 (disabled) and a truncated record.

  v53: the layout is ACPI 6.x (+4 ID, +8 flags, +12 UID; Table 5-58 in ACPI
  6.3); the pre-v53 code pinned the UID/ID fields swapped.

  @retval TRUE  every synthetic record decoded per ACPI 6.x.
**/
BOOLEAN
Sse42HvMadtEntrySelfTest (
  VOID
  )
{
  //
  // type 0: type,len,ACPI id @2, APIC id @3, flags @4.
  //
  STATIC CONST UINT8  Type0[8]  = { 0, 8, 0x11, 0x03, 0x01, 0x00, 0x00, 0x00 };
  STATIC CONST UINT8  Type0d[8] = { 0, 8, 0x11, 0x03, 0x00, 0x00, 0x00, 0x00 };
  //
  // type 9: type,len,reserved(2), x2APIC id @4, flags @8, UID @12.
  //
  STATIC CONST UINT8  Type9[16] = {
    9, 16, 0, 0,   0x22, 0, 0, 0,   1, 0, 0, 0,   7, 0, 0, 0
  };
  STATIC CONST UINT8  Type9s[16] = {
    9, 16, 0, 0,   7, 0, 0, 0,   1, 0, 0, 0,   0x22, 0, 0, 0
  };
  STATIC CONST UINT8  Type9d[16] = {
    9, 16, 0, 0,   0x22, 0, 0, 0,   0, 0, 0, 0,   7, 0, 0, 0
  };
  UINT32   ApicId;
  BOOLEAN  Enabled;

  ApicId  = 0;
  Enabled = FALSE;
  if (!Sse42HvMadtProcessorEntry (Type0, sizeof (Type0), &ApicId, &Enabled) ||
      (ApicId != 3) || !Enabled) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL MADT_TYPE0 id=%u en=%u\n",
            ApicId, (UINT32)Enabled));
    return FALSE;
  }
  ApicId  = 0;
  Enabled = TRUE;
  if (!Sse42HvMadtProcessorEntry (Type0d, sizeof (Type0d), &ApicId, &Enabled) ||
      Enabled) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL MADT_TYPE0_DISABLED en=%u\n",
            (UINT32)Enabled));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO, "[KAT] PASS MADT_TYPE0\n"));

  ApicId  = 0;
  Enabled = FALSE;
  if (!Sse42HvMadtProcessorEntry (Type9, sizeof (Type9), &ApicId, &Enabled) ||
      (ApicId != 0x22) || !Enabled) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL MADT_TYPE9_X2APIC_ID id=0x%x en=%u (expected 0x22; 7 "
            "means the UID at +12 was used)\n", ApicId, (UINT32)Enabled));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[KAT] PASS MADT_TYPE9_X2APIC_ID (id@+4, uid@+12)\n"));

  ApicId  = 0;
  Enabled = FALSE;
  if (!Sse42HvMadtProcessorEntry (Type9s, sizeof (Type9s), &ApicId, &Enabled) ||
      (ApicId != 7) || !Enabled) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL MADT_TYPE9_SWAPPED id=0x%x\n", ApicId));
    return FALSE;
  }
  ApicId  = 0;
  Enabled = TRUE;
  if (!Sse42HvMadtProcessorEntry (Type9d, sizeof (Type9d), &ApicId, &Enabled) ||
      Enabled) {
    DEBUG ((DEBUG_ERROR,
            "[KAT] FAIL MADT_TYPE9_DISABLED en=%u\n", (UINT32)Enabled));
    return FALSE;
  }
  ApicId  = 0;
  Enabled = FALSE;
  if (Sse42HvMadtProcessorEntry (Type9, 8, &ApicId, &Enabled)) {
    DEBUG ((DEBUG_ERROR, "[KAT] FAIL MADT_TYPE9_TRUNCATED accepted\n"));
    return FALSE;
  }
  DEBUG ((DEBUG_INFO,
          "[KAT] PASS MADT_TYPE9_FLAGS_TRUNCATION (flags@+8, truncation)\n"));
  return TRUE;
}

/**
  v53 (audit F-05): pin the MADT to the CPUs this driver actually virtualized.

  On firmware that publishes its ACPI tables only after the BSP launch, a late
  MADT can list a CPU that was never brought under VMX.  The OS would then send
  it an INIT-SIPI and run its trampoline on bare metal.  Rewriting the table is
  too invasive at that point, but clearing the "Enabled" flag of each such
  processor entry is enough: the ACPI interpreter will not bring up a disabled
  processor, so no INIT-SIPI is sent.

  Runs in place on the firmware MADT (same length, checksum repaired).  Called
  from the ReadyToBoot callback only when the BSP is already a guest and the
  final-MADT check found unvirtualized CPUs.

  @return number of processor entries disabled.
**/
UINTN
Sse42HvMadtDisableUnvirtualized (
  VOID
  )
{
  UINT8  *Sdt;
  UINTN   SlotOffset;
  UINTN   EntrySize;
  UINT8  *Madt;
  UINTN   Len;
  UINTN   Src;
  UINTN   Disabled = 0;
  BOOLEAN Changed  = FALSE;

  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: no MADT to disable unvirtualized CPUs\n"));
    return 0;
  }
  Len = *(UINT32 *)(Madt + 4);
  if (Len <= MADT_ENTRY_START || Len > 0x10000 ||
      (AcpiChecksum (Madt, Len) != Madt[ACPI_HDR_CHECKSUM])) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: table length/checksum invalid - refusing to "
            "modify it\n"));
    return 0;
  }

  Src = MADT_ENTRY_START;
  while (Src + 2 <= Len) {
    UINT8   Type = Madt[Src];
    UINTN   E    = Madt[Src + 1];
    UINT32  ApicId;
    UINT32  *Flags;

    if (E < 2 || Src + E > Len) {
      break;
    }
    if ((Type == MADT_TYPE_LAPIC) && (E >= MADT_LAPIC_LEN)) {
      ApicId = Madt[Src + 3];
      Flags  = (UINT32 *)(Madt + Src + 4);
    } else if ((Type == MADT_TYPE_LX2APIC) && (E >= MADT_LX2APIC_LEN)) {
      ApicId = *(UINT32 *)(Madt + Src + 4);
      Flags  = (UINT32 *)(Madt + Src + 8);
    } else {
      Src += E;
      continue;
    }
    if (!VmxIsApicIdPresent (ApicId) && ((*Flags & 0x1) != 0)) {
      *Flags &= ~1u;
      Changed = TRUE;
      Disabled++;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] MADT pin: disabled processor entry APIC ID %u - this "
              "driver did not virtualize that CPU\n", ApicId));
    }
    Src += E;
  }

  if (Changed) {
    Madt[ACPI_HDR_CHECKSUM] = AcpiChecksum (Madt, Len);
  }
  return Disabled;
}

//
// The OS-facing CPU pin (SVM launch).  At most this many Enabled flags are
// recorded for the undo path; a MADT with more processor entries than this is
// not a platform this backend can prove a CPU set for, and the caller refuses
// because the return value counts the enabled entries it could not clear.
//
#define MADT_PIN_MAX 32

STATIC UINT32  *mMadtPinFlags[MADT_PIN_MAX];
STATIC UINT32   mMadtPinValues[MADT_PIN_MAX];
STATIC UINTN    mMadtPinCount;
STATIC UINT8   *mMadtPinTable;
STATIC UINT32   mMadtPinLength;

/**
  Leave exactly one enabled processor in the firmware's MADT.  See the header
  for the contract; this is the implementation.
**/
UINTN
Sse42HvMadtKeepOnlyProcessor (
  IN  UINT32   KeepApicId,
  OUT BOOLEAN  *Found,
  OUT UINT32   *KeptApicId,
  OUT UINTN    *Disabled
  )
{
  UINT8    *Sdt;
  UINTN     SlotOffset;
  UINTN     EntrySize;
  UINT8    *Madt;
  UINTN     Len;
  UINTN     Src;
  UINTN     Enabled;
  UINTN     DisabledCount;
  BOOLEAN   Changed;

  if (Found != NULL) {
    *Found = FALSE;
  }
  if (KeptApicId != NULL) {
    *KeptApicId = 0xFFFFFFFFu;
  }
  if (Disabled != NULL) {
    *Disabled = 0;
  }
  mMadtPinCount  = 0;
  mMadtPinTable  = NULL;
  mMadtPinLength = 0;

  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: no MADT - cannot prove the guest's CPU set\n"));
    return 0;
  }
  Len = *(UINT32 *)(Madt + 4);
  if (Len <= MADT_ENTRY_START || Len > 0x10000 ||
      (AcpiChecksum (Madt, Len) != Madt[ACPI_HDR_CHECKSUM])) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: table length/checksum invalid (len=0x%lx) - "
            "refusing to modify it\n", (UINT64)Len));
    return 0;
  }

  if (Found != NULL) {
    *Found = TRUE;
  }
  mMadtPinTable  = Madt;
  mMadtPinLength = (UINT32)Len;

  Enabled       = 0;
  DisabledCount = 0;
  Changed       = FALSE;
  Src           = MADT_ENTRY_START;
  while (Src + 2 <= Len) {
    UINT8   Type = Madt[Src];
    UINTN   E    = Madt[Src + 1];
    UINT32  ApicId;
    UINT32  *Flags;

    if (E < 2 || Src + E > Len) {
      break;
    }
    if ((Type == MADT_TYPE_LAPIC) && (E >= MADT_LAPIC_LEN)) {
      ApicId = Madt[Src + 3];
      Flags  = (UINT32 *)(Madt + Src + 4);
    } else if ((Type == MADT_TYPE_LX2APIC) && (E >= MADT_LX2APIC_LEN)) {
      ApicId = *(UINT32 *)(Madt + Src + 4);
      Flags  = (UINT32 *)(Madt + Src + 8);
    } else {
      Src += E;
      continue;
    }

    if (ApicId == KeepApicId) {
      if (KeptApicId != NULL) {
        *KeptApicId = ApicId;
      }
      if ((*Flags & 0x1u) != 0) {
        Enabled++;
      }
    } else if ((*Flags & 0x1u) != 0) {
      if (mMadtPinCount < MADT_PIN_MAX) {
        mMadtPinFlags[mMadtPinCount]  = Flags;
        mMadtPinValues[mMadtPinCount] = *Flags;
        mMadtPinCount++;
      }
      *Flags &= ~1u;
      Changed = TRUE;
      DisabledCount++;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT pin: disabled processor entry APIC ID %u (this "
              "VMM does not virtualize it)\n", ApicId));
    }
    Src += E;
  }

  if (Changed) {
    Madt[ACPI_HDR_CHECKSUM] = AcpiChecksum (Madt, Len);
    AcpiLogChecksum ("MADT pin", Madt, Len);
  }
  if (Disabled != NULL) {
    *Disabled = DisabledCount;
  }
  return Enabled;
}

/**
  Undo the MADT pin.  See the header.
**/
VOID
Sse42HvMadtUndoKeepOnlyProcessor (
  VOID
  )
{
  UINTN  i;

  if (mMadtPinCount == 0) {
    return;
  }
  for (i = 0; i < mMadtPinCount; i++) {
    if (mMadtPinFlags[i] != NULL) {
      *mMadtPinFlags[i] = mMadtPinValues[i];
    }
  }
  if ((mMadtPinTable != NULL) && (mMadtPinLength != 0)) {
    mMadtPinTable[ACPI_HDR_CHECKSUM] =
      AcpiChecksum (mMadtPinTable, mMadtPinLength);
    AcpiLogChecksum ("MADT pin undo", mMadtPinTable, mMadtPinLength);
  }
  mMadtPinCount = 0;
}

/**
  Leave enabled exactly the processor entries whose APIC ID is in the keep set,
  and disable every other one.  See the header for the contract.

  This is the multi-CPU twin of Sse42HvMadtKeepOnlyProcessor(): the SVM backend
  uses it once every AP is pre-staged into SVM, because from then on a CPU the
  guest can see is a CPU this VMM runs.  The undo record is the same one
  Sse42HvMadtUndoKeepOnlyProcessor() restores, and only one pin per launch is
  ever applied.
**/
UINTN
Sse42HvMadtKeepProcessorSet (
  IN  CONST UINT32  *KeepApicIds,
  IN  UINTN          KeepCount,
  OUT BOOLEAN        *Found,
  OUT UINTN          *Enabled,
  OUT UINTN          *Disabled
  )
{
  UINT8    *Sdt;
  UINTN     SlotOffset;
  UINTN     EntrySize;
  UINT8    *Madt;
  UINTN     Len;
  UINTN     Src;
  UINTN     EnabledCount;
  UINTN     DisabledCount;
  UINTN     Index;
  BOOLEAN   Keep;
  BOOLEAN   Changed;

  if (Found != NULL) {
    *Found = FALSE;
  }
  if (Enabled != NULL) {
    *Enabled = 0;
  }
  if (Disabled != NULL) {
    *Disabled = 0;
  }
  if ((KeepApicIds == NULL) || (KeepCount == 0)) {
    return 0;
  }
  mMadtPinCount  = 0;
  mMadtPinTable  = NULL;
  mMadtPinLength = 0;

  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: no MADT - cannot prove the guest's CPU set\n"));
    return 0;
  }
  Len = *(UINT32 *)(Madt + 4);
  if (Len <= MADT_ENTRY_START || Len > 0x10000 ||
      (AcpiChecksum (Madt, Len) != Madt[ACPI_HDR_CHECKSUM])) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT pin: table length/checksum invalid (len=0x%lx) - "
            "refusing to modify it\n", (UINT64)Len));
    return 0;
  }

  if (Found != NULL) {
    *Found = TRUE;
  }
  mMadtPinTable  = Madt;
  mMadtPinLength = (UINT32)Len;

  EnabledCount  = 0;
  DisabledCount = 0;
  Changed       = FALSE;
  Src           = MADT_ENTRY_START;
  while (Src + 2 <= Len) {
    UINT8   Type = Madt[Src];
    UINTN   E    = Madt[Src + 1];
    UINT32  ApicId;
    UINT32  *Flags;

    if (E < 2 || Src + E > Len) {
      break;
    }
    if ((Type == MADT_TYPE_LAPIC) && (E >= MADT_LAPIC_LEN)) {
      ApicId = Madt[Src + 3];
      Flags  = (UINT32 *)(Madt + Src + 4);
    } else if ((Type == MADT_TYPE_LX2APIC) && (E >= MADT_LX2APIC_LEN)) {
      ApicId = *(UINT32 *)(Madt + Src + 4);
      Flags  = (UINT32 *)(Madt + Src + 8);
    } else {
      Src += E;
      continue;
    }

    Keep = FALSE;
    for (Index = 0; Index < KeepCount; Index++) {
      if (KeepApicIds[Index] == ApicId) {
        Keep = TRUE;
        break;
      }
    }
    if (Keep) {
      if ((*Flags & 0x1u) != 0) {
        EnabledCount++;
      }
    } else if ((*Flags & 0x1u) != 0) {
      if (mMadtPinCount < MADT_PIN_MAX) {
        mMadtPinFlags[mMadtPinCount]  = Flags;
        mMadtPinValues[mMadtPinCount] = *Flags;
        mMadtPinCount++;
      }
      *Flags &= ~1u;
      Changed = TRUE;
      DisabledCount++;
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MADT pin: disabled processor entry APIC ID %u (this "
              "VMM does not virtualize it)\n", ApicId));
    }
    Src += E;
  }

  if (Changed) {
    Madt[ACPI_HDR_CHECKSUM] = AcpiChecksum (Madt, Len);
    AcpiLogChecksum ("MADT pin", Madt, Len);
  }
  if (Enabled != NULL) {
    *Enabled = EnabledCount;
  }
  if (Disabled != NULL) {
    *Disabled = DisabledCount;
  }
  return EnabledCount;
}


/**
  Enumerate the platform's processors from the firmware's MADT.

  Both processor structure types are accepted: type 0 "Processor Local APIC"
  (8 bytes, APIC ID at +3, flags at +4) and type 9 "Processor Local x2APIC"
  (16 bytes, x2APIC ID at +4, flags at +8, UID at +12 - ACPI 6.x Table 5.29).
  A type-0 entry whose Enabled flag (bit 0) is clear is skipped: firmware that
  explicitly disables a CPU in the MADT does not want it started.  A disabled
  type-9 entry is skipped on the same rule.

  This must run BEFORE Sse42HvMadtExposeX2Apic rewrites the table, and is
  independent of EFI_MP_SERVICES: it is how the driver learns that a CPU
  exists when the firmware's MP protocol only exposes the BSP.

  @param[out] ApicIds  Receives the APIC IDs in MADT order.
  @param[in]  MaxIds   Capacity of ApicIds.

  @return Number of APIC IDs stored.
**/
UINTN
Sse42HvMadtListProcessors (
  OUT UINT32  *ApicIds,
  IN  UINTN    MaxIds
  )
{
  UINT8  *Sdt;
  UINTN   SlotOffset;
  UINTN   EntrySize;
  UINT8  *Madt;
  UINTN   Len;
  UINTN   Src;
  UINTN   Count = 0;
  UINTN   i;

  if (ApicIds == NULL || MaxIds == 0) {
    return 0;
  }

  Madt = AcpiLocateTable (MADT_SIG, &Sdt, &SlotOffset, &EntrySize);
  if (Madt == NULL) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] MADT: no ACPI table at driver entry - platform CPU list "
            "unavailable\n"));
    return 0;
  }
  Len = *(UINT32 *)(Madt + 4);
  if (Len <= MADT_ENTRY_START || Len > 0x10000) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] MADT: implausible length 0x%lx for the CPU list\n",
            (UINT64)Len));
    return 0;
  }

  Src = MADT_ENTRY_START;
  while (Src + 2 <= Len && Count < MaxIds) {
    UINTN   E    = Madt[Src + 1];
    UINT32  ApicId;
    BOOLEAN Enabled = TRUE;

    if (E < 2 || Src + E > Len) {
      break;
    }
    if (!Sse42HvMadtProcessorEntry (Madt + Src, Len - Src, &ApicId, &Enabled)) {
      Src += E;
      continue;
    }
    Src += E;
    if (!Enabled) {
      continue;
    }
    for (i = 0; i < Count; i++) {
      if (ApicIds[i] == ApicId) {
        break;
      }
    }
    if (i == Count) {
      ApicIds[Count++] = ApicId;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] MADT: firmware enumerates %lu processor(s)\n",
          (UINT64)Count));
  return Count;
}
/**
  Locate the INTEL MP TABLE's floating pointer ("_MP_") by scanning the same
  BIOS area Linux scans (0xE0000-0xFFFFF).  Returns the PCMP table address
  (entry-point pointer) or NULL.  Both structures live in low RAM on this
  firmware (Bochs ROM-BIOS builds them at 0xE0000+).
**/
STATIC
UINT8 *
MpTableFindConfigurationTable (
  VOID
  )
{
  UINTN   Addr;
  UINT32  TablePhys;
  UINT8  *Mpf;
  UINT8   Len;
  UINT8   Sum;
  UINTN   i;

  for (Addr = 0xE0000; Addr < 0x100000; Addr += 16) {
    Mpf = (UINT8 *)Addr;
    if (Mpf[0] != (UINT8)'_' || Mpf[1] != (UINT8)'M' ||
        Mpf[2] != (UINT8)'P' || Mpf[3] != (UINT8)'_') {
      continue;
    }
    Len = Mpf[8];
    if (Len < 1 || Len > 16) {
      continue;
    }
    //
    // v56 (audit F-7): the floating-pointer structure is Len*16 bytes from
    // Addr.  At the top of the BIOS area (Addr = 0xFFFF0, Len = 16) the old
    // checksum loop read up to 240 bytes past 1 MiB.  A candidate structure
    // that does not fit entirely inside the scanned window cannot be the MP
    // table; reject it before the checksum.
    //
    if (((UINTN)Len * 16) > (0x100000 - Addr)) {
      continue;
    }
    Sum = 0;
    for (i = 0; i < (UINTN)Len * 16; i++) {
      Sum = (UINT8)(Sum + Mpf[i]);
    }
    if (Sum != 0) {
      continue;
    }
    TablePhys = *(UINT32 *)(Mpf + 4);
    if (TablePhys == 0 || TablePhys >= 0x100000) {
      continue;
    }
    if (*(UINT32 *)(UINTN)TablePhys != 0x504D4350u) {   // "PCMP"
      continue;
    }
    return (UINT8 *)(UINTN)TablePhys;
  }
  return NULL;
}

BOOLEAN
Sse42HvMpTableHasIoApic (
  VOID
  )
{
  UINT8   *T;
  UINT16   Len;
  UINT16   Count;
  UINTN    Pos;
  UINTN    i;

  T = MpTableFindConfigurationTable ();
  if (T == NULL) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] MP table: none found (no MPS fallback to suppress)\n"));
    return FALSE;
  }
  Len   = *(UINT16 *)(T + 4);
  Count = *(UINT16 *)(T + 34);      // MP table header: entry count at 34
  if (Len < 44 || Len > 0x1000 || Count > 64) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] MP table at 0x%lx: implausible length/count 0x%x/%u - "
            "ignored\n", (UINT64)(UINTN)T, (UINT32)Len, (UINT32)Count));
    return FALSE;
  }

  Pos = 44;
  for (i = 0; i < Count && Pos + 1 <= Len; i++) {
    UINT8  Type = T[Pos];
    UINTN  Size;

    switch (Type) {
      case 0:  Size = 20; break;                    // processor
      case 1:  Size = 8;  break;                    // bus
      case 2:  Size = 8;  break;                    // I/O APIC
      case 3:  Size = 8;  break;                    // I/O interrupt
      case 4:  Size = 8;  break;                    // local interrupt
      default: Size = 0;  break;
    }
    if (Size == 0 || Pos + Size > Len) {
      break;
    }
    if (Type == 2 && (T[Pos + 3] & 1) != 0) {        // MP_IOAPIC + usable
      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] MP table at 0x%lx: usable IO-APIC id 0x%x found - "
              "the x2APIC MADT must keep a disabled IO-APIC entry so Linux "
              "does not fall back to this table\n",
              (UINT64)(UINTN)T, (UINT32)T[Pos + 1]));
      return TRUE;
    }
    Pos += Size;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] MP table at 0x%lx: no usable IO-APIC entry\n",
          (UINT64)(UINTN)T));
  return FALSE;
}

