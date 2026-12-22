# The Linux stall is not the hypervisor (control experiment)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The experiment

Same image, same loader, same machine model, two runs:

| run | hypervisor | last kernel message | time |
|---|---|---|---|
| A | armed at EBS | `Kernel/User page tables isolation: disabled on command line.` | 0.4146 s |
| B | **none** (`hv_size = 0`) | same message | 0.4128 s |

Both stall at the identical point, and in both the log then goes quiet for the
remaining ~200 s.

**Conclusion: the stall is not caused by the hypervisor.**  Everything the kernel
does up to and including `pti_init()` runs correctly under VMX, and the VMM is
transparent across that whole path - which is exactly what we wanted to prove
before blaming the VMM for anything later.

A second detail from the control run: without the hypervisor the log also shows

```
[    0.116214] last_pfn = 0x400000ff max_arch_pfn = 0x400000000
```

an obviously bogus pfn (0x400000ff = a 32-bit fragment of a base address) that
does *not* appear under the hypervisor.  So the firmware's e820 differs between
the two runs - worth remembering, but it is not the stall.

## What that redirects

The stall is in the kernel's own early init on this machine model, with or without
us, right after `pti_init()` - i.e. in `paging_init()` / `free_area_init()`.
Since we have the source, the way to progress is now kernel-side, not VMM-side:

1. **Build the same 6.10.14 with a debug print** in `free_area_init()`
   (`pr_info("free_area_init: nid %d start %llx end %llx\n", ...)` on entry and
   exit, plus one in the memblock loops) and boot it.  That localises the loop in
   one run instead of guessing.
2. **Or run with `CONFIG_DEBUG_MEMORY_INIT` / `memblock=debug`**, which prints
   the memory map walk.
3. Rule out a machine-model quirk: the same kernel on a reference VM (or a newer
   Bochs) tells us whether this is Bochs-specific - which matters, because the
   event that matters is real hardware, not this model.

## Notes for the next run

* Build the driver at production log level (`0x80000000`) for kernel-boot tests:
  at verbose level the driver's own output drowns the kernel console and the log
  ends up 20k lines of VMM chatter with the kernel messages buried.
* Keep the loader's command line normal (`console=ttyS0,... earlycon=...`); the
  `acpi=off nolapic nosmp nokaslr` set made no difference to the stall and only
  hides information.
* The 64-bit entry path in the loader is the one to use for 64-bit bzImages; the
  32-bit protocol cannot work on this CPU (documented separately).
