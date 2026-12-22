# Parallel Bochs rig capacity

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: implemented and measured on this host (8 logical CPUs, 32 GB RAM).
Scope: **test infrastructure only** -- no driver code is touched.

The problem this solves: every existing runner (`run_p.ps1`, `run_master.ps1`,
`run_sse41.ps1`, `vga_cap_run.ps1`, `ab_run.ps1`, `kd_ack_run.ps1`, ...) assumes
it owns the machine.  Some of them derive *some* filenames from a tag, but the
KD pipe, the disk image and the "a rig is already running" check are global, so
two runs either refuse to start or silently corrupt each other's evidence.

The parallel rig makes the **tag** the single source of truth: every writable
resource is derived from it, so two instances cannot name the same object.

```
bochstest\par\
  par_common.ps1        shared helpers (paths, config rewrite, claims, metrics)
  run_par.ps1           ONE instance, tag-derived, bounded, evidence-first
  launch_par.ps1        bounded worker pool (N=2..3) + preflight + pool report
  verify_isolation.ps1  cross-checks a finished pool for cross-contamination
  unit_config_test.ps1  no-Bochs unit test of the config derivation
  specs\*.json          pool specifications used for the proofs
```

---

## 1. Runner interface

```powershell
powershell -ExecutionPolicy Bypass -File bochstest\par\run_par.ps1 `
    -Mode Ovmf|Clover|WinPE -Tag <tag> [-Seconds 300] [options]
```

| parameter | meaning | default |
|---|---|---|
| `-Mode` | rig family: OVMF/Linux, Clover/SeaBIOS Linux, WinPE/KD | required |
| `-Tag` | 1-40 chars `[A-Za-z0-9_]`; names every resource below | required |
| `-Seconds` | wall-clock budget; the run stops at the budget and says so | 300 |
| `-BaseConfig` | base `bc_*.txt` to derive from | per mode |
| `-Master` | read-only base disk image | per mode |
| `-DiskMode` | `volatile` (default) \| `copy` \| `undoable` \| `flat` \| `none` | per mode |
| `-Lb` | container loaded through `BX_LOADFILE` (read-only) | per mode |
| `-Efi` | EFI binary, hashed for provenance only | per mode |
| `-StopMarker` | comma list; stop when com1 contains one | per mode |
| `-SuspendWindow` / `-StallSeconds` | stop N s after `S3INIT: writing`, or on a stall | 0 / 120 |
| `-Kd` | force COM1 to the per-tag named pipe + start `tools\kd_ack.py` | auto if base config uses pipe-server |
| `-Frames` | capture `BX_VGA_RGB` frames | off |
| `-Geom` | `<w>x<h>x<bpp>,0x<lfb>`; **both** env vars are always set together | `1280x800x32,0xC0000000` |
| `-CpuCount` | override the base config's `cpu: count=` | 0 = keep |
| `-MaxLogMB` / `-MaxComMB` | log bounds; exceeding them stops the run | 32 / 16 |
| `-MaxFrames` / `-FrameEvery` | frame evidence bound and decimation | 16 / 20 |
| `-KdClientSeconds` | lifetime of the KD client | budget+120 |
| `-PoolId` / `-Slot` | set by the launcher, recorded in the result | -- |
| `-Force` | allow reusing a tag that already has evidence | off |

Mode presets (all overridable):

| mode | base config | container | disk | stop marker |
|---|---|---|---|---|
| `Ovmf` | `bc_master_ovmf.txt` (2 vCPU) | `par\lb_par_lin.bin` | none | `Run /init` |
| `Clover` | `bc_master_s3.txt` (1 vCPU) | `par\lb_par_s3.bin` | `clover_n_s3_master.img` (volatile) | `S3INIT: WAKE-OK` |
| `WinPE` | `bc_w_kdpipe.txt` (2 vCPU) | `par\lb_par_win.bin` | `winpe_usb4.img` (volatile) | KD bugcheck / budget |

The containers are **private copies** under `bochstest\par\`.  The shared ones
(`lb_master_lin.bin`, `lb_master_s3.bin`, `lb_repro_diag_prod.bin`) were deleted
by other agents mid-session; a rig input that can vanish is not a rig input.

### Launcher

```powershell
powershell -ExecutionPolicy Bypass -File bochstest\par\launch_par.ps1 `
    -SpecFile bochstest\par\specs\same_rig_x3.json -MaxWorkers 3
```

