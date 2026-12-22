# V39: final merge (v38-audit-triage + emubatch), rigs, and the Windows 2-CPU frame

> **Historical record.** This document records the state of the project as of revision V39 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Both branches were based on master `18a32ee`; this document records the merge,
the mechanical audit, the KAT reconciliation, the five rigs, and the Windows
arm that captured the guest's own `NUMBER_OF_PROCESSORS=2` report.

## 1. Merge topology

| commit | parents | what |
|---|---|---|
| `984f05d` | `18a32ee` (master) + `b1ec5d9` (v38a) | v38 audit triage |
| `f6a449e` | `984f05d` + `501b1e5` (emubatch) | emubatch: RF fix, #UD batching (default 0), batch storm |

`git merge --ff-only v39-final` moved `master` from `18a32ee` to `f6a449e`; the
tree was left clean (`git status --short` empty) and every build below was made
from that tree (`work\Sse42HvDxe-v39`, branch `v39-final`).

## 2. Overlap and resolutions

The branches overlap in **five** files, not the seven the work order expected:
`Emulator.c`, `EmulatorKAT.c`, `Msr.c`, `Vmx.c` and the DSC/DEC were touched by
**v38a only** (emubatch's whole diff is `DxeMain.c`, `Internal.h`, `VmxExit.c`,
`VmxExit.h`, `VmxExitAsm.S`).  No hunk conflicted textually: `git merge` took
every one of them.  Each was then verified at the semantic level, because a
clean text merge is not a proof:

| file | v38a side | emubatch side | resolution / check |
|---|---|---|---|
| `VmxExit.c` | VM86 MISC_ENABLE shadow (~L1869/L1915); legacy-PAE PDPT decoder (~L10055-10300); task-switch/GETSEC halt (~L12138) | batch stats (~L2946), sampler print, `VmxExitBatchEmulate` (~L4160), the call in `HandleException` (~L4640), RF clear (~L4700), summary + storm (~L6511-6650) | disjoint regions; no function was edited by both. Both RF-clear sites exist: L4224 inside `#if SSE42HV_EXIT_BATCH`, L4700 unconditional in the write-back (the shipped fix). |
| `DxeMain.c` | H-03 MADT/AP launch gate before `VmxBenchCalibrate`; AP-failure mark-absent; refusal path | `VmxBatchStorm()` right after `VmxBenchStorm()` | both present in `Sse42HvDxeEntry`; the gate returns before the bench/storm window when it fires. |
| `Internal.h` | `MSR_IA32_CR_PAT`, PAT/MISC/PERF shadows, `mVmxHostStackPoolSlots`, `SSE42HV_APIC_ID_INVALID` | `SSE42HV_EXIT_BATCH*` block after `FetchCache.h` | three independent blocks, no duplicate definition; build proves it. |
| `VmxExit.h` | PDPT predicate prototype (mid-file) | `VmxBatchStorm` / `VmxAsmPcmpistriStorm4` (end) | both present. |
| `VmxExitAsm.S` | L-01 host-stack-pool bound at `.Lcpuidx`; L-02 R8 zero-extend in `VmxHostGpHandler` | `VmxAsmPcmpistriStorm4` after the storm | disjoint. |

## 3. Mechanical audit

`python tools\merge_audit.py --base 18a32ee --a v38a --b emubatch`, run in the
merged tree, audits both directions for all 15 files either side touched
(`diff(base->A)` vs `diff(B->merged)`, and the mirror image).  Result:

```
AUDIT RESULT: clean
```

15/15 files identical as added/removed line multisets in both directions; no
conflict marker left.  Full log: `tmp\v39_merge_audit.txt`.

## 4. KAT reconciliation

