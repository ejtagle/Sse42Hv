# Debugger-enabled Bochs built; why it needs a smarter break

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Done this turn

* Built Bochs from source with MSVC (VS2019 solution, x64 Release):
  `Bochs 3.1.devel (local MSVC build)`, 2,455,552 bytes, with `BX_DEBUGGER 1`
  and `BX_DISASM 1` in `build/win32/config.h`.  The binary now contains
  `breakpoint`, `disassemble`, `Next at t=` - the debugger is in.
* Only `bxhub` (an unrelated helper) fails to link; `bochs.exe` is produced.
* Speed experiment: raising `ips` from 50M to 400M cut the time to reach the
  stall from ~3 min to ~2 min, and the guest's own timestamp changed
  (0.41 s -> 0.12 s), but the stall is at the **same kernel message** either way.
  So it is a genuine spin/crash, not slowness.

## Why the naive break fails

An rc script needs `c <count>`; the kernel reaches the spin after roughly
2 minutes at 400 MIPS, i.e. tens of billions of instructions, and the debugger
build runs slower still.  A 4 G-instruction count (15 min) lands *before* the
kernel even starts.  So breaking in by instruction count is not practical.

## The right tool: the VMX preemption timer

Bochs advertises the preemption timer (`BX_SUPPORT_VMX >= 2`), Pin-based
control bit 6.  If our driver enables it and arms the guest timer with a small
value, the CPU exits periodically **even with interrupts disabled** - which is
exactly the situation in this spin.  Each expiry is exit reason 52
(`VMX_EXIT_PREEMPTION_TIMER`); logging `GUEST_RIP` there samples the spin.

That is a small, well-contained addition to the driver (enable the pin-based
control, write `VMCS_GUEST_PREEMPTION_TIMER` = e.g. 500000, handle reason 52 by
logging RIP and re-arming), and it doubles as a general watchdog: any future
"it stopped" becomes "it spent N exits at these RIPs".

Order of work:

1. Enable `PIN_PREEMPTION_TIMER` in `VmxSetupVmcsControls` (guarded by the
   capability MSR - if the CPU does not allow it, log and continue).
2. Arm the timer only after ExitBootServices, so it cannot flood during boot.
3. On reason 52: increment a per-RIP histogram (RIP >> 4) and log the top entries
   every N exits; do not advance RIP (the timer is not an instruction).
4. Boot LifeboatLinux and read the histogram: the spin location falls out.

## Meanwhile, unprompted but useful

`obj-release/bochs.exe` is now a debugger build, so future work can use
`-rc <file>` with breakpoints on kernel addresses once we know them, and the
magic break (`magic_break: enabled=1`, guest writes port 0x8A00) is available for
guest-triggered breaks - e.g. a patched loader can break right before jumping to
the kernel.
