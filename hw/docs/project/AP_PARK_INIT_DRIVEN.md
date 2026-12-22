# AP park reworked: driven by the INIT exit, no SIPI dependency

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Why rework it

A SIPI delivered to a CPU in VMX non-root must cause a VM exit (reason 4).  The
emulator this rig runs on does not model that exit, so a SIPI-based park can
never complete there - every attempt ended in `0/1 AP(s) parked` even after the
ICR encoding was fixed and INIT delivery was proven.

The fix is to stop needing the SIPI at all.  The AP is in VMX **root** while it
handles its INIT exit, so it can do the whole park itself:

* write the park flag the BSP polls (plain memory, root can write it);
* put its guest into the **HLT activity state** so it executes nothing more.

## Implementation

* `VMX_CPU_CONTEXT.ParkRequested` - the BSP sets it before INIT-ing an AP.
* `S3PerformArmedSleep()` sets the flag, clears the park byte, sends **only
  INIT** and waits for the flag.
* `HandleInit()` (on the AP): if `ParkRequested` is set, it writes the flag,
  clears the request, sets `GUEST_ACTIVITY_STATE = HLT` and resumes.

Normal INIT handling (an OS bringing APs up with INIT-SIPI-SIPI) is untouched:
the park branch only runs when the BSP explicitly requested it.

## Result

Both CPUs write to COM1 concurrently, so the serial log interleaves their
lines.  De-interleaved, the entry park block reads:

```
[AP 1] INIT exit (park slot=1)
[AP 1] parked on INIT (flag set, HLT activity state)
[BSP ] S3 entry: 1/1 AP(s) parked
[BSP ] S3 entry: BSP VMX off, issuing real sleep OUT 0x2400 -> port 0xB004
```

and the resume path finds the flag already set:

```
[BSP ] S3 resume: AP 1 flag before wait = 1 (slot=0xF000)
[BSP ] S3 resume: 1/1 AP(s) parked under the hypervisor
```

So the park now completes on the entry path - the last unexercised S3 branch -
with no dependence on emulator support for SIPI exits.

## Notes

* The interleaving is cosmetic: the driver's serial output has no inter-CPU
  lock.  For a rig it is fine; worth adding a spin lock if the logs ever need to
  be machine-parsed.
* The resume path still uses INIT-SIPI-SIPI and works there (the AP is bare
  metal after the S3 reset, so the SIPI needs no VM exit).  It could be migrated
  to the same INIT-driven scheme for symmetry, but there is no need.
* On real hardware the original SIPI design would also have worked; the INIT
  scheme is strictly simpler and has fewer moving parts, so it is the better
  default.
