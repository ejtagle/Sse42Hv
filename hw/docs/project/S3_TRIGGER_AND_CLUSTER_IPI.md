# S3 test trigger + x2APIC cluster IPIs: root causes and fix

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: both defects closed.  OVMF and Clover stay green with the production
PCDs (2 CPUs, /init, KAT 51/51, S3 ARMED, 0 resets / VM-entry failures /
triple faults / check_CR0 / gate faults).  The PI S3 cycle is proven again and
the legacy (Clover) wake-chain cycle is proven again.  The x2APIC-only platform
no longer loses IPIs; it still does not reach /init, for a *different* reason
documented below, so `PcdSse42HvForceX2ApicPlatform` stays FALSE.

Artifact of the commit: `out\Sse42HvDxe_RELEASE.efi`, 276,096 B, sha256
`56D8DC8C630AFBA7C6E08DE651EB9436BF3BBE735756BF4903D3A24ABCD2239E`;
container `bochstest\lb_rr2.bin`, sha256
`D22E46ABE39ADBE8A93EBCD1FA2E62E93741E0EA90DABB1B039B250683A4083A`
(kernel tail byte-identical to every other container used here, sha256
`8A9E1D7BB6AFBED8F836CAF12EB8BB5B304DD7F83767B8F8E746BE364FA7760B`).

## 1. Why the 40 ms S3 test trigger never fired (TASK A)

### Root cause: event-queue ordering, not the timer

`PcdSse42HvTestTriggerS3` (TEST ONLY, default FALSE) armed a 40 ms one-shot
timer at the END of the driver's ReadyToBoot callback.  The notify never ran.

EDK2 does not dispatch timer notifies from the timer interrupt: `CoreTimerTick`
signals the internal check-timer event, and `CoreCheckTimers` then signals the
expired timer events, which are queued **per TPL** and dispatched only on a TPL
unwind, in expiry order within a TPL
(`MdeModulePkg/Core/Dxe/Event/Tpl.c` `CoreRestoreTpl` +
`Event.c` `CoreSignalEvent`/`CoreDispatchEventNotifies`).

The harness (this repo's `harness\SelfTest.c`) arms its own **100 ms**
"boot the injected kernel" timer from *its* ReadyToBoot notification, and that
timer calls `ExitBootServices`, after which no timer can ever be dispatched
again.

The driver's ReadyToBoot callback runs the MADT rewrite, the ACPI scan and the
wake-chain prepare.  Measured on the rig (the new TSC trace lines):

```
[Sse42Hv] ReadyToBoot: callback entered (S3 ARMED)
[Sse42Hv] S3 test: trigger armed 40 ms from the START ... (TSC 0x10B3F895B)
[Sse42Hv] ReadyToBoot: callback body took 67399525 TSC ticks (~168 ms at 400 MHz)
[Sse42Hv] S3 test: deferred trigger firing - 72464498 TSC ticks after arming (~181 ms)
```

So the callback body alone is **168 ms**, i.e. longer than the 60 ms of slack
between the harness's arm point and its 100 ms expiry.  With the arm at the end
of the callback, the 40 ms trigger was created at t≈168 ms, when the 100 ms
boot timer was already due and already queued ahead of it: the kernel booted,
`ExitBootServices` ended timer dispatch, and the trigger was silently lost.

### Fix

Arm the trigger at the **START** of the same ReadyToBoot callback
(`S3TestTriggerArm`).  40 ms < 100 ms keeps it ahead of the boot timer in every
interleaving - the only calls between the two arm points are the other
ReadyToBoot handlers, and `S3TestTriggerS3` re-reads the FADT/FACS when it
fires, so `AcpiS3ContextSave` has published the firmware waking vector by
then.  A DEBUG line now records the callback entry and the TSC deltas, so a
future "it did not fire" is visible instead of silent.

### The deterministic Clover trigger: the OS, not the firmware

Clover boot7 **never signals ReadyToBoot**; the harness boots through its 5 s
fallback timer, and the log shows no `ReadyToBoot: callback entered` line.  No
ReadyToBoot hook can run there at all, so the PCD is documented as an
OVMF/PI-cycle trigger only.  The deterministic legacy trigger is the guest
itself: the S3 test initrd (`bochstest\n_init.c`) selects `deep` in
`/sys/power/mem_sleep` and writes `mem` to `/sys/power/state`, and the driver
traps the sleep write.

### Evidence: OVMF PI S3 cycle (test build `Sse42HvDxe_pi.efi`, sha256
`8A3B023C4786F2CF73843B236BDB8A865645D485F672A96F1B712DCED3647454`)

