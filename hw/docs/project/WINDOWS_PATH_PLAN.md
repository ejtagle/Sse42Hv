# From here to Windows

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Where we are

Linux boots to userspace under the hypervisor (commit `be8c880`): 1 GB RAM, two
emulated Penryn cores, the driver virtualising from ExitBootServices onward.  The
stall that blocked this for so long was ours - `boot_params.e820_table` was never
filled, so the kernel's page-table allocator wandered into ~4 TB of nonexistent
memory.  `memblock=debug` located it; no debugger was needed in the end.

That matters for the Windows plan because the same loader path and the same
VMX/emulation stack now demonstrably work end to end.

## Windows plan

1. **Chain-load WinPE's bootx64.efi through the loader.**  The loader already has a
   `LoadImage`/`StartImage` path for non-kernel payloads, the driver arms at the
   `ExitBootServices` that `winload` performs, and the ISO must be attached as a CD
   so bootmgr can read `sources/boot.wim`.
2. **Extract `EFI/Boot/bootx64.efi` from the ISO.**  The existing ISO9660 walker in
   `tools/tc_iso_container.py` works for TinyCore but returned nothing for this
   image, so it needs fixing (or a simpler raw scan for the `BOOTX64` directory
   record and its extent).
3. **Baseline first**: boot the ISO directly from the firmware (El Torito) with no
   hypervisor, to prove the Bochs CD setup and that WinPE reaches its shell.  Then
   add the loader, then the driver.
4. Expect it to be slow: WinPE in Bochs is likely tens of minutes per attempt, so
   each experiment should be launched as a background job with a long window.

## What will bite, in order

* **SMP**: WinPE alone runs single-core; the bugchecks arrive when multiple cores
  start.  The AP path is still the least-validated code (VM86 launch exists but has
  never been exercised by a real SIPI).
* **x2APIC**: the MADT now really forces type-9 entries, so Windows will enter
  x2APIC mode.  The emulation is per-CPU and self-tested, but this is the first
  guest that will use it in anger.
* **Emulated instruction coverage**: SSE4.1 gaps are dead code on this CPU (native),
  but POPCNT/SSE4.2 emulation now runs real userspace code - worth an explicit
  userspace test (`grep`, `cksum`) before trusting it under Windows.
* **Timing**: any timeout in the driver or in Windows' watchdog paths is measured
  against an emulator running two orders of magnitude slower than the real thing.
