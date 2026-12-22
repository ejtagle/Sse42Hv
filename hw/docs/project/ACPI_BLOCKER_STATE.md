# Current blocker: the guest kernel cannot initialise ACPI

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Linux boots to userspace under the hypervisor (commit `be8c880`), but ACPI does not
initialise, so SMP stays disabled:

```
[SELFTEST] acpi rsdp -> 0x000000003fb7e000
[    0.810608] ACPI: Early table checksum verification disabled
[    5.367666] APIC: ACPI MADT or MP tables are not detected
[    5.725357] smpboot: SMP disabled
[    5.737032] smpboot: Total of 1 processors activated (799.75 BogoMIPS)
```

## Ruled out, each by experiment

| hypothesis | result |
|---|---|
| our MADT x2APIC rewrite corrupts the tables | **no** - disabling it entirely (`MADT_REWRITE_TEST 0`) changes nothing |
| the driver's `\_S3` rename in the live DSDT breaks ACPI | **no** - making `Sse42HvAcpiApplyS3Policy` a no-op changes nothing |
| the RSDP is not passed to the kernel | **was real, now fixed** - `boot_params.hdr.acpi_rsdp_addr` (0x70) is filled from the EFI table or a checksummed low-memory scan, and the kernel receives `0x3fb7e000` |

## Ruled in

The kernel has **no x2APIC support**:

```
# CONFIG_X86_X2APIC is not set
CONFIG_SMP=y
CONFIG_ACPI=y
```

so it can only use type-0 (local APIC) MADT entries.  That matters for policy: our
rewrite emits type-9 only, which is right for Windows and would hide every CPU from
this kernel.  It stays off for the Linux bring-up.

## Next steps, in order

1. **Validate the RSDP/XSDT chain from the loader.**  The instrumentation was
   written but the edit landed outside the block, so it never printed.  What is
   needed: log the RSDP revision, the XSDT address, and the XSDT signature/length/
   checksum sum.  If the XSDT is not checksum-clean or not below 4 GB, that alone
   explains the kernel's failure.
2. **Check what the firmware advertises vs what we pass.**  The kernel trusts
   `acpi_rsdp_addr`; if the firmware's own RSDP is at a different address, compare
   the two.
3. **Try `acpi=force` on the command line** as a one-line experiment - cheap, and it
   separates "ACPI considered disabled" from "tables rejected".
4. Only after ACPI initialises do SMP and x2APIC become testable, and with them the
   POPCNT/SSE4.2 emulation under real userspace load.

## Note on process

Several edits this pass either missed their anchor or landed outside the intended
block and had to be reverted.  Everything committed is in a building state (driver
149,696 bytes with the S3 rename temporarily disabled for testing - that test
returned "no effect", so the no-op should be removed once the ACPI cause is found).
