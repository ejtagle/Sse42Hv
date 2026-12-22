# V55 — evidence prune, stale probe process, and the `KiBugCheckData = 0xEF` question

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round scope: reclaim disk on the superseded per-round evidence, kill the stale
`v48z_kd` probe, and close the one open item from v54 (a debugger-attached
WinPE arm read `KiBugCheckData[0] = 0xEF` where v53 read 0).

Tree under test: `work\Sse42HvDxe`, `master` **`f09e7da`**, clean, single
worktree. No driver source was changed in this round.

Media (hash-pinned this round):

| media | sha256 |
|---|---|
| `winpe_m2_pristine.img` (WinPE pristine, no-KD arm) | `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` |
| `winpe_m2_kd.img` (WinPE KD arm) | `DDC70CE814CA84FE45870A86CD14377C518BF740E21FE254BA0F8E0C12DF5F13` |
| `clover_n_s3_master.img` (Clover master the v54 rigs boot) | `7955FD3F…EFEA237D` |
| `lb_v54_win.bin` (WinPE lifeboat = v54 prod EFI) | `030FFE6155A3DEC653DF710EBA78830B3C23F4F35614487547387E81EEB5F226` |

Note on the two hashes in the round brief: `55FD134B…84AD` is the **WinPE
pristine** image and `DDC70CE8…` the **WinPE KD** image; the Clover master the
current specs name is `clover_n_s3_master.img` (`7955FD3F…`). All three were
kept.

## 1. Prune

Principle applied: the git log plus `docs\` are the findings/fixes history;
`symbols\` per-round trees are not. Every round tests the current working
tree, so only the current round's evidence and media are kept.

Method: parsed every `bochstest\par\specs\*.json`, every `bochstest\*.ps1` and
`tools\build_v54.ps1` for media names/hashes, built the keep-list first, then
computed the delete set from what remained.

Keep-list (everything here survived):

* `docs\**` — untouched (127 files, 1.39 MB).
* `work\**` — the repo.
* `symbols\kd\v53*` and `symbols\kd\v54*` — 55 directories, 0.53 GB.
* `symbols\` root (PDBs, `symbols\cache`, manifests) — untouched.
* Current masters: `clover_n_s3_master.img`, `winpe_m2_pristine.img`,
  `winpe_m2_kd.img`, plus the firmware masters the rigs copy per run
  (`OVMF_z.fd`, `flash_z_master.fd`, `OVMFW.fd`, `OVMF_shell3.fd`,
  `flash_shell3.fd`) and the base configs (`bc_*.txt`).
* Current containers: `lb_v54_{kat,lin,x2,s3,win}.bin`,
  `lb_v53_{kat,lin,s3,x2,x2diag,x2old}.bin`, and `lb_v52_x2.bin` (named by
  `v53_x2_v52.json`).
* `edkenv\edk2\Sse42Hv`, `Sse42HvV54`, `Build\Sse42HvV54`, `Build\OvmfX64`.

Delete set, as executed (0 failures, 50 s wall):

| category | items | size |
|---|---|---|
| `symbols\kd\` pre-v54 per-round trees (v18…v52, `wpe_*`, `wbsod_*`, `ab_*`, `par_*`, `fl*`, `gb*`, `cr*`, `m2*`, `campaign`, `vga`, `shell*`, `pool_*`) | 748 dirs | 14.37 GB |
| `bochstest\*.img` pre-v54 (41 of the 42 Clover copies + 3 superseded WinPE images) | 44 files | 14.12 GB |
| `bochstest\par\lb_*.bin` pre-v54 containers | 156 files | 3.56 GB |
| `tmp\` scratch last written before 2026-12-04 | 461 items | 0.82 GB |
| **total** | | **32.87 GB** (35,292,668,342 B) |

C: free **5.40 GB → 38.28 GB** (+32.88 GB).

Verification after the prune: 17 current `v53*/v54*` specs, 131 media
references, **0 missing**. `symbols` 14.93 → 0.55 GB, `bochstest` 22.65 →
4.97 GB, `tmp` 0.83 → 0.01 GB, `docs` unchanged.

Deliberately kept although arguably superseded (ambiguous, so kept):

* `bochstest\par\` per-round evidence for old tags (`flash_*`, `OVMF_*`,
  `vga_rgb_*`, `vol_*`, `bochs_*.log`, `com*.out`, `bc_*`, `key_*`) — 0.31 GB.
  Not on the delete list; cheap to keep.
* `bochstest\*.efi` pre-v54 builds — 0.16 GB. Referenced by the old specs,
  small.
* `symbols\kd\` loose root files (verdicts, `v33_SUMMARY.md`, probe logs) —
  0.6 MB. Findings, not per-round trees.

Known consequence to report: the launcher's *preset defaults* in
`run_par.ps1`/`run_par_probe.ps1` still name three pre-v54 containers
(`par\lb_par_lin.bin`, `par\lb_par_s3.bin`, `lb_repro_diag_prod.bin`) that the
prune removed. No current spec omits `lb`, so no run is affected; the presets
should be repointed at `lb_v54_*` in the next round.

## 2. Stale probe process

`Get-CimInstance Win32_Process` showed exactly one python process:

```
pid 10276  python.exe  created 2026-12-03 15:46:51
"C:\Users\ejtagle\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"
    tools\kd_cpuprobe.py --tag v48z_kd --late 1200 --every 240 --seconds 1650
