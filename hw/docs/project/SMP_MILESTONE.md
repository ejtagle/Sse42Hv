# 2-CPU rig: AP bring-up and the MADT rewrite now work

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The unlock was fw_cfg, not the driver

The rig had been running with `fw_cfg: enabled=0` because OVMF used to hang with
it enabled.  That is no longer true after the Bochs rebuilds - with
`fw_cfg: enabled=1` and `cpu: count=2` OVMF boots all the way to BDS:

```
[Bds] Unable to boot!
BdsDxe: No bootable option or device was found.
```

and Bochs reports what it publishes:

```
SMP support: yes, quantum=16
fw_cfg: generating ACPI tables for 2 CPUs, 1024 MB RAM
fw_cfg: added file 'etc/acpi/tables' (4424 bytes)
fw_cfg: added file 'etc/acpi/rsdp'
fw_cfg: added file 'etc/table-loader'
```

So Bochs' fw_cfg supplies the three things the driver needed and could not get
before: **the CPU count** (`FW_CFG_NB_CPUS`), **a MADT with N processors**, and
**`etc/system-states`** (which lets OVMF build S3 support:
`S3 support was detected on QEMU`, `S3Resume2Pei` loaded).

## Results on 2 CPUs

```
[Sse42Hv] detected 2 logical CPU(s)
[Sse42Hv] VMX initialised on cpu1
[Sse42Hv] all APs launched into VMX non-root
[Sse42Hv] === GUEST SELF-TEST PASSED: 13 passed, 0 failed ===
```

* AP bring-up works: the AP is put through INIT/SIPI by OVMF's MP services, gets
  its own VMXON/VMCS, and reaches VMX non-root (`all APs launched`).
* The guest test suite still passes, now on a 2-CPU system.
* The x2APIC guest MSR test (added this session) passes:
  `guest x2APIC MSR OK: TPR saved=0x0 wrote=0x20 read=0x20` - the guest really
  takes the `RDMSR/WRMSR 0x808` VM exit and gets the forwarded value back.

## The MADT rewrite is now proven (blocking gap B3 closed)

At driver entry the ACPI tables are not published yet, so the first attempt
still logs `MADT not found`.  The ReadyToBoot pass then runs for real:

```
[Sse42Hv] MADT locate: rsdp=3FE5D014 sdt=3FE5C0E8 entries=4 size=8
[Sse42Hv] MADT rewritten for x2APIC: 2 type-0 -> type-9, 0 LAPIC-address
          override dropped, new length 0x78
[Sse42Hv] MADT verify: 2 local x2APIC entries, 0 local APIC entries
```

That is exactly the intended end state: the OS can no longer find a Local APIC
structure, only Local x2APIC ones, so it must drive the MSR interface.

## New defect exposed by SMP: S3 arming fails on 2 CPUs

With one CPU the driver armed S3:

```
[Sse42Hv] S3 ARMED: dispatch hook registered ... 0 AP slot(s), 1 CPU(s)
```

With two CPUs it now fails:

```
[Sse42Hv] S3 resume support not armed (Device Error) - S3 sleep stays refused
[Sse42Hv] guest S3-refusal probe skipped (S3 SLP_TYP not learned from ACPI)
```

So `S3ResumeInit()` returns `EFI_DEVICE_ERROR` on the multi-CPU path - it has to
build park stubs / per-AP park VMCSes for the AP (which does not exist in the
1-CPU case).  This is the next thing to fix: S3 cannot be exercised until it
arms again, and the failure is specific to the SMP configuration that
production actually uses.

## Updated gap status

| gap | status |
|---|---|
| B1 SMP / AP bring-up | **validated** - 2 CPUs, AP in VMX non-root; cross-vCPU IPI still untested |
| B3 MADT rewrite | **closed** - 2 type-0 -> 2 type-9, verified |
| B4 x2APIC VM-exit path | **closed** - guest RDMSR/WRMSR 0x808 test |
| B2 S3 cycle | blocked - arming now fails on 2 CPUs, then the cycle must be run |
| B5 production VMXON path | still untested (PCD FALSE in the rig) |
| B6 real hardware | still untested |
| B7 Clover chain | still untested |
