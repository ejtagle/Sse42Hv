# Round 2: what closed, what the last runs showed, what is left

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Closed in this round

| item | result |
|---|---|
| ACPI parsing | **the kernel ignores `boot_params.acpi_rsdp_addr` (0x70)** but honours the command-line `acpi_rsdp=`; the loader now builds that parameter from the address `FindRsdp` returned |
| SMP | **two CPUs come up**: `smp: Brought up 1 node, 2 CPUs`, 1599 BogoMIPS |
| IOAPIC routing | `ACPI: Using IOAPIC for interrupt routing` |
| userspace | `Run /init as init process`, openrc and friends run |
| PAE PDPT | dedicated 4-entry Present-only table below 4 GB, used by the VM86 and shadow-paging CR3s |
| UC device window | `0xE0000000-0xFFFFFFFF` mapped `PCD|PWT` explicitly |
| VM86 `MOV r,CR0` | implemented - the Windows stub reads CR0 before writing it |
| VM86 exit | segments rebuilt (CS code type, others data) when leaving VM86 |
| `VmxPrepareGuestEntryMode` | now called from the resume tail |
| LDR, IN/OUT lengths, LMSW real CR0, FS/GS AR | fixed |
| corrupted token | `ret5rn` in Emulator.c from an old bulk edit; scanned for others, none |

## What the verbose run confirmed

```
[Sse42Hv] x2APIC self-test OK: tpr=0x20 ldr=0x1 svr=0x10F isr=0x0 id=0
[Sse42Hv] MADT locate: rsdp=3FB7E014 sdt=3FB7D0E8 entries=4 size=8
[Sse42Hv] MADT built: 2 type-9, 0 type-0, length 0x78
[Sse42Hv] MADT rewritten: 3 entries converted (type-0 APIC -> type-9, type-4 NMI -> type-10)
[Sse42Hv] MADT verify: 2 local x2APIC entries, 0 local APIC entries
[    6.555680] smp: Brought up 1 node, 2 CPUs
```

`ldr=0x1` is the new x2APIC LDR encoding working (logical id 0).  The rewrite runs,
verifies, and the kernel parses it - the `LAPIC_NMI ... lint[0x1]` line in the
kernel log is our converted type-10 record.

## Still open

1. **x2APIC activation**: with a type-9-only MADT, `CONFIG_X86_X2APIC=y` and
   CPUID.1:ECX[21] set, the kernel still does not print an x2APIC activation line.
   Next: log the guest's CPUID leaf 1 ECX and the MADT bytes as the kernel sees
   them, or check whether the kernel needs `x2apic_phys`/`intremap` conditions.
2. **ICR INIT/SIPI virtualisation**: the delivery-mode logic is not in yet (two
   attempts missed their anchor).  The design is settled: do not forward modes 5/6,
   park or wake the target ourselves, and let the existing SIPI interpreter run on
   the target CPU.
3. **MP Services fallback** and a UP mode for platforms without MP services.
4. **NMI in root** currently parks the machine; needs a post-mortem path.
5. **FPU save/restore** around root-mode code (conceptually odd, currently harmless).
6. **Launch only at ExitBootServices** - a design risk to revisit for HVM-style
   hand-off.
