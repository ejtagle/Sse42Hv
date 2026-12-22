# Linux boots under the hypervisor (LifeboatLinux.efi)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Milestone

Booting the supplied `LifeboatLinux.efi` through the test loader - with the
hypervisor armed at ExitBootServices - the kernel starts and runs:

```
[SELFTEST] bzImage:  setup=0x5000 kernel=0x211f400 entry=0x100000
[SELFTEST] bzImage:  entering the 64-bit entry point (paging stays on)
[    0.000000] Linux version 6.10.14 (hchinchilla@archer) (gcc 14.2.1) #2 SMP PREEMPT_DYNAMIC
[    0.000000] Command line: console=ttyS0,115200n8 console=tty0 ignore_loglevel earlycon=...
[    0.000000] NX (Execute Disable) protection: active
[    0.125474] MTRR map: 2 entries (2 fixed + 0 variable; max 18), built from 8 variable MTRRs
[    0.142478] x86/PAT: Configuration [0-7]: WB  WC  UC- UC  WB  WP  UC- WT
[    0.159147] last_pfn = 0x100000 max_arch_pfn = 0x400000000
[    0.413068] Kernel/User page tables isolation: disabled on command line.
```

This is the first time the guest kernel runs *as a VMX guest* on this rig through
its own 64-bit entry, with paging on - no mode switch, no paging wall.

Notes:

* `LifeboatLinux.efi` embeds a bzImage; the loader finds it and uses the 64-bit
  entry (`XLF_KERNEL_64` is set in its setup header).
* The MADT rewrite is **not** involved in the stall: disabling it entirely gives
  the identical stop at 0.413 s.
* Production log level (`PcdDebugPrintErrorLevel = 0x80000000`) makes the kernel
  console clean; verbose level interleaves driver DEBUG with kernel output and
  garbles it.

## Where it stops

The last kernel message is `Kernel/User page tables isolation: disabled` at
0.413 s, and after it **the hypervisor records no VM exits at all** during the
remaining ~200 s of wall time.

That signature matters: the guest is not faulting, not trapping, and not
executing a privileged instruction - it is spinning in guest code with interrupts
disabled (otherwise the timer would exit).  The next kernel steps after that
message are `paging_init()`/`free_area_init()` and the ACPI/APIC probes.

## Next diagnostic (in order)

1. **RIP sampling with the VMX preemption timer.**  Penryn supports it (pin-based
   control bit 6), it exits periodically, and it works with interrupts off.  Point
   it at a small value and log RIP on each expiry: the spin location falls out
   immediately.
2. If the timer is unavailable in this VMX model, use Bochs' own debugger (`obj-release`
   build) with `BX_KEYINJECT` to break in and dump RIP.
3. Once the RIP is known, map it against the LifeboatLinux vmlinux (the user has
   the kernel source and the build is a stock 6.10.14 defconfig - symbols can be
   recovered from the image's kallsyms).

## Corrections to earlier notes

* The `0F(Reserved)` exception dump is **intermittent** (one run in three) and
  never appears in our injection log, whose only vectors are `0x20` (timer).  It
  is not on the critical path for the Linux boot, which proceeds past that point
  in runs where it happens at all.
* Non-ASCII characters are gone from the sources (827,981 bytes removed), and the
  driver is 152,288 bytes at verbose level, 150,656 at production level.
