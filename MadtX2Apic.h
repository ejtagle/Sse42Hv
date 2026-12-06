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
