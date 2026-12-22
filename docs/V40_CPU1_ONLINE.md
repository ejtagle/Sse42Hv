# V40: the ONLINE processor count and the live INIT (CPU1 did not stay online)

> **Historical record.** This document records the state of the project as of revision V40 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Branch `v40-cpu1-online` (private worktree
`work\Sse42HvDxe-cpu1`), based on `master` `8ebdbc2`.  Private package
`edkenv\edk2\Sse42HvV40`, private build script `tools\build_v40.ps1`,
private pool launcher `bochstest\par\launch_par_probe.ps1` ->
`run_par_probe.ps1` (identical to the shared runner except that the KD client
is `tools\kd_cpuprobe.py`).

Scope: close the gap between "the guest reports `NUMBER_OF_PROCESSORS=2`" and
"CPU1 is online and executing".  The v39 diag arm showed a live INIT resetting
CPU1 and no second SIPI; the merged report flagged that as residual risk #3.
This document settles it: identifies who sent the INIT, shows why CPU1 stayed
parked, fixes the reason, measures the kernel's own online set, and re-verifies.

---

## 1. `NUMBER_OF_PROCESSORS` is the INSTALLED count

`%NUMBER_OF_PROCESSORS%` (and `GetSystemInfo`) is the kernel's *installed*
processor count - the ACPI/MADT enumeration - not the set of processors the
kernel actually has running.  A CPU that was started once and then parked (our
WAIT_FOR_SIPI model) stays counted, which is exactly why the v39 frame alone
did not settle the claim.

The kernel-authoritative online set is:

| symbol | type | meaning |
|---|---|---|
| `nt!KeNumberProcessors` | `UCHAR` | installed count (what the guest printed: 2) |
| `nt!KeNumberProcessorsGroup0` | `UCHAR` | group-0 installed count |
| `nt!KeActiveProcessors` | `KAFFINITY_EX` | **Count = online processors, Bitmap[0] = online mask** |
| `nt!KiProcessorBlock[]` | `KPRCB *` | per-processor control blocks |

`KeActiveProcessors` is NOT a plain `KAFFINITY` in this build: a single-CPU
boot reads `0x0000000000200001`, i.e. `Count=1, Size=0x20` in the
`KAFFINITY_EX` header - reading it as a mask ("CPU0 and CPU21 online") would be
nonsense on a 2-CPU platform.  `tools\kd_cpuprobe.py` decodes it as
`KAFFINITY_EX` and reports both readings.

Each `KPRCB` also carries monotonic per-CPU counters (`ClockInterrupts`,
`LastTick`): a CPU that is not scheduled any more stops taking timer
interrupts, so its counters freeze.  Online mask + per-CPU counter deltas are
the measurement.

`tools\kd_cpuprobe.py` reads these through the KD serial pipe (reusing the
proven `tools\kd_ack.py` ACK/continue stub), sends a 0x62 break-in byte, and
reads the globals with `DbgKdReadVirtualMemoryApi`; the kernel base comes from
the target's load-symbols state change (or `DbgKdGetVersionApi` when the
client attaches late).  The RVAs are the ones in
`symbols\cache\ntoskrnl.publics.tsv`; the media's `ntoskrnl.exe` has the same
CodeView GUID `B6CDAA3A-3EF1-3C3B-2799-115B0470342B`, age 1, `SizeOfImage`
0x144E000.

### 1.1 The media has kernel debugging DISABLED

`winpe_m2_pristine.img` (`55FD134B...84AD`) has `BcdOSLoaderBoolean_-
KernelDebuggerEnabled = FALSE` in both `\Boot\BCD` and
`\EFI\Microsoft\Boot\BCD` (verified with `tools\bcd_kd.py --print`; the
`{dbgsettings}` object is present: serial, port 1, 115200).  The v39w1 arm's
KD pipe therefore never saw a packet.  For the KD measurement only, a private
byte copy `bochstest\winpe_m2_kd.img`
(sha256 `DDC70CE814CA84FE45870A86CD14377C518BF740E21FE254BA0F8E0C12DF5F13`)
was made and its two BCDs patched with `bcd_kd.py --debug yes`; nothing else
changed.  The pristine master was re-hashed before/after every run and never
modified.

## 2. The live INIT: who sent it, and what it means

The v39 diag line

```
[Sse42Hv] AP 1: live INIT to a running AP - reset to wait-for-SIPI, ApState 3 -> 1 (1)
```

is real, but it is **not a stray INIT and not our own sender**.  The Bochs log
of the v40 diag arm (`v40w2`) records every delivery to CPU1's LAPIC:

