# V35: merge v34 + fastlog, kill the VMREAD spam, and the 1800 s Windows boot

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Master worktree `work\Sse42HvDxe` (was `6def30b`).
Private package `edkenv\edk2\Sse42HvV34` via `tools\build_v34.ps1`.
This file is the run report; Job 3's section is filled after the long pool.

---

## 1. The merge

| commit | contents |
|---|---|
| `6def30b` | base (also the archived master evidence point) |
| `68a486e` | `--no-ff` merge of `v34-ap-lifecycle` (`0621aeb` = `fd1bac0` + docs-only comment fix) |
| `e04b8ab` | `--no-ff` merge of `fastlog` (`e3f95c6`) |
| `82ca155` | Job 2: the GUEST_IA32_EFER VMREAD gate + EFER-fallback KAT |
| `50db1ae` | Job 1 fix: `PcdDebugPropertyMask` 0x4 -> 0x6 (see 1.3) |

### 1.1 Conflicts

**No textual conflict in either merge.**  `git merge --no-ff` completed both
times with the ort strategy and an empty index.

The overlap the brief expected was NOT there at these tips:

* `VmxExit.c` -- v34 touches it (607 lines); fastlog **does not** touch it at
  all.  The ring is a `Sse42HvSerialLib` transport: `SerialPortWrite()` is the
  single entry point every `DEBUG()` already uses, so the dispatcher tail needs
  no change.  (The brief's "ring logging in the dispatcher tail" is the
  pre-merge mental model, not what `e3f95c6` contains.)
* `Vmx.c`, `Msr.c` -- v34 only.
* `Sse42HvSerialLib.c` -- fastlog only (36 +, 1 -).  v34 does not touch the
  serial library.
* The real overlap was `DxeMain.c` (v34: 37 lines at `ReadyToBoot` + the AP
  KAT call; fastlog: 128 lines at driver entry + the include) and
  `Sse42HvDxe.dsc` (v34: the debug-mask block; fastlog: the three ring PCDs).
  Git merged both automatically because the hunks are in different regions.

Semantic checks done on the merged text (the mechanical audit cannot see these):

* `Sse42HvDxe.dsc` -- `PcdSse42HvDebugTransport|0` (serial stays the default),
  `PcdSse42HvDebugRingBase|0`, `PcdSse42HvDebugRingSize|0x11000`, and the
  v34-chosen `PcdDebugPropertyMask` are all present.
* `Sse42HvDxe.dec` -- the three new tokens are `0x20/0x21/0x22`; the highest
  pre-existing token is `0x14`, so no collision.
* `DxeMain.c` -- the transport arm (line ~2778) runs before the AP-lifecycle
  KAT (~2902), the EFER KAT (~2950) and `EmulatorKAT` (~2957), i.e. the KAT
  output uses whichever transport the build selected, and the ring exists
  before the first launch.
* Merged-vs-parent deltas are exactly the other side's diff: `0621aeb..e04b8ab`
  is fastlog's 8 files, `e3f95c6..e04b8ab` is v34's 9 files.

### 1.2 Mechanical audit (`tools\merge_audit.py`, both directions)

Run at the merge commit `e04b8ab` (a throwaway worktree, so the later Job 2
commits do not pollute it):

```
python tools\merge_audit.py --base 6def30b --a 0621aeb --b e3f95c6   -> clean, rc=0
python tools\merge_audit.py --base 6def30b --a e3f95c6 --b 0621aeb   -> clean, rc=0
```

15 files audited, every added/removed line multiset identical in both mirror
directions; no conflict marker anywhere.  Transcripts:
`tmp\v35_merge_audit_fwd.txt`, `tmp\v35_merge_audit_rev.txt`.

### 1.3 Two integration defects the merge exposed (both fixed)

