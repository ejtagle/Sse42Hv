# V34: AP lifecycle — the silently disappearing CPU

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Branch `v34-ap-lifecycle` (private worktree
`work\Sse42HvDxe-ap`), based on `master` `6def30b`.  Private package
`edkenv\edk2\Sse42HvV34`, private build script `tools\build_v34.ps1`.

Scope: the AP-lifecycle defects that can make a CPU silently disappear, which
is the best-supported explanation for the "random bugchecks" (a fixed build
loses an AP and the OS then copes with it: IPI timeouts, scheduler deadlock).

---

## 1. Priority 1 — `ApHltWatch` was never disarmed when the OS launched the AP

### 1.1 Mechanism (confirmed in code, before the fix)

`VmxArmApHltExiting` (VmxExit.c) arms `PROC_HLT_EXITING` and sets
`Ctx->ApHltWatch = TRUE` on every firmware-started AP.  While that flag is set,
`VmxApHltParkToWaitForSipi` (called from `HandleHlt`) treats **any IF=0 HLT** as
a firmware park and rewrites the guest state:

```
GUEST_ACTIVITY_STATE = WAIT_FOR_SIPI
ApState = 0, WaitForSipi = TRUE, SipiPark = TRUE, SipiVector = 0
```

The only disarms were (a) an IF=1 HLT on that CPU and (b) the park itself.
**`HandleSipi` and `SipiEmulateAndLaunch` never cleared `ApHltWatch` or the HLT
exiting bit**, so after the OS started the AP:

* HLT exiting stayed armed for the rest of the process lifetime (every HLT on
  that AP cost a VM exit), and
* the first OS `cli; hlt` on that AP was converted into the firmware
  WAIT_FOR_SIPI park: the CPU stops executing, leaves the OS's running set, and
  only an INIT+SIPI can bring it back.  Windows executes `cli; hlt` on an AP in
  real paths (`KeBugCheckEx` -> `HalStopOtherProcessors`, processor parking /
  sleep, some idle/DPC paths).

A vanished AP ⇒ IPI timeouts ⇒ `CLOCK_WATCHDOG_TIMEOUT` / scheduler deadlock —
a "random bugcheck" with no defect in any single exit path, and one that
disappears when the guest is slower to reach that state (A1/A2 both reduce
exits/overhead, which is consistent with the measured p=0.0071).

### 1.2 Fix

* New per-CPU latch `VMX_CPU_CONTEXT.ApHltWatchRetired` (Internal.h).
* `VmxDisarmApHltWatch(CpuIndex, Retire)` (VmxExit.c, exported):
  clears `ApHltWatch`, clears the HLT/MWAIT exiting bits **unless an ACKed
  interrupt is still queued** (that path owns them), and with `Retire = TRUE`
  sets the latch so the watch can never be re-armed.
* Called with `Retire = TRUE` at **every launch**:
  * `HandleSipi` launch branch (before the guest runs),
  * `SipiEmulateAndLaunch`, both success points (VM86 launch and protected-mode
    launch — this also covers the sender-side INIT launch in `HandleInit`),
  * and at the readiness-probe re-park with `Retire = FALSE` (the probe is not a
    launch: the CPU goes back into the park and the OS still has to start it).
* `VmxArmApHltExiting` refuses to re-arm a retired CPU (a VMCS re-setup after
  S3/relaunch can no longer resurrect the defect).
* Belt-and-braces park guard: `VmxApHltParkToWaitForSipi` returns FALSE (i.e.
  the HLT keeps its architectural meaning) for an OS-owned CPU, via the pure
  predicate `VmxApHltParkIsOsOwned (Retired, ApState)` = `Retired || ApState==3`,
  and logs the refusal (bounded).
* Boot KAT `VmxApLifecycleSelfTest` pins the six-case ownership table
  (state 0/1/2 parkable; state 3 and retired never) and refuses to launch the
  guest if it fails.

### 1.3 Can an OS-owned AP still vanish?  (evidence)

Log signals after the fix, per run:

* `CPU<n>: AP HLT watch RETIRED (HLT exiting cleared - this CPU is owned by the
  OS from now on)` — the disarm happened at the launch;
* `CPU<n>: IF=0 HLT -> WAIT_FOR_SIPI park #<n>` must appear **only before** the
  retire line for that CPU; a park line after a retire line would be the defect;