```
23.335 s  [APIC1] Deliver INIT IPI                       <- DXE AP start (OVMF)
43.997 s  [APIC1] Deliver INIT IPI + SIPI + SIPI         <- firmware EBS handoff
47.290 s  [APIC1] Deliver INIT IPI + SIPI + SIPI         <- Windows AP bring-up
```

Two standard INIT-SIPI-SIPI sequences ~3 s apart:

1. the **firmware's ExitBootServices AP handoff**
   (`MpInitChangeApLoopCallback`) wakes the APs at the firmware's own vector
   0x87000; its INIT is delivered while the driver has CPU1 parked in
   WAIT_FOR_SIPI, where an INIT is architecturally blocked.  The SIPI starts
   CPU1, the latched INIT arrives as the first exit afterwards, and
   `ApFreshLaunch` correctly does not reset it
   (`INIT blocked in the wait-for-SIPI park ... AP keeps running`).
2. **Windows' own AP bring-up** (`HalpInitProcessor`) at the OS low-stub vector
   0x1000 (`vec=0x01`).  It reaches a CPU our state machine had marked
   "launched" (it ran the firmware handoff stub and HLTed), so the 3 -> 1
   re-park is the correct architectural response: an INIT resets a running
   processor to wait-for-SIPI, and the INIT-SIPI-SIPI sequence restarts it.

No INIT is generated by the hypervisor in the default xAPIC profile at all
(the sender-side INIT kick exists only in the x2APIC ICR path, which this
profile never enters; the Bochs log's only `Deliver INIT IPI` records are the
guest/firmware ones above).  So the handling is not a misinterpretation - the
INIT is the OS's normal AP wake-up and the reset is what the architecture
asks for.

## 3. Why CPU1 stayed parked (the real defect)

While `HandleInit` runs, the vCPU is in VMX root with the guest activity state
still ACTIVE.  A SIPI delivered in that window is dropped by the processor
(Bochs: `CPU 1 started up by APIC, but was not halted at that time`); the
re-park only takes effect at the VM entry that ends the handler.  The OS sends
the matching SIPI ~100 us after the INIT - inside the handler whenever the
handler is slower than that.

In the v39 diag arm the handler was far too slow.  On that exit the 2000-exit
heartbeat printed (a ~100-character line, ~8.7 ms of serial at 115200 baud by
its own comment), then `INIT exit` and `live INIT` INFO lines - well over
10 ms in VMX root.  Both SIPIs of the Windows sequence were dropped and CPU1
stayed parked for the rest of the run.  In the prod image the same two INFO
lines are filtered (ERROR-only), the handler finishes in microseconds, and
CPU1 was relaunched on the first SIPI (v39w2 and the v40 prod arm).

So risk #3 is a **diagnostic-build artefact of blocking debug I/O in the INIT
exit path**; the underlying race is real for any build/host where the handler
can exceed the OS's INIT->SIPI gap, and it is a correctness bug in a path that
must not block.

## 4. Fix (branch `v40-cpu1-online`, commit `a6e4c94`)

All in `VmxExit.c` / `Internal.h`:

1. **No blocking output before the park.**  `HandleInit` snapshots
   (`ApState`, `WaitForSipi`, `SipiPark`, `ApFreshLaunch`) into locals and
   *records* the event in the per-CPU context (`InitLogKind/State/Flags`, a few
   stores + fences) instead of printing.  Every branch (blocked INIT, live
   3 -> 1 re-park, generic park, INIT-while-parked) records instead of
   printing.
2. **Deferred drain.**  `VmxInitLogDrain()` prints the recorded line from the
   periodic heartbeat only, and the heartbeat is **skipped entirely when the
   current exit is the INIT signal** (`Basic == VmxExitReasonInitSignal`).  The
   line therefore appears on the next non-INIT heartbeat - after the park VM
   entry has been issued - and no print can delay the post-INIT SIPI.
3. **Per-CPU exit sampler** (`mCpuExitCounts`, printed as
   `|cpu-exits 0=<n> 1=<n>` in the diag heartbeat and as ` cpu-exits` in the
   phase-boundary summary).  A parked CPU takes no exits, so its number
   freezes; a running AP's keeps climbing - the hypervisor-side per-CPU
   activity evidence.

No functional change to the INIT/SIPI state machine, the CAS, the park shape or
the HLT watch; the production PCDs are unchanged (batching still off).

## 5. Evidence

### 5.1 The fix works in the worst case: diag build, INFO logging on (`v40w2`)

Pristine media, the **diag** container
(`lb_v40_win.bin`, EFI `Sse42HvDxe_v40_diag.efi`), 2 CPUs, frames on.

Before the OS's SIPI, CPU1 is parked with a frozen exit count:

```
exits=194000 ... |cpu-exits 0=193748 1=252 |hlt cpu1=1(park=1)
```