| tree | KAT total | note |
|---|---|---|
| master `18a32ee` (v37) | 126/0 | V37_RESULTS |
| v38a `b1ec5d9` | **128/0** | +2: `XSAVE_MXCSR_RESERVED`, `VMX_PDPT_PREDICATE` |
| emubatch `501b1e5` | 126/0 (batch ON) | adds no KAT; RF path exercised by the same tests |
| **merged `f6a449e`** | **128/0** | 128 `[KAT] PASS` lines in `v39r_kat`; 0 FAIL |

Both new KATs are registered in `EmulatorKAT()` and pass at runtime
(`[KAT] PASS XSAVE_MXCSR_RESERVED`, `[KAT] PASS VMX_PDPT_PREDICATE`).
Registration audit (`tools\kat_registration.py` pointed at the merged
`EmulatorKAT.c`): 126 `Kat*` definitions, 123 called from the runner, the 3
uncalled ones (`KatDumpXmm`, `KatGuestMemSetup`, `KatXsaveEvidence`) report no
result and are helpers; **no unregistered test, no duplicate label, no ghost
call** - `REGISTRATION AUDIT: clean`.  (The runtime 128 is the authoritative
count: several tests loop and report one pass per row, so distinct result
labels - 122 - is not the total.)

## 5. Builds (Release, CLANGPDB, private package `Sse42HvV39`)

| arm | bytes | sha256 (first 16) | PcdDebugPropertyMask |
|---|---|---|---|
| prod | 483,360 | `42F8784679B26171` | 0x6 |
| lin | 483,360 | `49D2B954462396EE` | 0x6 |
| x2 | 483,360 | `8AD6F2B47CD6CCF8` | 0x6 |
| diag | 483,360 | `FD1E2622DB55DD45` | 0x7 |
| s3test | 483,360 | `F154853FA7ABD7BE` | 0x7 |
| diag batch=1 probe=1 (compile-only arm) | 484,192 | `09582B60E56C2284` | 0x7 |

All six built with **0 compiler warnings** (53-57 s each).  The shipped default
is batching OFF and that is checked mechanically, not assumed: the prod image
contains no `batch-summary` / `batch-probe` strings, while the batch=1 arm
contains both.  `-Batch 1` also compiles clean, i.e. the merge did not orphan
the `#if SSE42HV_EXIT_BATCH` path.

`PcdDebugPropertyMask` is 0x6 in every release build and 0x7 only in diag and
s3test (`tools\build_v39.ps1` prints the value it wrote; the merged DSC itself
is `0x6`).

## 6. Rigs (pool `pool_20261202_183143`, 3 workers, released images)

| tag | rig | result |
|---|---|---|
| `v39r_kat` | OVMF 2-CPU, diag | **GREEN**: KAT **128/0**, `/init`, 2 CPUs, 74,000 exits, guest 13.35 s |
| `v39r_ovmf` | OVMF 2-CPU, lin | **GREEN**: `smp: Brought up 1 node, 2 CPUs`, `/init`, guest 14.13 s |
| `v39r_x2` | OVMF 2-CPU, x2APIC | **GREEN**: `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs, `/init`, guest 13.32 s |
| `v39r_clov` | Clover 2-CPU, s3test | **GREEN**: KAT **128/0**, `smp: Brought up 1 node, 2 CPUs`, `/init`, 142,000 exits, guest 17.78 s |
| `v39r_s3c1` | Clover **1-CPU** S3, s3test | **GREEN**: `S3INIT: WAKE-OK`, KAT **128/0**, 164,000 exits, guest 22.65 s |

Per-log counters across all five: **0** VM-entry failures, **0** triple
faults, **0** `REFUSING`/launch-gate refusals, **0** `does not decode as a
PDPT`, **0** `UNHANDLED EXIT` halts.  Clover master `7955FD3F...EA237D`
unchanged before/after both Clover runs.

Extra arm (not part of the required five): `v39r_b1` = OVMF 2-CPU with the
**batch=1** image, to prove the merged `#if SSE42HV_EXIT_BATCH` path *runs* and
not just compiles: **GREEN**, KAT **128/0**, `/init`, 72,000 exits, guest
13.73 s.  Its probe lines also show the RF fix working live:

