# S3 suspend/resume cycle passes end to end

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Blocking gap **B2** is closed: the machine suspends, wakes, OVMF replays its S3
boot script, **the hypervisor re-arms itself from that dispatch entry**, and the
rest of the script runs as a VMX guest.

## The enabling change

OVMF's PEI asserts on the S3 resume path because of a newer EDK2 feature:

```
PopulateMemoryTypeInformation: No Memory Type Information HOB found
ASSERT [PeiCore] MemoryServices.c(203)
```

The guard is `FeaturePcdGet (PcdPeiMemoryBinsEnable)` in
`MdeModulePkg/Core/Pei/Memory/MemoryServices.c`: when enabled it expects the
memory-type information HOB that only a cold boot builds.  OVMF sets it TRUE;
on the resume path the HOB is absent, so it asserts.

Setting `gEfiMdeModulePkgTokenSpaceGuid.PcdPeiMemoryBinsEnable|FALSE` in
`OvmfPkgX64.dsc` lets the resume proceed.

## The full sequence

```
[Sse42Hv] S3 test: writing 0x2400 to PM1a_CNT (0xB004) - suspending now
[Sse42Hv] IO: armed S3 sleep write 0x2400 -> port 0xB004 (teardown + real OUT)
[Sse42Hv] S3 ENTRY: parking 0 AP(s) before BSP teardown
[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT 0x2400 -> port 0xB004
Bochs:    ACPI control: suspend to ram

          ... machine resets, firmware restarts, OVMF enters its S3 resume ...

AcpiS3Context->BootScriptStackBase = 3FB4F000
S3ResumeExecuteBootScript()
[Sse42Hv] S3 RESUME: boot-script dispatch - re-arming the hypervisor
[Sse42Hv] VmxLaunchGuestForCpu ENTER: CpuIndex=0 GuestRip=0x3FA8B0A8 ...
[Sse42Hv] S3 resume: BSP re-launched into VMX non-root - wake vector will run as a guest
ExecuteBootScript - 3FB68018
EFI_BOOT_SCRIPT_INFORMATION_OPCODE
BootScriptInformation: 00000000: DE AD BE EF
ExecuteBootScript - 3FB68023
S3_BOOT_SCRIPT_LIB_TERMINATE_OPCODE
S3BootScriptDone - Success
Call SwitchStack() to return to S3 Resume in PEI Phase
Install PPI: 88C9D306-0900-4EB5-8260-3E2DBEDA1F89
```

Read that as: the guest's `SLP_TYP|SLP_EN` write traps, the hypervisor parks the
APs (none here), turns VMX off and issues the *real* sleep OUT; the emulator
suspends; the firmware wakes from the reset vector and runs its S3 resume; the
script's DISPATCH entry calls `S3VmxReArm`, which re-enables VMX, rebuilds the
VMCS and **re-launches the boot-script executor as a guest**; the remaining
script opcodes then execute under the hypervisor, and the resume hands back to
PEI.

## Also confirmed in the same run

```
[Sse42Hv] MADT rewritten for x2APIC: 1 type-0 -> type-9, 0 LAPIC-address override dropped
[Sse42Hv] MADT verify: 1 local x2APIC entries, 0 local APIC entries
```

so the x2APIC forcing works on the S3-capable firmware too.

## What this does and does not prove

Proven: S3 entry, VMX teardown, real suspend, wake, firmware S3 resume,
hypervisor re-arm from the boot script, and continued script execution in VMX
non-root - on a 1-CPU rig.

Not yet:
* the same cycle on **2 CPUs** (the park/AP SIPI path exists and S3 arms there,
  but the AP parking during entry and the AP re-launch at resume have not run);
* resume all the way back into an **OS** (this rig has no OS - the script ends
  in PEI);
* the real machine.