* `CPU<n>: IF=0 HLT on an OS-owned AP ... NOT parking it` — the guard fired
  (counted, bounded).  Absence is the normal case.

(Measured counts in §5.)

---

## 2. Priority 2 — VM86 AP launch and unhandled `#GP` (`PcdSse42HvVm86GpHalt`)

Measurement build: `-Profile gphaltlin` (Linux) / `gphalt` (Windows) sets
`PcdSse42HvVm86GpHalt=TRUE`, which turns an unhandled VM86 `#GP` from "skip
`SkipLen` bytes and resume" into a loud halt that names CS:RIP, the bytes and
the register state.

The question: does the Windows/Linux AP start ever hit an unhandled `#GP`
(which would leave the AP half-configured and faulting much later)?

Result: **see §5** — `VM86: unhandled #GP` lines during AP start: yes/no.

---

## 3. Priorities 3

### 3.1 (audit 2.2) event injection vs STI/MOV-SS blocking — fixed

`GuestCanAcceptInterrupt*` already refused to arm an external interrupt while
interruptibility bits 0:2 were set, but the state can change *after* that check
(a park, a CR write, the write-back).  Two changes:

* a single choke point at the dispatcher tail: an armed **external interrupt**
  (VM-entry interruption type 0) is re-checked against
  `GUEST_INTERRUPTIBILITY & 3` at resume time; if blocked it is moved back to
  the per-CPU queue, the entry field is cleared, and interrupt-window + HLT
  exiting stay armed, so the vector is delivered when the guest really can take
  it (bounded log, counter `mBlockedArmDeferrals`).
* `VmxRepairEntryState (Field == 6)` no longer truncates RIP/RSP.  A
  "repaired" AP resumed at `RIP & 0xFFFFFFFF` is worse than a halt: it runs at an
  address the guest never executed and its later fault names the fabricated
  address.  The full 64-bit RIP/RSP is now logged and the entry failure takes
  the forced-guest-#GP path (`VmxForceGuestFaultOnEntryFailure`), which also
  logs the original values before it builds a legal entry state.

### 3.2 (audit 2.5) INIT/SIPI races — fixed

* `HandleInit`'s 3 → 1 re-park is now a compare-exchange, and the pre-launch
  publication (`WaitForSipi = TRUE`, `SipiVector = 0`) plus the park write happen
  **before** the transition (a plain store could become visible first and let
  the sender claim 1 → 2 while the flags still held old values).
* The sender (`Msr.c`) publishes `ApLastSipiVector` **before** the 1 → 2 CAS.
  The old order (claim, then store) could launch the trampoline at vector 0.
  On x86 a store is ordered before a locked CAS, so the swap is sufficient.

### 3.3 (audit 2.6) S3 refused while the guest was not told — **mostly already
fixed; verified, not restructured**

Verified in tree: `Sse42HvAcpiApplyS3Policy(FALSE)` renames every `\_S3`
(`Name(_S3,...)`, `Name(\_S3,...)`, `Method(_S3,...)`, `Method(\_S3,...)`) in the
recorded DSDT/SSDTs and re-checksums those tables, and `HandleIoInstruction`
drops S3-typed `SLP_EN` writes while disarmed.  The "a `_S3` definition could not
be renamed" residual was **already** `DEBUG_ERROR` (AcpiSleep.c).  ACPI has no
FADT "S3 supported" flag - the S-states are expressed by `\_S3` - so removing
`\_S3` is the correct lever; nothing else was restructured.

Added: a loud `DEBUG_ERROR` line at ReadyToBoot stating which contract the guest
gets (`S3 DISARMED - the guest is offered no suspend state` or `S3 ARMED`), so a
disarmed boot can never be silent again.  This is independent of the open
2-CPU `cf7a3da` bug.

### 3.4 (audit 2.3) queue eviction — counted, and corrected

* The overflow backstop stays counted (`mIntrDropped`, bounded log).
* **Correction (second audit):** the victim selection was inverted — it kept the
  **largest** priority class, i.e. it dropped the timer/IPI class first.  It now
  evicts the **least urgent** class (smallest `vector >> 4`).
* The evicted vector is **EOIed** deliberately (`ApicMsrWrite(0x80B, 0)`, the
  portable xAPIC/x2APIC form) and the line records victim, class, count and EOI.
  Residual risk, documented in code: an xAPIC EOI retires the LAPIC's current
  highest in-service class, which is not necessarily the victim; with v32/A1 the
  queue is VM86-phase-only and an overflow needs 64 distinct vectors pending, so
  the path is a backstop.  Doing nothing left the evicted class wedged forever.

