/** @file
  MADT rewrite: advertise Local x2APIC structures instead of the xAPIC ones.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
**/
#ifndef SSE42HV_MADT_X2APIC_H
#define SSE42HV_MADT_X2APIC_H

#include <Uefi.h>

EFI_STATUS  Sse42HvMadtExposeX2Apic (OUT UINT32 *Converted, OUT UINT8 **NewMadt);
EFI_STATUS  Sse42HvMadtVerify        (OUT UINT32 *Type9, OUT UINT32 *Type0);

/**
  List the processor APIC IDs the *firmware's* MADT enumerates, before the
  rewrite.  This is the platform's own statement of which CPUs exist: on
  Clover/SeaBIOS the MP-services protocol exposes only the BSP on a two-vCPU
  machine while the MADT still lists both.
**/
UINTN
Sse42HvMadtListProcessors (
  OUT UINT32  *ApicIds,
  IN  UINTN    MaxIds
  );

/**
  Decode one MADT processor structure (type 0 Local APIC or type 9 Local
  x2APIC).  For type 9 the x2APIC ID is the dword at +4, Enabled is bit 0 of
  the flags dword at +8, and the ACPI Processor UID is at +12 (ACPI 6.x
  Table 5.29).  Exported so the KAT can pin the layout.
**/
BOOLEAN
Sse42HvMadtProcessorEntry (
  IN  CONST UINT8  *Entry,
  IN  UINTN         Remaining,
  OUT UINT32       *ApicId,
  OUT BOOLEAN      *Enabled
  );

/**
  v53 (audit F-05): clear the Enabled flag of every MADT processor entry whose
  APIC ID is not in this driver's virtualized-CPU map.  Used when a late MADT
  is discovered after the BSP launch, where refusing the launch is no longer
  possible.  Returns the number of entries disabled.
**/
UINTN
Sse42HvMadtDisableUnvirtualized (
  VOID
  );

/**
  Leave exactly one enabled processor in the firmware's MADT: the entry whose
  APIC ID is KeepApicId.  Every other type-0 "Processor Local APIC" and type-9
  "Processor Local x2APIC" structure has its Enabled flag (bit 0) cleared, and
  the table checksum is repaired in place.

  This is the AMD-V launch's OS-facing CPU pin: the deferred launch virtualizes
  the BSP only, so the guest must not see an AP it would start with INIT-SIPI
  on bare metal.  The VT-x backend does not need it because it virtualizes every
  CPU the MADT lists; the SVM backend's fallback is to advertise only the CPU it
  really runs.

  @param[in]  KeepApicId  APIC ID of the only processor entry to leave enabled
                          (the BSP's).
  @param[out] Found       TRUE when a MADT was located and its length/checksum
                          were valid enough to modify.
  @param[out] KeptApicId  APIC ID of the enabled entry that matched
                          KeepApicId, or 0xFFFFFFFF when none did.
  @param[out] Disabled    Number of processor entries whose Enabled bit was
                          cleared.

  @return Number of ENABLED processor entries whose APIC ID equals KeepApicId.
          One is the only value the launch accepts; a table with no MADT, no
          matching entry, or a duplicate matching entry answers 0 or >1 and the
          launch refuses.
**/
UINTN
Sse42HvMadtKeepOnlyProcessor (
  IN  UINT32   KeepApicId,
  OUT BOOLEAN  *Found,
  OUT UINT32   *KeptApicId,
  OUT UINTN    *Disabled
  );

/**
  Multi-CPU twin of Sse42HvMadtKeepOnlyProcessor(): leave enabled exactly the
  processor entries whose APIC ID appears in KeepApicIds, and clear the Enabled
  flag of every other type-0/type-9 processor entry (repairing the checksum).

  The SVM backend applies this once every AP has been pre-staged into SVM:
  unlike the BSP-only pin, a CPU the guest can see from then on is a CPU this
  VMM runs, so the whole set can be advertised.  The caller must check that the
  returned enabled count equals KeepCount: a keep ID missing from the table, or
  one listed twice, is a CPU set the launch cannot prove and must refuse.

  The undo record is Sse42HvMadtUndoKeepOnlyProcessor()'s; only one pin is ever
  applied per launch.

  @param[in]  KeepApicIds  APIC IDs to leave enabled (the BSP and every AP).
  @param[in]  KeepCount    Number of entries in KeepApicIds.
  @param[out] Found        TRUE when a MADT was located and was modifiable.
  @param[out] Enabled      Enabled processor entries whose ID is in the set.
  @param[out] Disabled     Processor entries whose Enabled bit was cleared.

  @return Enabled (convenience copy of *Enabled).
**/
UINTN
Sse42HvMadtKeepProcessorSet (
  IN  CONST UINT32  *KeepApicIds,
  IN  UINTN          KeepCount,
  OUT BOOLEAN        *Found,
  OUT UINTN          *Enabled,
  OUT UINTN          *Disabled
  );

/**
  Undo Sse42HvMadtKeepOnlyProcessor(): restore the Enabled flags it cleared and
  repair the checksum.  Called only when the launch never entered the guest
  (VMRUN refused), so a failed launch leaves the machine's own CPU list exactly
  as the firmware published it.  A no-op when nothing was changed or the table
  was already consumed by a guest run.
**/
VOID
Sse42HvMadtUndoKeepOnlyProcessor (
  VOID
  );

/**
  v42 (audit F): known-answer test for the type-0/type-9 processor decoder with
  synthetic MADT records (type-9 UID and x2APIC ID deliberately differ).
**/
BOOLEAN
Sse42HvMadtEntrySelfTest (
  VOID
  );

/**
  TRUE if the firmware publishes an INTEL MP TABLE (Bochs ROM-BIOS and
  SeaBIOS do) with a *usable* IO-APIC entry.

  Linux 6.10 skips the MP table entirely when both acpi_lapic and acpi_ioapic
  are set (mpparse_get_smp_config), so on such a firmware the x2APIC-only MADT
  must keep a disabled IO-APIC entry (address 0, which mp_register_ioapic
  rejects) to keep acpi_ioapic=1.  Otherwise the MPS fallback re-registers the
  IO-APIC from the ROM-resident MP table - which cannot be patched - and
  setup_IO_APIC() BUG_ONs on the x2APIC + IO-APIC combination.
**/
BOOLEAN
Sse42HvMpTableHasIoApic (
  VOID
  );


#endif