```

Single thread, `Responding=True`, parent pid 11064 already gone — the
`v48z_kd` probe waiting on a KD pipe whose Bochs had exited. Killed
(`Stop-Process -Force`), verified gone; no other python processes remained.

## 3. `KiBugCheckData = 0xEF`

Previous state (v54): the debugger-attached WinPE arm `v54wb_kd` read
`KiBugCheckData code=0xEF p1=0xFFFFBA04E860B140 p2=0 p3=0xFFFFBA04E860B140
p4=0` at its single stop (t=1438.6 s); the v53 arm read 0; the no-KD shell arm
was clean.  `docs/V54_MERGE_EVIDENCE.md` §5 left this unresolved.

This round, same protocol/media/container/base config as `v54wb_kd`
(`kdLate=1200`, 2 vCPU, `winpe_m2_kd.img`, `lb_v54_win.bin`,
`bc_w_run_shell3.txt`, `Sse42HvDxe_v54_prod.efi`), but with the probe taking a
sample at **every** stop, plus a 2400 s no-KD control on the pristine media in
the same pool (2 workers; `contended=true`).

`tools/kd_cpuprobe.py` gained one read-only field for this test:
`KiBugCheckDataInitialized` (RVA `0xE65C44` from `symbols/cache/
ntoskrnl.publics.tsv`), so a non-zero code can be told apart from a stray value.

| sample | wall | `KeNumberProcessors` | `KeMaximumProcessors` | `KeActiveProcessors` | `KiBugCheckData` | `initialized` |
|---|---|---|---|---|---|---|
| S1 — first stop (the break-in latching) | 1358.7 s | 2 | 2 | `Count=1 Size=32 bitmap0=0x3` | `0x0` p1..p4 `=0` | `0x0` |
| S2 — +328 s | 1686.6 s | 2 | 2 | same | `0x0` | `0x0` |
| S3 — +320 s | 2007.0 s | 2 | 2 | same | `0x0` | `0x0` |

The stop is the same one v54 saw: `STATE_CHANGE64 state=DbgKdExceptionStateChange
pc=nt+0x488AD0 exc=STATUS_BREAKPOINT` — `v54wb_kd`'s pc was
`0xFFFFF800C8688AD0` at `nt_base=0xFFFFF800C8200000` (offset `0x488AD0`); this
round's is `0xFFFFF80685688AD0` at `nt_base=0xFFFFF80685200000` (same offset).
Both CPUs were `idleHalt=1` at S1, i.e. Windows was fully up and idle.

No-KD control (`v55w_shell`, 2400 s, `winpe_m2_pristine.img`):
`resets=0`, `kernel_panic=0`, `triple_fault=0`, `vm_entry_fail=0`, disk
`unchanged=True`, container unchanged, COM2 18,560 B — the same byte count as
the v53/v54 shell arms.

### Verdict

1. **The 0xEF does not reproduce on the current tree.** At the first stop of an
   equivalent debugger-attached boot the value is `0x0` with `initialized=0x0`,
   and it stays `0x0` across three stops.
2. **The break-in is exonerated as the writer.** In the v54 instance the code
   was already in the kernel global *at the first stop*; the break-in only
   halts the CPU and writes no kernel global. The stop form and pc are
   identical in both rounds, so the probe path is not the difference.
3. **The no-KD arm never shows it** (1500 s in v54, 2400 s now), and its COM2 is
   byte-identical to v53. Without a debugger the merged driver behaves exactly
   like v53.
4. **Conclusion:** the `v54wb_kd` reading was a real `CRITICAL_PROCESS_DIED`
   record written during that one debugger-attached WinPE boot (the kernel was
   already at the bugcheck/break point when sampled). It did not recur in an
   equivalent instrumented boot and never appears without a debugger, so it is
   documented as a **non-reproducible debugger-attached-boot artefact, not a
   hypervisor/driver defect**. No driver source was changed. Residual: the
   trigger in that single boot is not established, and its `p1 == p3` pointer
   shape is not explained.
5. Caveat on "several minutes later": the per-CPU clock-interrupt counters did
   not advance between S1/S2/S3 (`+0`), and an unsolicited second break arrived
   at t=1525.3 s — the guest was in the debugger's hands between samples, not
   running freely. S2/S3 therefore show the value is stable while stopped; the
   free-running behaviour is covered by the no-KD arm.

### Shell prompt

Not captured, and the reason is now specific: the VGA capture stops at
**t=838 s**, and the last distinct frame (`frame_060_821s`) is the **TianoCore
splash with the spinner** — Windows only takes over after that, and from 838 s
to the end of the 2400 s run the captured framebuffer is black (the final frame
equals frame 2's all-black hash). The firmware→Windows handoff is not painted
into the captured LFB, so no console was ever visible to capture.

The pre-boot key injection was exercised anyway: 5,586 characters over 133
cycles were appended to `key_v55w_shell.txt` after the runner truncated it
(one character per 60 ms, so the 16-byte i8042 buffer is not overrun), including
`set N>COM2`, `echo PROBEEND>COM2` and `set N>COM1`. Neither COM capture gained
a single byte of that text (COM1 99,084 B, COM2 18,560 B, both unchanged) — the
redirect never executed, or WinPE's `cmd.exe` has no COM1/COM2 device. The
processor count therefore remains evidenced by the kernel
(`KeNumberProcessors=2`, `KeActiveProcessors.Count=1`, `bitmap0=0x3`), not by a
shell echo.

### Rig defect found (not fixed this round)

Both KD arms — `v54wb_kd` and now `v55w_kd` — fail to write `RESULT.json` /
`RUN.txt`: `run_par_probe.ps1:642` does `$result | ConvertTo-Json -Depth 8` and
throws `System.OutOfMemoryException`, so the KD runner exits **3** even though
the run and its KD evidence are complete. This is the "wrapper hung after the
run" note in `V54_MERGE_EVIDENCE.md`. No `RESULT.json` exists for either KD
arm; the evidence was copied before the failure. The next round should guard
that serialization (or drop the offending member) rather than leave KD runs
looking failed.

## 4. Tree state after this round

No driver source changed. `work\Sse42HvDxe` remains `master` `f09e7da`, clean,
single worktree; KAT evidence `symbols\kd\v54a_kat` still reports
**167 passed / 0 failed**, and the six v54 rigs still show `exit=0`, `/init`,
`S3INIT: WAKE-OK`. Files added outside the repo: this document,
`bochstest\par\specs\v55_win_probe.json`, `tmp\keyfeed_v55w.ps1`, and the
read-only `KiBugCheckDataInitialized` field in `tools/kd_cpuprobe.py`.