`-Spec` takes the same JSON inline.  `-MaxWorkers` is clamped to 1..3.  The
launcher starts **exactly** `MaxWorkers` `run_par.ps1` processes, each in its own
`powershell.exe`, and never more.  `-DryRun` prints the plan and the preflight
result without starting anything.

Spec entries use the runner's parameters in camelCase:

```json
[
  { "mode": "Ovmf", "tag": "par_a1", "seconds": 300 },
  { "mode": "Clover", "tag": "par_m2", "seconds": 300 },
  { "mode": "WinPE", "tag": "par_k1", "seconds": 840, "kd": true, "frames": true }
]
```

Preflight -- all of it fails the launch **before** the first instance starts:

* a compiler/build process is running (`cl`, `clang`, `link`, `nmake`, `msbuild`,
  `GenFw`, `iasl`, or `python ... build.py`) -> refuse;
* any bochs is already running (foreign, or a leftover of ours) -> refuse;
* duplicate tags, or a tag whose `symbols\kd\<tag>\RESULT.json` already exists
  without `-Force` -> refuse;
* a base image that a job wants writable, while another job (or a running
  bochs) also uses it -> refuse; two `volatile` readers of one base are allowed
  by design (the base is opened read-only);
* a base image referenced by a running bochs whose config is **not** under
  `bochstest\par\` -> refuse (someone else's rig owns it);
* free disk space < 3 GB -> refuse.

During the pool the launcher re-checks the build/foreign-bochs gate before each
additional start; if a build appears mid-pool it stops scheduling and reports
the remaining jobs as `not-started` instead of silently dropping them.

Per instance the launcher records exit code, its own stopwatch wall time, the
runner's wall time, stop reason and the guest progress numbers, then writes
`symbols\kd\<pool>\POOL.csv`, `POOL.json` and `POOL.txt`.

Because other agents share this host, `launch_when_free.ps1` queues a pool
until the preflight passes (it only waits on "bochs already running" / "a
build is running"; any real error is returned immediately):

```powershell
powershell -ExecutionPolicy Bypass -File bochstest\par\launch_when_free.ps1 `
    -SpecFile bochstest\par\specs\same_rig_x2.json -MaxWorkers 2 -WaitMinutes 30
```

Once the pool starts it holds the host: the older single-instance runners see a
`bochs.exe` and refuse to start, so a pool is not interrupted by another agent's
rig.

---

## 2. Every colliding resource, and what it is now