33.3 s wall, exit -1 (killed at the marker), budget 200 s, marker stop.

```
[Sse42Hv] ReadyToBoot: callback entered (S3 ARMED)
[Sse42Hv] S3 test: trigger armed 40 ms from the START ...
[Sse42Hv] S3 test: deferred trigger firing - 72464498 TSC ticks after arming (~181 ms)
[Sse42Hv] S3 test: FADT=3FB7B000 FACS=0x3FBFB000 waking=0x0 PM1a=0xB004 SLP_TYP=1
[Sse42Hv] S3 test: writing 0x2400 to PM1a_CNT (0xB004) - suspending now
[Sse42Hv] S3 ENTRY: parking 1 AP(s) before BSP teardown
[Sse42Hv] S3 entry: 1/1 AP(s) parked
[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT 0x2400 -> port 0xB004
[bochs  ] ACPI control: suspend to ram
[bochs  ] ACPI: no firmware waking vector reported - S3 behaves as a cold reset
[bochs  ] cpu reset: S3 resume, waking vector ...
[Sse42Hv] S3 RESUME: boot-script dispatch - re-arming the hypervisor
[Sse42Hv] S3 resume: 1/1 AP(s) parked under the hypervisor
[Sse42Hv] S3 resume: BSP re-launched into VMX non-root
[com1   ] S3BootScriptDone - Success
[com1   ] Call SwitchStack() to return to S3 Resume in PEI Phase
[com1   ] Install PPI: 88C9D306-0900-4EB5-8260-3E2DBEDA1F89
```

0 VM-entry failures, 0 triple faults, 0 guest-requested platform resets,
0 check_CR0.  (OVMF publishes no FACS waking vector, so its resume is the
documented reset-vector/boot-script wake.)

### Evidence: Clover legacy wake chain (guest-initiated, 1 CPU)

134.7 s wall, exit -1 (killed at the marker), budget 240 s, marker
`S3INIT: WAKE-OK`.  Container `lb_s3.bin` (the S3 test initrd, driver
`Sse42HvDxe_rr2.efi`), Clover 1-CPU config `bc_p_clover1.txt`, master
`clover_n_s3_master.img`.

```
[com1   ] S3INIT: writing 'mem' to /sys/power/state (deep = ACPI S3)
[Sse42Hv] S3 IO: OUT 0xB004 <- 0x2401 (size 2) SLP_TYP=1 S3=1 S5=0 armed=1 chain=1 ...
[Sse42Hv] S3 wake: FACS=0x3FFF00C0 len=0x40 ver=0 wake32=0x8F1D0 wake64=0x0 page=0x84000
[Sse42Hv] S3 wake: published stub 0x84000 (OS vector 0x8F1D0 saved in block 0x84200)
[Sse42Hv] S3 ENTRY: parking 0 AP(s) before BSP teardown
[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT 0x2401 -> port 0xB004
[bochs  ] ACPI control: suspend to ram
[bochs  ] ACPI: S3 resume will start at firmware waking vector 0x00084000
[bochs  ] cpu reset: S3 resume, waking vector 0x00084000
[Sse42Hv] S3 WAKE: stage 3 (C) entered, wake page 0x84000, vector 0x8F1D0
[Sse42Hv] S3 WAKE: VM86 guest: vector 0x8F1D0 -> CS=8F1D base=0x8F1D0 ...
[Sse42Hv] S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = 8F1D:0000 (linear 0x8F1D0)
[Sse42Hv] S3 WAKE: forward continuation - CR0.PE=1 at rip=0x11E9 (...)
[Sse42Hv] S3 WAKE: CR0.PE=0 -> back to VM86 at 8E00:11FD (...)
[Sse42Hv] S3 WAKE: forward continuation - CR0.PE=1 at rip=0x1044 (...)
[com1   ] ACPI: PM: Waking up from system sleep state S3
[com1   ] PM: suspend exit
[com1   ] S3INIT: WAKE-OK (suspend returned 0x0000000000000003)
```

