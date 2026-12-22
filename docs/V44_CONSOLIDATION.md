# V44: consolidation of `v42-boot-path-fixes` and `v43-windows-ap-fix`

> **Historical record.** This document records the state of the project as of revision V44 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-03.  Worktree `work\Sse42HvDxe` (master).  Private package
`edkenv\edk2\Sse42HvV44`, private build script `tools\build_v44.ps1`.
Containers `bochstest\par\lb_v44_*.bin`; rig pool `bochstest\par\launch_par.ps1`
(specs `v44_rigs.json`, `v44_win_both.json`, `v44_win_diag.json`).

Scope: merge the two fixed branches into master, close the two open gaps they
left (the KD-path unknown-MSR `#GP`, and the `KeActiveProcessors` re-measurement
that depended on it), verify the merged tree on all five rigs and on Windows,
and leave master green and clean.

---

## 1. The merge

### 1.1 Parents and history

| item | commit |
|---|---|
| base | `a2f24f4` (v40 master) |
| v43 branch tip | `4bf3251` (`v43-windows-ap-fix`, child of `4a22734`) |
| v42 branch tip | `9f6209e` (`v42-boot-path-fixes`, child of `a2f24f4`) |
| line-ending normalisation (child of `9f6209e`) | `917bbfd` (`v42-lf`) |
| merge commit | `309834d` (parents `917bbfd`, `4bf3251`) |
| KD/MSR fix | `05160af` |

The v42 tree's editor had rewritten seven files that master stores as LF
(`AcpiSleep.c`, `Emulator.c`, `EmulatorCrypto.c`, `EmulatorCrypto.h`,
`EmulatorKAT.c`, `Sse42HvSerialLib/Sse42HvDebugRing.c`,
`Sse42HvSerialLib/Sse42HvDebugTransport.h`) to CRLF.  Without a fix every
content diff of that branch was a 12,598-line rewrite, which would have hidden
the real resolutions in `git log -p` and made the mechanical audit report
line-ending noise instead of content.  `917bbfd` restores LF on exactly those
files; `git diff --ignore-cr-at-eol 9f6209e 917bbfd` is empty, so no content
changed.  The merge parent is therefore `917bbfd`, and `9f6209e` remains its
ancestor.

### 1.2 Conflicts and resolutions

`git merge --no-ff 4bf3251` from `917bbfd`: **zero textual conflicts**.  Both
branches were children of `a2f24f4`, and every overlapping region merged
cleanly.  That does not mean the merge was mechanical: the following files were
touched by *both* sides and each region was read and checked to make sure the
auto-merge landed each side's change in the right place.

| file | v42 change kept | v43 change kept |
|---|---|---|
| `Emulator.c` | `EmuSse41` requires the 66 mandatory prefix (bare `0F 38/3A` → `#UD`) | architectural prefix/REX scan (repeated REX, legacy-after-REX), `Addr32` address-size decision, `CS.base` in the fetch linear address, `EmulatorGetDecodeMode`/`GetLastDecodeInfo` |
| `EmulatorKAT.c` | new `SSE41_NO_66_UD` KAT + registration | the **two corrected KATs** (below) plus all v41 KATs |
| `Internal.h` | `Sse42HvAcpiClassifySleepWrite` / `Sse42HvAcpiSleepClassifySelfTest` | PAT MSR-list defines/`VmxRefreshPatMsrList`, new `VmxHostAtomicOrGuestPhysical64` signature |
| `Msr.c` | SIPI with no recorded INIT (state 0) forwarded instead of suppressed (`AllSipiClaimed`) | unknown-MSR `#GP` policy + deviation allowlist, PAT via VM-entry/exit MSR lists |
| `S3Resume.c` | `S3ResumePrepare`/`Arm`/`Finish` split (no boot services in the root-mode window), park-slot split, SDT/FADT checksums | `S3MarkRearmFailure` permanent re-arm-failure marker in `S3VmxReArm` |
| `Vmx.c` | S3/FACS fields preserved across the per-CPU `ZeroMem` | PAT rides the MSR-load/exit lists (count 2) |
| `VmxExit.c` | `SLP_TYP` classifier in `HandleIoInstruction` | PDPTE bit-63 reserved even with `EFER.NXE`; CAS write-back that never clobbers a newer guest entry |
| `VmxHost.c` | UC identity map from the firmware map; image/arena U/S=0; `VmxHostSyncScalar` copy-address guard | `VmxHostAtomicOrGuestPhysical64` CAS with `Observed`/`Applied` |
| `Sse42HvDxe.dsc` | (no v42 DSC change) | single `CLANGPDB:*_*_X64_CC_FLAGS` line carrying `-mno-sse -mno-mmx … -DSSE42HV_EXIT_BENCH=0` |
| `Sse42HvDxe.inf` | (no v42 INF change) | `VmxAsm.asm` dropped from the sources (the `.S` files are what the build compiles); `GCC:*` flags added |
| `VmxAsm.asm` | — | deleted (v43) |

