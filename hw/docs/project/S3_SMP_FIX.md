# S3 arming on SMP: two bugs found and fixed

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


On the 1-CPU rig S3 armed fine.  On the 2-CPU rig it refused:

```
[Sse42Hv] S3 resume support not armed (Device Error) - S3 sleep stays refused
```

because `S3ResumeInit()` builds a park slot + park VMCS per AP, and that path
had never executed.

## Bug 1: the park VMCS had no revision identifier

```
[Sse42Hv] S3: VMPTRLD park VMCS err=2
```

`err=2` is VMfailValid.  VMPTRLD requires the VMCS revision identifier
(`IA32_VMX_BASIC[30:0]`, 0x2B on this part) in the first dword of the region.
`VmxAllocateVmcs()` stamps it for the main VMCS, but the park VMCS is allocated
straight from the arena, which returns **zeroed** pages, and nothing wrote it.

Fixed by stamping the revision id before the first VMPTRLD, and by using the
translated physical address (`VmxHostVaToPa`) for VMPTRLD/VMCLEAR instead of the
virtual pointer.

## Bug 2: the host stack was re-allocated per call, exhausting the arena

After bug 1 the next failure was:

```
[Sse42Hv] S3: park VMCS setup failed: Out of Resources
```

`VmxSetupVmcsHost()` allocated a fresh 8-page (32 KiB) host stack on every call.
It is called once per CPU during bring-up and then **again** when the park VMCS
is built for that same AP, so the second call burned another 32 KiB per CPU from
a 356 KiB per-CPU arena - enough to fail with two CPUs.

The park VMCS is a clone that must share the AP's host stack anyway (it is never
run concurrently), so the allocation is now conditional on `Ctx->HostStack == NULL`.

## Result

```
[Sse42Hv] detected 2 logical CPU(s)
[Sse42Hv] all APs launched into VMX non-root
[Sse42Hv] S3 ARMED: dispatch hook registered at 0x3FD6A4AB, park page 0xF000,
          1 AP slot(s), 2 CPU(s)
[Sse42Hv] === GUEST SELF-TEST PASSED: 13 passed, 0 failed ===
```

One AP park slot exists, both CPUs are in VMX non-root, and the S3 dispatch hook
is registered - i.e. the whole arming path that production needs.

## What is still missing for S3 (gap B2)

Arming is not the cycle.  Nothing has yet *entered* S3, so:

* Bochs' S3 wake-vector support (added earlier) has never been used;
* `S3VmxReArm()` has never executed;
* the guest has never resumed.

The loader app cannot trigger it: it runs at DXE dispatch, before OVMF publishes
ACPI, so it logs `[SELFTEST] no FADT - S3 test skipped`.  The trigger needs to
happen after the ACPI tables exist - either a ReadyToBoot callback in the loader
(one firmware rebuild) or, cheaper, a test hook in the driver behind a PCD that
fires at ReadyToBoot: report the FACS waking vector to Bochs on ports
0x4FA..0x4FD, then write `SLP_TYP|SLP_EN` to PM1a_CNT.
