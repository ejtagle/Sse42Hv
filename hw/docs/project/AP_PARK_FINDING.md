# AP park during S3: the AP never sees the INIT/SIPI exits

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What the run shows

With two CPUs the S3 cycle completes (suspend, wake, firmware resume, hypervisor
re-arm, boot-script replay), but the AP is never parked:

```
[Sse42Hv] VMX initialised on cpu1
[Sse42Hv] all APs launched into VMX non-root
[Sse42Hv] S3 ENTRY: parking 1 AP(s) before BSP teardown
[Sse42Hv] S3 entry: AP 1 (APIC 1) did not park
[Sse42Hv] S3 entry: 0/1 AP(s) parked
```

The AP-side instrumentation added for this - a log line at the top of
`HandleInit()` and of the `HandleSipi()` wait-for-SIPI branch - produced
**neither line**.  So the AP never takes an INIT or SIPI VM exit at all.

That rules out the interesting failure modes (bad park VMCS, stub failing to
VMXON, interpreter rejecting the park code) and leaves two:

1. **The IPIs are not delivered.**  `LapicSendIpi()` returns success when the
   ICR delivery-status bit clears, but that does not prove the target APIC
   accepted the vector.  Bochs' LAPIC delivery for a software ICR write to
   another CPU is the thing to verify next.
2. **The AP is not in VMX non-root when the IPIs arrive**, despite
   `all APs launched into VMX non-root` (that line comes from the BSP's own
   status bookkeeping, not from the AP confirming it).

## How much this actually matters

On a real S3 the OS parks the APs (INIT or wait-for-SIPI) before the sleep, and
the sleep transition resets every CPU - which is exactly what the emulator does
too, so the eventual reset covers the AP regardless.  The park sequence exists
to guarantee that no AP is still executing when the BSP tears VMX down, which is
the architecturally clean thing to do, but the cycle does complete without it.

So this is a **correctness/robustness gap, not a cycle blocker** - which is why
the 2-CPU cycle above still reaches `S3BootScriptDone - Success`.

## Next steps, in order

1. Prove or disprove IPI delivery: from the BSP, send a fixed vector to the AP
   and have the AP's guest acknowledge it (it already has a guest test harness);
   or read the LAPIC ICR delivery-status bit and the target's IRR.
2. If delivery is broken in the emulator, drive the park differently (e.g. have
   the BSP write the park state into each AP's VMCS while it is stopped, which
   needs no IPI at all).
3. Re-run the 2-CPU S3 cycle and confirm `1/1 AP(s) parked`.
