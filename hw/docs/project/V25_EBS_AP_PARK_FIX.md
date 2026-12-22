# V25: the 2-CPU `ExitBootServices` AP-park fix — real-mode CR0 view + deferred CR3

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 6).  Repo `work/Sse42HvDxe`, branch `v25-ebs-ap-park`,
commit **`2a6b1d1`** on top of `775916b` (`v24-integration` merged into
`master` first, fast-forward, KAT-80 baseline).  Private package
`Sse42HvV25` for every rig build; the shared `edkenv/edk2/Sse42Hv` package is
only resynced from the repo for the canonical `tools\build_efi.ps1` artifact
(§5), per `docs/REPO_WORKFLOW.md`.

## 1. Fix chosen, and why the other one was rejected

**Chosen: the deferred-CR3 fix inside the VM86 AP launch ("option 2"), split
into its root cause and a backstop:**

1. **`SipiSetupVm86Guest` now publishes an architectural real-mode CR0 in the
   read shadow** (`PE=0`, `PG=0`), instead of the forced VMCS value
   (`PE|PG`, `CR0=0x80000031`).  A SIPI'd AP *is* unpaged (INIT/SIPI reset
   CR3 and CR0.PG); the old shadow was a lie the guest could act on.
2. **The VM86 → protected-mode `mov cr0` arms `ShadowPaging`
   unconditionally.**  Every CR3 write from the AP's trampoline is deferred
   into `ShadowCr3` and the CPU keeps running on the identity tables; the
   guest's own `CR0.PG=1` write is the commit point (`HandleCrAccess`
   installs `ShadowCr3` with `LMA` derived at the commit).  This is exactly
   the order the firmware's `MpFuncs.nasm Flat32Start` expects:
   `mov cr3` (paging off) → `EFER.LME` → `bts eax,31 / mov cr0`.

**The trigger is the guest's own instruction in the VM-exit path — not a
firmware event.**  The arming happens on the AP's `MOV CR0` VM exit
(`HandleVm86Privileged`, `SipiVm86Guest`), which the AP executes because the
OS (or firmware) started it with a SIPI through our VM86 launch.  There is no
`ReadyToBoot`/`ExitBootServices` callback involved anywhere in the fix, and
no EBS-timing change was added.  This is deliberate and required:
CloverEFI/DUET delivers **neither** notification dependably, and the whole
reason the AP launch runs through VM86 is to use one execution path for both
firmwares.  Measured proof in §3.2: the Clover 2-CPU log arms the illusion
while `ExitBootServices callback FIRED` and `ReadyToBoot: callback entered`
are both **absent** (0 occurrences in the whole COM2 log).

**"Option 1" (arm the AP takeover only after `ExitBootServices`) was
rejected**, on two independent grounds:

* *Design*: it is OVMF-only in disguise.  Clover never fires EBS reliably, so
  a takeover armed from that notification would simply never arm there —
  reintroducing the firmware/OS asymmetry that the VM86 path exists to
  remove.  An event-triggered arm would have to be a *second* trigger at
  most, never the only one; this fix needs no event at all.
* *Mechanism*: the firmware's own `MpInitChangeApLoopCallback` **must** see
  its `RelocateApLoop` run on each AP (`mNumberToFinish` only reaches 0 when
  the APs execute it).  Our APs are already in VMX non-root; they cannot be
  de-virtualized remotely (VMXOFF is per-CPU and can only run on the AP
  itself), and the firmware's handshake cannot be completed without either
  running its stub correctly or faking its completion.  So "stop owning the
  APs during EBS" is not implementable in this architecture; making the
  existing launch path correct for the stub is.

A third, narrower possibility — pretending the AP completed the relocation by
decrementing the firmware's own `mNumberToFinish` from the BSP — was rejected
outright: it writes firmware-private state and hides the defect instead of
fixing it.

## 2. Root cause (measured)

`ExitBootServices` on 2 CPUs, before the fix (run `v24w2`):

