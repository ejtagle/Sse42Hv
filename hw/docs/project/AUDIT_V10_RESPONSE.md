# Response to the v10 audit

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Driver 155,328 bytes, HEAD `eb2555d`.  Fixed below; the open list is recorded at the
end so the next pass starts from it.

## Fixed in this pass

| item | fix |
|---|---|
| x2APIC LDR encoding | now `((id >> 4) << 16) \| (1 << (id & 0xF))`, so logical id 0 reads `0x00000001`, not `0x01000000` |
| VM86 IN/OUT lengths | `E4-E7` take an imm8 port (2 bytes), `EC-EF` use DX (1 byte); the `(opcode & 1)` rule landed RIP mid-instruction for E4, E6, ED, EF |
| LMSW real `GUEST_CR0` | uses the same qualification-derived value as the read shadow; it had still been taking a GPR |
| FS/GS access rights | `0xF3` like the other four segments - Bochs compares the whole AR word |
| `SSE42HV_SIPI_VM86` | back to 0; the macro said 1 while the comment said "off by default" |

Confirmed from the new kernel config: `CONFIG_X86_X2APIC=y` (in addition to
`CONFIG_SMP=y`), so the x2APIC path is now testable on Linux.

## Measured with the x2APIC kernel (MADT rewrite on)

ACPI still fails before the MADT is read:

```
[SELFTEST] acpi rsdp -> 0x000000003fb7e000   rsdp rev=0  (ACPI 1.0, RSDT only)
[    0.801704] ACPI: Early table checksum verification disabled
[    5.407772] APIC: ACPI MADT or MP tables are not detected
[    5.778866] smpboot: SMP disabled
[    5.824353] ACPI: Interpreter disabled.
```

So a valid, checksummed ACPI 1.0 RSDP is delivered and the kernel still disables the
interpreter - the failure is in table discovery, not in table contents and not in
our rewrite (proven earlier by disabling it).

## Next experiment, precise

Pass the RSDP on the kernel command line as well: `acpi_rsdp=0x3fb7e000`.  That is a
documented parameter and separates "the kernel ignores `boot_params.hdr.acpi_rsdp_addr`"
from "the tables it finds are unusable".  One OVMF rebuild, one run.

If `acpi_rsdp=` works, the bug is in how we set the boot_params field (offset or
timing).  If it does not, the next step is to print the RSDT entry signatures from
the loader - the instrumentation exists but needs a single anchored edit inside the
`if (Rsdp != 0)` branch, which three attempts failed to achieve.

## Open, in the order I will take them

1. Dedicated 4-entry PDPT below 4 GB with only the Present bit, used for the PAE
   CR3 in both the VM86 and shadow-paging paths (PDPTE bit 1 is reserved).
2. `MOV r, CR0` (`0F 20`) in the VM86 decoder - the Win11 stub reads CR0 before it
   writes it.
3. Rebuild segments when leaving VM86: clearing `RFLAGS.VM` leaves CS with a data
   type, and Bochs requires a code type for the next entry.
4. Explicit `PCD|PWT` mapping for `0xE0000000-0xFFFFFFFF` instead of trusting the
   firmware MTRRs.
5. Cache the CPU index per exit (`VmxGetCurrentCpuIndex` executes CPUID and now runs
   several times per exit).
6. Give `VmxPrepareGuestEntryMode` its callers, or delete it.
7. ICR INIT/SIPI delivery-mode logic; MP Services fallback; NMI in root; the FPU
   save/restore; launching only at ExitBootServices.