KAT 51/51, `check_CR0` 0, gate 0, resets 0, triple faults 0, VM-entry
failures 0, panic 0.

* 2 CPUs: the BSP half of the chain is proven (see section 4), but the AP is
  not parked at S3 entry.  `S3PerformArmedSleep` skips any AP whose
  `ParkSlotAddr` is 0, and **only the PI path (`S3ResumeInit`) allocates park
  slots**.  On Clover `S3ResumeInit` returns early (no
  `EFI_S3_SAVE_STATE_PROTOCOL`) and the wake chain never allocates them, so the
  run says `S3 ENTRY: parking 1 AP(s)` / `S3 entry: 0/1 AP(s) parked` and the
  guest cannot bring CPU1 back after the wake (it ends in `mwait_idle`).  This
  is a pre-existing gap in the legacy 2-CPU path, not a regression: the
  documented WAKE-OK was a 1-CPU run.  Closing it needs the PI path's park-slot
  allocation factored out and reused by the wake chain.

## 2. x2APIC cluster IPIs (TASK B)

### The spin, named first

The guest stopped with its LAPIC tick still running.  The heartbeat's hottest
interrupted RIP was `0xFFFFFFFFA0554A5B`.  The same run's hot EOI RIP was
`0xFFFFFFFFA04652BD`, which disassembles to the `wrmsr` of
`native_apic_msr_eoi` (link address `0xffffffff810652bd`), giving a KASLR slide
of `0x1F400000`.  Therefore:

```
0xFFFFFFFFA0554A5B - 0x1F400000 = 0xffffffff81154A5B
= smp_call_function_many_cond+0x1eb   ->   f3 90   pause
   (the csd_lock_wait() loop: kernel/smp.c csd_lock_wait / smp_cond_load_acquire)
```

So the guest was waiting for a cross-CPU call to be acknowledged by the other
vCPU - a lost IPI, not an APIC register that reads back wrong.

### Root cause: forwarding logical destinations to an xAPIC that lost its LDR

Clover's FADT claims cluster-format destinations, so with the BIOS-enabled
x2APIC path Linux selects the `x2apic_cluster` APIC driver
(`APIC: Switched APIC routing to: cluster x2apic`).  Its IPIs carry
`(cluster << 16) | mask` in the ICR destination field and `APIC_DEST_LOGICAL`.

The driver used to push that 32-bit destination into the real xAPIC's 8-bit
logical destination field and let the **real** LAPIC match it.  But that LAPIC
is an xAPIC owned by the firmware, and Bochs (like hardware) resets LDR to 0 in
`bx_local_apic_c::reset()` - which is exactly what the OS's own INIT-SIPI-SIPI
does to every AP.  An x2APIC guest can never restore LDR (the MSR is
read-only), so the real LDR stayed 0 and *every* logical IPI to that AP matched
no local APIC and was dropped without a trace.  DFR (`0x80E`) was not modelled
at all and LDR (`0x80D`) writes were forwarded although the register is
read-only in x2APIC mode.

### Fix: model the architectural state, decode the destination

* LDR = `((APIC ID >> 4) << 16) | (1 << (APIC ID & 0xF))`, read-only, derived
  from the same per-CPU APIC ID the guest reads from `0x802`.
* DFR = `0xFFFFFFFF`, read-only (writes ignored, reads are stable).
* An ICR write is decoded against that model - physical ID, cluster logical ID,
  the three shorthand forms, all-ones broadcast - and re-issued as **one
  physical xAPIC IPI per matching vCPU**.  A destination that matches no vCPU is
  dropped (counted and logged), never mis-delivered.  `Msr.c`'s INIT/SIPI state
  machine uses the same decoder, so "which CPUs does this ICR name" has one
  answer.