1. **Build integration.**  `Sse42HvSerialLib.inf` now names
   `Sse42Hv/Sse42HvDxe/Sse42HvDxe.dec` (the DEC that declares the ring PCDs).
   `tools\build_v34.ps1` re-rooted `Sse42Hv/` -> `Sse42HvV34/` only in the
   driver's DSC/INF, so the library still pointed at the *shared* DEC, which
   has no ring PCDs: build error 3000 on every profile.  Fixed in the build
   script (re-root every `*.inf`/`*.dsc` in the private package, which is what
   `build_fastlog.ps1` already did).  No source change was needed.
2. **`PcdDebugPropertyMask 0x4` is not "ASSERT off" - it is "no output at
   all".**  MdePkg `DebugLib.h` defines ASSERT=0x01, PRINT=0x02, CODE=0x04 and
   compiles `DEBUG()` as `if (DebugPrintEnabled ()) _DEBUGLIB_DEBUG (...)`;
   v34's 0x7 -> 0x4 cleared BIT1 as well.  Measured here: the 0x4 `lin` image
   prints **0** driver lines on COM2 while the 0x7 `s3test` image prints 126
   KAT lines on the same rig.  The shipped value is now **0x6** (print + code,
   ASSERT off) and the DSC comment records the correction.  Consequence:
   v34's "no `AP parked`, no triple fault in the Windows arms" was taken on a
   build that could not print those lines; this report re-measures it on a
   build that can.

### 1.4 Builds (RELEASE CLANGPDB, private package, 0 compiler warnings)

All images are 470,496 B (v34 was 468,096 B: +ring code +Job 2).

| profile | sha256 |
|---|---|
| prod  | `BB444D26FA400AE6886EA849E64B046BB09A0CB6C612561CA5BD1FC98129FF99` |
| lin   | `433B6049EB82543BBFD8E489317DC080A8A2EBB58B6517727003139C813AA2E0` |
| s3test| `5B7BF717386FA5CB53C71D9CE9F1BC3D4565A304C48EC0851750F2C684E19BC2` |
| x2    | `4663127C29855F0CAE9995CA0B2EFAFC1E24C2416BE00FD823CF12DAFDF40348` |
| diag  | `5C4D2D9B4C73A469994BD3A0D31D6A34B6E0DB552E534FE4F826F781509F0634` |

Containers (only the blob replaced; shared payloads read-only):

| container | sha256 |
|---|---|
| `lb_v35_lin.bin` | `8ABBC5E90EE7090D6E0171E70020A05AFC731F066C6E3704456A5A3F6A8F581F` |
| `lb_v35_x2.bin`  | `1268C34B08BF0DC7E6682CC2F7E38048B2BE786C2EED323A3BACC822B850D345` |
| `lb_v35_kat.bin` | `460E277FF8B27EF09B92DE317EBB7C8DD534B35F81DF5CFD555F709FCF2869E1` |
| `lb_v35_s3.bin`  | `3B39436FA7A235789F29C7525B2353265F79F1B16F8491C1A27BFD8336F7C9CB` |
| `lb_v35_win.bin` | `9228A04C26C0EDD3F0F5F3313AA0589E719DB6FEC8F2D08FB6433BEA06514E1E` |

The first container set was built before the 0x6 fix; the final `lin`/`x2`/
`win` containers above are from the corrected images.  `s3.bin` and `kat.bin`
are byte-identical across both sets (their profiles were already 0x7).

### 1.5 KAT

`v35kat` (diag image, OVMF, 2 CPUs):

```
[Sse42Hv] KAT AP-HLT-park ownership: PASS (6/6: state 0/1/2 parkable, state 3 and retired never)
[Sse42Hv] KAT EFER fallback (PG=0 mask, shadow retained): PASS (6/6)
[KAT] === Summary: 126 passed, 0 failed ===
```

126/0 is the v34 count; the AP-HLT-park KAT is v34's, the EFER-fallback KAT is
Job 2's (added because the shadow is now load-bearing).  Both refuse to launch
on failure.

---

## 2. Job 2 -- stop the VMREAD spam

### 2.1 The gate