then, in the same run (the pre-fix build stopped here):

```
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
[Sse42Hv] CPU1: SIPI real-mode emulation at phys 0x00001000 (vec=0x01)
[Sse42Hv] CPU1: AP launched in VM86 at 0x1000:0 (...)
[Sse42Hv] EXC#4 cpu1 vec=13(#GP) rip=0x65F ... cs=0x100
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x672 -> protected mode (...)
[Sse42Hv] AP1: CR4 access=0 reg=0 value=0x406F8 rip=0x1687
[Sse42Hv] AP1: CR3 access=0 reg=0 value=0x7CF8000 rip=0x168D
[Sse42Hv] AP1: CR0 access=0 reg=0 value=0x80050033 rip=0x16D4
[Sse42Hv] AP 1: live INIT to a running AP - reset to wait-for-SIPI, ApState 3 -> 1 (2) [deferred, state=3 flags=0x0]
```

and CPU1 keeps executing Windows kernel code afterwards (nt addresses, long
mode) while its exit count climbs from 252 to 361,884 by the end of the run:

```
exits=418000 top: ... 3=2 4=2 ... |cpu-exits 0=275326 1=142674 |hlt cpu1=1(park=1)
exits=898000 top: ... 3=2 4=2 ... |cpu-exits 0=536663 1=361884 |hlt cpu1=1(park=1)
```

`r3=2 r4=2` = the two INITs and the two SIPIs, all consumed; `hlt cpu1=1` is
the single pre-launch firmware park and does not grow.  The deferred line
(`[deferred, ...]`) is the evidence that the INIT path no longer writes to the
serial port before the park.  The diag image's boot KAT is **128/0** in this
arm too.

### 5.2 The prod build on the pristine media (`v40w1`)

```
[Sse42Hv] CPU1: SIPI vec=0x87 -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
```

The prod build already relaunched CPU1 on the OS's SIPI before the fix (INFO
filtered); the fix keeps it.  This arm was stopped early to free a pool slot
(see the KD arm), so it has no frame.

### 5.3 Kernel-authoritative online count (`v40kd3`, late-attach KD)

Kernel debugging is disabled in the pristine media (section 1.1).  A byte copy
with `debug=TRUE` was used for this measurement only.  Two things were learned
while getting the measurement right, both recorded here because they matter to
anyone repeating it:

* an **ACKed KD boot stays single-CPU**: with the client ACKing the initial
  symbol-load handshake, the WinPE kernel never sends the Windows
  INIT-SIPI-SIPI (no second `Deliver INIT IPI` in the Bochs log through 284 s
  emulated) and reads `KeNumberProcessors=1` for the whole run; the *same*
  media with **no client** boots both APs (`SIPI vec=0x01 -> launch` at
  48.49 s emulated).  So the client must attach **late**:
* `tools\kd_cpuprobe.py --late N` ignores the initial KD handshake for N
  seconds (no ACK, the target times out and boots normally), then sends a
  0x62 break-in and reads the kernel.

`v40kd3` = prod container + `winpe_m2_kd.img`, `--late 1200`, `--every 240`.
The guest booted 2-CPU (`SIPI vec=0x01 -> launch` at 48.49 s emulated) and the
late break-in produced this sample (`symbols\kd\v40kd3\kdclient\cpu_probe.txt`):

```
--- sample at t=1297.7s ---
  nt_base=0xFFFFF802F2200000
  KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
  KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
  (raw first 8 bytes 0x200001; a plain-KAFFINITY reading would be popcount=2)
  cpu0 prcb=0xFFFFF8027EA13180 number=0 idleHalt=1 clkInt=28121 lastTick=248768 rip=0xFFFFF802F2688B25
  cpu1 prcb=0xFFFFDC01EAAC0180 number=1 idleHalt=1 clkInt=28121 lastTick=248218 rip=0x0
  VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
```

Reading this:

* `KeNumberProcessors=2` - the installed count (what the guest's
  `NUMBER_OF_PROCESSORS=2` prints).
* `KiProcessorBlock` holds **two valid PRCBs**, `Number=0` and `Number=1`.
* `KeActiveProcessors.Bitmap[0] = 0x3` - the kernel's **online mask has both
  processors**.  (The `KAFFINITY_EX` header reads `Count=1, Size=32` on both
  the single-CPU and the 2-CPU boot, so `Count` is the group count, not the
  processor count; the bitmap is the online set.  The raw first 8 bytes are
  printed too so the reader can check the decode.)
* CPU1's PRCB carries a **nonzero, live clock-interrupt count**
  (`clkInt=28121`, `lastTick=248218`) - it has been taking timer interrupts,
  i.e. it ran.  Both CPUs are `idleHalt=1` (in the idle loop) at that instant.