Single-side files were taken whole: v42 owns `AcpiSleep.c`, `DxeMain.c`,
`EmulatorCrypto.c/.h`, `MadtX2Apic.c/.h`, `Sse42HvDebugRing.c`,
`Sse42HvDebugTransport.h`; v43 owns `Cpuid.c`, `Emulator.h`, `GuestMemory.c/.h`,
`Sipi.c`, `Xsave.c`, `X86.h`, the DSC and the INF.

### 1.3 The KAT trap (why "keep both" was wrong)

v41 had **corrected two KATs that pinned old, wrong behaviour**, and v42 is
based on the pre-correction master.  A merge that preferred v42's copy of
`EmulatorKAT.c`, or resolved its regions by hand without reading them, would
have resurrected both:

* `CPUID_LEAF_0B`: the merged test pins the leaf-0B core shift
  `ceil(log2(Cpus))` and the per-CPU APIC-ID/leaf-0B agreement, and deliberately
  does *not* pin the leaf-1 EBX / synthesized leaf-4 topology pair (v43
  withdrew that pair: Windows 11 25H2 bugchecked `0xA` in `ntoskrnl` on the AP).
* `VmxSanitizeLegacyPdptBuffer(…, NXE=1)`: bit 63 must now be **rejected**
  (reserved in a legacy-PAE PDPTE even with `EFER.NXE`); master's KAT expected
  it accepted and preserved.

Both v43 versions are the ones in the merge; v42's only addition to that file
is the `SSE41_NO_66_UD` test and its registration.

### 1.4 Mechanical audit

`tools\merge_audit.py --base a2f24f4 --a v42-lf --b v43-windows-ap-fix`, run
from a worktree checked out at the merge commit, compares
`diff(base→v42-lf)` with `diff(v43→merged)` and the mirror image
`diff(base→v43)` with `diff(v42-lf→merged)`, per file, as multisets of added
and removed lines.  Result: **`AUDIT RESULT: clean`** for all 29 touched
files, in **both directions** (the swapped `--a/--b` invocation is clean too).
The full output is committed as `docs/V44_MERGE_AUDIT.txt`.

The only pre-merge noise was line endings (§1.1); with `917bbfd` as the parent
the audit sees content only.

### 1.5 KAT reconciliation

| source | new central KATs |
|---|---|
| v40 (`a2f24f4`) baseline | 128 |
| v41/v43 (`4a22734` + `4bf3251`) | +12 (`DECODE_16BIT_ADDR67`, `DECODE_REPEATED_REX`, 5×`GUESTMEM_*`, 3×`XSAVE_*`) |
| v42 (`9f6209e`) | +1 (`SSE41_NO_66_UD`) |
| v44 (this merge) | **141** |
| v44 + the KD/MSR fix (`05160af`) | **142** |

Measured on the merged tree (`v44r_kat`, OVMF 2-CPU, diag):
**`[KAT] === Summary: 142 passed, 0 failed ===`**, 2 CPUs, `/init`, plus 19
standalone `[KAT] PASS` lines from the v42 modules (13 SHA-256 vectors, 2 AES,
3 MADT, 1 SLP_TYP classifier) — 161 PASS lines in the log in total.

