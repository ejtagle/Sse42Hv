# Milestone: ACPI, two CPUs, and userspace - all under the hypervisor

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Commits `27828b0` (RSDP on the command line) and `860fd45` (PAE PDPT, UC window,
VM86 MOV r,CR0, segment rebuild, entry-mode caller).

## The measured run

```
[SELFTEST] cmdline -> ... memblock=debug acpi_rsdp=0000000003fb7e000
ACPI: RSDP 0x3FB7E000 (v00 BOCHS)
ACPI: RSDT / FACP / DSDT / FACS parsed
ACPI: LAPIC_NMI (acpi_id[0xff] dfl dfl lint[0x1])        <- our type-10 record
IOAPIC[0]: apic_id 2, version 17, address 0xfec00000, GSI 0-23
setup_percpu: NR_CPUS:64 nr_cpumask_bits:2 nr_cpu_ids:2
smp: Brought up 1 node, 2 CPUs
smpboot: Total of 2 processors activated (1599.50 BogoMIPS)
ACPI: Interpreter enabled
ACPI: Using IOAPIC for interrupt routing
Run /init as init process
```

Two emulated Penryn cores, real ACPI, IOAPIC interrupt routing, and userspace
running on top - with the driver virtualising from ExitBootServices onward.

## Why ACPI was the last blocker

`boot_params.acpi_rsdp_addr` (offset 0x70) is set correctly, but this kernel ignores
it: with only that field, ACPI reports "Interpreter disabled" and SMP stays at one
CPU.  The documented `acpi_rsdp=` command-line parameter does work, so the loader
now appends it, built from the address `FindRsdp` returned (EFI configuration table
first, checksummed low-memory scan as fallback).

That single change turned three separate failures green: ACPI parsing, SMP bring-up,
and IOAPIC routing.

## What this run exercises

* the e820 fix (page tables allocate inside real RAM)
* RSDP hand-off and ACPI table parsing
* the interpreter-based AP bring-up (VM86 is off, so this is the 16-bit interpreter)
* the CR0.PG ownership work and per-CPU APIC_BASE shadowing
* the MADT rewrite: the `LAPIC_NMI ... lint[0x1]` line is our converted type-10 record
* the emulation paths under sustained userspace load afterwards

## Remaining

* x2APIC activation is not observed in the log even with the type-9 rewrite and an
  x2APIC-capable kernel; worth confirming whether the kernel chooses x2APIC here and
  if not, why (it may require `CONFIG_X86_X2APIC` plus a MADT without type-0 entries,
  which is what the rewrite produces - so this needs one verbose run).
* VM86 AP launch is still off; the interpreter path above is what works today.
* ICR INIT/SIPI delivery modes, MP Services fallback, NMI in root, FPU save/restore,
  launching only at ExitBootServices.