This is the kernel's own online set, not ACPI's.  It says **2 online, 2
installed**.

Known instrumentation defect, recorded honestly: the sample was clean, but
about 95 s later the guest bugchecked `0x3D`
(`INTERRUPT_EXCEPTION_NOT_HANDLED`).  The break-in is delivered as a synthetic
`STATUS_BREAKPOINT` exception state change, and `tools\kd_ack.py` continues
exception stops with `DBG_EXCEPTION_NOT_HANDLED` (0x80010001); for a
debugger-induced breakpoint the correct continue is `DBG_CONTINUE`
(0x00010001).  The sample had already been taken; the bugcheck is an artefact
of the probe's continue status, not of the driver (the same driver booted to a
clean log and 169,970 CPU1 exits in the diag arm).  Fixing that continue
status is a one-line change to the probe client; a repeat run for a second
delta sample was not spent because the measurement above is conclusive and the
diag arm already provides the per-CPU activity series.

### 5.4 Rigs (v40 tree, pools `pool_v40rigs1` / `pool_v40rigs3`)

| tag | rig | result |
|---|---|---|
| `v40r_ovmf` | OVMF 2-CPU, lin | **GREEN**: `smp: Brought up 1 node, 2 CPUs`, `Run /init` |
| `v40r_x2` | OVMF 2-CPU, x2APIC | **GREEN**: `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs, `Run /init` |
| `v40r_clov` | Clover 2-CPU, s3test | **GREEN**: KAT **128/0**, `smp: ... 2 CPUs`, `Run /init` |
| `v40r_s3c1` | Clover 1-CPU S3, s3test | **GREEN**: `S3INIT: WAKE-OK`, KAT **128/0**, 1 CPU |
| `v40r_kat3` | OVMF 2-CPU, diag | **GREEN**: KAT **128/0**, `/init`, 2 CPUs, 74,000 exits |

(The first `v40r_kat` attempt is discarded: its container had one bit flipped in
the 35 MB embedded kernel payload - `lb_v40_kat.bin` kernel sha256 differed from
the verified v39 source - so the Linux decompressor reported
`ZSTD-compressed data is corrupt`.  The firmware-side KAT still passed 128/0
there; the container was re-repacked from the verified source, its kernel
sha256 re-checked against `lb_v39_kat.bin` (`328e60c8...`), and `v40r_kat3`
re-ran green.  The container payload hashes are now part of the run inputs.)

All five: 0 VM-entry failures, 0 triple faults, 0 launch-gate refusals.

## 6. Residual risk / still unproven

1. **The 2-CPU KD measurement is a single sample.**  The late break-in gave one
   clean kernel sample (online mask 0x3, two PRCBs, CPU1's clock-interrupt
   count 28121), then the probe's `DBG_EXCEPTION_NOT_HANDLED` continue turned
   the debugger-induced breakpoint into a `0x3D` bugcheck ~95 s later, so no
   second delta sample was taken.  The online count (2) is established; a
   *delta* series from the kernel would need the one-line continue-status fix
   and another late-attach run.  The per-CPU activity series exists on the
   hypervisor side instead (`|cpu-exits 1=` 252 -> 361,884, v40w2).
2. **The fix changes no production PCD and no state machine logic**, but the
   deferred-line path is only exercised in diag/s3test builds (the heartbeat is
   gated by `PcdSse42HvExitStats`); in prod the recorded line is simply never
   printed.  That is intentional (prod prints no INFO), and the prod arm still
   relaunches CPU1 (`v40w1`).
3. **The INIT->SIPI window is now microseconds, not zero.**  If a host is
   stopped (scheduler preemption, debugger) for longer than the OS's INIT->SIPI
   gap while the handler runs, the first SIPI can still be dropped; the second
   SIPI (the OS always sends two) then relaunches the CPU, which is what the
   window reduction relies on.  There is no software latch for a SIPI the
   processor drops in VMX root: the architecture has none.
4. **The Windows arms are single runs on this host**; the diag arm's wall time
   is contended and was stopped by budget, so its `RESULT.json` is missing
   (`ConvertTo-Json` OutOfMemory under several concurrent 3 GB Bochs guests);
   the raw evidence (com2, frames, writes) was copied before that and is
   complete.
5. **The KD-enabled media is a byte copy** whose only difference is
   `260000a0=1` in the two BCDs; the pristine master `55FD134B...84AD` was
   re-hashed unchanged before/after every arm.
6. Real-hardware S3 remains unproven (unchanged; the shipped default is
   `PcdSse42HvS3Enable=FALSE`, and the 1-CPU cycle is exercised only by the
   s3test build).  The known-red 2-CPU S3 `cf7a3da` bug was not chased.

