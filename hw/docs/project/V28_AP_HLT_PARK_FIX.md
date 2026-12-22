# V28: the lost CPU1 on OVMF + xAPIC — firmware AP HLT park -> WAIT_FOR_SIPI

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (evening, America/Buenos_Aires).  Repo `work\Sse42HvDxe`:
branch `v28-ap-hlt-park` == `master` == **`eee2f4b`** (fast-forwarded from
`v28-merge` = `f45782f`), tree clean.
Sources touched: `Internal.h`, `Vmx.c`, `VmxExit.c`, `VmxExit.h` (no PCD
change; committed defaults `ForceX2Apic=FALSE`, `LinuxDropIoApic=FALSE`,
`KvmCompat=FALSE`, `CpuGateFault=0`, `TestTriggerS3=FALSE` on every rig build).

## 1. The defect (measured, deterministic)

OVMF + xAPIC + Linux brought up **one** CPU, 7/7 runs (the A/B in
`docs/V28_MERGE_AB_RESULT.md`).  OVMF's firmware-started AP is parked by
MpInitLib's `PlaceAPInHltLoop` (`DisableInterrupts(); CpuSleep();` i.e.
`cli; hlt`) in the **HLT** activity state.  Linux sends INIT then SIPI
~200 ns apart.  The INIT is a reason-3 VM exit; while the AP is in VMX root
inside `HandleInit`, Bochs' `BX_CPU_C::deliver_SIPI` finds
`activity_state != WAIT_FOR_SIPI` and **drops** the SIPI
(`CPU 1 started up by APIC, but was not halted at that time`).  Measured:
`reason 4 = 0`, `INIT exit: CPU1 state=0 waitSipi=0`, guest
`CPU1 failed to report alive state`, `smp: Brought up 1 node, 1 CPU`.

The same guest's INIT-SIPI **does** start a self-started AP (Clover), because
that AP is launched into `WAIT_FOR_SIPI` — the state a SIPI delivery honours.
That asymmetry is the defect: a boot path that can silently lose an AP.

## 2. The fix, and why the other options were rejected

**Chosen: option 1 — make the firmware-started AP sit in `WAIT_FOR_SIPI`
instead of HLT, event-free, by trapping its HLT.**  The trap is armed per AP
on the AP's own VMCS, and the conversion reuses the cold-boot park shape
(`WAIT_FOR_SIPI` + `SipiPark` + `WaitForSipi`) that
`Sse42HvApSelfStart`/`S3ReArmApsForOs` already use.

* `VmxArmApHltExiting()` (VmxExit.c, called from `VmxInitializeForCpu()` right
  after the controls are set) sets `PROC_HLT_EXITING` on the
  **firmware-started AP's** VMCS.  It is skipped for CPU 0, for self-started
  APs (already launched into `WAIT_FOR_SIPI`) and when `IA32_VMX_MISC` bit 8
  is clear (Penryn/Wolfdale cannot VM-enter `WAIT_FOR_SIPI`; HLT is then the
  only legal park, and on real VT-x a SIPI to a non-root CPU exits regardless
  of activity state, so nothing is lost there).
