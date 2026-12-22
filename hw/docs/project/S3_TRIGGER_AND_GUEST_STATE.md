# S3 trigger implemented; it exposed a guest-state sync defect first

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What was added (test-only, behind a PCD)

`PcdSse42HvTestTriggerS3` (DEC 0x00000006, FALSE by default, TRUE in the rig's
DSC) plus `S3TestTriggerS3()` in S3Resume.c:

1. locate the FADT via the RSDP/xSDT, read `X_FIRMWARE_CTRL` -> FACS ->
   `firmware_waking_vector` / `x_firmware_waking_vector`;
2. report that vector to the emulator on ports 0x4FA..0x4FD (Bochs then starts
   the CPU there after the S3 reset, like a real chipset);
3. write `SLP_TYP | SLP_EN` to PM1a_CNT - the machine suspends.

It is invoked from a **one-shot timer** armed at ReadyToBoot, not from the
callback itself: OVMF's `AcpiS3ContextSave` is another ReadyToBoot handler and
may run after ours, and at that moment the FACS waking vector is still 0.  The
first attempt proved exactly that:

```
[Sse42Hv] S3 test: FADT=3FE62000 FACS=0x3FEE2000 waking=0x0 PM1a=0xB004 SLP_TYP=1
[Sse42Hv] S3 test: FACS has no waking vector - the wake would land on the reset
          vector (cold boot), aborting
```

so the guard works and the deferral is the right shape.

## Two SMP-only S3 arming bugs fixed on the way

* park VMCS was never stamped with the VMCS revision identifier -> VMPTRLD
  failed with `err=2` (VMfailValid);
* `VmxSetupVmcsHost()` re-allocated a 32 KiB host stack on every call, so the
  park-VMCS pass exhausted the per-CPU arena -> `Out of Resources`.

With both fixed, on 2 CPUs:

```
[Sse42Hv] S3 ARMED: dispatch hook registered at 0x3FD6A4AB, park page 0xF000,
          1 AP slot(s), 2 CPU(s)
```

## The run did not get to the trigger - and why that matters

With the deferred trigger in place, the machine halted **before ReadyToBoot**,
while the firmware was still loading drivers:

```
  Loading driver ... RamDiskDxe.efi
  ...
  Loading driver E660EA85-058E-4B55-A54B-F02F83A24707
  [Sse42Hv] VM-entry failure: basic=33 (InvalidGuestState) instr_error=0xC RIP=0x3FB7536F
```

The guest self-tests had already passed earlier in the same run (13/13), so VMX
was working; the failure happened during ordinary firmware execution, at a
firmware RIP.

### Leading hypothesis: guest segment state is not kept in sync

On VM entry the CPU loads CS/SS/DS/ES/FS/GS from the VMCS.  The hypervisor
writes those fields **once**, in `VmxSetupVmcsGuest()` at launch, from the state
observed at that moment (flat 64-bit code/data descriptors, our own GDT).  There
is no handling for the guest subsequently changing them:

* no interception of `LGDT/LIDT/LLDT/LTR` or `MOV SS` (and VMX offers no such
  intercept on this hardware class);
* no re-reading of the segment registers on VM exit;
* `HandleCrAccess` keeps CR0/CR3/CR4 in sync, but nothing does the same for
  segments.

So if firmware replaces the GDT, switches a segment to 32-bit compatibility, or
loads a selector whose DPL/type no longer matches what the VMCS holds, the next
VMRESUME fails the guest-state consistency checks - exactly the observed
`InvalidGuestState` / `instr_error=0xC`.

This matters far beyond the rig: **Windows 11 reloads GDT/IDT and segments
during boot**, so a hypervisor that only survives a guest which never touches
them cannot boot it.

### Why this had not shown up before

Earlier runs used `fw_cfg: enabled=0`, so OVMF had no ACPI tables and a much
smaller device set; the firmware reached BDS and idled in BDS without loading
the full driver set.  With fw_cfg on (needed for SMP and S3) OVMF loads more
drivers, and one of them perturbs the segment state.

## Next steps, in order

1. **Confirm the hypothesis**: log the live CS/SS/DS/ES/FS/GS selectors and the
   VMCS copies at the failing exit, plus the exit reason that preceded it.  If
   they differ, the fix is clear.
2. **Fix it**: re-sync the VMCS guest segment fields (selector + base + limit +
   access rights + GDTR/IDTR) from the live CPU state on every VM exit before
   VMRESUME.  Hidden descriptor parts are not directly readable in root mode,
   so this means resolving each selector through the *guest* GDT (we already
   have a guest-memory walker) - the same machinery the SIPI interpreter uses.
3. Only then re-run the S3 trigger: the cycle needs the guest to survive to
   ReadyToBoot first.

## Honest status

S3 remains **unproven**: arming works on 1 and 2 CPUs, the trigger machinery
exists and its safety guard demonstrably works, but the machine now halts
earlier for an unrelated reason.  The new finding (guest segment state not kept
in sync) is more important than the S3 trigger itself, because it blocks any
guest that is not already flat and static.
