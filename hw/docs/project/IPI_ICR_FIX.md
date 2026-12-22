# ICR encoding bug fixed; INIT now reaches the AP, SIPI still does not exit

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The bug

`S3Resume.c` encoded IPIs as

```c
#define IPI_INIT   0x00005000
#define IPI_SIPI(Vector) ((Vector) | 0x00006000)
```

ICR low-half layout (SDM 10.6.1, Table 10-2) puts the delivery mode in
**bits 10:8**: 0 = fixed, 5 = INIT, 6 = SIPI.  `0x5000` and `0x6000` put the
"5"/"6" in bits 14:12 instead, so the target decoded:

* delivery mode **000 (fixed)**,
* level = assert,
* plus the reserved bit 13 (`0x6000`) or the read-only status bit 12
  (`0x5000`),

with **vector 0**.  A fixed-mode IPI with vector 0 to an AP is ignored, which is
exactly why no AP ever took an INIT or SIPI exit - the earlier conclusion that
"the park machinery is broken" was really "we never sent a legal IPI".

Corrected:

```c
#define IPI_INIT            0x00004500              // mode 5<<8 | assert
#define IPI_SIPI(Vector)    ((Vector) | 0x00004600) // mode 6<<8 | assert
```

## Result: INIT arrival proven

```
[Sse42Hv] S3 ENTRY: parking 1 AP(s) before BSP teardown
[Sse42Hv] AP 1: INIT exit (park slot=1)
```

The AP takes the INIT VM exit, so the IPI path (ICR write -> LAPIC delivery ->
target CPU -> VM exit -> `HandleInit`) is now verified end to end.

## What still does not happen: the SIPI

There is no `AP 1: SIPI vector=...` line, so either the SIPI is not delivered or
Bochs does not model a SIPI exit for a CPU in VMX non-root.  The second is
plausible: with no Unrestricted Guest support, a SIPI would drop the AP into
real mode inside the guest, which VMX cannot enter on this hardware class - the
driver's whole SIPI design exists because of that (it emulates the real-mode
trampoline in software, `Sipi.c`).

Consequence: the park completes at INIT only in the sense that the AP stops
taking work; the park stub never runs, so the park flag is not set on the entry
path.

## Inconsistency to resolve

The resume path reports

```
[Sse42Hv] S3 resume: 1/1 AP(s) parked under the hypervisor
```

while the entry path reports `0/1`.  Since the park slot lives in RAM that S3
preserves, the flag may simply be stale (or the resume-side check is not
equivalent to the entry-side one).  That needs a look before either number is
trusted.

## Status

* ICR encoding: **fixed and proven** (INIT arrives).
* AP park at S3 entry: still incomplete - the SIPI path does not run in this
  emulator.
* S3 cycle itself: still completes; the sleep transition resets every CPU
  anyway, so the park is a robustness measure rather than a functional
  requirement for the cycle.
* The resume-side "1/1 parked" claim: unverified, possibly stale state.