### 3.5 (audit 2.4) Clover boot-services repair — assessed, kept lazy

* Current shape: firmware-vendor ("CLOVER") gated, `GetMemoryMap` wrapper ORs
  `EFI_MEMORY_RUNTIME` into boot-services descriptors, and the EFI_BOOT_SERVICES
  table is snapshotted and restored.  The restore is single-writer
  (CAS 1 → 3 → 2) and per-8-byte-slot.
* **Moving the restore into the ExitBootServices callback is not safe**: DxeCore
  zeroes `gBS` (`CoreExitBootServices: ZeroMem (gBS); gBS = NULL`) *after* the
  notifications are dispatched, so at callback time the table is still intact
  and the snapshot would be pointless; the firmware runtime driver calls happen
  after the zeroing, which is exactly why the restore must be lazy (triggered by
  the "BOOTSERV" signature disappearing on a VM exit).  Keeping the lazy path.
* No PCD was added on purpose: the vendor gate is already the stronger control
  (on non-Clover firmware the `NOT armed ... is not CLOVER` line is printed and
  nothing is ever written), and a default-FALSE PCD would remove a fix Clover
  needs from the single shipped image.  Recording the assessment here is the
  deliverable the audit asked for.

### 3.6 (audit 2.8) host IDT `#PF` — added

Root IDT vector 14 now points at `VmxHostPfHandler` (VmxExitAsm.S), which passes
CR2 and the interrupted RIP to `VmxHostPageFaultFatal` (VmxExit.c): one
`DEBUG_ERROR` line naming both, POST 0xE2, then dead loop.  It does **not**
recover (a root page fault means the hypervisor touched an unmapped address;
resuming unknown state is silent corruption).  IST slots are not configured
(`VmxHostBuildGdtAndTss` leaves IST=0) so a stack-overflow `#PF` would fault
again; that is documented in the code and is the reason the values are packed
into the log line as early as possible.

### 3.7 (audits 2.9/2.10/2.11) LOW — fixed

* 2.9: `LMSW`/`CLTS` now apply the same `(CR0 | CR0_FIXED0) & CR0_FIXED1`
  hardening as `MOV CR0`; `LMSW PE=0` can no longer clear the live PE and turn
  the next entry into a reason-33 failure.
* 2.10: the four "unknown/unemulated MSR" `DEBUG_WARN` sites are rate-limited
  through `MsrLogUnknown` (first 8, then one per 1024 with the running total).
* 2.11: `VmxLeaveVm86RealMode` re-derives the IA-32e entry control from
  `EFER.LMA` unconditionally (and logs when the `Vm86SavedEntryCtls` snapshot was
  missing), instead of leaving the VM86-programmed control in place when the
  snapshot save had failed.

### 3.8 Second-audit items

* **Queued interrupt injection ignored CR8/TPR — real, fixed.**  Long-mode
  injection from the queue *is* reachable: since v32/A1 external-interrupt
  exiting is VM86-only, but a vector ACKed and queued during a VM86 phase is
  deliberately kept queued when the guest leaves VM86, and is then injected in
  long mode by `HandleInterruptWindow` / the HLT delivery path - with no TPR
  test.  New `VmxVectorAllowedByTpr` (`vector >> 4 > CR8[3:0]`, always true for
  vectors < 16) is applied in both injection paths, after a CR8 write, and in a
  per-exit tail retry; a blocked head is **not** popped.  The window exiting bit
  is cleared on a block (a window exit with nothing injected re-fires immediately
  and would livelock the vCPU) and re-armed by the tail/CR8/HLT retry points.
  Counter `mIntrBlockedByTpr` + bounded log tells us whether it happens at all.
* **`PcdDebugPropertyMask 0x7` put `ASSERT()`s in the exit path — real, fixed.**
  Measured: `ASSERT [` is present in the RELEASE `Sse42HvDxe_v33prod.efi`
  (`MDEPKG_NDEBUG` is not passed by this CLANGPDB toolchain), and
  `BaseDebugLibSerialPort`'s `DebugAssert` ends in `CpuDeadLoop()`.  The shipped
  DSC now sets `PcdDebugPropertyMask|0x4` (ASSERT off, print/code on); the diag
  profile sets 0x7 explicitly so bring-up keeps assert-and-stop.
