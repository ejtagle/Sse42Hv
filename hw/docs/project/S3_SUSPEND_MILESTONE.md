# First real S3 entry: the machine suspends

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The two harness bugs that were blocking it

### 1. The timer never fired (`EVT_NOTIFY_SIGNAL`)

`gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, S3TestTimerNotify, ...)` never
invokes the notify function: per the UEFI spec a timer event only signals its
notify function when `EVT_NOTIFY_SIGNAL` is also set, otherwise it must be
waited on explicitly.  BDS's idle loop does not wait on our event, so nothing
happened - which looked exactly like "BDS does not dispatch timers".

Fixed with `EVT_TIMER | EVT_NOTIFY_SIGNAL`.  Confirmed:

```
[Sse42Hv] S3 test: deferred trigger firing
```

(Key injection into BDS is still useful to keep its event loop turning, and the
rig now has that trick in its toolbox: append bytes to `BX_KEYINJECT`'s file.)

### 2. The FACS waking vector is legitimately zero

The trigger aborted on `waking=0x0`.  That is correct for this firmware: OVMF
does not publish a waking vector - its S3 resume path is entered from the
**reset vector** and recognises the resume by finding the preserved boot script
in ACPI NVS.  The test now reports a vector when one exists and otherwise falls
back to a reset-vector wake:

```
[Sse42Hv] S3 test: no FACS waking vector - relying on a reset-vector wake
```

## The suspend happened

```
[Sse42Hv] S3 test: writing 0x2400 to PM1a_CNT (0xB004) - suspending now
Bochs:   ACPI control: suspend to ram
Bochs:   ACPI: no firmware waking vector reported - S3 behaves as a cold reset
```

So the whole chain up to and including the power transition works: the guest
wrote SLP_TYP|SLP_EN, the I/O bitmap exit handled it, the emulator entered the
suspend path, and the machine reset into the wake path.

## Where it stops: inside OVMF's PEI, not the hypervisor

After the reset the firmware re-enters PEI and asserts:

```
PopulateMemoryTypeInformation: No Memory Type Information HOB found, S4 resume is likely to fail
Memory Type Information HOB not found during memory services initialization but PCD was set
ASSERT [PeiCore] MemoryServices.c(203)
```

`S3VmxReArm()` still has not run - the firmware dies before the S3 boot script
is replayed, so the hypervisor's resume hook is never reached.

Two candidate causes, in order:

1. **Bochs' S3 wake is a plain reset**, and OVMF's resume path expects the
   memory-type information HOB that a cold boot builds in PlatformPei.  On the
   resume path PEI starts from the saved context, so the HOB is missing and the
   `PcdMemoryTypeInformation` assert fires.
2. OVMF's S3 resume on this platform needs `PcdMemoryTypeInformation` disabled
   (a DSC change), or the S3 entry must be told to preserve that HOB.

Either way this is now **firmware configuration, not hypervisor logic** - which
is a good place to be, because the hypervisor side of S3 entry is proven.

## Status

| step | state |
|---|---|
| S3 arming (1 and 2 CPUs) | works |
| guest SLP_TYP/SLP_EN write + I/O exit | works |
| emulator suspend | works |
| wake / reset into firmware | works |
| OVMF S3 resume to the boot script | **fails** - PEI memory-type HOB assert |
| `S3VmxReArm()` (hypervisor re-arm) | not reached |