The capability probe already existed: `VmxSetupVmcsGuest` (Vmx.c) writes
`GUEST_IA32_EFER` and reads it back at **every VMCS setup**, and logs
`write_status`/`readback`.  Its verdict is now recorded per CPU in
`VMX_CPU_CONTEXT.EferFieldState` (`SSE42HV_EFER_FIELD_UNPROBED/PRESENT/ABSENT`)
and `VmxRead` returns `EFI_DEVICE_ERROR` for that one field *without issuing the
VMREAD* when the verdict is ABSENT.  No new probe was added; the readback is
attempted only when the write succeeded, and the verdict is re-probed at every
setup because support can differ per VMCS.

That per-VMCS difference is real and was observed on the same boot:

```
[Sse42Hv] EFER: ... write_status=Device Error readback=0x0 VMCS field absent - shadow used, no further VMREAD
[Sse42Hv] EFER: ... write_status=Success   readback=0x500 VMCS field usable
```

Every caller already falls back to `Ctx->GuestEfer`, so behaviour is unchanged;
only the rejected instruction disappears.  The new `VmxEferFallbackSelfTest`
pins the fallback's contract (PG=0 illusion mask + shadow retained).

### 2.2 Measured line counts (Bochs's own log, `VMREAD: not supported field 0x00002806`)

| run | before | after |
|---|---|---|
| Windows 900 s `v34w1a` (archived) | **538,492** of 546,381 lines | -- |
| Windows 120 s `v35smoke` | -- | **0** |
| Windows 1800 s `v35wL1` | -- | **0** of 18,892 lines (1.78 MB) |
| Windows 1800 s `v35wL2` | -- | **0** of 18,890 lines |
| Windows 1800 s `v35wL3` | -- | **0** of 18,898 lines |
| Linux/OVMF `v34lin` (archived) | 541 of 1,851 | -- |
| Linux/OVMF `v35ovmf2` | -- | **0** of 1,308 |
| Clover `v35clov2` | -- | **0** of 11,500 |

That is a 5+ order-of-magnitude drop on the Windows path (538,492 -> 0) and
the end of the 32 MB cap: the 1800 s runs produce 1.78 MB instead of hitting
the cap before 900 s.  The only remaining `0x2806` line is the *write* side
(`VMWRITE: not supported field 0x00002806`, 5 per run = one per VMCS setup),
which the driver deliberately keeps attempting because support can differ per
VMCS; it is 5 lines, not 538,492.

### 2.3 The paths still work

Verified with the gated image: OVMF 2-CPU `/init` (VM86 thunks), Clover 2-CPU
`/init`, Clover 1-CPU S3 `WAKE-OK` (S3 + AP relaunch), x2APIC boot, and the
Windows WinPE boot (§3).

---

## 3. Job 1 rigs (merged tree, final images)

| tag | rig | result |
|---|---|---|
| `v35ovmf2` | OVMF 2-CPU Linux | **GREEN**: `smp: Brought up 1 node, 2 CPUs` @8.07 s, `Run /init` @12.14 s |
| `v35clov2` | Clover 2-CPU Linux | **GREEN**: 2 CPUs @8.12 s, `Run /init` @15.60 s, KAT 126/0 |
| `v35s3c1` | Clover **1-CPU** S3 | **GREEN**: 1 CPU, `S3INIT: WAKE-OK`, KAT 126/0, 104,000 exits |
| `v35x2b` | OVMF x2APIC | boots to `/init` @27.6 s; **1 CPU**: `CPU1 failed to report alive state` @17.53 s |
| `v35s3p2` | Clover 2-CPU S3 (known-red) | `S3INIT: WAKE-OK`, then `rip=0xFF65` triple fault + `AP parked` |
| `v35kat` | diag OVMF | KAT 126/0 + both self-tests |

* The 1-CPU S3 rig (`cpuCount=1`) reaches `WAKE-OK` with no post-marker fault.
  Note: the archived "1-CPU" v34 A/B (`v34s3m1`/`v34s3n1`) actually ran
  `bc_v28_clover.txt`, which is `count=2` - that is why they showed the
  `rip=0xFF65` AP-relaunch fault post-marker.  With a genuine 1 vCPU there is
  no AP to relaunch and no fault.
