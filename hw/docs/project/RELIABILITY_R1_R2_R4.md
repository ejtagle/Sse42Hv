# Reliability gaps R1, R2 and R4 implemented

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


All three were pure driver work - none needed the physical machine.

## R1 - HLT no longer spins the host CPU

`HandleHlt()` used to return `ExitActionResume` immediately, so the guest
re-executed the HLT, exited again, and burned a core for as long as it idled (on
a G41 board: heat and power for nothing).

Now it advances the guest RIP past the HLT and sets
`GUEST_ACTIVITY_STATE = HLT`.  VM entry then genuinely suspends the guest, the
CPU waits, and the next external interrupt exits to us and is delivered by
`HandleExternalInterrupt` / the interrupt-window path.  Activity state HLT is
universally supported (IA32_VMX_MISC bit 6), unlike WAIT_FOR_SIPI.

The first three halts are logged so the path is visible in the field:

```
[Sse42Hv] HLT: guest halted at rip=0x... (no busy-spin, wakes on interrupt)
```

**Status: implemented, not yet exercised** - the firmware in this rig never
executes HLT during our runs (BDS polls rather than halts).  A guest test of the
form `sti; hlt` (with the LAPIC/PIT timer guaranteed to fire) would exercise
both the halt and the wake-by-injection path; that is the next step.

## R2 - triple fault and machine check are now handled explicitly

Both previously fell into the `default` case, which advanced RIP (meaningless
for these) or halted with no information.

* `HandleTripleFault()` (exit 2) logs RIP, RSP, CR0, CR3, CR4, dumps the full
  VMCS guest state, then halts.  A triple fault is a guest defect and cannot be
  resumed; a silent hang is the worst possible outcome for diagnosis.
* `HandleMachineCheck()` (exit 41) logs and halts - without MCA virtualization
  there is no correct delivery decision to make.

Neither has fired in our runs (good news), so both are implemented but
unexercised, like R1.

## R4 - exit accounting and heartbeat

`VmxExitAccount()` counts every exit per basic reason (array of 64) and totals.
Every 200k exits it prints a compact breakdown:

```
[Sse42Hv] exits=200000 top: 10=... 12=... 1=...
```

This turns "the machine stopped" into "it stopped after N exits, dominated by
reason R" - the difference between a field hang that can be reported and one
that cannot.  The heartbeat has not fired yet in short runs (threshold is 200k
exits); it will in a long boot.

## Regression check

With all three changes in place, on 2 CPUs:

```
[Sse42Hv] === GUEST SELF-TEST PASSED: 13 passed, 0 failed ===   (entry)
[Sse42Hv] S3 resume: 1/1 AP(s) parked under the hypervisor
[Sse42Hv] === GUEST SELF-TEST PASSED: 13 passed, 0 failed ===   (after resume)
```

## Remaining non-hardware work

* Exercise R1/R2 with a guest `sti; hlt` test and a deliberate triple fault in a
  scratch guest (the latter needs care: it kills the machine).
* B5: the production VMXON path (`DeferVmxonToExitBootServices = TRUE`) can be
  exercised in this rig by invoking the ExitBootServices callback from a
  ReadyToBoot test hook - no hardware needed.
* Cosmetic: a spin lock around the serial output (the two CPUs interleave).
* R6: XSAVE/XRSTOR emulation is latent (CPUID hides XSAVE); not urgent.
