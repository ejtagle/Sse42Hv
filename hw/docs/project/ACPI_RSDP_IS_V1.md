# The RSDP we pass is ACPI 1.0 (RSDT only) - and that is the next thread

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Measured

The loader's validation (now reverted, output captured) printed:

```
[SELFTEST] acpi rsdp -> 0x000000003fb7e000
[SELFTEST] rsdp rev=0x0000000000000000 xsdt=0x0000000000000000
```

So the RSDP at `0x3fb7e000` is **revision 0**, i.e. an ACPI 1.0 RSDP: it has no
XSDT pointer at offset 24, only an **RSDT** pointer at offset 16.  My validation
code only looked at the XSDT, which is why it printed zeros - the value is not
missing, it is simply not there in this revision.

The kernel follows the RSDT in that case, and still reports

```
APIC: ACPI MADT or MP tables are not detected
```

so either the RSDT has no MADT entry, or the entry points at memory the kernel
cannot read (for example a table above 4 GB).

## Note for the MADT rewrite

The driver's `MadtFindRsdp`/`MadtLocate` already handle both revisions (`Rsdp[15] >= 2`
selects XSDT, else RSDT), which is why the driver found and rewrote the MADT.  The
kernel is the one that comes up empty, so the difference to explain is between the
two readers, not in the tables' existence.

## Next step, precise

Print the RSDT's entry signatures from the loader: read the SDT at `Rsdp+16`, check
its length and checksum, then print up to eight 4-byte entry signatures (addresses
of the FADT, MADT, etc.).  That answers in one run whether a MADT is present in the
RSDT and where it lives.

Implementation note: this must be a single anchored edit inside the
`if (Rsdp != 0)` branch - three attempts this pass landed outside it or left
remnants referencing a removed local.  The tree is now clean (harness reverted to
HEAD), so the next attempt starts from a known state.
