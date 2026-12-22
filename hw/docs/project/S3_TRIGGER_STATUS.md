# S3 trigger: armed but the timer never runs under BDS

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What works

The trigger plumbing is complete and the ReadyToBoot path is confirmed:

```
[Sse42Hv] ACPI S3 policy: ARMED - \_S3 KEPT
[Sse42Hv] S3 test: trigger deferred 2 s so AcpiS3ContextSave can publish the FACS waking vector
```

So `PcdSse42HvTestTriggerS3` is honoured, the callback runs, and the one-shot
timer is created and armed.

## What does not

The timer never fires.  The log ends with BDS idle:

```
[Bds] Unable to boot!
BdsDxe: No bootable option or device was found.
BdsDxe: Press any key to enter the Boot Manager Menu.
```

and no `S3 test: deferred trigger firing` appears even after ~150 s of emulated
time.  BDS's key-wait path evidently does not dispatch our `TPL_CALLBACK` timer
notification (it spins in a wait that does not reach callback TPL), so the
trigger is never reached.

### Ways out, cheapest first

1. **Fire it from the callback itself**, after `gBS->Stall()`: this runs before
   BDS, so the FACS waking vector must already be published by then.  It is not
   (the earlier attempt read `waking=0x0`), so this only works if we can find
   OVMF's S3 resume entry ourselves.
2. **Push a key into BDS** with the rig's key injection (`BX_KEYINJECT`) so the
   Boot Manager menu runs - its loop does dispatch timer events, and the trigger
   fires there.
3. **Hook ExitBootServices** instead of ReadyToBoot - correct ordering, but with
   no OS present BDS never calls it.

## The InvalidGuestState failure did not reproduce

The previous run halted with

```
[Sse42Hv] VM-entry failure: basic=33 (InvalidGuestState) instr_error=0xC RIP=0x3FB7536F
```

This run got all the way to ReadyToBoot with **no such failure**.  It is
therefore timing/interleaving dependent, not a deterministic state bug - which
fits the "guest changed a segment/CR and the exit happened at an unlucky moment"
theory.  A full VMCS guest-state dump (`DumpGuestStateOnEntryFailure`) is now
wired into the failure path and will print every relevant field the next time it
reproduces, including the exit reason that preceded it.