```
POSTEBS n=26 cpu1 rdmsr EFER        rip=0xBF5E401A cr0=0x80000033 cr3=0xBFAFD000
POSTEBS n=27 cpu1 wrmsr EFER=0x800  rip=0xBF5E4020
POSTEBS n=28 cpu1 mov cr3 0xBFC01000 rip=0xBF5E4043
POSTEBS n=29 cpu1 basic=2            rip=0xBF5E4046  *** TRIPLE FAULT ***
Bochs: 0x00000000bf5e4046: (instruction unavailable) page not present
```

`0xBF5E4000` is OVMF's `CpuMpData->WakeupBufferHigh` (the copy of
`MpFuncs.nasm`); `0xBF5E4046` is the `mov ecx, 0xC0000080` immediately after
`mov cr3`, and the byte offsets match `Flat32Start` byte-exactly.

The 16-bit half of `MpFuncs.nasm` enters protected mode with

```
mov eax, cr0        ; read shadow  -> 0x80000031 (PE|PG forced)
or  eax, 3          ; PE|MP
mov cr0, eax        ; -> 0x80000033: PG=1 !
```

so the VM86 leave saw `RequestedCr0.PG = 1`, skipped the PG=0 illusion, and
the stub's `mov cr3, CpuMpData->Cr3` (a 4-level PML4) was installed **live**
while the CPU was still in 32-bit PAE with `EFER=0x800` (LME=0).  The next
fetch found no translation; `IDTR` was still 0, so the `#PF` could not be
delivered and the AP triple-faulted.  The firmware's park handshake then
never completed: `MpInitChangeApLoopCallback` stayed in
`while (mNumberToFinish > 0) CpuPause();` inside `ExitBootServices`, so EBS
never returned and winload never got control.

With the fix (run `v25w2`):

```
SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=0xBFAFD000 stays identity)
SIPI/VM86: CPU1 left VM86 at rip=0x35 -> protected mode (cr0.real=0x80000033 view=0x33 shadowPaging=1)
POSTEBS n=28 cpu1 mov cr3 0xBFC01000 ... (deferred: live CR3 stays 0xBFAFD000)
POSTEBS n=31 cpu1 mov cr0 ... LMA derived from CR0.PG=1 EFER.LME=1: guest EFER 0x900 -> 0xD00
POSTEBS n=32 cpu1 rip=0xBF5E40C8 cs=0x38 cr3=0xBFC01000 efer=0xD00     <- long mode, OVMF PML4
```

## 3. Measured results

### 3.1 Windows (WinPE 25H2) on OVMF, 2 CPUs — EBS returns, kernel runs

Run `v25w2b`: `wpe_run.ps1 -Tag v25w2b -Seconds 600 -Config bc_w_disk.txt
-Img winpe_usb4.img -LoadFile lb_v25diag.bin` (diagnostic build
`Sse42HvDxe_v25diag.efi` `7FDE90D2…`, container `lb_v25diag.bin`
`019E94A7…`; wall 600.2 s, exit -1 budget-exhausted).  The same result was
measured in a 330 s run (tag `v25w2`, wall 334.7 s) whose on-disk captures
were later overwritten by a retry; its COM2 evidence is quoted in §2.  A
second 330 s attempt (same tag) on a slower host window did not reach EBS
inside its budget (62,000 exits vs 76,000+) — pure run-to-run emulation
speed, no fault: no triple fault, no reset, no exception in the Bochs log.

Windows-side evidence (not just our log):

