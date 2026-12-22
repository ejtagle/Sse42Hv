# 32-bit boot protocol loader: implemented, stops in the mode switch

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What works (measured)

```
[SELFTEST] bzImage: setup=0x5000 kernel=0x721200 entry=0x100000 initrd=0x1186fee
[SELFTEST] bzImage: pref=0x1000000 placed at 0x3c800000
[SELFTEST] bzImage: booting via the 32-bit boot protocol
[SELFTEST] ExitBootServices done
```

In order:

1. the bzImage setup header is parsed (setup size, protected-mode size, entry);
2. reserved memory is allocated for `boot_params` (0x10000), the command line
   (0x20000), the stack (0x30000) and the kernel, preferring the image's
   `pref_address` and falling back to any 2 MB-aligned region below 1 GB;
3. `boot_params` is built: `cmd_line_ptr`, `ramdisk_image`/`ramdisk_size`,
   `code32_start`, and **`pref_address` rewritten to the actual placement** (the
   image's own 0x1000000 is owned by this firmware, so letting the decompressor
   relocate there was a collision waiting to happen);
4. `ExitBootServices` completes (with memory-map retries);
5. control enters `BootProtocolAsm.S`, which drops from long mode to 32-bit
   protected mode with paging off and jumps to the kernel with `%esi` pointing
   at `boot_params`.

The EFI stub, `SetVirtualAddressMap` and the firmware's image placement are no
longer in the path at all.

## Where it stops

```
!!!! X64 Exception Type - 0D(#GP - General Protection)  CPU Apic ID - 00000000 !!!!
```

A general-protection fault inside the mode switch.  The first suspect is already
fixed (EFER.LME may only be cleared while paging is off - the trampoline cleared
it before CR0.PG, which is illegal; the order is now PG then LME and the fault
moved from none to a clean #GP that is clearly attributable to this code).

## Next step, precise

Instrument the trampoline: write a byte to the serial port (0x3F8) after each
stage - after `lgdt`, after the far return into compatibility mode, after
clearing PG, after clearing LME, after loading the data segments, before the
final `jmp`.  The last byte that appears names the faulting instruction, and
each is a one-line change in `BootProtocolAsm.S`.

Candidates, in order:

1. the far return that switches to the 32-bit code segment (descriptor or RIP
   width issue in long mode);
2. `mov %cr0` with PG clear while a 64-bit code segment was still active;
3. `wrmsr` of EFER (LME clear) - only legal when PG=0, and only on some models
   while the code segment is 32-bit;
4. the final `jmp` to the entry (wrong address or wrong segment state).

## Repo

```
284a9a9 harness: 32-bit boot protocol loader (replaces the EFI stub path for bzImages)
2ff6625 apic: per-CPU APIC_BASE shadow seeded from the live MSR (BSP flag was always 0)
254330b harness: version the OVMF test loader; fix its two blind paths
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (...)
```