| resource | before (collision) | now (derived from `<tag>`) |
|---|---|---|
| Bochs config | shared `bc_*.txt` rewritten in place, or `bc_w_run_<tag>.txt` | `bochstest\par\bc_<tag>.txt` -- generated, never shared |
| Bochs log (`log:`) | `bochs_master_*.log` / fixed | `bochstest\par\bochs_<tag>.log`, capped (`-MaxLogMB`) |
| COM1 text capture | `com1_w_<tag>.out` in some scripts, fixed in others | `bochstest\par\com1_<tag>.out`, capped (`-MaxComMB`) |
| COM2 text capture | `com2_master_*.out` / fixed | `bochstest\par\com2_<tag>.out`, capped |
| **KD serial pipe** | `\\.\pipe\kdcom1` (one pipe, one guest) | `\\.\pipe\kdcom1_<tag>` written into the config **and** passed to `tools\kd_ack.py --tag <tag>` (new); `PIPE.txt` in the client dir records it |
| KD client evidence | `symbols\kd\<tag>\kdclient` (tag already) | same, plus the pipe name is now proven per instance |
| `BX_VGA_RGB` | fixed output path | `bochstest\par\vga_rgb_<tag>.bin` (`<abs>` path, per process env) |
| `BX_VGA_GEOM` | must also be set or nothing is written | always set **together** with `BX_VGA_RGB` when `-Frames`; cleared otherwise |
| VGA text dump (`BX_VGA_DUMP`) | `vga_w_<tag>.txt` (tag already) | `bochstest\par\vga_<tag>.txt` |
| Keystroke injection (`BX_KEYINJECT`) | `key_w_<tag>.txt` (tag already) | `bochstest\par\key_<tag>.txt` |
| Bochs debugger log / rc | `-dbglog` not used by the rigs | `bochstest\par\dbg_<tag>.log`, `rc_<tag>.txt` |
| Port 0x80/POST | not used by these rigs; `port_e9_hack` output goes to `log:` | therefore already per-tag via `log:` |
| Firmware (`romimage`) | `OVMF_w.fd` / `OVMF_v28.fd` rewritten in place | `bochstest\par\OVMF_<tag>.fd` (private copy) |
| Flash (`flash_data`) | `flash_w.fd` / `flash_v28.fd` rewritten in place | `bochstest\par\flash_<tag>.fd` (private copy) |
| **Disk image** | `mode=flat` on a shared/copied image | `mode=volatile` on the **read-only** master + `journal="bochstest\par\vol_<tag>"` -> Bochs creates `vol_<tag>.XXXXXX` and deletes it at close |
| Evidence directory | `symbols\kd\<tag>` in the newest runners, missing in the older ones | `symbols\kd\<tag>\`, written **before** the transient files are deleted |
| Tag claim | none | `bochstest\par\claims\tag_<tag>.json` (atomic; stale pid reclaimed) |
| Image claim | none | `bochstest\par\claims\img_<image>.json` (shared only between `volatile` readers) |
| Stale image lock | `-unlock` blindly removed any `.lock` | only a lock with no live bochs using that image is removed; otherwise refuse |

`Write-ParConfig` finishes with a hard check: every `key="path"` in the
generated config that points into `bochstest\` must be under
`bochstest\par\` or be the explicitly allowed read-only input (the master
image).  A new base config that carries a second writable disk is refused
instead of silently sharing it.

---

## 3. Disk-image strategy

**Chosen: Bochs `mode=volatile` with a per-instance journal.**  The master
image is opened `O_RDONLY` by `volatile_image_t`; every guest write goes to a
redolog created with `mkstemp("<journal>.XXXXXX")` in `bochstest\par\`, and the
redolog is unlinked when Bochs closes.  Two or more instances can therefore
share a 330 MB Clover image or a 538 MB WinPE image without copying it and
without either being able to modify it.  That matters here: the host has only
~8 GB free, the two large images are 330 MB and 538 MB, and the guests *do*
write (BCD, page file, ext4 journal).

`-DiskMode copy` exists for the case where a base must really be writable: it
takes an exclusive claim, copies the image to
`bochstest\par\<image>_<tag>.img`, boots it `mode=flat`, records the copy in
`RESULT.json`, and deletes it afterwards.  `-DiskMode flat` (writable in place)
is refused unless `-Force`, and always takes an exclusive claim.

Proof that the guests still boot in volatile mode is in section 5: the Clover
1-CPU S3 guest reaches `S3INIT: WAKE-OK` and the WinPE/KD guest reaches KD
attach and the bugcheck, both from a `volatile` overlay, with the master's
SHA-256 identical before and after and `'volatile' disk opened` in the log.

---

## 4. Bounded resources

* Bochs log: `-MaxLogMB` (32).  Exceeding it stops the run with
  `stop_reason=log-cap`; the evidence is kept, the disk is not filled.
* COM1/COM2: `-MaxComMB` (16) each, `stop_reason=com-cap`.
* KD client `serial.log`: `tools\kd_ack.py --max-serial-bytes` (16 MB).  Once
  capped the protocol keeps running and the event log says so.
* VGA frames: first 8 distinct frames, then every `-FrameEvery`-th, at most
  `-MaxFrames` (16); the **last** distinct frame is always kept so
  `crash_detect.py` can score it.  `writes_<tag>.csv` still records every
  settled write with its hash, so the cadence is not lost.
* Volatile journal: the runner stops with `stop_reason=disk-low` if free space
  drops below 1 GB.
* Evidence: one copy only.  After `symbols\kd\<tag>\MANIFEST.txt` is written,
  the transient files in `bochstest\par\` are removed, so there is no second,
  stale copy to mistake for live state.

---

## 5. Timing semantics -- read this before comparing any two runs

**`wall_s` is no longer a property of the arm; it is a property of the load.**
With 2 instances of a 2-vCPU guest on an 8-core host, four cores are busy and
the wall clock per run grows; with 3 instances it grows more.  A run that
overlapped anything else is marked `contended=true` in its `RUN.txt`,
`RESULT.json` and in the pool report.

Use the guest's own progress for A/B instead:

| metric | where it comes from | why it is safe |
|---|---|---|
| `guest_uptime_s` | last `[   17.438238]` kernel timestamp on com1 | emulated time advanced inside the guest, independent of host load |
| `exit_count` | max `exits=N` on com2 | VM-exit count produced by the guest |
| `kat_pass` / `kat_fail` | last `[KAT] === Summary: N passed, M failed` | the test's own verdict |
| `run_init` / `s3init_wake_ok` | com1 markers | the guest's own state transition |
| `cpus_detected`, `smp: Brought up` | com2/com1 | guest topology, not host speed |

The rule, printed by both the runner and the launcher:

> wall_s is a CONTENDED wall clock. It is NOT comparable between arms or
> against a serial run: use guest_uptime_s, exit_count and the KAT/marker
> counts for A/B.

Past conclusions of the form "the fix made boot faster" that were derived from
wall time must not be extended to a contended run; a contended wall time can
even make a faster arm look slower.

---

## 6. Measured results (2026-12-01, this host: 8 logical CPUs / 32 GB)

All runs below used `bochstest\par\launch_par.ps1`; every instance's evidence is
in `symbols\kd\<tag>\` and every pool report in `symbols\kd\pool_<pool>\`.

### 6.1 Same rig x2 -- two OVMF 2-vCPU Linux guests at once

`specs\same_rig_x2.json`, `-MaxWorkers 2`, pool `par_pool_x2`, window
17:36:57-17:39:14.

| instance | exit | runner wall_s | guest emulated s at `/init` | `/init` | com2 bytes | com2 sha256 |
|---|---|---|---|---|---|---|
| par_a1 | 0 | 123.3 | 23.395593 | 1 | 28567 | 25BDD7D04D207153... |
| par_a2 | 0 | 123.8 | 23.401046 | 1 | 28567 | 25BDD7D04D207153... |

Overlap 122.7 s.  `verify_isolation.ps1 -Pool par_pool_x2` -> **PASS** on every
check (distinct config/log/com2, no foreign tag, one `[SELFTEST] entry` per
instance, container hash unchanged, no transients left in `bochstest\par`).

### 6.2 Same rig x3 -- three instances at once

`specs\same_rig_x3.json`, `-MaxWorkers 3`, pool `par_pool_x3`, 17:39:14-17:41:50.

| instance | exit | wall_s | guest emulated s | `/init` | com2 bytes |
|---|---|---|---|---|---|
| par_b1 | 0 | 144.6 | 23.387804 | 1 | 28567 |
| par_b2 | 0 | 143.6 | 23.395979 | 1 | 28567 |
| par_b3 | 0 | 141.8 | 23.402885 | 1 | 28567 |

Every pair overlapped >=141 s.  `verify_isolation.ps1 -Pool par_pool_x3` -> **PASS**.

### 6.3 Two different rigs at once -- OVMF 2-CPU + Clover 1-CPU S3

`specs\mixed_ovmf_clover.json`, pool `par_pool_mixed`, 17:41:50-17:43:56.
The Clover guest booted from a **volatile** overlay of the shared master and ran
a complete suspend/resume cycle while the OVMF guest was booting:

| instance | mode | exit | wall_s | guest emulated s | result |
|---|---|---|---|---|---|
| par_m1 | OVMF 2 vCPU | 0 | 117.0 | 23.397440 | `Run /init` |
| par_m2 | Clover 1 vCPU | 0 | 90.7 | 22.484771 | `S3INIT: WAKE-OK` + `ALIVE after resume` |

Overlap 90.8 s.  `verify_isolation.ps1 -Pool par_pool_mixed` -> **PASS**, including

```
master 'clover_n_s3_master.img' unchanged  before=7955FD3F... after=7955FD3F...
volatile overlay opened: ro-file is '...\clover_n_s3_master.img',
    redolog is '...\bochstest\par\vol_par_m2.a11048'