| evidence | value |
|---|---|
| firmware EBS callback completed | COM1 `MpInitChangeApLoopCallback() done!` at offset 100,157 (absent in the pre-fix 2-CPU log `com1_w_v24w2.out`) |
| AP survived the firmware stub | CPU1 at `0xBF5E40C8`, CS 0x38, `CR3=0xBFC01000`, `EFER=0xD00`, no fault (COM2 `POSTEBS n=32`) |
| winload continues past n=28 | BSP `MODE CR3w cpu0 rip=0x1FE324F` = winload!ArchSetPagingContext+0x37 (`mov %rax,%cr3`), alternating `0xBFC01000 <-> 0x1AD000` |
| **kernel runs** | COM1 KD stream, 87 packets (`tools/kd_decode.py`): `STATE_CHANGE64/LoadSymbols` → ntoskrnl `\SystemRoot\system32\ntoskrnl.exe`, base `0xFFFFF800A9800000`, size `0x144E000`; `DEBUG_IO` print `KDTARGET: Refreshing KD connection`; `STATE_CHANGE64/ExceptionStateChange` `STATUS_BREAKPOINT (0x80000003)` at `0xFFFFF800A9C88AD0` = **`ntoskrnl!DbgBreakPointWithStatus+0x0`** (RVA `0x488AD0`, the 2-byte `CC C3` stub; confirmed against the PDB *and* against the `ntoskrnl.exe` extracted from `boot.wim`: same `SizeOfImage 0x144E000`, same checksum `0x00C02825`, instruction bytes `CC C3 CC …` match), first-chance, retransmitted 77× inside the capture window because no debugger ACKs |
| faults | 0 triple faults, 0 VM-entry failures, 0 platform resets (Bochs `resetting` = 0, `check_CR0` = 0) |

So the 2-CPU `ExitBootServices` hang is gone: the firmware's handshake
completed, winload got control, and the Windows kernel started and reached
its KD attach breakpoint.  Copies of the capture:
`bochstest/com1_w_v25w2b.keep.out` (121,777 B) and
`bochstest/com2_w_v25w2b.keep.out` (55,442 B); meta
`bochstest/wpe_v25w2b.meta.txt`, Bochs log `bochstest/bochs_w_v25w2b.log`
(1,487,846 B, 0 resets).

### 3.2 Clover: the fix arms with **no** EBS and **no** ReadyToBoot event

Run `run_p.ps1 -Mode Clover -Tag v25clover` (2 CPUs, `lb_v25.bin`,
`Sse42HvDxe_v25lin.efi` `BACEE8D1…`; wall 135.7 s, exit -1 marker stop):

```
[Sse42Hv] platform: firmware MADT enumerates 2 CPU(s), MP services exposes 1 - 1 CPU(s) provisioned for AP self-start
[Sse42Hv] AP self-start: 1 AP(s) virtualized ... (the OS's SIPI starts the AP natively)
[Sse42Hv] S3 park: page 0x82000, 1 AP slot(s), ... park=WAIT_FOR_SIPI          <- driver entry
[Sse42Hv] S3 ARMED (wake chain): no PI S3 stack, so the driver owns the FACS...
[Sse42Hv] CPU1: AP launched in VM86 at 0x7C000:0 (identity paging, CR0.real=0x80000031 view=0x30 ...)
[Sse42Hv] SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=0x3FB61000 stays identity)
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (cr0.real=0x80050033 view=0x50033 shadowPaging=1)
```

* `ExitBootServices callback FIRED` occurrences in the whole Clover COM2 log: **0**
* `ReadyToBoot: callback entered` occurrences: **0**
* the whole chain is event-free: CPU1 is **self-started and parked in
  WAIT_FOR_SIPI at driver entry** (`S3 park`/`S3 ARMED` are entry-time
  `S3ResumeInit` output), the guest OS's own **SIPI** launches it through
  `SipiEmulateAndLaunch`, and the deferred-CR3 illusion is armed by that AP's
  own `MOV CR0` VM exit.

So the arm is event-free and works on the firmware that cannot deliver those
events.

### 3.3 Linux rigs (private builds, `PcdSse42HvLinuxDropIoApic=TRUE`)

| rig | wall / exit | result |
|---|---|---|
| OVMF 2 CPU (`run_p_Ovmf_v25ovmf`) | 104.3 s / -1 marker | `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS` (2 lines) + `physical x2apic` (2); `x2APIC self-test OK`; `S3 ARMED`; MADT 2 type-9; **KAT 80/0**; VM-entry failures 0; triple faults 0; resets 0; `check_CR0` 0; gate flood 0; panic 0 |
| Clover 2 CPU (`run_p_Clover_v25clover`) | 135.7 s / -1 marker | `/init`; `smpboot: Total of 2 processors activated`; `S3 ARMED (wake chain)`; MADT 2 type-9; **KAT 80/0**; 0 VM-entry failures / resets / `check_CR0` / gate flood / panic; EBS+ReadyToBoot 0 (see §3.2) |
| Clover 1 CPU S3 (`run_p_Clover_v25s3c1`, `bc_p_clover1.txt`, `clover_n_s3_master.img`) | 200.8 s / -1 marker | `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)` + `ALIVE after resume`; `/init`; MADT 1 type-9; **KAT 80/0**; `S3 ARMED`; 1 `suspend to ram` + 2 resume-vector lines in the Bochs log; 0 resets / faults / panic |