* **`GetGuestBytes` and the PG=0 illusion — corrected.**  While the illusion is
  armed the guest believes paging is off, so its linear addresses are physical
  and `VMCS_GUEST_CR3` holds our identity PDPT, not the guest's tables.  The
  walker is now told "unpaged" in that state (`State.Cr0 &= ~CR0_PG`) rather than
  being pointed at `ShadowCr3`, which would apply page tables the guest is not
  using - the guest's view is the correct one, and it also avoids walking a CR3
  that is not a legal PAE PDPT (the measured below-1-MiB case).
* **Queue eviction inverted — fixed** (§3.4).
* **S3 "not told" — partly wrong, verified** (§3.3).

---

## 4. Builds, rigs, KAT

### Builds (private package `Sse42HvV34`, `tools\build_v34.ps1`)

| profile | purpose |
|---|---|
| `prod` | shipped PCDs (ERROR only, ASSERT off) — Windows arm |
| `lin` | prod + `LinuxDropIoApic` — Linux OVMF rig |
| `s3test` | diag + `S3TestArm` — Clover S3 rigs |
| `x2` | prod + `ForceX2ApicPlatform` — x2APIC rig |
| `diag` | ERROR+INFO + exit stats — KAT run |
| `gphalt` / `gphaltlin` | prod/lin + `Vm86GpHalt=TRUE` — audit 2.7 measurement |

Artifacts and sha256 are recorded in §5.

### Rigs (parallel runner, unique `v34*` tags, `diskMode=volatile`)

Pool 1 (Linux, 6 jobs, `tmp\v34_linux.json`): `v34lin` (OVMF 2-CPU Linux),
`v34s3c1` (Clover 1-CPU S3, must print `S3INIT: WAKE-OK`), `v34x2` (OVMF
x2APIC), `v34s3c2` (Clover 2-CPU S3 — expected RED, `cf7a3da`), `v34gp` (same
Linux with `Vm86GpHalt=TRUE`), `v34kat` (diag; the AP lifecycle KAT line).

Pool 2 (Windows, 6 jobs, `tmp\v34_win.json`, N=3 per arm): `v34w1a..c` (prod),
`v34wg1..3` (`Vm86GpHalt=TRUE`).  Media: one read-only master
`winpe_m2_pristine.img` whose sha256 must be `55FD134B…` before any arm counts
(checked by `tmp\v34_win_score.ps1`).

Containers: `tmp\v34_containers.ps1` repacks the shared read-only Linux/Clover/
WinPE payloads with the private EFI (only the hypervisor blob changes);
outputs are `bochstest\par\lb_v34_*.bin`.


## 5. Results

### 5.1 Builds (all `rc=0`, 0 compiler warnings, 468,096 B each)

| profile | sha256 |
|---|---|
| prod | `33A32665B58A2567D8B5EE97D9BC481FE42A67323EA8989877A0A908CB931639` |
| lin | `CEB785C0C1842CA40DC31244B81C09323B935F413B3469DBB71E78288194A13F` |
| s3test | `43B4D7934F585F236F2A20B92B746C62B62A162A7E357D7D28A92DD2C731BC92` |
| x2 | `76566BC98C06CCEE752A00F3B6AAB0F49AF8021E93DF08DE62FEA2BF0A82210C` |
| gphalt | `48ABDFE980A966363C48F9D817B662FD6DD532B2AF901F5EC08571F300104FD7` |
| gphaltlin | `20157CC842BB0CD8393E9ED0E9A6C1F08A538358C4CDFFA508356B124BB8258D` |
| diag | `E653B0D997FB2016807CA8A4894A8E06A12606C52B1F1FAF23C690E945710DCD` |

Containers (only the hypervisor blob replaced): `lb_v34_lin.bin`
`5A2163B2…`, `lb_v34_x2.bin` `8DFC16AE…`, `lb_v34_gplin.bin` `FDD3DA07…`,
`lb_v34_kat.bin` `C91A2AA2…`, `lb_v34_s3.bin` `32D9A119…`, `lb_v34_win.bin`
`DFDB5401…`, `lb_v34_wgp.bin` `04980CFD…`.

### 5.2 Priority 2 measurement (`Vm86GpHalt`)

Two independent lines of evidence:

1. **No unhandled VM86 `#GP` is logged by any guest we can boot.**  The skip
   path prints its first sites at `DEBUG_ERROR` ("`VM86: unhandled #GP #n … -
   unhandled`" / "`- skipping N byte(s) and resuming`"), which survives the
   shipped `DEBUG_ERROR`-only print level.  Zero such lines appear in:
   * the Linux/OVMF diag run (`v34kat`, 47 KB of driver log),
   * the Clover 1-CPU and 2-CPU S3 diag runs (360 KB of driver log each),
   * the Linux/OVMF prod run (`v34lin`),
   * all six Windows runs (the only driver-output channel, COM2, contains no
     `Sse42Hv` line at all in a clean prod boot - the level filter, not a dead
     channel: the same config on a diag image carried 47 KB).
2. **The `Vm86GpHalt=TRUE` images were built and booted** (Linux/OVMF `v34gp`,
   Windows `v34wg1..3`).  Build validity was checked at the generated-module
   level: the clean `gphalt` build has
   `#define _PCD_VALUE_PcdSse42HvVm86GpHalt ((BOOLEAN)1U)` in the module's
   `AutoGen.h` (and the same build under `prod` has 0).  The two images differ
   by only two bytes of code, i.e. clang folded the flag through the const PCD
   global; the halt is therefore a *cold* path that these guests never enter -
   which is the result: the Linux arm still reached `Run /init` with 2 CPUs,
   and all three Windows gphalt runs booted, ran the full ~700 s and stayed
   clean (a halt would have stopped the vCPU at the first unhandled `#GP`).

Conclusion for the audit's question: **no unhandled `#GP` appears during AP
start — or anywhere else — in Linux (OVMF and Clover) or Windows under this
tree.**  The concern is refuted for these guests; the skip policy was not
exercised by any of them, so the "skip only a known-benign set" change is not
justified by evidence and was not made.



### 5.3 Linux pool (6 jobs, 3 workers, pool_20261202_020058)

| tag | profile | wall s | guest | verdict / evidence |
|---|---|---|---|---|
| v34lin | lin | 92.0 | `/init` @ 11.28 s | **GREEN**: `smp: Brought up 1 node, 2 CPUs`, `Total of 2 processors activated`, `Run /init as init process` |
| v34kat | diag | 96.1 | `/init` @ 12.29 s | **GREEN**: 2 CPUs, KAT `126/0` + `KAT AP-HLT-park ownership: PASS (6/6)`; `CPU1: AP HLT park armed` → `CPU1: AP HLT watch RETIRED (HLT exiting cleared - this CPU is owned by the OS from now on)` → `INIT exit: CPU1 state=3`; no `IF=0 HLT -> WAIT_FOR_SIPI park` after the retire |
| v34gp | gphaltlin | 88.4 | `/init` @ 11.66 s | **GREEN**: 2 CPUs; no `VM86: unhandled #GP` and no `halting instead of skipping` anywhere (the gphalt build would have stopped on the first one) → **audit 2.7: no unhandled VM86 #GP on the Linux/OVMF boot** |
| v34x2 | x2 | 102.7 | `/init` @ 26.51 s | boots to `/init`, but **1 CPU** (`CPU1 failed to report alive state` @ 17.49 s). **Pre-existing at master**, not a v34 regression: the archived `v33x2` evidence at `6def30b` shows the identical line at 17.56 s and `Total of 1 processors activated`. |
| v34s3c1 | s3test | 161.9 | `S3INIT: WAKE-OK` | **GREEN** for the 1-CPU S3 rig (marker reached, KAT 126/0). Post-marker the driver re-launches AP1 and it triple faults at `rip=0xFF65` — see §5.4 (the same pre-existing signature, reached only because the kill happened later than in the archived master run). |
| v34s3c2 | s3test | 152.8 | `S3INIT: WAKE-OK` | **RED as expected (`cf7a3da`)**: CPU1 launched after the wake (`SIPI vec=0x8F -> launch`, `left VM86 at rip=0x1044 -> protected mode`), then `*** GUEST TRIPLE FAULT *** rip=0xFF65 rsp=0x94020 cr0=0x80050033`, `CPU1 triple fault contained: AP parked`; the BSP keeps running (exits continue to 94,000). Priority 1 did **not** change this signature — the AP is lost to the 0xFF65 guest fault, not to the HLT park. |



### 5.4 Windows arm (N=3 at the full 900 s budget, plus 3 that hit the log cap)

One read-only master `winpe_m2_pristine.img`, sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`
(verified before and after: `disk_unchanged = True`), `diskMode=volatile`,
`bc_w_run_shell3.txt`, 3 workers, otherwise idle host.

| tag | arm | wall s | stop | crash verdict |
|---|---|---|---|---|
| v34w1d | prod | 900 | budget | **CLEAN (high)** - 0.1% blue, screen still changing 0.2 s before the end |
| v34w1e | prod | 900.1 | budget | **CLEAN (high)** - 0.0% blue, still changing 28.5 s before the end |
| v34w1f | prod | 900 | budget | **CLEAN (high)** - 0.1% blue, still changing 3.4 s before the end |
| v34w1a/b/c | prod | 697/717/712 | log-cap | CLEAN (high) - 0.0% blue, still changing ~48 s before the end |
| v34wg1/2/3 | gphalt | 695/692/708 | log-cap | CLEAN (high) - 0.0% blue, still changing ~48 s before the end |

**0 crashes in 9 runs** (0/3 at the full 900 s that matches the baseline arms'
budget; 0/9 including the log-capped ones).  Fisher one-sided against the
session's own baseline counts: 0/3 vs 3/4 -> p = 0.114; 0/3 vs 5/6 -> p = 0.048;
0/9 vs 8/10 -> p = 0.0006.  **N=3 at 900 s is weak** - this is consistent with
the fix, not proof of it.

**"A CPU vanished" signals in the fixed Windows arms: absent.**  `*** GUEST
TRIPLE FAULT ***` and `CPU<n> triple fault contained: AP parked` and `IF=0 HLT ->
WAIT_FOR_SIPI park` are all `DEBUG_ERROR`, so they would appear in a shipped
(ERROR-only) log.  All nine Windows runs have **zero** driver lines on COM2
(404 B = the firmware's BdsDxe banner): no triple fault, no AP parked, no HLT
park.  (Positive control for the channel: the same config on the diag image
carried 47 KB / 463-702 driver lines.)

**Log cap.**  Six of the nine runs stopped at `log-cap` (32 MB) after ~700 s:
Bochs logs one `VMREAD: not supported field 0x00002806` line (guest DS segment
selector, which Bochs does not implement) per VM86 thunk entry - 538,492 of
546,381 log lines in v34w1a.  That is pre-existing and independent of v34, but
it truncates a 900 s arm to ~700 s; the three 900 s runs were made with
`maxLogMB = 160`.  Any future Windows A/B must raise that cap or it will miss
late bugchecks (the reference 0xA was at 839 s).

### 5.5 Two-CPU S3 and the pre-existing `0xFF65` signature

* Clover 2-CPU S3 (`v34s3c2`): `S3INIT: WAKE-OK`, then the post-wake AP launch
  (`CPU1: SIPI vec=0x8F -> launch`, `left VM86 at rip=0x1044 -> protected
  mode`) ends in `*** GUEST TRIPLE FAULT *** rip=0xFF65 rsp=0x94020
  cr0=0x80050033` + `CPU1 triple fault contained: AP parked`, BSP keeps running
  to 94,000 exits.  **Unchanged from `cf7a3da`** - Priority 1 did not touch it.
* The same `rip=0xFF65` signature appears in the *1-CPU* Clover S3 rig after
  the marker, so it was A/B'd against a master-era image in the same session
  (`v34s3m1` = `Sse42HvDxe_v33s3test.efi` at `6def30b`, `v34s3n1` = v34):
  **both** show `GUEST TRIPLE FAULT rip=0xFF65 rsp=0x94020 cr0=0x80050033
  cr3=0x3FB61000 cr4=0x20B0` and `CPU1 triple fault contained`.  It is a
  pre-existing AP-relaunch defect, not a v34 regression.

### 5.6 What was NOT exercised

* No guest reached a state where an **OS-owned AP executes `cli; hlt`**: the
  Linux APs idle with `sti; hlt` (IF=1, never watched), and the Windows APs did
  not park.  Evidence for the fix is therefore (a) the disarm line at the
  launch, (b) no park line afterwards for that CPU, (c) the AP count intact.
* `blocked by TPR`, `deferred external vector`, the queue-overflow eviction and
  the host `#PF` handler did **not** fire in any run (no such line in any log).
  They are defence-in-depth, not measured behaviour.
* The Clover gBS repair ran only on Clover (vendor-gated as before).
* x2APIC AP loss is pre-existing (see 5.3) and was not chased.