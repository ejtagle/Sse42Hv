# Clover AP self-start: what landed, and the exact stopping point

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: 2026-11-28. Repo `work\Sse42HvDxe`, HEAD `58fa276` (one commit on top of
`1a9d86b`). Driver `out\Sse42HvDxe_RELEASE.efi`, 186,272 B, sha256
`AAB02B8C91BCD36B400FADBF9BCB4D0BC9515E61244C3EC99AB4A6CAA887A2B7`;
container `bochstest\lb_z.bin`, 34,884,528 B, sha256
`27F140BDEB3BCDD07C4367EE102AE5901A9E07C50C9A8B74A4DF0D7776D6830F`
(kernel/initrd tail copied byte-for-byte from `lb_x.bin`).

## Verdict

* **OVMF: unchanged and green.** 84.2 s wall (budget 240 s, marker stop,
  exit -1): 2 logical CPUs, `smp: Brought up 1 node, 2 CPUs`, `Decompressing` ->
  `Run /init` at 12.44 s, 40/40 KAT, x2APIC self-test OK, `S3 ARMED`,
  MADT 2 type-9, panic 0, resets 0, VM-entry failures 0, triple faults 0.
* **Clover: boots to /init but stays at 1 CPU, by design and by detection.**
  107.4 s wall (budget 300 s, marker stop, exit -1): `/init` at 27.74 s,
  40/40 KAT, one `[SELFTEST] entry`, `check_CR0` 0, resets 0, gate 0,
  VM-entry failures 0, triple faults 0, panic 0, MADT 1 type-9.
  The driver *does* start AP1 and virtualize it (see the evidence below), then
  proves it cannot be woken on this emulator and removes it before advertising,
  so the guest stays on the known-good single-CPU xAPIC path.

## What is implemented

### 1. Detect that a second CPU exists

`Sse42HvMadtListProcessors()` (MadtX2Apic.c) walks the firmware's *original*
MADT (type-0 and type-9 processor entries; type-0 disabled entries are skipped)
before any rewrite.  On Clover it reports 2 CPUs while
EFI_MP_SERVICES reports 1.  CPUs not in the MP-service map are provisioned
into `mApicIdToCpuIndex[]`/`gVmxContext[]` before `VmxHostPrepare` (the
relocated image snapshot must contain their indices), with `Present`
provisional until the start succeeds.

### 2. Start the AP with the S3 machinery, but into the normal AP path

`Sse42HvApSelfStart()` (S3Resume.c) allocates one EfiReservedMemory page per AP
in the **first MiB** and sets up `S3ApStartStubTemplate`:

* the 8-bit SIPI vector addresses `vector << 12`, i.e. pages 0x00-0xFF of the
  first MiB.  The S3 park comment ("must live below 64 KiB") was too
  conservative; on Clover nothing below 64 KiB is free (the original allocation
  failed with Out of Resources) while a page at 0x84000 was available.  The
  stub therefore uses a 16:32 far pointer and one page per AP (SIPI starts at
  the page base, so two APs cannot share a page);
