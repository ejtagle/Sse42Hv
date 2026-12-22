# Progress: MADT now exercised, host map WB, and what is left

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver builds (154,752 bytes) and the rig confirms: kernel reaches 0.1203 s, no
exception dumps, MADT rewritten and verified.

## Closed in this pass

| item | result |
|---|---|
| MADT discovery | the rewrite never ran - the RSDP was not in the EFI configuration table.  `MadtFindRsdp` now falls back to scanning `0xE0000-0xFFFFF` for "RSD PTR " with a checksum check |
| MADT verified on a real path | `MADT locate: rsdp=... sdt=... entries=4 size=8`, `MADT built: 2 type-9, 0 type-0`, `MADT verify: 2 local x2APIC entries, 0 local APIC entries` |
| the 3-vs-2 discrepancy | not a table bug: the counter also counts type-4 NMI -> type-10 conversions and this firmware has one, so 2 APIC + 1 NMI = 3.  The rewrite now self-checks the table it built and the message names both kinds |
| host identity map | was UC for all RAM (PWT|PCD on every PDE); now WB, so the exit path is cached.  MMIO stays UC via the MTRRs.  Verified: nothing regressed |
| harness | boots Linux with ACPI/LAPIC/SMP enabled instead of `acpi=off nolapic nosmp`, which is why the MADT bug survived |
| ELF payload | `IsElf64`/`BootVmlinux`: boot a vmlinux directly, no decompression, symbols match |

## Still open

1. **VM86 decoder**: legacy prefixes (`2E:` before `lgdt` is realistic), the 16-bit
   ModRM rm encoding (currently the 32-bit map is used), and IN/OUT/HLT.  The VM86
   path stays compiled out until these are in.
2. **`int n`** in VM86 (BIOS calls), and x2APIC logical-destination translation.
3. **The 0.120 s stall**: machine-model/kernel, reproduces with the hypervisor
   absent; needs the debug vmlinux and a debugger session (see
   `KERNEL_SYMBOLS_AND_DEBUGGER_LIMITS.md` for the payload-loading obstacle).

## Note on editing

Several attempts in this pass failed mechanically (anchors that did not match, a
block inserted inside a function call).  Each was caught by the build and reverted
or repaired, but the lesson is to use one anchored edit per change and rebuild
immediately - which is why the tree is committed in a building state.
