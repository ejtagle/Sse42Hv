# A real bug found by tracing: IA32_APIC_BASE never reported the BSP

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## How it surfaced

With `DEBUG_VERBOSE` on and the opcode bytes added to the unhandled-instruction
log, the TinyCore run produced 36k lines - and no unhandled instruction at all.
Instead the trace showed one MSR dominating:

```
RDMSR 0x0000001B (APIC_BASE) -> 0x00000000FEE00800 (intercept shadow)
... 469 of these in the last 5000 lines ...
```

`0xFEE00800` has bit 11 (global enable) set and **bit 8 (BSP) clear**.  It was one
hardcoded constant returned for every CPU.

## Why that is fatal

`IA32_APIC_BASE[8]` is how a guest asks "is this processor the bootstrap
processor?".  With it clear on *every* CPU, no processor is the BSP.  OVMF's own
firmware code makes that test, which is exactly why the guest was sitting inside
firmware services looping on that MSR instead of getting on with the boot.

## The fix (commit 2ff6625)

* the shadow is now per-CPU (`mApicBaseMsr[SSE42HV_MAX_VCPU]`);
* on first read it is seeded from the **live** MSR, which carries the correct BSP
  flag and the real base the firmware chose;
* writes preserve base + the three software bits, per CPU.

Measured after the fix:

```
RDMSR 0x1B -> 0xFEE00900      (bit 8 now set on the BSP)
```

The firmware loop is gone.

## What is still true

* The guest still triple-faults, and now does so quickly enough that the run
  shows repeated `ReadyToBoot: booting the injected kernel` lines (our 8042
  reset handler rebooting the machine each time).
* Still **no** `#UD on unhandled insn` - our emulation is not the thing failing.
* No kernel output yet.

## Repo

```
2ff6625 apic: per-CPU APIC_BASE shadow seeded from the live MSR (BSP flag was always 0)
254330b harness: version the OVMF test loader; fix its two blind paths
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (...)
```

## Next

The trace is now informative enough to follow a single boot to the death: with
the BSP loop gone, capture the last ~50 exits and the last MSR/IO accesses before
the triple fault.  That is a much smaller window than before, because the guest
is no longer stuck in firmware.
