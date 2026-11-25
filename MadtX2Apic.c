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
**/

#include "Internal.h"

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define MADT_REWRITE_TEST  1   // 0 = leave the firmware MADT alone (debug)
#define MADT_SIG            0x43495041u   /* "APIC" little-endian */
#define RSDP_SIG_0          0x52          /* 'R' */
#define ACPI_HDR_SIZE       36u
#define MADT_HDR_EXTRA      8u            /* local APIC address + flags */
#define MADT_ENTRY_START    (ACPI_HDR_SIZE + MADT_HDR_EXTRA)

#define MADT_TYPE_LAPIC     0u
#define MADT_TYPE_NMI_SRC   4u
#define MADT_TYPE_LAPIC_OVR 5u
#define MADT_TYPE_LX2APIC   9u
#define MADT_TYPE_LX2APIC_NMI 10u

#define MADT_LAPIC_LEN      8u
#define MADT_LX2APIC_LEN    16u
#define MADT_LAPIC_NMI_LEN  6u
#define MADT_LX2APIC_NMI_LEN 12u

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
    Sum = (UINT8)(Sum + Table[i]);
  }
  return (UINT8)(0x100 - Sum);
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
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi10TableGuid)) {
      return (UINT8 *)gST->ConfigurationTable[i].VendorTable;
    }
  }
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid)) {
      return (UINT8 *)gST->ConfigurationTable[i].VendorTable;
    }
  }
  DEBUG ((DEBUG_ERROR, "[Sse42Hv] MADT: RSDP GUID not in config table (%lu entries)\n",
          (UINT64)gST->NumberOfTableEntries));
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
MadtLocate (
  OUT UINT8  **Sdt,
  OUT UINTN   *SlotOffset,
  OUT UINTN   *EntrySize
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
  if (Rsdp[15] >= 2 && *(UINT64 *)(Rsdp + 24) != 0) {
    Table      = (UINT8 *)(UINTN)*(UINT64 *)(Rsdp + 24);
    Offset     = 36;
    Size       = 8;
    *EntrySize = 8;
  } else if (*(UINT32 *)(Rsdp + 16) != 0) {
    Table      = (UINT8 *)(UINTN)*(UINT32 *)(Rsdp + 16);
    Offset     = 36;
    Size       = 4;
    *EntrySize = 4;
  } else {
    //
    // The configuration table is not always populated when we run (AcpiTableDxe
    // may install later, and some firmware never exposes the 2.0 GUID).  Fall
    // back to the classic scan: "RSD PTR " on a 16-byte boundary in the BIOS
    // area, with a valid checksum.
    //
    {
      UINTN    Addr;
      UINT8   *P;
      UINT8    Sum;
      UINTN    k;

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
    }

    return NULL;
  }
  if (Table == NULL) {
    return NULL;
  }
  Count = (*(UINT32 *)(Table + 4) - ACPI_HDR_SIZE) / Size;
  if (Count > 128) {
    Count = 128;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] MADT locate: rsdp=%p sdt=%p entries=%lu size=%lu\n",
          Rsdp, Table, (UINT64)Count, (UINT64)Size));
  for (i = 0; i < Count; i++) {
    UINT8 *T = (Size == 8)
                 ? (UINT8 *)(UINTN)*(UINT64 *)(Table + Offset + i * 8)
                 : (UINT8 *)(UINTN)*(UINT32 *)(Table + Offset + i * 4);
    if ((T != NULL) && (*(UINT32 *)T == MADT_SIG)) {
      *Sdt        = Table;
      *SlotOffset = Offset + i * Size;
      return T;
    }
  }
  return NULL;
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
  // TEST: MADT rewrite disabled to see whether the Linux early boot
  // stalls in ACPI parsing.  Set MADT_REWRITE_TEST to 1 to restore.
  #if !MADT_REWRITE_TEST
  return EFI_UNSUPPORTED;
  #endif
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
  UINT32  Type0Count = 0;
  UINT32  ConvertedCount = 0;
  UINT32  DroppedCount = 0;

  if (Converted != NULL) {
    *Converted = 0;
  }
  if (NewMadt != NULL) {
    *NewMadt = NULL;
  }

  Madt = MadtLocate (&Sdt, &SlotOffset, &EntrySize);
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
  if (NewMadt != NULL) {
    *NewMadt = Madt;
  }

  //
  // First pass: count what has to change.
  //
  Src = MADT_ENTRY_START;
  while (Src + 2 <= OldLen) {
    UINT8  Type = Madt[Src];
    UINTN  Len  = Madt[Src + 1];
    if (Len < 2 || Src + Len > OldLen) {
      break;
    }
    if (Type == MADT_TYPE_LAPIC && Len >= MADT_LAPIC_LEN) {
      Type0Count++;
    } else if (Type == MADT_TYPE_LX2APIC) {
      Type9Count++;
    }
    Src += Len;
  }

  if (Type0Count == 0) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] MADT: no type-0 local APIC entries (%lu type-9 already) - nothing to do\n",
            (UINT64)Type9Count));
    return EFI_SUCCESS;
  }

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
      NewLen += MADT_LX2APIC_LEN;
    } else if (Type == MADT_TYPE_NMI_SRC && Len >= MADT_LAPIC_NMI_LEN) {
      NewLen += MADT_LX2APIC_NMI_LEN;
    } else if (Type == MADT_TYPE_LAPIC_OVR) {
      /* dropped */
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
      //
      // Type 0 layout: type, len, ACPI Processor ID(1), APIC ID(1), flags(4).
      // Type 9 layout (ACPI 6.x): type, len, reserved(2),
      //                ACPI Processor UID(4) @4, x2APIC ID(4) @8, flags(4) @12.
      //
        NewTable[Dst + 0] = MADT_TYPE_LX2APIC;
        NewTable[Dst + 1] = MADT_LX2APIC_LEN;
        NewTable[Dst + 2] = 0;
        NewTable[Dst + 3] = 0;
        //
        // The source is a type-0 Local APIC record: ACPI processor ID @2,
        // APIC ID @3, flags (dword) @4.  Zero-extend the two one-byte IDs
        // into the 32-bit UID and x2APIC ID fields.
        //
        *(UINT32 *)(NewTable + Dst + 4)  = Madt[Src + 2];              // ACPI Processor UID
        *(UINT32 *)(NewTable + Dst + 8)  = Madt[Src + 3];              // x2APIC ID
        *(UINT32 *)(NewTable + Dst + 12) = *(UINT32 *)(Madt + Src + 4); // Flags
        ConvertedCount++;
        Dst += MADT_LX2APIC_LEN;
    } else if (Type == MADT_TYPE_NMI_SRC && Len >= MADT_LAPIC_NMI_LEN) {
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
    } else if (Type == MADT_TYPE_LAPIC_OVR) {
      DroppedCount++;
    } else {
      CopyMem (NewTable + Dst, Madt + Src, Len);
      Dst += Len;
    }
    Src += Len;
  }

  *(UINT32 *)(NewTable + 4) = (UINT32)Dst;
  NewTable[9] = AcpiChecksum (NewTable, Dst);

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
      Sdt[9] = AcpiChecksum (Sdt, SdtLen);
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
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] MADT rewritten: %lu entries converted (type-0 APIC -> type-9, type-4 NMI -> type-10), %lu LAPIC-address override dropped, new length 0x%lx\n",
            (UINT64)ConvertedCount, (UINT64)DroppedCount, (UINT64)Dst));
    return EFI_SUCCESS;
}

/**
  Verify the rewrite: every processor entry must now be a type 9 x2APIC entry.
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
  Madt = MadtLocate (&Sdt, &SlotOffset, &EntrySize);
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
  return (*Type0 == 0 && *Type9 > 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}