* a 16-bit real-mode stub loads its own GDT (copied from the VMX host block)
  and the private VMX-root IDT, enables PAE/LME and sets CR0/CR3 from the BSP
  (the AP runs on the BSP's own page tables, exactly like a firmware AP), then
  enters long mode and calls `ApSelfStartEntry` -> `ApVmxEntry`; the AP does the
  normal `VmxInitializeForCpu` (VMXON, VMCS, host stack) and
  `AsmVmxLaunchTrampoline` (VMLAUNCH) itself;
* a stub fault before VMXON hits the private IDT's cli/hlt sink: it halts that
  AP, never resets the platform.  A failed VMLAUNCH reports flag=2 and the AP
  is also parked;
* the wrapper records success in the low page and parks in HLT.

### 3. The safety gate: probe before advertising

Before a self-started CPU is advertised, `ApSelfStartProbeInitWake()` sends it a
probe INIT and waits (bounded) for `HandleInit` on that CPU to bump the new
per-CPU `InitAckCount`.  **On Bochs this probe fails**: a CPU parked in the HLT
activity state in VMX non-root never processes a pending INIT (measured: eight
INIT kicks, zero INIT exits; the guest's own INIT-SIPI also produced none).  The
driver then clears the provisional map/Present entry, keeps `NumCpus` at the
firmware count, does **not** lock x2APIC, and the MADT rewrite drops AP1 -
i.e. exactly the batch-D single-CPU Clover configuration, with a log line that
names the reason:

```
[Sse42Hv] platform: firmware MADT enumerates 2 CPU(s), MP services exposes 1 - 1 CPU(s) provisioned for AP self-start (first: index 1 APIC 1)
[Sse42Hv] AP self-start: CPU1 (APIC 1) started from the BSP - SIPI page 0x84000 vector=0x84, INIT-SIPI-SIPI accepted, AP is in VMX non-root
[Sse42Hv] AP self-start: CPU1 (APIC 1) is virtualized but did not acknowledge an INIT probe - this platform cannot wake a non-root CPU from HLT here. ...
[Sse42Hv] MADT: drop local APIC id 0x1 (uid 0x1) - not in the MP CPU map
[Sse42Hv] MADT built: 1 type-9, 0 type-0, length 0x52
```

### 4. The x2APIC/IO-APIC handoff if a self-started AP is accepted

When a self-started AP passes the probe, `ApicLockX2ApicPlatform()` runs at
driver entry (Clover never reaches ReadyToBoot, so the guest would otherwise
keep the untrappable xAPIC MMIO ICR).  Two extra pieces make the x2APIC-only
platform bootable on a BIOS that also publishes an INTEL MP TABLE:

* `Sse42HvMpTableHasIoApic()` (MadtX2Apic.c) scans the ROM-resident MP table.
  If it has a usable IO-APIC, the MADT rewrite keeps that IO-APIC entry as a
  **disabled placeholder** (address 0, GSI base 0).  `mp_register_ioapic()`
  rejects address 0, so no IO-APIC is registered, but
  `acpi_parse_madt_ioapic_entries()` still counts the entry and sets
  `acpi_ioapic=1` - and Linux then skips the MP table entirely
  (`mpparse_get_smp_config`: `if (acpi_lapic && acpi_ioapic) return;`).
  Without the placeholder the ROM MP table re-adds the IO-APIC and
  `setup_IO_APIC()` BUG_ONs on the x2APIC + IO-APIC combination (measured).
* The MP table itself cannot be patched: it lives in the ROM shadow
  (`rom[]` in Bochs) and writes are inhibited.  The MP table header's entry
  count is at offset **34**, not 20 (the first attempt read the product-ID
  string as a count and silently took the WARN path).

### 5. Sender-side / self-start coherence

`Present` is only set for a CPU after it is virtualized *and* has passed the
probe, so the sender-side SIPI machine (Msr.c) can never act on a CPU that was
not started by us; a self-started CPU is otherwise indistinguishable from a
firmware-started one (`VmxOn`, `ApicId`, `ApState`, `Present` all published to
the relocated image).  `KickMask` is now `UINT64`: it was `UINT32` and
`1u << Ap` for `Ap >= 32` wrapped (Ap=33 -> bit 1), which silently added an INIT
to APIC 0 for every kick.

## The precise stopping point for 2 CPUs on Clover

The AP is virtualized and parked in non-root, but this Bochs does not deliver a
pending INIT to a CPU in the HLT activity state in VMX non-root, so the OS's
INIT never becomes a VM exit and `SipiEmulateAndLaunch` never runs.  Two
candidate continuations, both tested around the edges here, remain:

1. **WAIT_FOR_SIPI park + SIPI kick.** Bochs' `deliver_SIPI` calls
   `VMexit(SIPI)` synchronously when the target activity state is
   WAIT_FOR_SIPI (`BX_CPU_C::deliver_SIPI`), which does not depend on the async
   event wake.  This needs (a) parking self-started APs in WAIT_FOR_SIPI when
   IA32_VMX_MISC bit 8 allows it (Bochs: 1; real Wolfdale: 0, so HLT + INIT
   stays for hardware), (b) a sender-side kick that sends a SIPI instead of an
   INIT for such APs, and (c) `HandleSipi` using the recorded
   `ApLastSipiVector` rather than the kick's own vector.
2. **LAPIC-timer wake watchdog.** Program the parked AP's LVT timer (periodic,
   dedicated vector) so it wakes from HLT periodically and processes the
   pending INIT; consume the park-tick vector in `HandleExternalInterrupt`
   (EOI, no injection) and mask the timer in the launch path.  A spin park was
   rejected: it is wakeable but starves Bochs' single-threaded SMP scheduler
   (`quantum=16`), measured as no boot progress in 300 s.

Neither is enabled: option 1 needs a real-hardware-vs-Bochs split and option 2
injects a synthetic interrupt into the AP's early kernel window.  The probe gate
keeps the platform safe (and the code path exercised) until one of them is
landed.

## Artifacts

| run | wall | exit | budget | result |
|---|---|---|---|---|
| OVMF z10 | 84.2 s | -1 (killed at marker) | 240 s, marker stop | /init @12.44 s, 2 CPUs, KAT 40/40, x2APIC OK, S3 ARMED, 2 type-9, panic 0, resets 0, VM-entry 0, triple 0 |
| Clover z10 | 107.4 s | -1 (killed at marker) | 300 s, marker stop | /init @27.74 s, **1 CPU**, KAT 40/40, one `[SELFTEST] entry`, check_CR0 0, resets 0, gate 0, VM-entry 0, triple 0, MADT 1 type-9 |

Private rig only: `bc_z_ovmf.txt`, `bc_z_clover.txt`, `run_z.ps1`,
`clover_z.img`, `OVMF_z.fd`, `flash_z.fd`, `lb_z.bin`,
`com1_z_*`/`com2_z_*`/`bochs_z_*`/`run_z_*`.  Shared `OVMF_x.fd`/
`flash_x_master.fd`/`clover_x_master.img` were only read; `bc_x_*` untouched.
`PcdSse42HvTestTriggerS3` is still FALSE.