Registration audit (`tools\kat_registration.py` on the merged
`EmulatorKAT.c`): 142 definitions (142 unique), 137 called from the runner,
5 helpers with no result (harmless), 0 unregistered tests, 0 duplicate labels,
0 labels shared by two tests — **clean**.

---

## 2. The KD-path unknown-MSR `#GP` and the `KeActiveProcessors` measurement

### 2.1 The defect, measured

v41's unknown-MSR policy turns any MSR the platform does not implement into
`#GP(0)`.  The v43 arms recorded what Windows reads:

```
v43w1b (normal media) and v43w2b (normal media), 8 lines each:
[Sse42Hv] MSR-UNKNOWN-GP: RDMSR 0x0000019A …
[Sse42Hv] MSR-UNKNOWN-GP: RDMSR 0x0000019B …
[Sse42Hv] MSR-UNKNOWN-GP: RDMSR 0x0000019C …
[Sse42Hv] MSR-UNKNOWN-GP: RDMSR 0x0000019D …
(each read twice)
```

On the normal media Windows recovers and reaches the shell.  On the
**`KernelDebuggerEnabled=TRUE` copy** the same fault kills the debugger path:
`v43kd2`'s KD client shows `packets=0` and the `0x62` break-in never latched
across 80 s of retries, so `kd_cpuprobe` could not sample.  That is why the
`KeActiveProcessors` measurement had to wait.

### 2.2 The fix (`05160af`)

`Msr.c`: four entries in `mMsrDeviations[]` (read 0; write accepted and
discarded), with the reason and the measurement in the comment:

| MSR | name | why |
|---|---|---|
| `0x19A` | `IA32_CLOCK_MODULATION` | read by the KD-enabled HAL every boot; no clock/thermal hardware here |
| `0x19B` | `IA32_THERM_INTERRUPT` | read by the HAL; written by Linux `therm_throt` (`0x3`); no thermal LVT to arm |
| `0x19C` | `IA32_THERM_STATUS` | no DTS; "below threshold" is the coherent virtual answer |
| `0x19D` | `IA32_THERM2_CTL` | no thermal hardware to control |

`Msr.h` exports `MsrDeviationAllows()` so the policy is testable;
`EmulatorKAT.c` adds `MSR_DEVIATION_ALLOWLIST`, which pins both directions: the
four MSRs allowed for read and write, `IA32_PLATFORM_ID` read-only, and
**`0x140`/`0x345` still refused** (the two MSRs the Linux rigs are measured to
probe).  An over-broad allowlist would otherwise silently turn "absent means
`#GP`" back into "absent reads 0" — the v41 bug.

### 2.3 `KeActiveProcessors` on the merged tree — raw probe output

Method: `docs\V40_CPU1_ONLINE.md` §5.3.  The pristine media is
`55FD134B…84AD`; a byte copy with `KernelDebuggerEnabled=TRUE`
(`bochstest\winpe_m2_kd.img`, sha256 `DDC70CE8…5F13`, the two BCDs patched with
`tools\bcd_kd.py --debug yes`, nothing else) is used for this arm only.  The
probe attaches **late** (`kd_cpuprobe.py --late 1200 --every 240`) because an
ACKed KD boot stays single-CPU.

Arm `v44kd1`: prod container (`lb_v44_win.bin`) + `winpe_m2_kd.img`, 2 vCPUs.
The `0x62` break-in was sent at t=1200 s and latched at t≈1302 s; the client
then continued the debugger breakpoints with **DBG_CONTINUE (0x00010001)** -
the v40 probe's `DBG_EXCEPTION_NOT_HANDLED` defect, which bugchecked the guest
`0x3D` ~95 s after the sample, is fixed in `tools/kd_ack.py` - and took three
samples (`symbols\kd\v44kd1\kdclient\cpu_probe.txt`, verbatim):

