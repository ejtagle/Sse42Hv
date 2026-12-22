# SIPI exits are not modelled by Bochs: entry-park cannot work in the emulator

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The measurements

```
[Sse42Hv] S3 entry: AP 1 (APIC 1) did not park
[Sse42Hv] S3 entry: 0/1 AP(s) parked

[Sse42Hv] S3 resume: AP 1 flag before wait = 0 (slot=0xF000)
[Sse42Hv] S3 resume: 1/1 AP(s) parked under the hypervisor
```

and, across the whole run, **no `SIPI exit on cpu` line at all** - the
unconditional log added at the top of `HandleSipi()` never fired.

## What that means

* **At S3 entry the AP is a VMX guest.**  A SIPI delivered to a CPU in VMX
  non-root must cause a VM exit (reason 4) and reach `HandleSipi`.  Bochs does
  not model that exit, so the AP never sees the SIPI, the park stub never runs,
  and the flag stays 0 - hence `0/1 parked`.
* **At S3 resume the AP is bare metal again** (the S3 reset reset every CPU).
  The same SIPI is then delivered natively by the LAPIC: the CPU starts at the
  SIPI vector in real mode with no VMX involved, the park stub runs its
  VMXON/VMLAUNCH, and the flag appears.  The new log proves it is not stale
  state: it reads **0 before the wait** and is set during it, so
  `1/1 AP(s) parked` at resume is genuine.

So the two contradictory counts were both correct: the park works where the SIPI
is delivered to a non-VMX CPU, and fails where it would need a SIPI VM exit.

## Is the driver wrong?

Not on the evidence available.  On real hardware a SIPI to a CPU in VMX non-root
does cause a VM exit (SDM: exit reason 4), so `HandleInit`/`HandleSipi` would
run and the entry park should behave like the resume park.  This rig simply
cannot exercise that exit.

That is now the limiting factor for this specific test - and it is an emulator
gap, not a hypervisor defect.  Two ways forward:

1. **Accept and document**: the entry park is exercised only at resume in this
   rig; on hardware it should work, but it is unproven.  S3 still completes
   because the sleep transition resets every CPU.
2. **Remove the dependency**: instead of relying on SIPI delivery, have the BSP
   write each AP's park VMCS state directly (the AP is stopped by then for the
   duration of the sleep) - no IPI round trip needed at all.  That removes an
   unproven path from the critical sequence.

## Also learned

The ICR encoding bug fixed in the previous step is confirmed working: the INIT
IPI now produces `AP 1: INIT exit`, so INIT delivery and `HandleInit` are
verified.  Only the SIPI-exit leg is missing.
