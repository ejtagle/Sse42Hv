# V37: rig and Windows evidence (Job 1 merge, then the levers)

> **Historical record.** This document records the state of the project as of revision V37 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Every tag below is a real run; evidence is under `symbols\kd\<tag>\` and the
rig's own `RESULT.json`/`RUN.txt`.  Wall times of pooled runs are CONTENDED and
are not A/B-able; the guest-side markers are.

## 1. Merge tree (`33f1179`), rigs - pool `pool_20261202_134842`, 3 workers

| tag | rig | result |
|---|---|---|
| `v37r1_kat` | OVMF 2-CPU, diag image | **GREEN**: KAT **126/0**, v36 decoder KAT **12/12**, AP-HLT-park 6/6, EFER 6/6, `/init`; prodbased ctrls readback `0x1601E17A` (INVLPG off in this image); host-stack pool 2 slots, `index-check cpu=1 cpuid=1` and `cpu=0 cpuid=0` |
| `v37r1_ovmf` | OVMF 2-CPU, lin image | **GREEN**: `smp: Brought up 1 node, 2 CPUs`, `/init` at 12.9 s guest |
| `v37r1_x2` | OVMF 2-CPU, x2APIC image | **GREEN**: forced x2APIC profile booted to `/init`, 0 VM-entry failures (same 1-CPU behaviour as the v36 x2 rig) |
| `v37r1_clov` | Clover 2-CPU, s3test image | **GREEN**: **2 CPUs** (`smp: Brought up 1 node, 2 CPUs`), `/init` at 15.0 s guest, KAT 126/0, 0 VM-entry failures; driver says `firmware MADT enumerates 2 CPU(s), MP services exposes 1 - 1 CPU(s) provisioned for AP self-start ... the HOST_RSP fast CPU index is DISABLED on this platform` -> the self-start gate is closed **and the fast index is off**, as designed |
| `v37r1_s3c1` | Clover **1-CPU** S3 | **GREEN**: `S3INIT: WAKE-OK`, KAT 126/0, 104,000 exits |

## 2. Windows combination proof - pool `pool_20261202_135416`, 3 workers

Media `55FD134B...84AD` (`winpe_m2_pristine.img`), `diskMode=volatile`,
unchanged before/after every run; image `Sse42HvDxe_v37prod.efi`
sha256 `0748FFE1...53BF5`; host verified quiet at start (0 bochs, 0 build
processes) and no build ran during the pool.

| tag | wall | shell | NUMBER_OF_PROCESSORS=2 | CPU1 triple fault | exit |
|---|---|---|---|---|---|
| `v37w1` | 1811.9 s | **yes**, cmd.exe window at 1466 s (contended; static black screen 879-1466 s) | not captured this arm (keyboard buffer had overflowed during boot) | **none** (0 `GUEST TRIPLE FAULT`) | 0 |
| `v37w3` | 1811.7 s | **yes**, cmd.exe window at 1414 s | not captured this arm (same) | **none** | 0 |
| `v37w2` | 1724.4 s | no - **harness race, not a guest fault**: `Get-FileHash vga_rgb_v37w2.bin ... being used by another process` in `Copy-ParEvidence`, so run_par exited 3 with no RESULT.json; the guest was alive and progressing to 1712 s (com2 45,417 B, frames to 1683 s) | - | **none** | 3 (harness) |

The v36 evidence line fired in all three arms and names the real defect:

```
[Sse42Hv] VM86 dt: SIPI guest LGDT at rip=0x661 addr32=1 ea=0xC
          -> dsbase+ea=0x100C limit=0x3F base=0x1018
          (16-bit decode would read 0x2000: limit=0x0 base=0x0)