```
--- sample at t=1302.2s ---
  nt_base=0xFFFFF8049FE00000
  KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
  KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
  (raw first 8 bytes 0x200001; a plain-KAFFINITY reading would be popcount=2)
  cpu0 prcb=0xFFFFF8042FE73180 number=0 idleHalt=1 clkInt=26131 (+None) lastTick=230871 (+None) rip=0xFFFFF804A0288B25
  cpu1 prcb=0xFFFF93818E6C0180 number=1 idleHalt=1 clkInt=26131 (+None) lastTick=230327 (+None) rip=0x0
  KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 (no bugcheck)
  VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
--- sample at t=1612.1s ---
  nt_base=0xFFFFF8049FE00000
  KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
  KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
  (raw first 8 bytes 0x200001; a plain-KAFFINITY reading would be popcount=2)
  cpu0 prcb=0xFFFFF8042FE73180 number=0 idleHalt=1 clkInt=26131 (+0) lastTick=230871 (+0) rip=0xFFFFF804A0288B25
  cpu1 prcb=0xFFFF93818E6C0180 number=1 idleHalt=1 clkInt=26131 (+0) lastTick=230327 (+0) rip=0x0
  per-CPU clock-interrupt delta since the previous sample: cpu0:+0 cpu1:+0
  KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 (no bugcheck)
  VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
--- sample at t=1915.3s ---
  nt_base=0xFFFFF8049FE00000
  KeNumberProcessors=2  Group0=2  KeMaximumProcessors=2
  KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3  <-- KERNEL ONLINE SET
  (raw first 8 bytes 0x200001; a plain-KAFFINITY reading would be popcount=2)
  cpu0 prcb=0xFFFFF8042FE73180 number=0 idleHalt=1 clkInt=26131 (+0) lastTick=230871 (+0) rip=0xFFFFF804A0288B25
  cpu1 prcb=0xFFFF93818E6C0180 number=1 idleHalt=1 clkInt=26131 (+0) lastTick=230327 (+0) rip=0x0
  per-CPU clock-interrupt delta since the previous sample: cpu0:+0 cpu1:+0
  KiBugCheckData code=0x0 p1=0x0 p2=0x0 p3=0x0 p4=0x0 (no bugcheck)
  VERDICT: installed=2  KeActiveProcessors.Count=1  online_bitmap0=0x3
```

Reading this:

* `KeNumberProcessors=2`, `Group0=2`, `KeMaximumProcessors=2`: the installed
  set (what `NUMBER_OF_PROCESSORS` reports).
* `KeActiveProcessors.Bitmap[0] = 0x3` at **all three samples**: the kernel's
  own online set contains both processors.  (`KAFFINITY_EX` `Count=1` is the
  group count, as in v40; the raw first 8 bytes are printed so the decode can
  be checked.)
* `KiProcessorBlock` holds **two valid, distinct PRCBs**: `Number=0` and
  `Number=1`, both `IdleHalt=1` (in the OS idle loop).  That is the second
  live PRCB.
* `KiBugCheckData[0] = 0` at every sample: no bugcheck, and the instrument
  itself was read successfully (this is the capture that the prior arms could
  not get because the KD path was dead).
* The clock-interrupt counters did **not advance** between samples
  (`clkInt=26131`, `lastTick` constant, both CPUs identical).  They are read
  from the right offsets (`llvm-pdbutil pretty --classes
  --include-types=_KPRCB symbols\ntkrnlmp.pdb`: `LastTick +0x38C0`,
  `ClockInterrupts +0x38C4`, `IdleHalt +0x07`, `Number +0x24`), so the reading
  is real; WinPE at the prompt is in tickless idle with both CPUs halted, and
  no clock interrupt was taken in those windows.  It is **not** used as
  liveness evidence here (see §3.2 for the hypervisor-side per-CPU series).

The KD probe's own bookkeeping: `packets=120 acks=60 continues=9`, all nine
continues `ContinueStatus=0x00010001` and accepted; the target stopped and
resumed nine times without a bugcheck.

---

## 3. Verification

### 3.1 Five rigs (merged tree, final binaries)