* `v35s3p2` reproduces the **identical** `rip=0xFF65 rsp=0x94020
  cr0=0x80050033 cr3=0x3FB61000 cr4=0x20B0` + `CPU1 triple fault contained:
  AP parked` signature that both v34 A/B arms (master-era `v34s3m1` and v34
  `v34s3n1`) show.  It is the pre-existing 2-CPU S3 defect (`cf7a3da`), not a
  merge regression.
* The x2APIC AP loss is the pre-existing one: 17.53 s here vs 17.49 s in
  `v34x2` and 17.56 s in the archived `v33x2` at `6def30b`.  Unchanged, not
  chased.

---

## 4. Job 3 -- the long Windows run: it reaches the shell

**Headline: the guest reaches the WinPE command prompt in 3 of 3 runs.**  The
boot is slow, not hung.  Media `winpe_m2_pristine.img` sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` before and
after every run (`disk_unchanged = True`), `diskMode=volatile`, KD off,
`maxLogMB=200`, 3 workers, 1800 s budget.

| tag | wall | stop | first shell | wpeinit done | final screen | crash verdict |
|---|---|---|---|---|---|---|
| `v35wL1` | 1810.8 s | budget | **1043.4 s** | 1273.7 s | WinPE prompt | **CLEAN (high)** |
| `v35wL2` | 1811.2 s | budget | **1036.6 s** | 1261.1 s | WinPE prompt | **CLEAN (high)** |
| `v35wL3` | 1811.1 s | budget | **1029.2 s** | 1253.3 s | WinPE prompt | **CLEAN (high)** |

All three exit 0; `wall_s` is contended (3 guests on 8 cores) and is not
comparable across arms.  N=3 is weak as a statistical statement, but the
milestone is a *binary* event and it happened 3/3, deterministically, at the
same point.

### 4.1 What the screen shows, in order

| wall | frame (raw sha256) | screen |
|---|---|---|
| 36 s | `BF17AB302721C833...FE70` | `BdsDxe: loading/starting Boot0002` text over the TianoCore logo |
| 594 s | `F6907C1A8461F731...10AB7` | TianoCore logo + **Windows boot spinner** ("Please wait") |
| 678 s | `830497ACDC4CBDEB...0EA3419` | **black** (kernel takes over the display; same hash as the 33 s screen clear) |
| 1029-1043 s | `BF54C7B1E192BD5F...19B4` | **`X:\Windows\System32>wpeinit`** in `cmd.exe - startnet.cmd` (blue desktop, console window) |
| 1253-1273 s | `85ADDF52BF548A59...FAABE5` | **prompt returned**: `X:\Windows\System32>wpeinit` / `X:\Windows\System32>` , title `Administrator: X:\windows\system32\cmd.exe` |
| 1274-1800 s | same `85ADDF52...` (cursor-blink variants) | prompt, idle |

The last distinct frame is at 1795.7/1797.7/1797.9 s - 2.4-4.4 s before the
end - i.e. the screen was still changing (the console cursor blinks); that is
why `crash_detect` calls it CLEAN ("no dominant blue field (49.8%)").  The
50 % blue is the WinPE desktop background, not a bugcheck (the reference
bugcheck is 97.6 % blue).  The final frame is identical in all three runs
(`85ADDF52...`), i.e. the same shell screen.

Evidence per tag in `symbols\kd\<tag>\`: `SHELL_final_1800s.png`,
`SHELL_first_1047s.png` (wL1), `SCREEN_spinner_643s.png`,
`SCREEN_black_678s.png`, plus the raw frames under `raw\` and the full change
timeline in `frames_<tag>.csv` (168-170 distinct screens per run).

### 4.2 Why it is slow (measured)

The guest's own progress marker is the bounded fault sampler in the driver
(`rip-sample#N`, printed every 50,000 guest exceptions; `tag=6` = `#UD`):