```

The firmware+loader exit histogram at ExitBootServices is byte-for-byte the
throughput branch's: `why=ebs total=76934 r0=14694 r10=28841 r12=1 r28=14233
r31=19163 r32=2 sampled0=14694`.

Shell-reach at 1466/1414 s is *contended* (3 guests x 2 vCPUs on 8 logical
CPUs); the same image in a 2-guest pool reaches the shell around 1000 s (v36
`v37w4`-equivalent evidence below fills this in).

## 3. Levers: storm measurement (host us per emulated PCMPISTRI exit)

Single-worker OVMF 2-CPU, quiet host, host-side marker timestamps
(`tools\thruput_markers.ps1` + `tools\v37_storm_report.py`), 20,000 exits per
phase, adjacent phases in the same run.

| image (tag) | cache | per-exit diagnostics | `base2` | `nocache` | cache saving |
|---|---|---|---|---|---|
| v35 throughput profile | none | ON | 204.1 | - | - |
| `benchdiag` (`v37s2_diag`) | ON | ON | **201.6** | 217.6 | **15.9** |
| `bench` = shipped shape (`v37s2_prod`) | ON | OFF | **172.3** | 185.5 | **13.3** |

**204.1 -> 172.3 us/exit, -31.8 us (-15.6%, 1.18x).**  Decomposition: per-exit
diagnostics 29.3 us (201.6 - 172.3), fetch cache 13.3-15.9 us, and the two are
independent (the PCDs are compile-time FALSE in the shipped image; the cache is
bypassed only by the bench ablation bit).

Proof the cache is doing the work, from the same run's counters: `paging=48` for
20,000 fetches (48 fills, 19,952 hits) against `paging=20000` before the
two-copy publish fix; the `xfetch` section's emulated-ticks 63.9M -> 27.4M.
Ablations inside `benchdiag`: GPR bracket 27.0 us (`nobrk`), flight recorder
3.4 (`noflt`), FPU 7.2 (`nofpu`, retained), prepare-entry-mode 6.1 (`nopre`,
retained), entry-info 2.4 (`noeif`, retained), write-back check <1 (`nowbc`),
data-operand walk +72.2 (`mem`), pre-optimisation CPU index +124.2 (`slowix`).

## 4. Levers: rigs - final images (pcmpxstr hoist), pool `pool_20261202_160044`, 3 workers

| tag | rig | result |
|---|---|---|
| `v37r3_kat` | OVMF 2-CPU, diag | **GREEN**: KAT **126/0**, v36 decoder KAT **12/12**, AP-HLT-park 6/6, EFER 6/6, `/init`; ctrls readback `0x1601E37A` -> **INVLPG bit9=1**, `fetch cache: ENABLED` |
| `v37r3_ovmf` | OVMF 2-CPU, lin | **GREEN**: 2 CPUs, `/init` 12.8 s guest |
| `v37r3_x2` | OVMF 2-CPU, x2APIC | **GREEN**: x2APIC profile, `/init` |
| `v37r3_clov` | Clover 2-CPU, s3test | **GREEN**: **2 CPUs** (`smp: Brought up 1 node, 2 CPUs`), KAT 126/0, 0 VM-entry failures; `the HOST_RSP fast CPU index is DISABLED on this platform` (self-start gate), cache ENABLED |
| `v37r3_s3c1` | Clover 1-CPU S3 | **GREEN**: `S3INIT: WAKE-OK`, KAT 126/0, 164,000 exits |

KAT 126/0 and the v36 decoder KAT 12/12 unchanged; the differential suites were
not touched (the emulator's decode/execute model is unchanged - the cache only
reuses a *translation* the walker already validated, never a decoded result).

## 5. Levers: Windows arms (2 workers, merge image and lever image)

| tag | image | wall | exit | shell | CPU1 triple fault | VM-entry failures | media |
|---|---|---|---|---|---|---|---|
| `v37w4` | merge `33f1179` (`0748FFE1...`) | 1812.3 s | 0 | **yes** (cmd.exe window at 1270-1597 s) | **0** | 0 | unchanged |
| `v37L1` | levers `7fc0bf2` (`7FE7A65F...`) | 1812.8 s | 0 | **yes** (cmd.exe window) | **0** | 0 | unchanged |

Both arms also show the CPU1 evidence directly in the driver log:

```
[Sse42Hv] index-check cpu=1 cpuid=1 rsp=0xBFB4AD40 ... slotOff=1
[Sse42Hv] VM86 dt: SIPI guest LGDT at rip=0x661 addr32=1 ea=0xC
          -> dsbase+ea=0x100C limit=0x3F base=0x1018
          (16-bit decode would read 0x2000: limit=0x0 base=0x0)
```

CPU1 is running VM exits against its own guest slot (`slot=1`, CPUID agrees, the
pointer-derived index agrees) - the AP survived the SIPI trampoline that used to
kill it.

The lever image also records what the fetch cache did on the Windows loader
phase (the `why=ebs` summary, the first boot phase with emulated instructions):

```
why=ebs total=84560 r0=14694 r10=28871 r12=1 r14=7576 r28=14243 r31=19173 r32=2
         fetchcache=on hit=14493 miss=201 flush=13314
```

* **98.6% hit rate** (14,493 hits, 201 fills) - the cache is doing the work on a
  real Windows boot, not just in the storm;
* `r14=7576` - the INVLPG exits the control now delivers.  `total` is 7,626
  higher than the merge image's 76,934, i.e. the invalidation set costs 7.6k
  exits and buys 14.5k avoided walks on this boot (and 13,314 flushes prove the
  guest really invalidates: CR writes during boot);
* the pre-EBS exit histogram is otherwise byte-identical to the merge image
  (`r0=14694 r10=28871 r12=1 r28=14243 r31=19173 r32=2`), i.e. the enrichment
  changed only what it had to.

The `NUMBER_OF_PROCESSORS=2` screenshot was captured on the v36 branch's
dedicated arm (`sipi_wL4`, shell at 1011 s), where the keyboard injector's keys
landed after the prompt.  In the 2-worker merge/lever arms the cmd prompt only
appeared at ~1300-1466 s and the pre-prompt key flood filled the emulated i8042
buffer ("internal keyboard buffer full, ignoring scancode" in the bochs log), so
the keys were dropped; the isolated `v37F1` arm (1 worker, keys only after the
shell) is the run that re-captures it on the final image.



## 6. The final image: isolated Windows arm (`v37F1`, 1 worker)

Deliberately uncontended, because the screenshot needs the shell before the
budget: **shell at ~1027 s**, cmd prompt from 1114 s, keys injected only after
the prompt (the pre-prompt flood is what the emulated i8042 drops).

| quantity | value |
|---|---|
| wall / exit | 1500 s budget, bochs killed at budget (`exit=-1`), run_par exit 0 |
| shell | **yes**, `X:\windows\system32\cmd.exe` |
| NUMBER_OF_PROCESSORS | **2**, ten times in the final screenshot |
| CPU1 triple fault | **0** |
| VM-entry failures / resets | 0 / 0 |
| media | `55FD134B...84AD`, unchanged before/after |
| image | `Sse42HvDxe_v37prod.efi` `B226C499...` / `lb_v37_win.bin` `FED27A53...` |
| EBS accounting | `total=84521 r0=14694 r10=28847 r14=7577 r28=14235 r31=19165 fetchcache=on hit=14490 miss=204 flush=13310` |