* `HandleHlt()` calls `VmxApHltParkToWaitForSipi()`.  An HLT with
  **`RFLAGS.IF == 0`** is a park only INIT/NMI/SMI can wake (`cli; hlt`, the
  firmware's AP idle loop, and the relocated `AsmRelocateApLoop` loop), so the
  HLT is retired and the CPU is entered in `WAIT_FOR_SIPI` with the park flags
  set.  An HLT with **IF == 1** is an OS idle wait (Linux
  `default_idle`/`native_safe_halt`, Windows `sti; hlt`); it must stay in HLT
  so a maskable interrupt wakes it, so the trap is disarmed for that CPU the
  first time one is seen (`ApHltIdleSeen`, one line).
* `VmxSetHaltMwaitExiting(FALSE)` (the pre-existing queued-interrupt drain)
  preserves `PROC_HLT_EXITING` while `ApHltWatch` owns it, so a queued
  timer/IPI cannot silently disarm the AP park.
* **`HandleSipi()` now treats the VMCS activity state as authoritative** in
  addition to the software `WaitForSipi` flag (and `ApState != 3`): a SIPI
  delivered to a processor in `WAIT_FOR_SIPI` starts it (SDM).  This is
  measured, not theoretical: on OVMF the SIPI finds the firmware-parked AP in
  `WAIT_FOR_SIPI` with **every software flag clear** —
  `CPU1: SIPI vec=0x99 -> launch (activity=3 waitSipi=0 apState=0 sipiPark=0)`
  — while on Clover the self-start park has them set
  (`activity=3 waitSipi=1 apState=0 sipiPark=1`).  The flag is bookkeeping of
  the path that parked the CPU; the activity state is the hardware truth, and
  the firmware HLT park's flag update does not survive the relocated-image
  boundary.  Trusting only the flag dropped the SIPI (`4=1`, no launch, 1 CPU).

### Why option 2 (re-park at EBS) was rejected

`ReadyToBoot` is too early (OVMF's EBS AP-parking callback runs later) and
Clover never signals EBS at all, so an EBS-triggered park would be an
*additional* path on OVMF and no path on the legacy firmware — the firmware
asymmetry the VM86 work exists to remove.  The HLT trap is event-free.
Measured support: the driver's `ExitBootServices callback FIRED` occurs **0
times** in the OVMF Linux container runs (they boot through a ReadyToBoot
handler) and 0 times on Clover, and 1 time in the Windows run — so an
EBS-only fix could not even be exercised on the failing rig.

### Why option 3 (a hybrid catching the rapid INIT directly) was rejected

When the SIPI arrives the INIT is already being processed; the target cannot
see the sender's next ICR write (xAPIC MMIO is untrappable on this CPU class —
no APIC-access virtualization, no EPT), so "make sure the AP is in
WAIT_FOR_SIPI before the sender writes" can only be proactive, which is
option 1.  The sender-side re-kick in `Msr.c` only exists for x2APIC.

### Why the BSP is untouched

`VmxArmApHltExiting()` refuses CPU 0 and self-started APs, and
`VmxApHltParkToWaitForSipi()` refuses CPU 0 independently.  The BSP's
`sti; hlt` idle therefore keeps running natively.  The only BSP HLT/MWAIT
exits possible are the pre-existing queued-interrupt deliveries (armed for one
delivery, then disarmed), which are independent of this change.  Measured
numbers in §3.2.

## 3. Measured results

Every rig build used private package `Sse42HvV28` (copy of the shared
package's build infrastructure; every driver source overlaid from the repo by
`bochstest\merge_build.ps1`), and every Linux container was rebuilt with
`tools\mk_container.py` around the usual `tmp\lifeboat_kernel.efi`
(sha256 `328E60C8…`) and `tmp\n_initrd.gz` (`3F1EB02B…`).  Each run records
wall time, exit code, budget state and both sha256s in
`bochstest\run_p_*.meta.txt`; captures were copied to `symbols\kd\v28ap\`
immediately.

### 3.1 OVMF + xAPIC + Linux — **2 CPUs** (6/6 fixed-build runs, 0/7 before)

| run | EFI | wall / exit | guest | KAT | S3 | faults |
|---|---|---|---|---|---|---|
| `canon3` (canonical `out\Sse42HvDxe_RELEASE.efi`) | `7CE4B637` | 89.1 s / -1 marker | `/init` @ 12.15 s; **`smp: Brought up 1 node, 2 CPUs`**; `Total of 2 processors activated` | 86/0 | `S3 ARMED` | VM-entry 0, triple 0, resets 0, `check_CR0` 0, panic 0 |
| `canon2` (same EFI, no SIPI log line) | `08C64EA0` | 116.5 s / -1 marker | `/init` @ 12.08 s; **2 CPUs** | 86/0 | `S3 ARMED` | 0 / 0 / 0 |
| `fix1` (earlier build) | `36C07ACE` | 80.9 s / -1 marker | `/init` @ 12.07 s; **2 CPUs** | 86/0 | `S3 ARMED` | 0 / 0 / 0 |
| `fix1b` (same build) | `36C07ACE` | 82.1 s / -1 marker | `/init` @ 12.00 s; **2 CPUs** | 86/0 | `S3 ARMED` | 0 / 0 / 0 |
| `fixr` (earlier build) | `0F9B5157` | 80.3 s / -1 marker | `/init` @ 12.05 s; **2 CPUs** | 86/0 | `S3 ARMED` | 0 / 0 / 0 |

The pre-fix A/B is 7/7 one-CPU (`docs/V28_MERGE_AB_RESULT.md` §2).  The
fixed builds are 6/6 two-CPU (`t1`, `fix1`, `fix1b`, `fixr`, `canon2`,
`canon3`; the four earlier instrumented `dbg*` builds predate the
activity-state launch change and still lost CPU1 — that is exactly how the
`waitSipi=0` case was found).  The fixed sequence is the same every run:

```
[Sse42Hv] CPU1: SIPI vec=0x99 -> launch (activity=3 waitSipi=0 apState=0 sipiPark=0)
[Sse42Hv] CPU1: SIPI real-mode emulation at phys 0x00099000 (vec=0x99)
[Sse42Hv] CPU1: AP launched in VM86 at 0x99000:0 (identity paging, ...)
[Sse42Hv] INIT exit: CPU1 state=3 waitSipi=0                       <- the latched INIT
[Sse42Hv] AP 1: INIT blocked in the wait-for-SIPI park (delivered after the SIPI launch)
```

i.e. the AP is in `WAIT_FOR_SIPI` when Linux sends INIT+SIPI: the INIT is held
pending (Bochs latches it), the SIPI is the reason-4 exit `HandleSipi` turns
into `SipiEmulateAndLaunch`, and the latched INIT is consumed by the V24-2
`ApFreshLaunch` window instead of resetting the CPU.  Before the fix the same
SIPI found the AP in the HLT state and was dropped (`reason 4 = 0`).

### 3.2 HLT-exit counts (BSP-idle proof) and boot time

Counted twice: the exit-reason histogram (`12=`) and a per-CPU
`HltExitCount` printed in the 2000-exit heartbeat (`|hlt cpuN=...`).  Last
heartbeat before the stop marker:

| rig | reason 12 total | per-CPU HLT exits | queued-at-HLT deliveries | CPU0 parked by the AP watch |
|---|---|---|---|---|
| OVMF xAPIC `canon3` | 3 | cpu1=2 | 2 (`0x21` cpu0, `0xFB` cpu1) | **0** |
| OVMF xAPIC `canon2` | 7 | cpu0=4, cpu1=2 (plus `36=1` MWAIT) | 5 (`0xEC`/`0xFB` cpu0, `0x22`/`0xFB` cpu1) | **0** |
| OVMF xAPIC `fix1` | 2 | cpu1=1 | 0 | **0** |
| OVMF xAPIC `fix1b` | 2 | cpu1=1 | 1 (`0xEC` cpu0) | **0** |
| OVMF xAPIC `fixr` | 3 | cpu1=2 | 2 (`0xEC` cpu1, `0x21` cpu0) | **0** |
| OVMF x2APIC `fixx2` | 1 (idle is MWAIT: `36=4`) | — | 4 (`0x3C` cpu0, MWAIT) | **0** |
| Clover 2 CPU `canonc` | 3 | cpu1=3 (self-started AP, no watch) | 3 (`0xFB`/`0xEC` cpu1) | n/a |

The BSP takes **no AP-park HLT exit**: HLT exiting is never armed on CPU 0 by
this change, `|hlt cpu0=` appears only with the queued-delivery counts above
(0-4 per whole boot), and every CPU 0 HLT/MWAIT exit in every log is a
`HLT/MWAIT: delivered queued vector …` line — the CPU was halted with an
ACKed interrupt queued (the 2-CPU run has IPIs from CPU1, so this pre-existing
path fires a handful of times).  There is no repeating HLT exit at the idle
RIP, no `HLT: could not set…`, and no serial/exit explosion:
`canon3` reaches `/init` at **12.15 s guest time / 89.1 s wall**
(pre-fix: 17.6 s to the failed CPU1 timeout, 27.5 s to `/init`, 90-93 s
wall), and com2 is 41 KB (pre-fix 34.6 KB, the growth being the second CPU's
normal exits).

`default_idle` is provably not an exit storm: the AP's OS idle HLTs are not
intercepted either — the single CPU1 `IF=1 HLT` line is the first OS idle
HLT, which disarms the trap, after which the CPU halts natively.

### 3.3 The rest of the matrix (KAT total 86/0 on every rig)

| rig | EFI | wall / exit | result |
|---|---|---|---|
| OVMF **x2APIC** (`ForceX2Apic=TRUE` + `LinuxDropIoApic=TRUE`) | `55CD15EE` | 83.9 s / -1 marker | `/init` @ 12.72 s; **2 CPUs**; `x2apic: enabled by BIOS` + `physical x2apic`; MADT 2 type-9; KAT 86/0; `S3 ARMED`; 0 VM-entry/triple/resets |
| **Clover** xAPIC 2 CPU | `7CE4B637` (canonical) | 129.2 s / -1 marker | `/init` @ 14.70 s; **2 CPUs**; self-start path unchanged (`1 AP(s) provisioned`, `S3 park: page 0x82000`); `SIPI vec=0x7C -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)`; KAT 86/0; `S3 ARMED (wake chain)`; `check_CR0` 0, gate 0, resets 0, VM-entry 0 |
| Clover xAPIC 2 CPU (earlier build `fixr`) | `0F9B5157` | 110.1 s / -1 marker | same: `/init`, **2 CPUs**, KAT 86/0, `S3 ARMED`, `check_CR0` 0, gate 0, resets 0 |
| **Clover 1 CPU S3** (`bc_p_clover1.txt`, `clover_n_s3_master.img`) | `0F9B5157` | 186.6 s / -1 marker (`ALIVE after resume`) | `S3INIT: WAKE-OK (suspend returned 0x3)` **and** `S3INIT: ALIVE after resume`; KAT 86/0; `S3 ARMED`; 4 S3 IO; 1 suspend-to-RAM + 1 resume vector; resets 0, `check_CR0` 0, gate 0 |

No run shows a VM-entry failure, guest triple fault, platform reset,
`check_CR0` complaint or gate-descriptor flood.

## 4. What this does not change

* Committed PCD defaults unchanged; xAPIC remains the shipped profile, x2APIC
  stays opt-in (and still boots 2 CPUs).
* Self-started APs (Clover) are on the old path: `SelfStarted` keeps
  `VmxArmApHltExiting()` away, and `HandleSipi()`'s activity test is true for
  them exactly as `WaitForSipi` already was (measured: `waitSipi=1`
  `sipiPark=1` in the Clover canonical run).
* The S3 park/re-arm machinery is untouched (its park VMCSes are separate).
* The x2APIC sender-side state machine is untouched; a firmware AP parked by
  this fix works there whether `SipiPark` is visible (INIT suppressed, SIPI
  kicked) or not (INIT forwarded and masked, SIPI kicked under the
  `VmxMiscWaitForSipiSupported` policy).  Measured: 2 CPUs on the x2APIC rig.

## 5. Windows (WinPE 25H2, OVMF, 2 CPUs, xAPIC)

Run `v28win1`: 600.1 s wall / exit -1 (`EXHAUSTED-TIMEOUT`, the expected end
state — there is no serial stop marker), driver `Sse42HvDxe_fixr.efi`
(`0F9B5157…`, same code as the canonical EFI except the bounded SIPI-launch
log line), container `lb_fixwin.bin` (`30D93154…`), image `winpe_usb4.img`,
config `bc_w_disk.txt`.

| evidence | value |
|---|---|
| firmware EBS AP-park handshake | COM1 `MpInitChangeApLoopCallback() done!` (1) |
| driver EBS notification | COM2 `ExitBootServices callback FIRED` (1) — the only run in this session where it fires |
| kernel started | COM1 KD stream (10 packets, `tools/kd_decode.py`): `ntoskrnl.exe` loaded base `0xFFFFF80680600000`, size `0x144E000`, checksum `0x00C02825`; `KDTARGET: Refreshing KD connection`; the last packet is retransmitted without an ACK (no debugger attached — the pre-existing KD-attach stall, V25 §4) |
| faults | 0 VM-entry failures, 0 triple faults, 0 platform resets, 0 `check_CR0` |

So the xAPIC Windows path still boots to a running kernel with this change.

## 6. Artifacts

| file | bytes | sha256 |
|---|---|---|
| `out\Sse42HvDxe_RELEASE.efi` (canonical, shared `Sse42Hv` resynced, 0 source diffs) | 299,520 | `7CE4B637A3BDB0FDAA9AB1EAEEFA5C57A5090394F80B7EEB6CD901F0F345B49D` |
| `bochstest\Sse42HvDxe_canon.efi` (copy of the canonical artifact) | 299,520 | `7CE4B637…` |
| `bochstest\lb_canon.bin` (canonical 2-CPU Linux container) | 34,997,776 | `608E3CFFF1BF0528E29D41E9E12EC77B6ED46E0938611EFCE70659505805C950` |
| `bochstest\Sse42HvDxe_fix1.efi` (first rig-tested build) | 299,264 | `36C07ACEA52F350402AB16E9EE52CD099ADF1FAED73AA5B46FFFC98E2A1456AC` |
| `bochstest\lb_fix1.bin` | 34,997,520 | `5BD4CF5C1C359F255240DF4DAD6669096F3384006285188A37C8CEC871926B84` |
| `bochstest\lb_fix1s3.bin` (S3 initrd container) | 34,999,533 | `51AF51E9D6CCB7CBD45593B0BA34830B5DC33C546798F7CF28D908B92D3A4362` |
| `bochstest\Sse42HvDxe_fixx2.efi` (x2APIC reference, not shipped) | 299,264 | `55CD15EE01E6E45652EB5476F723184BCF7751BF7C7045DB326EFEEFECCE5A66` |
| `bochstest\lb_fixx2.bin` | 34,997,520 | `AD78690D7F3AA7A347066FC25EA91ECC600B2BF38356B5DA98FD98C4C08C4E34` |
| `bochstest\Sse42HvDxe_fixr.efi` (final pre-log build; Windows + Clover 2CPU + Clover S3) | 299,296 | `0F9B515769305C32C180DDA7048784ECB0F612BB134E53ADAF4DD587B9D423D9` |
| `bochstest\lb_fixr.bin` | 34,997,552 | `BC8DB91041B3D3AC3F5DFE641FF4B43F048A02EAC5C1A2EE89D4BF28FBD621D5` |
| `bochstest\lb_fixwin.bin` (WinPE driver-only container) | 299,312 | `30D93154FEFC654FC4F36298D208EC23CD2620A9630618C5C8A6BAD14DD2DAAA` |

Run records: `bochstest\run_p_Ovmf_canon2.*`, `run_p_Ovmf_canon3.*`,
`run_p_Clover_canonc.*`, `run_p_Ovmf_fix1.*`, `run_p_Ovmf_fix1b.*`,
`run_p_Ovmf_fixr.*`, `run_p_Ovmf_fixx2.*`, `run_p_Clover_fixc.*`,
`run_p_Clover_fixs3.*`, `wpe_v28win1.*`, plus the tagged `com1_/com2_/bochs_`
captures they name.

## 7. Remaining, documented

* **MWAIT-parked APs.**  The trap converts an `hlt` park.  A firmware that
  relocates its APs into `mwait` before the OS (OVMF's
  `MpInitChangeApLoopCallback` does when it runs; `IsMwaitSupport` is true for
  this CPU model) leaves the AP in the MWAIT activity state instead.  This rig
  does not reach that state before the OS (the Linux container boots through
  ReadyToBoot; the firmware EBS callback fires 0 times there), and on real
  VT-x a SIPI to a non-root CPU exits regardless of activity state, so this is
  a model-only exposure.  Covering it would need MWAIT exiting armed per AP,
  disarmed on the first IF=1 MWAIT so an OS `mwait_idle` does not exit per
  idle entry — a separate, testable change that was not needed for this
  defect.
* **NMI to a WAIT_FOR_SIPI park.**  An NMI cannot be injected into a
  `WAIT_FOR_SIPI` guest (VM entry rejects it).  This is the same exposure the
  self-started APs have had since their park was introduced
  (`VmxParkApInHlt`'s NMI exiting/drop guard covers the HLT park only); no NMI
  source exists on these rigs.
* The park's per-CPU software flags are not observable in the relocated-image
  context on OVMF (measured: `waitSipi=0 apState=0 sipiPark=0` at the SIPI,
  while the VMCS activity state is 3).  The fix does not depend on them for
  the launch; that is exactly why `HandleSipi` reads the activity state.
