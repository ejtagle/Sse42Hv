# S3 + IOAPIC work (in progress)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## IOAPIC virtualization: blocked by the platform

The IOAPIC lives at MMIO 0xFEC00000. Intercepting those accesses needs EPT,
APIC-access virtualization, or shadow paging. Penryn/Wolfdale VT-x has none of
the first two, and shadow paging is an architectural change (virtualizing the
guest's page tables), not a patch. The trap-capable APIC path on this part is
**x2APIC MSRs** (0x800-0x8FF), which virtualizes the local APIC (IPI/EOI/TPR)
and is the implementable equivalent; the IOAPIC itself stays pass-through with
1:1 pinned vCPUs.

## S3: implemented in Bochs, enabled in firmware and driver

Bochs already handled PM1_CNT `SUS_EN`/type 1 as a **cold hardware reset**, which
is why OVMF never performed an S3 resume (the driver's own comment noted OVMF's
S3 resume "crashes before the wake vector" - it never ran).

Added to Bochs:

* `bx_s3_wake_vector` (siminterface.h, defined in cpu/init.cc). When non-zero,
  `BX_CPU_C::reset()` starts execution at the firmware waking vector in real
  mode (CS = vec >> 4, IP = vec & 0xF) instead of the reset vector - which is
  what a real chipset does on S3 wake.
* `iodev/acpi.cc` logs whether a waking vector is present when the guest writes
  SLP_EN, and keeps it for the reset to consume.
* I/O ports `0x4FA..0x4FD` accept the 32-bit waking vector from the guest.

Enabled `gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiS3Enable = TRUE` (OVMF now loads
`S3Resume2Pei`/`S3SaveStateDxe`) and `PcdSse42HvS3Enable = TRUE` (driver arms the
S3 boot-script hook).

The loader app finds the FADT via the RSDP/xSDT, reads `X_FIRMWARE_CTRL` -> FACS,
takes the waking vector, reports it on 0x4FA..0x4FD, then writes
`SLP_TYP=1 | SLP_EN` to PM1a_CNT to request suspend.

## Test harness reworked: the driver is no longer in the firmware

A generic loader (one-time firmware build, zero driver bytes) allocates a 4 MB
buffer, hands its physical address to Bochs over ports 0x4F0..0x4F7, triggers the
load on 0x4F8, polls 0x4F9, then `LoadImage`/`StartImage` from that buffer. The
driver image is supplied per run via `BX_LOADFILE=<path>`. Driver iterations no
longer rebuild the firmware (minutes -> ~1 minute + a 2-3 minute boot).

## Real driver bug found: DRBG lock deadlock (this was the "ACPI scan stall")

`EmulatorCrypto.c` had a local `InterlockedExchange32` wrapper whose CAS loop
passed the arguments in the wrong order:

```c
while (InterlockedCompareExchange32 (Value, New, Old) != Old);
```

so "unlock" (New = 0) actually stored `Old` back - i.e. it **re-locked** the
mutex. The first RDRAND committed the lock and never released it; every later
RDRAND/RDSEED emulation spun forever inside `DRBG_LOCK()`. On this rig that
surfaced as the driver apparently hanging in `Sse42HvAcpiScanAndPatch()`, because
`KatRdrand()` is the KAT that runs immediately before the scan.

Fixed by releasing with a plain volatile 32-bit store (atomic on x86-64) and
adding a non-blocking re-entrancy guard: a re-entrant call returns a TSC-derived
value instead of deadlocking. **RDRAND must always make progress** - a lock that
can hang the firmware is worse than a repeated value.

Result: `[KAT] === Summary: 30 passed, 0 failed (of 30) ===`, the ACPI scan runs,
`detected 1 logical CPU(s)`, and `VmxHostPrepare` starts relocating the image.

## Current blocker

The driver stops right after

```
[Sse42Hv] VmxHost: image relocated orig=0x3EF83000 new=0x3FDE6000 size=0x40000;
          arena=0x3FC76000 size=0x57000 (1 CPUs)
```

i.e. inside `VmxHostPrepare`, after the relocated image copy. Next step is to
instrument that function the same way (it is now cheap: driver rebuild only).
Once past it, VMXON runs, the S3 hook arms, and the app's SLP_EN write exercises
the real suspend/resume path with the waking-vector handoff.

## Note on the sandbox

The workspace-write sandbox runner lost its temp directory mid-session, and
PowerShell fell back to ConstrainedLanguage (.NET calls blocked). MSBuild also
needs `TMP`/`TEMP` pointed at a workspace directory. Workarounds are in place.
