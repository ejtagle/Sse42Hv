# V54 — MADT type-9 field layout: spec verification

> **Historical record.** This document records the state of the project as of revision V54 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Question raised while merging `v53-audit`: the v53 report says it "corrected"
the Processor Local x2APIC layout to `+4 = x2APIC ID, +8 = flags,
+12 = ACPI Processor UID`, and the merge task asserted the opposite
(`+4 = UID, +8 = x2APIC ID, +12 = flags`, ACPI 6.x).  The two cannot both be
right.

**Verdict: v53 is correct and the merge task's quoted layout is reversed.**
The tree keeps `+4 = x2APIC ID`, `+8 = flags`, `+12 = ACPI Processor UID`.
No revert was made.

## 1. The spec table

ACPI Specification, Version 6.3 (January 2019), Section 5.2.12.12
"Processor Local x2APIC Structure", **Table 5-58** (printed page 161):

| Field             | Byte Length | Byte Offset | Description |
|-------------------|-------------|-------------|-------------|
| Type              | 1           | 0           | 9 – Processor Local x2APIC structure |
| Length            | 1           | 1           | 16 |
| Reserved          | 2           | 2           | Reserved – must be zero |
| **X2APIC ID**     | 4           | **4**       | The processor's local x2APIC ID |
| **Flags**         | 4           | **8**       | Same as Local APIC flags |
| **ACPI Processor UID** | 4      | **12**      | matched against the processor device's `_UID` |

This was extracted from the published PDF (`acpi_spec_6.3_201901.pdf`,
PDF page 214) and is quoted verbatim in `tmp/spec_x2apic_6_3.txt` in the
workspace.  ACPI 6.0 Errata A has the same rows (`Flags` offset 8,
`ACPI Processor UID` offset 12).

The "offset 16 = Clock ID" field in the merge task's quote does not exist in
this structure: it is 16 bytes long (offsets 0..15).  A Clock ID field belongs
to other ACPI tables (e.g. the SRAT x2APIC affinity structure), which is the
likely source of the mix-up.

## 2. Independent cross-checks

| source | layout |
|---|---|
| EDK2 `MdePkg/Include/IndustryStandard/Acpi60.h:490-497` and `Acpi63.h:496-503` | `Type, Length, Reserved[2], X2ApicId, Flags, AcpiProcessorUid` |
| ACPICA `source/include/actbl2.h:1633-1641` (`ACPI_MADT_LOCAL_X2APIC`) | `Header, Reserved, LocalApicId, LapicFlags, Uid` |
| Windows kernel `_PROCLOCALX2APIC` (Vergilius) | `APICID @0x4, Flags @0x8, ACPIProcessorID @0xc` |
| ACPI 6.3 §5.2.12.12 / Table 5-58 | `X2APIC ID @4, Flags @8, UID @12` |

All four agree with v53.  Whatever fixed offsets the pre-v53 code used, it was
not the architecture.

## 3. What v53 actually changed

* `Sse42HvMadtProcessorEntry()` type-9 branch: reads the ID from `+4`
  (was `+8`) and the Enabled bit from the flags dword at `+8` (was `+12`).
* `Sse42HvMadtExposeX2Apic()` emitter: writes `+4 = APIC ID` (source type-0
  `+3`), `+8 = flags` (source type-0 `+4`), `+12 = UID` (source type-0 `+2`).
* `Sse42HvMadtDisableUnvirtualized()`: type-9 reads `+4` / `+8`.
* KAT synthetic records re-ordered to the architectural layout.

Reader and emitter agree, and both match Table 5-58.

## 4. Was the KAT bent to fit the change?

No.  The KAT that existed at `b061390` was itself pinning the wrong layout
(its type-9 record put the UID at `+4` and the ID at `+8`, matching the
pre-v53 code).  v53 changed the code and the KAT together, which is what a
KAT update for a corrected layout looks like.

The updated KAT still distinguishes the fields and would fail on either swap:

* `Type9`: `id = 0x22 @+4`, `flags = 1 @+8`, `uid = 7 @+12`; expects
  `ApicId == 0x22`, enabled — reading `+12` yields 7 and fails.
* `Type9s`: `id = 7 @+4`, `uid = 0x22 @+12`; expects `ApicId == 7` — a reader
  that always takes `+12` fails.
* `Type9d`: `flags = 0 @+8`, `uid = 7 @+12`; expects disabled — reading the
  flags from `+12` yields 7 (enabled) and fails.
* Eight-byte truncation is rejected.

So both the ID and the flags offsets are pinned, with UID ≠ x2APIC ID.

Stale log text inherited from the pre-v53 KAT was corrected in the same
follow-up commit (`MADT_TYPE9_X2APIC_ID (+8)` printed while reading `+4`;
`flags@+12` printed while reading `+8`).

## 5. Consequence for the merge

`v53-audit` was fast-forwarded into `master` unchanged.  The merge audit is
clean; the rebuilt images' KAT reports `167/0` and the type-9 line now reads
`PASS MADT_TYPE9_X2APIC_ID (id@+4, uid@+12)`.
