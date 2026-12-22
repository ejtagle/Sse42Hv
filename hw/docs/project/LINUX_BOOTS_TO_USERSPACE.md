# Linux boots to userspace under the hypervisor

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Commit `be8c880`.  With 1 GB of RAM, two emulated Penryn cores, and the driver
virtualising the machine from ExitBootServices onward, the LifeboatLinux kernel
runs to a userspace init.

## The bug that cost the most time

The loader zeroed `boot_params` and never supplied a memory map.  A kernel entered
in protected/long mode cannot call `int 15h` to ask the firmware, so it had no
usable description of memory, and its page-table allocator wandered into
impossible physical addresses.  The last thing it printed before going quiet was

```
memblock_phys_alloc_range: 2097152 bytes align=0x200000 from=0x100000 max_addr=0x4000000ff000  init_mem_mapping+0x1aa
memblock_phys_alloc_range: 4096 bytes align=0x1000 from=0x3ffe0000000 max_addr=0x4000000000  alloc_low_pages+0x139
memblock_reserve: [0x000003fffffff000-0x000003ffffffffff]  memblock_alloc_range_nid+0x83
```

`0x3fffffff000` is about 4 TB - far beyond the machine.  The kernel was mapping
page tables into nothing and then spinning.

**Why it looked like a machine-model problem:** the control run with the hypervisor
*absent* stalled at the same place.  That ruled out the VMM but not the loader, and
the loader is shared by both runs.  The `memblock=debug` output is what finally
located it, so keeping that option available was worth more than any debugger
session here.

## The fix

`BuildE820` converts the EFI memory map into `boot_params.e820_table` (offset
0x2D0, 20-byte entries, `e820_entries` at 0x1E8) immediately before
`ExitBootServices` - the only place `GetMemoryMap` still works and the same call
whose map key `ExitBootServices` needs.  EFI types map to e820
usable/reclaimable/NVS/reserved; anything at or above 4 GB is dropped and regions
straddling 4 GB are clipped.

## Measured result

```
[SELFTEST] e820: 0x57 entries from the EFI memory map
[    0.000000] BIOS-e820: [mem 0x0000000000000000-0x000000000000ffff] usable
...
[    5.771061] ACPI: Interpreter disabled.
[    5.811171] PCI: Probing PCI hardware
[   12.828657] Freeing unused kernel image (initmem) memory: 26252K
[   13.247260] x86/mm: Checked W+X mappings: passed, no W+X pages found.
[   13.247340] Run /init as init process
[   13.295460] fstabinfo (58) used greatest stack depth: 13560 bytes left
[   21.960106] openrc (53) used greatest stack depth: 13320 bytes left
[   22.498930] random: crng init done
```

openrc is Alpine's init system, so this is userspace, not just late kernel init.

## What this validates

Everything the audit was about is now on a path that actually runs: the emulated
CPUID and the #UD trap, MSR emulation (the DRBG, APIC, EFER), the shadow paging
machinery (not needed by this kernel, but compiled and inert), the MADT rewrite
(now found and self-verified), and the ACPI/wake logic.

## Next

* Boot the same image with the **hypervisor's own console output quiet** and let it
  reach a shell, then run something that exercises SSE4.2/POPCNT emulation in
  userspace.
* Then the Windows path, which was the original goal.