```
[Sse42Hv] batch-probe  cpu0 rip=0xFFFFFFFF9A2418E0 rflags=0x10246 vm86=0/0/0 max=64
[Sse42Hv] batch-reject cpu0 st=Unsupported rip=0xFFFFFFFF9A2418E0 rflags=0x246 len=1
```

`RF=1` on entry (0x10246) and `RF=0` after the emulated instruction completed
(0x246) - the one-instruction qualifier is cleared at the boundary, and the
next instruction was native so the batch stopped at length 1, the same shape
the Windows measurement found.

## 7. The Windows arm: the guest's own `NUMBER_OF_PROCESSORS=2`

Media `winpe_m2_pristine.img` (`55FD134B...84AD`) hashed **before** every arm and
`disk_unchanged=true` in both `RESULT.json`s (volatile overlay, no image copy).

Two arms were run, because the diag build turned out to be too slow to reach an
interactive prompt inside a sane budget:

| arm | image | wall | stop | KAT | shell | result |
|---|---|---|---|---|---|---|
| `v39w1` | `Sse42HvDxe_v39_diag.efi` (`FD1E2622...`) | 2100 s | budget | 128/0 | startnet console at ~1456 s, `wpeinit` still running at 2099 s | no prompt -> keys queued in the startnet console never executed |
| `v39w2` | `Sse42HvDxe_v39_prod.efi` (`42F87846...`) | 2100.2 s | budget | - (prod PCDs) | **startnet console ~648 s, Administrator `cmd.exe` prompt by ~743 s** | **`NUMBER_OF_PROCESSORS=2` captured** |

Both arms: `exit=0` (the harness kills Bochs at budget), `disk_unchanged=true`,
container unchanged.  `v39w2` stop is `budget`; the screen was still changing
0.0 s before the end (the injector ran to t=2041 s).

### 7.1 The frame (acceptance evidence)

`symbols\kd\v39w2\last_frame.bin` = `raw\frame_326_2100s_final.bin`, captured at
t=2100.2 s (2026-12-02T19:48:33-03:00), 4,096,000 bytes:

| artifact | sha256 |
|---|---|
| raw framebuffer `last_frame.bin` (== `vga_rgb_v39w2.bin`) | `F00CEEAB78A91FB50BB14FD641B836C1E52BD86999C16388C79277BBCE7001F0` |
| PNG `last_frame.png` (1280x800) | `87977D5C57BC375279E762BA7AE5DF1E87399A29A1420F1C3E656986F1558330` |

The frame shows the `Administrator: X:\windows\system32\cmd.exe` window with
ten `X:\Windows\System32>set N` / `NUMBER_OF_PROCESSORS=2` pairs and the prompt
- the guest's own report, not a hypervisor-side inference.

A second, independent capture exists from mid-run: the frame at t=1140 s
(`49626221A6597B387AC2C89EC17E5F0358FD510CAC431CB70B02CDB97EEA8D12`, eight
pairs, PNG `C4A5F770...`).  The injection was a 1000-2050 s drip of
`set N`<Enter> every 20 s (53 injections, `key_v39w2.txt` 318 B), started only
after the interactive prompt: the pre-prompt flood is what the v37 arms lost.

### 7.2 Diag log from `v39w1` (same source tree, diag image)

`wpeinit` never returned in diag (in prod the interactive prompt was already up
at 743 s), but the diag arm is the one that carries the per-CPU and PDPT
evidence:

```
[KAT] === Summary: 128 passed, 0 failed ===
[Sse42Hv] CPU1: AP HLT park armed ...
[Sse42Hv] CPU1: SIPI vec=0x87 -> launch (activity=3 waitSipi=1 apState=0 sipiPark=1)
[Sse42Hv] CPU1: AP HLT watch RETIRED (HLT exiting cleared - this CPU is owned by the OS from now on)
[Sse42Hv] CPU1: SIPI real-mode emulation at phys 0x00087000 (vec=0x87)
[Sse42Hv] CPU1: AP launched in VM86 at 0x87000:0 (identity paging, CR0.real=0x80000031 ...)
[Sse42Hv] CPU1: VM86 interrupt arming ON ... / OFF ...
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x35 -> protected mode (cr0.real=0x80000033 ...)
[Sse42Hv] AP 1: live INIT to a running AP - reset to wait-for-SIPI, ApState 3 -> 1 (1)
```

CPU1 took the OS's SIPI, ran the real-mode trampoline under VM86 emulation and
left VM86 into protected mode: the AP is executing guest code.  Windows then
addressed a live INIT at it, which the park path handles (`ApState 3 -> 1`).

Defect counters in that run (`RESULT.json` + log): `vm_entry_fail=0`,
`triple_fault=0`, `resets=0`, 0 `does not decode as a PDPT`, 0 `UNHANDLED EXIT`.

**The "PDPT success line" the work order asked for does not exist in this run,
and no captured log under `symbols\kd` (any branch, any tag) has ever printed
it.**  The line `legacy-PAE PDPT at CR3=... decoded` is emitted only when the
sanitizer actually clears a reserved bit; in this boot either the legacy-PAE
path never ran or it never found a reserved bit to clear (the 64-bit WinPE
loaders run IA-32e, and no `does not decode` diagnostic was produced either).
What the arm does show is the *absence* of the failure mode the fix targets: no
`does not decode as a PDPT` diagnostic and zero VM-entry failures.  The live
write path therefore remains covered by the KAT (`VMX_PDPT_PREDICATE`, 7 cases)
and code review, not by a captured boot event - see section 8.

## 8. Still unproven / risky

1. **The PDPT sanitizer's write path has never been observed live.**  No run in
   this workspace (any branch) contains the `decoded` INFO line; the gate's
   accept/reject table is proven by the boot KAT, and this arm proves the boot
   is not perturbed (0 rejections, 0 entry failures), but "the write happens on
   a real Windows legacy-PAE PDPT" rests on the KAT and the code.
2. **The 2-CPU frame is from the prod image; the diag evidence is from a second
   run** of the same tree.  The diag image could not reach an interactive prompt
   in 2100 s (`wpeinit` still running at 2099 s) - the diag instrumentation is
   that expensive on this guest.  So no single run contains both the frame and
   the diag log.
3. **CPU1 online-ness in the diag arm**: CPU1 executed the SIPI trampoline and
   left VM86, then a live INIT reset it to the wait-for-SIPI park and no second
   SIPI appears in the log.  The OS's AP bring-up completing is therefore not
   directly evidenced in that arm; the guest's `NUMBER_OF_PROCESSORS=2` is the
   ACPI processor count, not an AP-online report.
4. **Real-hardware S3 is still unproven** (unchanged; the shipped default is now
   `PcdSse42HvS3Enable=FALSE`, and the 1-CPU cycle is exercised only by the
   s3test build).
5. **MTRR writes are still passed through** to the host (documented host-integrity
   exposure in `Msr.c`); PAT/MISC_ENABLE/PERF_GLOBAL_CTRL are shadowed now, but
   MTRR is accepted by design on this CPU class.
6. **Guest PAT entries 4..7 stop taking effect** (no EPT; the host PAT resolves
   the guest's PTEs).  A performance fidelity difference for WC guest mappings,
   not a correctness one.
7. **#UD batching is compiled out** (measured unprofitable).  The merged tree
   builds clean with `-DSSE42HV_EXIT_BATCH=1` and that image was run
   (`v39r_b1`, KAT 128/0, `/init`, probe/reject lines above), so the merged
   path is not orphaned - but the shipping default is 0 and no Windows arm was
   run on a batch=1 image here.
8. Single-run Windows arms (no repeats).  The frame is deterministic evidence of
   the guest's own report, but it is one boot on one image.