All four Linux rig containers/drivers were hash-checked immediately before each
run (see §5).

### 3.4 2-CPU S3 park re-check — blocked by the rig, not by the fix

`Sse42Hv`'s S3 park machinery (`S3PerformArmedSleep`, park slots,
`HandleInit`'s `ParkRequested`/`SipiPark` branches) is **not touched** by this
commit: the diff is `SipiSetupVm86Guest`'s CR0 read shadow + the
`SIPI/VM86` leave path.  The 2-CPU S3 *resume* uses the same SIPI/VM86 launch
as every cold-boot AP start, which the two 2-CPU rigs exercise.

The 2-CPU Clover S3 rig itself could not be re-run: its documented master
image `clover_dbg2.img` (S3_PARK_AND_MADT_FOLLOWUPS round 1/2) is **no longer
present** in the workspace.  With the available `clover_v18_master.img` +
`bc_s3_clover2.txt` the run reaches KAT 80/0, `S3 ARMED`, `S3 park: page
0x82000, 1 AP slot(s)` and 2 activated CPUs, but the **loader** fails before
the guest: `[SELFTEST] bzImage: low page allocation failed at
0x0000000000010000 status=0x800000000000000e` (EFI_OUT_OF_RESOURCES on the
fixed bzImage low page; our own low allocations are the park page 0x82000 and
the AP self-start page, both taken at the top of the sub-1 MiB window), so it
falls back to `LoadImage` without our S3 initrd, the guest never issues the S3
request, and `1/1 AP(s) parked` is never reached.  That is a pre-existing
2-CPU Clover loader interaction, independent of this fix (it happens before
any SIPI/VM86 launch and is unchanged from the v24 baseline); the 1-CPU S3 rig
above is the `WAKE-OK` regression guard.

## 4. Next Windows blocker

**The next blocker is the kernel debugger configuration, not the hypervisor.**
The decoded KD stream (above) shows the kernel fully started: ntoskrnl loaded
at `0xFFFFF800A9800000` (KASLR base of this boot), a `KDTARGET: Refreshing KD
connection` print, and then `STATUS_BREAKPOINT` at
`0xFFFFF800A9C88AD0` = `ntoskrnl!DbgBreakPointWithStatus+0x0` reported
first-chance and retransmitted while no debugger ACKs on the serial port (77
packets inside this capture window; the count varies per run and is bounded by
the capture, not by the protocol).  The guest is therefore parked at the
initial kernel-debugger breakpoint.  That is consistent with — but, from
symbols alone, not proven to cause — the COM2 exit histogram stopping at
78,000 exits: KD polls the UART with port I/O, which is not trapped, so the
retry loop itself produces no VM exits.

The correct next step is to boot the same image with **KD disabled** (or with
a debugger actually attached), which is a BCD change, not a driver change.
Once the kernel is past that breakpoint, the next hypervisor-relevant stage is
the OS's own AP bring-up (`KeStartAllProcessors` → INIT-SIPI-SIPI to CPU1 →
our `HandleInit`/`HandleSipi` → `SipiEmulateAndLaunch`), because this run's
`3=1 4=1` exit counts are still the firmware's single EBS wake — the kernel
never reached it while parked at the breakpoint.

## 5. Artifacts

