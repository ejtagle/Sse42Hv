# V40: the ONLINE processor count and the live INIT (CPU1 did not stay online)

Date: 2026-12-02.  Branch `v40-cpu1-online` (private worktree
`work\Sse42HvDxe-cpu1`), based on `master` `8ebdbc2`.  Private package
`edkenv\edk2\Sse42HvV40`, private build script `tools\build_v40.ps1`.

Scope: close the gap between "the guest reports `NUMBER_OF_PROCESSORS=2`" and
"CPU1 is online and executing".  The v39 diag arm showed a live INIT resetting
CPU1 and no second SIPI: the merged report flagged that as residual risk #3.
This document settles it: measures the kernel's own online set, identifies who
sent the INIT, fixes the reason the AP stayed parked, and re-verifies.

---

## 1. What `NUMBER_OF_PROCESSORS` is (and is not)

`%NUMBER_OF_PROCESSORS%` (and `GetSystemInfo`) comes from the kernel's
*installed* processor count - the ACPI/MADT enumeration - not from the set of
processors the kernel actually has running.  A CPU that was started once and
then parked (our WAIT_FOR_SIPI model) stays counted.

The kernel-authoritative online set is:

| symbol | type | meaning |
|---|---|---|
| `nt!KeNumberProcessors` | `UCHAR` | installed count (what the guest printed: 2) |
| `nt!KeMaximumProcessors` | `ULONG` | `KiProcessorBlock` array bound |
| `nt!KeActiveProcessors` | `KAFFINITY` | **the online processor mask** |
| `nt!KiProcessorBlock[]` | `KPRCB *` | per-processor control block |

and each `KPRCB` has monotonic per-CPU counters (`ClockInterrupts`,
`LastTick`): a CPU that is not scheduled any more stops taking timer
interrupts, so its counters freeze.  Those two facts are the measurement:
online mask + per-CPU counter deltas.

`tools\kd_cpuprobe.py` reads exactly these through the KD serial pipe (the
proven `tools\kd_ack.py` ACK/continue stub, plus a 0x62 break-in byte and
periodic samples), so the numbers come from the running kernel, not from the
hypervisor's view.

## 2. The live INIT: what sent it, and what it means

The v39 diag log line

```
[Sse42Hv] AP 1: live INIT to a running AP - reset to wait-for-SIPI, ApState 3 -> 1 (1)
```

is real, but it is **not a stray INIT and not our own sender**.  The Bochs log
of the same arm records every INIT delivery to the target LAPIC:

```
43.994 s  [APIC1] Deliver INIT IPI
43.998 s  [APIC1] Deliver Start Up IPI
43.998 s  [APIC1] Deliver Start Up IPI
47.210 s  [APIC1] Deliver INIT IPI
47.210 s  [APIC1] Deliver Start Up IPI
47.210 s  [APIC1] Deliver Start Up IPI
```

Two standard INIT-SIPI-SIPI sequences, ~3 s apart:

1. the **firmware's ExitBootServices AP handoff** (`MpInitChangeApLoopCallback`
   wakes the APs at the firmware's own vector 0x87000 so they can check in;
   the same vector the firmware used during DXE).  Its INIT is delivered while
   our driver has CPU1 parked in WAIT_FOR_SIPI, where an INIT is architecturally
   blocked; the SIPI starts it, and the latched INIT is delivered as the first
   exit afterwards.  `ApFreshLaunch` recognises that one and does not reset the
   AP (`INIT blocked in the wait-for-SIPI park ... AP keeps running`).
2. **Windows' own AP bring-up** (`HalpInitProcessor`), at the OS's low-stub
   vector (0x1000, `vec=0x01`).  This INIT reaches a CPU that our state machine
   had marked "launched" (it had run the firmware handoff stub and HLTed), so
   the 3 -> 1 re-park is the correct architectural response: an INIT resets a
   running processor to wait-for-SIPI, and the INIT-SIPI-SIPI sequence restarts
   it.

So the handling is not a misinterpretation: the INIT is the OS's normal AP
wake-up, and the 3 -> 1 transition is what the architecture asks for.  The
defect is what happened **next**.

## 3. Why CPU1 stayed parked (the real defect)

While `HandleInit` runs, this CPU is in VMX root with the guest activity state
still ACTIVE.  A SIPI delivered in that window is dropped by the processor
(Bochs: `CPU 1 started up by APIC, but was not halted at that time`); the
re-park only takes effect at the VM entry that ends the handler.  The OS sends
the matching SIPI ~100 us after the INIT - inside the handler if the handler
takes longer than that.

In the v39 diag arm the handler was far too slow: on that exit the 2000-exit
heartbeat printed (~8.7 ms of serial at 115200 baud, by its own comment), then
the `INIT exit` INFO line, then the `live INIT` INFO line - >10 ms in VMX root.
Both SIPIs of the Windows sequence were dropped; the CPU parked and never came
back for the rest of the run.  In the prod image the same two INFO lines are
filtered (ERROR-only), the handler finishes in microseconds, and CPU1 was
relaunched on the first SIPI (`SIPI vec=0x01 -> launch (activity=3 waitSipi=1
apState=1 ...)`).

So risk #3 is a **diagnostic-build artefact of blocking debug I/O in the INIT
exit path**, but the underlying race is real for any build/host where the
handler can exceed the OS's INIT->SIPI gap.  It is a correctness bug in a
path that must not block.

## 4. Fix (branch `v40-cpu1-online`)

All in `VmxExit.c` / `Internal.h`:

1. **No blocking output before the park.** `HandleInit` snapshots
   (`ApState`, `WaitForSipi`, `SipiPark`, `ApFreshLaunch`) into locals and
   *records* the event in the per-CPU context (`InitLogKind/State/Flags`,
   a few stores + fences) instead of printing it.  Every branch (blocked INIT,
   live 3 -> 1 re-park, generic park, INIT-while-parked) records instead of
   printing; the prints are gone from the critical path.
2. **Deferred drain.** `VmxInitLogDrain()` is called from the periodic
   heartbeat only, and the heartbeat is **skipped when the current exit is the
   INIT signal** (`Basic == VmxExitReasonInitSignal`).  So the deferred line
   appears on the next non-INIT heartbeat - after the park VM entry has been
   issued - and no print can ever delay the post-INIT SIPI.
3. **Per-CPU exit sampler** (`mCpuExitCounts`, printed as
   `|cpu-exits 0=<n> 1=<n>` in the diag heartbeat and as ` cpu-exits` in the
   phase-boundary summary).  A parked CPU takes no exits, so its number
   freezes; a running AP's keeps climbing.  This is the hypervisor-side
   per-CPU activity evidence.

No functional change to the INIT/SIPI state machine, the CAS, the park shape,
or the HLT watch; the production PCDs are unchanged (batching still off).

## 5. Evidence

(filled in by the runs below)

## 6. Residual risk

(filled in)