| tag | rig | result |
|---|---|---|
| `v44r_ovmf` | OVMF 2-CPU, lin | **GREEN** `smp: Brought up 1 node, 2 CPUs`, `Run /init` |
| `v44r_x2` | OVMF 2-CPU, x2APIC | **GREEN** `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs, `Run /init` |
| `v44r_kat` | OVMF 2-CPU, diag | **GREEN** KAT **142/0**, 2 CPUs, `Run /init` |
| `v44r_clov` | Clover 2-CPU, s3test | **GREEN** KAT **142/0**, `smp: … 2 CPUs`, `Run /init` |
| `v44r_s3c1` | Clover 1-CPU S3 | **GREEN** `S3INIT: WAKE-OK (0x3)`, KAT **142/0**, `Run /init` |

Pool `v44p_rigs`, 3 workers; every arm exit 0, no VM-entry failure, no triple
fault.  `RSLT` summary: `symbols\kd\v44p_rigs`.

`PcdDebugPropertyMask` in the release DSC is **0x6**
(`gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x6`), and the private prod
build applied it (`private DSC: profile=prod debug=0x80000000 propmask=0x6`).
Diag/s3test builds use 0x7 (ASSERT on); that is what the KAT rigs run.

### 3.2 Windows (N=2)

**Normal media, `v44w1`** — pristine `winpe_m2_pristine.img`
(`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`, hashed
before *and* after the run: unchanged), prod `Sse42HvDxe_v44_prod.efi`
(`83C12F93…BF5`, 512,448 B), 2 vCPUs, frames on, 1800 s budget:

* exit 0, `stop_reason=budget`, `crash_verdict = **CLEAN**` — "no dominant
  blue field (50.1%); last changed frame 3.0 s before the run ended; the screen
  was still changing at the end", 228 distinct frames.
* **shell + `NUMBER_OF_PROCESSORS=2`**: the final frame
  (`symbols\kd\v44w1\last_frame.png`, reproduced in the report) shows the
  WinPE console at `X:\Windows\System32>` with repeated `set N` /
  `NUMBER_OF_PROCESSORS=2` pairs typed by `tools\v37_win_keys.ps1`.
* **zero** `MSR-UNKNOWN-GP` lines in `symbols\kd\v44w1\com2_v44w1.out`
  (the v43 arms had eight); this is the non-KD-boot qualification.
* **no NMI**: `Deliver NMI` count in the Bochs log is **0**; the only APIC
  deliveries to CPU1 are the firmware/OS INIT-SIPI sequences.
* **CPU1 launched by the OS**: `[Sse42Hv] CPU1: SIPI vec=0x01 -> launch`
  in the driver log; CPU1's pre-launch exit count is 51 and the post-launch
  activity is pinned by the diag arm below.

**Diag media, `v44w2`** — same pristine media, `Sse42HvDxe_v44_diag.efi`
(`ExitStats` on), 2 vCPUs, 1000 s budget, exit 0, KAT **142/0**, 0
`MSR-UNKNOWN-GP` lines, 0 `Deliver NMI`, 0 triple faults.  The firmware
handoff (`SIPI vec=0x87`) and the OS bring-up (`SIPI vec=0x01`) both launch
CPU1, and its exit count then climbs (verbatim from
`symbols\kd\v44w2\com2_v44w2.out`; the OS launch is the `SIPI vec=0x01` line):

```
exits=194000 ... |cpu-exits 0=193748 1=252 |hlt cpu1=1(park=1)
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
[Sse42Hv] CPU1: SIPI real-mode emulation at phys 0x00001000 (vec=0x01)
[Sse42Hv] CPU1: AP launched in VM86 at 0x1000:0 (identity paging, ...)
...
exits=610000 ... |cpu-exits 0=414756 1=195273 |hlt cpu1=1(park=1)
```

CPU1 goes from **252** exits (the firmware handoff stub, pre-OS) to **195,273**
after the OS SIPI: it executes kernel code for the rest of the arm.  The HLT
watch stays at its pre-launch value (`hlt cpu1=1(park=1)`), i.e. the AP is
owned by the OS from the launch on.

### 3.3 The KD instrument (`tools\kd_cpuprobe.py`, `tools\kd_ack.py`)

Three changes make the measurement repeatable (all in the tools, not the
driver):

1. **Continue status.**  `kd_ack.py` continued every exception state change
   with `DBG_EXCEPTION_NOT_HANDLED` (0x80010001).  For a debugger-induced
   breakpoint that is wrong: the kernel has no handler for it, so the v40 arm
   bugchecked `0x3D` ~95 s after its sample.  `cont()` now takes the exception
   code and sends **`DBG_CONTINUE` (0x00010001)** for `STATUS_BREAKPOINT`
   (0x80000003), `STATUS_SUCCESS` for a load-symbols report and
   `DBG_EXCEPTION_NOT_HANDLED` for any other exception.  Measured: nine stops,
   nine accepted `ContinueStatus=0x00010001`, no bugcheck.
2. **`KiBugCheckData` capture.**  `kd_cpuprobe.py` reads
   `nt!KiBugCheckData` (RVA `0xF21300`, code + 4 parameters) at every sample
   and prints `KiBugCheckData code=… p1=… p2=… p3=… p4=…` (`(no bugcheck)` when
   the code is 0) and stores it in `cpu_probe.json`.  The next regression's
   bugcheck is therefore captured from the kernel itself, without a re-run.
3. `launch_par_probe.ps1` now forwards a spec's `kdLate` to the runner (it
   forwarded `kd` but not `kdLate`, so the late-attach method could only be run
   by hand).

### 3.4 Rigs and infrastructure

* The five rigs in §3.1 ran on the merged tree with the final binaries
  (`v44p_rigs`, 3 workers); every arm exit 0, 0 VM-entry failures, 0 triple
  faults.
* **VGA file-lock retry.**  The 1 Hz frame capture hashed/copied
  `BX_VGA_RGB` while the instrumented Bochs was rewriting it; a sharing
  violation under `$ErrorActionPreference="Stop"` killed the arm.  Both runners
  now use `Copy-ParFileRetry` / `Get-ParSha256Retry` (`bochstest\par\par_common.ps1`)
  for the per-frame hash, the stored-frame copy and the final-frame copy: 12
  attempts at 150 ms, a warning and a skipped frame if every attempt fails.
  (The 1800 s Windows arm produced 1469 frame writes / 228 distinct frames
  without an arm-killing lock.)
* **`PcdDebugPropertyMask` 0x6** is the release DSC value
  (`gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x6`); the private prod
  build applied it (`private DSC: profile=prod debug=0x80000000 propmask=0x6`).
  Diag/s3test builds use 0x7 with ASSERT enabled — that is what the KAT rigs
  run, deliberately.
* **No blocking in VMX root.**  The root-mode window is unchanged from v42:
  `RaiseTPL(TPL_HIGH_LEVEL)` → `VmxInitialize` → `S3ResumeArm` (VMPTRLD/VMCLEAR
  only) → `VmxBenchCalibrate` → `AsmVmxLaunchTrampoline`; every boot service
  (S3 `LocateProtocol`/allocations, event registration, protocol install) is
  before the window, and `S3ResumeFinish` (the boot-script dispatch write) is
  after VMLAUNCH with TPL restored.  The INIT exit path keeps v40's
  record-and-defer shape: no serial write before the post-INIT SIPI.

### 3.5 Artifacts

Final (post-`05160af`) builds, all CLANGPDB RELEASE, 0 compiler warnings,
512,448 bytes each:

| profile | sha256 | ran in |
|---|---|---|
| prod | `83C12F9309C09FB594D16E14D92A8EAFAC7E0CB4521DA297C4A0A5D7C2D36BF5` | `v44w1` (pristine), `v44kd1` (KD copy) |
| diag | `F406953C7E641AF734E123C128F92D20F430FA7E5B9671C2C0C724B421CA8A27` | `v44r_kat`, `v44w2` |
| lin | `FCEF79464A8822983A538F28C6C7B92A0F5C83B3B639A44F72FA7352E4732170` | `v44r_ovmf` |
| x2 | `74A64BF529EEEC99EFF9F9151302F5A7B5C16479DF4814DA87ECC3BC0F7F93F9` | `v44r_x2` |
| s3test | `9332A92314A49924A47681DF5A46E0F67D288A4D8E58271C4904E62313C50981` | `v44r_clov`, `v44r_s3c1` |

Containers `bochstest\par\lb_v44_{kat,lin,x2,s3,win}.bin`: each `hv` blob is
the matching post-fix EFI above (verified by SHA-256), and the
kernel/initrd payload is unchanged from the verified source
(`328e60c8…`, 34,698,240 bytes).  Each rig's `RESULT.json` records the exact
`efi_sha256` and `container_sha256` it ran with.

---

## 4. Still unproven / residual

1. **The KD arm's `RESULT.json` is missing.**  Its runner reached
   `[phase] writing RESULT.json` and then spent >400 s of CPU there; the pool's
   deadline killed it (`exit=3`, `wall=2600 s`, "did not complete"), the same
   `ConvertTo-Json` pathology `docs\V40_CPU1_ONLINE.md` §6.4 records.  All raw
   evidence was copied before that point: `cpu_probe.txt/.csv/.json`,
   `kd_events.txt`, `serial.log`, `com2_v44kd1.out`, the Bochs log, and the
   frames manifest.  The measurement in §2.3 is from those files.  The KD
   media's sha256 was re-verified after the arm: unchanged (`DDC70CE8…5F13`).
2. **The PRCB clock-interrupt counters do not advance in these samples.**
   The offsets are correct (PDB-checked), the values are identical on both
   CPUs and constant across three samples 300 s apart: WinPE at the prompt is
   in tickless idle and no clock interrupt was taken in those windows.  The
   counters are therefore not used as liveness evidence; the hypervisor-side
   per-CPU exit series (§3.2) and the kernel online mask are.
3. **Windows arms are single runs on this host** (one normal-media arm, one
   diag arm, one late-attach KD arm).  `wall_s` is contended; the numbers
   quoted are guest/probe values, not wall-time claims.
4. **The KD media is a byte copy** of the pristine image whose only difference
   is `260000a0=1` in the two BCDs (`tools\bcd_kd.py --debug yes`).  The
   pristine image was hashed before and after every arm and never changed
   (`55FD134B…84AD`).
5. **Linux still takes `#GP` for genuinely absent MSRs** — every rig log has
   `MSR-UNKNOWN-GP: RDMSR 0x00000140` (twice) and `RDMSR 0xC0011029`, and the
   guest still reaches `/init`.  The 0x19A..0x19D block is now answered on
   every guest (not just Windows); that is the intentional deviation, and a
   boot KAT (`MSR_DEVIATION_ALLOWLIST`) pins it plus the 0x140/0x345 refusals.