### Result on the x2APIC-only platform (`PcdSse42HvForceX2ApicPlatform` ON,
`PcdSse42HvApicTrace` ON; TEST ONLY, still FALSE by default)

`Sse42HvDxe_x2.efi` sha256
`F152C738B6FFA74FF46F23F4841BA837B01A6007C23559DEEE55BDAC4BAF10D3`;
260 s wall, budget 260 s exhausted, 2 CPUs, KAT 51/51, no resets / VM-entry
failures / triple faults.

* `APIC: Switched APIC routing to: cluster x2apic` - the cluster path is
  exercised.
* The old hang is **gone**: the guest is no longer stopped at
  `smp_call_function_many_cond` / `csd_lock_wait`.  It boots through ACPI/PM
  init (`PM: RTC time`), reaches the SCSI/ATA probe and keeps running for
  370 s of guest time.
* The heartbeat proves the decode is doing the work: `icr=404` trapped ICR
  writes -> `ipi phys=400 drop=0 undeliv=0` (400 logical IPIs re-issued as
  physical, none lost, none undeliverable).
* It still does not reach `/init`, for a different reason: with the IO-APIC
  entry removed from the MADT (`Bogus (zero) I/O APIC address found,
  skipping!`), Linux falls back to the legacy 8259/PIC, whose interrupts arrive
  as ExtINT through LINT0.  Those are not delivered to the guest, so libata
  times out on every command (`ata1: soft resetting link`, `EH complete`,
  repeated for 370 s) and the root disk never appears.  The final guest RIP is
  `mwait_idle+0x46` (the idle loop, resolved with the same KASLR-slide trick),
  i.e. the guest is waiting on the ATA timeouts, not spinning.
* The MADT rebuild with the IO-APIC dropped also leaves a bad table checksum
  (`Incorrect checksum in table [APIC]`), another follow-up item on this
  test-only path.

`PcdSse42HvForceX2ApicPlatform` stays FALSE: the trappable-APIC combination that
boots this guest is the KVM-compat PCD from `docs/X2APIC_KVM_COMPAT.md`.

## 3. Rig verification (private rigs; wall / exit / budget beside every log)

Both rigs, final production artifact (all PCDs at their defaults):

| rig | wall / exit | budget | result |
|---|---|---|---|
| OVMF 2 CPU | 84.1 s / -1 (marker stop) | 240 s | `/init`, 2 CPUs, KAT 51/51, `x2apic enabled by BIOS` + `physical x2apic`, `S3 ARMED`, 2 type-9, resets 0, VM-entry failures 0, triple faults 0, panic 0 |
| Clover 2 CPU | 115.1 s / -1 (marker stop) | 260 s | `/init`, 2 CPUs, KAT 51/51, `S3 ARMED (wake chain)`, 2 type-9, `check_CR0` 0, gate 0, resets 0, VM-entry failures 0, panic 0, boot-services repair fired |

Logs: `bochstest\com1_rm_Ovmf_rr2.out`, `com2_rm_Ovmf_rr2.out`,
`run_rm_Ovmf_rr2.summary.txt`; `com1_rm_Clover_rr2.out`,
`com2_rm_Clover_rr2.out`, `run_rm_Clover_rr2.summary.txt`.

Supporting runs: `bochstest\run_p_Ovmf_pi.out` (PI cycle, 33.3 s / marker
stop / 200 s), `run_p_Clover_s3c1.out` (1-CPU legacy cycle, 134.7 s / marker
stop / 240 s), `run_p_Clover_s3.out` (2-CPU legacy cycle, 240.4 s / budget
exhausted), `run_rm_Clover_x2.summary.txt` (x2APIC-only, 260.4 s / budget
exhausted).

Known rig flakes seen while producing this evidence (same binaries, reruns
green): the documented OVMF reason-1/reason-32 livelock (one run), and two
Clover runs that stalled just before `free_initmem` with **no VM exits at all**
(emulator spinning, guest silent); the identical container was green on the
next run, and the unmodified baseline was green in between, so this is the
documented host/timing flakiness - re-run before believing a red Clover.