```

That is the disk-strategy proof: the guest wrote through the per-instance
redolog, completed S3, and the 330 MB master is byte-identical afterwards.

### 6.4 Two KD instances, two tag-derived pipes (no pipe cross-talk)

`specs\kd_x2.json`, pool `par_pool_kd`, 17:44:00-17:52:10, 2 x WinPE 2-vCPU with
`mode=pipe-server` COM1, both booting the same 538 MB `winpe_usb4.img` volatile:

| instance | pipe (from config and `PIPE.txt`) | KD client attach | packets | acks | continues | probe |
|---|---|---|---|---|---|---|
| par_k1 | `\\.\pipe\kdcom1_par_k1` | `connected to COM1 \\.\pipe\kdcom1_par_k1` | 65 | 33 | 14 | `MZ header OK`, GetContext OK |
| par_k2 | `\\.\pipe\kdcom1_par_k2` | `connected to COM1 \\.\pipe\kdcom1_par_k2` | 65 | 33 | 14 | `MZ header OK`, GetContext OK |

* The two clients attached to **different** pipes and each ran a complete,
  independent KD session (kernel base `0xFFFFF807D0400000` vs
  `0xFFFFF807D2200000` -- two different boots, not one stream read twice).
* Neither artefact contains the other instance's tag or pipe name (0 hits in
  both directions).
* Bochs's pipe server uses `FILE_FLAG_FIRST_PIPE_INSTANCE`: a second instance on
  the same pipe name fails in `CreateNamedPipe`, so the tag-derived names are
  what makes two KD guests possible at all.
* The full protocol path survived: 16-byte ACKs, `ApiNumber 0x3136` continue,
  `0x3130` read, `0x3132` GetContext, `0x3137` KSPECIAL (`probe_special.bin`),
  file-I/O replies, duplicate-`0x3130` handling.  No driver or client protocol
  code was changed; only the endpoint is now a parameter.
* Caveat, reported honestly: both runners hit a bug in my *post-run* record step
  (a WMI query in the result block) and were killed before writing
  `RESULT.json`; the KD evidence above comes from the raw artefacts
  (`PIPE.txt`, `kd_events.txt`, `status.txt`, `serial.log`, `probe_*.bin`,
  `last_frame.*`).  The WMI call has been removed from the post-run path and
  phase tracing added; the x2/x3/mixed pools (which had no `-Frames`/KD client)
  were not affected.

### 6.5 Timing semantics in practice

`guest_uptime_s` at `/init` across the six OVMF instances: **23.388 - 23.403 s**
(spread 0.015 s, 0.06 %) while their wall clocks ranged **117.0 - 144.6 s**.
The guest took exactly the same emulated time; only the host-side wall clock
moved.  That is precisely why the arm comparison must use the guest numbers.

`wall_s` per instance (runner clock, Bochs start->stop):

| pool | instances | wall_s each | mean |
|---|---|---|---|
| x2 | 2 | 123.3 / 123.8 | 123.5 |
| x3 | 3 | 144.6 / 143.6 / 141.8 | 143.3 |
| mixed | 2 (1+1 vCPU) | 117.0 / 90.7 | -- |

The third OVMF instance added ~16 % to each run's wall clock (123.5 -> 143.3 s).
A same-container **serial** baseline was queued (`specs\serial_ovmf_same_container.json`)
but could not be measured: the host was continuously occupied by another agent's
rigs and builds, and the one hard slot that was offered (18:17-18:21) was lost to
a WMI hang in my own launcher (see 6.6).  The absolute inflation factor versus a
clean serial run is therefore **not quoted** here -- inventing it would be
exactly the mistake this document warns about.  What is measured is:

* the same guest work (emulated time at the stop marker) in every instance,
* the x2 -> x3 wall-clock cost of the third instance (+16 %),
* the per-instance wall clocks above, recorded, not assumed.

> A historical serial OVMF run (`symbols\kd\par_s1`, 114.1 s, `/init` at
> 12.207835 s emulated, KAT 116/0) used the container that has since been
> deleted from `bochstest\` and is **not** comparable to the numbers above.
> The current containers (`lb_v32_*`) do not emit the `[KAT]` harness lines at
> all, which is why the tables above use emulated time / markers instead of KAT
> counts.  This is a property of the container build, not of the parallel rig.

### 6.6 Operational caveat found the hard way: CIM/WMI can block for minutes

Twice in this session a post-run `Get-CimInstance` call (once `Win32_Processor`
for a load percentage, once `Win32_ComputerSystem` for the CPU count) blocked
for 20+ minutes while Bochs guests were being torn down.  A blocked CIM call has
no timeout and looks like a hung rig.  Consequences, now built into the code:

* no CIM at all in `run_par.ps1`'s post-run path or in `launch_par.ps1`'s
  bookkeeping (`[Environment]::ProcessorCount` instead);
* the pollers (`Get-ParBochsProcesses`, `Get-ParBuildProcesses`) answer the
  common "nothing is running" case with `Get-Process` and only read command
  lines through CIM when a candidate actually exists;
* `run_par.ps1` prints `[phase] ...` lines (bochs stopped / evidence copied /
  crash scored / writing RESULT.json) so a future hang is localised in the pool
  log instead of being invisible;
* the KD pool's missing `RESULT.json` (section 6.4) was the first instance of
  this bug.

### 6.7 Guards, exercised

| guard | test | result |
|---|---|---|
| build running | `launch_par.ps1` while agent `sse41-merge-s3` built `Sse42HvS3Bisect`, and again while `v32-interrupts` built `Sse42HvV32` | refused: `refusing to start: a build is running (N process(es)): pid=... clang.exe ...` |
| bochs already running | any pool while another agent's `bc_master_*.txt` ran | refused: `refusing to start a pool: bochs already running (1): pid=... cfg=...` |
| duplicate tag in a spec | `-SpecFile` with two `par_dup` jobs | refused: `duplicate tag 'par_dup' in the spec: tags must be unique` |
| tag already has evidence | `run_par.ps1 -Tag par_a1` after the x2 pool | refused: `tag collision: 'par_a1' already has evidence ... (pass -Force to overwrite)` |
| shared writable path in a new base config | `unit_config_test.ps1` case with a second `ata1-master` disk in `bochstest\` | `Write-ParConfig` throws instead of sharing the file |
| no pipe cross-talk | two KD guests | two distinct pipes, two independent KD sessions (6.4) |
| volatile really read-only | S3 guest writes through the overlay | master SHA-256 unchanged, redolog per tag (6.3) |

---

## 7. What is still single-instance-only, and why

* **The host is shared with other agents.**  `launch_par.ps1` refuses to start
  while *any* foreign bochs runs, and the older single-instance scripts
  (`run_master.ps1`, `run_sse41.ps1`, ...) refuse while *any* bochs runs -- so a
  pool blocks them for its duration.  That is deliberate: they write shared
  filenames (`clover_master_*.img`, `com1_w_*.out`) that a pool cannot protect.
* **Builds.**  No instance may start while a compiler is running; the guard is
  process-based and host-wide.
* **A build that starts mid-pool** stops further scheduling (the running
  instances are allowed to finish rather than being killed).
* **KD pipe**: Windows named-pipe semantics give one server instance per name
  (Bochs uses `FILE_FLAG_FIRST_PIPE_INSTANCE`) and one client per server.  The
  tag makes the name unique; a *single* pipe can still only serve one guest,
  which is exactly the isolation we want.
* **The `-DiskMode flat` path** is single-writer by construction (exclusive
  claim); it exists only for debugging a master in place.
* **`bochstest\vga_cap_run.ps1` / `ab_run.ps1`** are unchanged by default;
  `vga_cap_run.ps1` gained opt-in `-Pipe` and `-DiskMode volatile` so it can be
  used in a pool too, but `ab_run.ps1` still drives it single-instance.
* **Memory**: the WinPE rig requests 3 GB per instance; 3 of those plus the
  host is close to the 32 GB limit, so `-MaxWorkers 2` is the safe setting for
  WinPE/KD and 3 is only used for the 1 GB Linux rigs.

---

## 8. Files

Added (all under `bochstest\par\`, test infrastructure only):

| file | purpose |
|---|---|
| `par_common.ps1` | paths, config rewrite + shared-path guard, claims, guest metrics, safe log reader |
| `run_par.ps1` | one tag-derived instance (the parallel-aware evolution of `run_p.ps1` / `run_master.ps1` / `vga_cap_run.ps1`) |
| `launch_par.ps1` | bounded pool + preflight + per-instance records + pool report |
| `launch_when_free.ps1` | waits for a quiet host, then runs a pool |
| `run_proof_sequence.ps1` | the x2 / x3 / mixed / KD proof sequence |
| `verify_isolation.ps1` | cross-checks a finished pool for contamination |
| `unit_config_test.ps1` | no-Bochs unit test of the derivation and the shared-path guard |
| `specs\*.json` | the pool specifications used for the proofs |
| `lb_par_lin.bin`, `lb_par_s3.bin`, `lb_par_win.bin` | private copies of the containers (the shared ones are deleted by other agents) |
| `normalize_ascii.ps1` | keeps this document and the scripts pure ASCII |

Reproduce the proofs:

```powershell
# the whole sequence (waits for a quiet host between pools)
powershell -ExecutionPolicy Bypass -File bochstest\par\run_proof_sequence.ps1 -WaitMinutes 40