All built from `2a6b1d1` in the private `Sse42HvV25` package; the only PCD
difference is `PcdSse42HvLinuxDropIoApic` (FALSE for production, TRUE for the
Linux rigs).  Every other PCD is at its committed default
(`ForceX2ApicPlatform`/`KvmCompat`/`Sse42HvTestTriggerS3` FALSE,
`CpuGateFault` 0, `POST_EBS_TRACE` 0 except the two diagnostic builds noted).
The canonical `tools\build_efi.ps1 -Target RELEASE` artifact was rebuilt too
(the repo sources were resynced into the shared `edkenv/edk2/Sse42Hv`
package first, per `docs/REPO_WORKFLOW.md`): `out/Sse42HvDxe_RELEASE.efi`,
290,080 B, sha256 `AE09C9485965FDD49652A38A6372C1E075936D04A5DD8F63AD448AC37CDC998C`
(the private-package binary differs only by the embedded package directory
name, as in previous rounds).

| file | size | sha256 |
|---|---|---|
| `out/Sse42HvDxe_RELEASE.efi` (canonical production build) | 290,080 B | `AE09C9485965FDD49652A38A6372C1E075936D04A5DD8F63AD448AC37CDC998C` |
| `bochstest/Sse42HvDxe_v25prod.efi` (production PCDs, private package) | 290,080 B | `9497EE989486715FCC7FCB8FB18D50DD83AF8E7C0386128638522A68CB5529C1` |
| `bochstest/Sse42HvDxe_v25lin.efi` (Linux rigs, DropIoApic=TRUE) | 290,080 B | `BACEE8D1A4F6F351A4A734A50F7AD1284E97F83EC339822A3C87F64C300DDE79` |
| `bochstest/lb_v25.bin` (2-CPU Linux container) | 34,988,336 B | `BC84932B330197A0B3BB1AE8B32A0B169BA7E6BA10781E83A39299B8B8B85481` |
| `bochstest/lb_v25s3.bin` (S3 container) | 34,990,349 B | `98DFAE68CC7317FDB6A21851AB380D3B7BE6ED59B23B56979934AE30129E6367` |
| `bochstest/Sse42HvDxe_v25diag.efi` (production + POST_EBS_TRACE=1) | 291,200 B | `7FDE90D29478BEA65C8097D2C272872175B492CDF4A1736330155BE4BE9C2CBF` |
| `bochstest/lb_v25diag.bin` (WinPE container, hv only) | 291,216 B | `019E94A73D47E16AC4FD415ED87D89AB718BB588E55A38B84ECC480396509E1B` |
| `bochstest/com1_w_v25w2b.keep.out` (WinPE 2-CPU COM1, 87 KD packets) | 121,777 B | `2E0590F4D4408D5A5F6508621191FE422512315879A987BCEE085B2C1B1D47E7` |
| `bochstest/com2_w_v25w2b.keep.out` (WinPE 2-CPU COM2) | 55,442 B | `900B579D99207DA7167134092BF59415484E25E302E64C7FC0142068CC41E462` |
| `bochstest/bochs_w_v25w2b.log` (Bochs log, 0 resets) | 1,487,846 B | `921F2B614201DD7A6D9E7242E237D9DF478AF6BE6016CB7342D92915EF5F25AA` |

Build scripts (private): `bochstest/v25_build.ps1` (package `Sse42HvV25`,
`-LinuxDropIoApic on|off`, `-DiagPostEbs 0|1`).  The Linux containers are
`tools/mk_container.py` around `tmp/lifeboat_kernel.efi` (+`tmp/n_initrd.gz`
for S3).

Run records (wall / exit in every meta): `bochstest/run_p_Ovmf_v25ovmf.{out,meta.txt}`
(104.3 s / -1 marker), `run_p_Clover_v25clover.*` (135.7 s / -1),
`run_p_Clover_v25s3c1.*` (200.8 s / -1, `WAKE-OK`),
`run_s3_Clover2_v25s3park.summary.txt` (320.5 s / -1 budget),
`wpe_v25w2b.meta.txt` (600.2 s / -1 budget), plus the per-tag
`com1_/com2_/bochs_` captures they name.

Diagnostics reverted before the commit: none of the commit's changes are
instrumentation.  The `POST_EBS_TRACE` macro stays 0 in the tree (the two
diagnostic builds override it in the private package copy only); the added
`view=`/`shadowPaging=` fields are part of the two existing bounded
per-AP-launch DEBUG_INFO lines.