* at the end the counter is **#850,000** (17 windows), i.e. the guest executed
  >= 850,000 instructions that had to be emulated out of a `#UD`.
* the dominant RIPs are `0xFFFFF806DD47DE49` (397,185 hits) and
  `0xFFFFF806DD26BABD` (173,697) - ntoskrnl - and the faulting bytes at the
  first dump are `66 0F 3A 63 C8 41` = **`PCMPISTRI`**, an SSE4.2 string
  instruction.  Each SSE4.2 instruction costs one VM exit + emulation
  (~2,000 per second of guest time).  That, not a hang, is the boot cost: the
  guest's emulated clock only reaches **980-1009 s** in 1800 s of wall time
  (Bochs runs at ~0.55x its nominal IPS under the exit load).
* the WPE console appears at wall ~1030 s = guest ~560 s, and `wpeinit`
  (device/network install) takes another ~230 s wall.

### 4.3 The AP is lost -- and it is visible only because of the 0x6 fix

All three runs show, deterministic and identical:

```
[Sse42Hv] CPU1: SIPI vec=0x87 -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
[Sse42Hv] CPU1: AP HLT watch RETIRED (HLT exiting cleared - this CPU is owned by the OS from now on)
[Sse42Hv] CPU1: SIPI vec=0x01 -> launch (activity=3 waitSipi=1 apState=1 sipiPark=0)
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x675 rsp=0xFFFE cr0=0x80000031 cr3=0xBFAFD000 cr4=0x2021
[Sse42Hv] CPU1 triple fault contained: AP parked, platform NOT reset; the BSP keeps running
```

It happens between the `#50000` sample window and `exit#72756` (the flight
record line just before it), i.e. in the first few minutes - after the
firmware AP launch (`vec=0x87`) but during the **OS's own SIPI trampoline**
(`vec=0x01`, real-mode CS=0x100, base 0x1000, `mov ds, ax` at 0x1675 after the
emulated `mov cr0` sequence).  The BSP survives, completes the boot on one
CPU, and reaches the shell.

Consequences:

* **`AP parked` was NOT absent in the Windows arms** - v34's "absent
  everywhere" was measured on a build whose `PcdDebugPropertyMask|0x4` had
  compiled DEBUG() out entirely (see 1.3), so it could not have printed this.
  The corrected reading is: one contained AP triple fault per Windows boot,
  no platform reset, no bugcheck.
* It is the same class as the pre-existing 2-CPU S3 `0xFF65` AP-relaunch fault
  (§3): the OS AP trampoline faults while the hypervisor is emulating its
  VM86 -> protected-mode transition.  It was not introduced by this merge
  (the merged tree is v34 + the ring transport, which is off), but it is now
  visible and it is a real defect worth a round of its own.
* It does **not** prevent the milestone: Windows boots on the BSP.

### 4.4 Crash counts

* `crash_detect.py`: **CLEAN (high) 3/3**; 0.0 % of frames show a bugcheck
  field; no `*** GUEST TRIPLE FAULT ***` of the *platform* kind, no `ASSERT [`,
  no `WAIT_FOR_SIPI park`, no PCI/IDE panics in COM2.
* The one contained CPU1 triple fault per run is counted above; it is not a
  platform crash (the guest continues and reaches the shell).
* Log sizes stayed far from the cap: 1.78 MB / 18,890 lines per run (the cap
  was 200 MB); the mid-run check at 362/482/603/884/1266 s never exceeded
  1.4 MB.

---

## 5. What was not exercised

* The ring transport was not used for the long runs: with Job 2 the serial log
  is ~3.5 MB per 1800 s run, so the ring buys nothing here and serial keeps
  the proven channel.  The ring code paths are untouched by the merge and were
  not re-measured in this round.
* Host `#PF` handler, queue eviction, TPR-blocked injection: still never fired
  (v34's list stands).
* Real hardware: none (S3 on real hardware remains unvalidated, H-2).