# or one pool at a time
powershell -ExecutionPolicy Bypass -File bochstest\par\launch_when_free.ps1 `
    -SpecFile bochstest\par\specs\same_rig_x2.json -MaxWorkers 2 -PoolTag par_pool_x2

# and check it
powershell -ExecutionPolicy Bypass -File bochstest\par\verify_isolation.ps1 -Pool par_pool_x2

# no Bochs needed: prove every path is tag-derived
powershell -ExecutionPolicy Bypass -File bochstest\par\unit_config_test.ps1
```

Changed (additive and backward compatible):

* `tools\kd_ack.py` -- `--tag` derives `\\.\pipe\kdcom1_<tag>` and
  `symbols\kd\<tag>\kdclient`; `--pipe`/`--out` still override; `PIPE.txt`
  records the endpoint; `--max-serial-bytes` bounds `serial.log`.  The KD
  protocol code is untouched.
* `tools\crash_detect.py` -- `--tag` / `--root` so a per-instance artefact
  directory can be scored without knowing the workspace layout.
* `bochstest\vga_cap_run.ps1` -- opt-in `-Pipe` and `-DiskMode volatile`, so the
  existing capture tool can be used in a pool too; the defaults reproduce the
  previous behaviour exactly, so `ab_run.ps1` and friends are unaffected.

Not changed: `run_p.ps1`, `run_master.ps1`, `run_sse41.ps1`, `ab_run.ps1`,
`wpe_run.ps1`, `kd_ack_run.ps1`, and every driver source file.