6. **The `PcdSse42HvVm86GpHalt` comment in `VmxExit.c` is stale**: it calls
   the loud halt the "V41 shipping default", but both the DEC and the DSC ship
   `FALSE` (and the private builds force `FALSE`), so the shipped
   configuration never halts on an unhandled VM86 `#GP`.  Comment-only; not
   changed here so the tree matches the tested binaries byte for byte in
   meaning.  Worth a one-line fix with the next code change.
7. **Real-hardware S3 remains unproven** (unchanged from v40/v42/v43): the
   shipped default is `PcdSse42HvS3Enable=FALSE`, the 1-CPU cycle is exercised
   only by the s3test build, and the 2-CPU legacy wake chain is still
   `UNVALIDATED` on silicon.
8. **The v42 identity-map UC derivation is inert on the Bochs rigs** (OVMF
   reports 0 `EfiMemoryMappedIO` descriptors); it needs real hardware to be
   exercised.
9. **The v42 `SIPI` 3→1 duplicate-kick window** (H-3) remains documented, not
   fixed (per-AP kick epoch would be needed).
10. **The v42 SIPI state-0 fix and the v43 withdrawn CPUID overlays are
    independent**: this merge keeps both, but the leaf-1/leaf-4 topology pair
    must not be reintroduced without a Windows AP arm — the KAT no longer pins
    it, by design.
