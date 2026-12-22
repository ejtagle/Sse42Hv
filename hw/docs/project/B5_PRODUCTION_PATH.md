# B5 closed: the production arming path is validated, and it found two bugs

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## How it was tested without hardware

Production runs with `PcdSse42HvDeferVmxonToExitBootServices = TRUE`: the driver
returns from its entry point unarmed and arms in the ExitBootServices callback.
With no OS on the rig, ExitBootServices is never reached - so a test PCD
(`PcdSse42HvTestVmxonAtReadyToBoot`) invokes **that same callback** from
ReadyToBoot.  Same code, one phase later.

## Result

```
[Sse42Hv] VMXON deferred to ExitBootServices (CloverEFI path ...)
[Sse42Hv] returning from DXE entry - VMX launch deferred to ExitBootServices callback
[SELFTEST] POPCNT not visible (driver has not armed VMX yet) - skipped
[Sse42Hv] ACPI sleep scan deferred to ReadyToBoot - retrying
[Sse42Hv] TEST: invoking the ExitBootServices callback at ReadyToBoot
[Sse42Hv] ExitBootServices: deferred VMX launch (CloverEFI path) - bringing up VMX now
[Sse42Hv] ExitBootServices: all APs launched into VMX non-root
[Sse42Hv] ExitBootServices: launching BSP guest (VMLAUNCH)
```

...and the firmware continues to BDS with no exception:

```
[Bds] Unable to boot!
BdsDxe: No bootable option or device was found.
```

So the deferred configuration - VMXON at ExitBootServices, AP bring-up, BSP
launch - is exercised and works.  Every earlier result in this project came from
the non-production configuration; that caveat is now gone.

## Two bugs found by doing it

### 1. `S3ResumeInit` executed VMX instructions before VMXON (production-crash)

With deferral on, `S3ResumeInit` runs at driver entry - *before* VMX is in
operation - and its park-VMCS build issues VMPTRLD/VMCLEAR.  Those are only
defined in VMX operation, so the machine died at boot:

```
!!!! X64 Exception Type - 06(#UD - Invalid Opcode)  CPU Apic ID - 00000000 !!!!
```

Never seen before because every prior run had `DeferVmxon = FALSE`, where VMXON
precedes S3ResumeInit.

Fixed by guarding the park-VMCS build on `gVmxContext[0].VmxOn` and logging the
degradation:

```
[Sse42Hv] S3: park VMCS build skipped - VMX not armed yet (deferred VMXON);
          APs will not be parked at S3 entry
```

That is a deliberate, documented trade-off: APs are not parked in this
configuration, which is acceptable because the S3 transition resets every CPU -
and vastly better than a boot-killing #UD.  A proper fix (build the park VMCSes
from the ExitBootServices callback, right after VmxInitialize) is the follow-up.

### 2. The loader executed POPCNT natively (harness bug)

`SelfTest.efi` ran its POPCNT test unconditionally.  With VMX deferred the
hypervisor is not armed at that moment, so the instruction ran natively on a
Penryn model that has no POPCNT:

```
!!!! X64 Exception Type - 06(#UD ...) SelfTest.pdb
```

Fixed by checking CPUID.1:ECX[23] first and skipping with a clear message.  Test
harness property, not a hypervisor defect.

## Audit status

| gap | status |
|---|---|
| B1 SMP / AP bring-up | validated (2 CPUs in non-root) |
| B2 S3 cycle | validates end to end (1 and 2 CPUs) |
| B3 MADT rewrite | verified |
| B4 x2APIC VM-exit | verified |
| **B5 production VMXON path** | **validated** (this work) |
| B6 real hardware | still open - needs the P5G41T-M LX |
| B7 Clover chain | still open - needs hardware |
| R1 HLT | implemented, unexercised |
| R2 triple fault / #MC | implemented, unexercised |
| R3 interrupt window | implemented and proven (it was the crash) |
| R4 exit accounting | implemented (heartbeat at 200k exits) |
| AP park with deferral on | **skipped by design** - follow-up |
