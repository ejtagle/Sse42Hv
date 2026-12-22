# Methodology correction: my timeouts were the "hang"

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


You were right: I was calling `taskkill` after 200-240 s of wall clock and then
reading the last line as a hang.  With a 18-minute run the picture changes.

## What a long run actually shows

```
[    0.410734] Kernel/User page tables isolation: disabled on command line.
   (+3 min): 96 lines
   (+6 min): 96 lines
   (+9 min): 96 lines
   (+12 min): 96 lines
   (+15 min): 2650 lines   <- the machine has reset and is booting again
   (+18 min): 5520 lines   <- several more cycles
```

So the kernel does not hang forever: it spins for something over 12 minutes on
this machine model and then **triple-faults and resets**.  The cycle repeats.  My
earlier "it stops at 0.41 s" was an artefact of killing the process too early.

Two things follow:

* the guest kernel is *very* slow here (0.41 s of kernel time in ~3 min of wall
  time, i.e. roughly 400-500x slower than native), so any timeout needs to be in
  tens of minutes, never a couple of minutes;
* there is a real crash, not just slowness, and it happens with **and without**
  the hypervisor - the control run (no hypervisor at all) also stopped at
  0.4128 s and produced nothing further.

## Second kernel for comparison

`CorePure64-17.1` through the same loader (64-bit entry, quiet driver) produces
**no kernel output at all** in 10 minutes - 5520 lines of boot cycles and no
`Linux version`.  LifeboatLinux is much further along, so it stays the primary
vehicle.

## Next: a debugger build of Bochs

The decisive tool is the one you suggested.  This tree is the full Bochs source
and it ships a VS2019 solution:

```
edkenv/Bochs/bochs/vs2019/bochs.sln
edkenv/Bochs/bochs/build/win32/vs2019-workspace/vs2019/bochs.sln
```

and MSVC is already available (EDK2 builds use it).  Plan:

1. Build the solution with the **debugger** configuration (`BX_DEBUGGER`), which
   adds the internal debugger to the binary; the current `obj-release/bochs.exe`
   is a 2.4 MB non-debugger build with no debugger strings at all.
2. Drive it non-interactively: break in after the kernel reaches the spin
   (either `c <count>` for a large instruction count, or a magic-break write),
   then `reg`, `x /16i $rip`, `info tab`, and walk the stack.
3. With the RIP in hand, map it against the 6.10.14 sources - `paging_init()` /
   `free_area_init()` are the prime suspects given the last successful print.

That turns "it spins somewhere for twelve minutes" into "it spins here", which is
the only way to tell a VMM bug from a machine-model bug - and the control run
already tells us it is the latter, since it happens with our code completely out
of the picture.
