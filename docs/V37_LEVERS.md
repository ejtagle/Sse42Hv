# V37: the merge that proves CPU1, and the next exit-path levers

> **Historical record.** This document records the state of the project as of revision V37 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Worktree `work\Sse42HvDxe-v37` (branch `v37-merge`, merged into
master as `33f1179`), private package `edkenv\edk2\Sse42HvV37T`, built by
`tools\build_v37.ps1`.

Two independently verified branches were merged first (Job 1), because each one
lacks what the other provides:

* `v36-sipi-dt` (`8e86d4e`) fixes Windows CPU1: `Vm86DecodeDtOperand` honours the
  0x67 address-size prefix for LGDT/LIDT/SGDT/SIDT, so the OS SIPI trampoline's
  `lgdt fword ptr [0x0C]` reads its pseudo-descriptor at DS:0x100C instead of the
  zeros at 0x2000 (GDTR base 0/limit 0 -> `mov ds, ax` #GP -> triple fault).  The
  throughput branch still showed that contained triple fault;
* `thruput` (`fc61448`, 8 commits) profiles and optimises the exit path
  (`docs/V35_EXIT_PROFILE.md`), but its Windows arms were slowed by a 4-way
  build through the pool and it makes no timing claim, and its CPU1 was still
  dead.

## 1. The merge

Both branches are single-parent descendants of `50db1ae` and, in the event,
touch disjoint regions of the two shared files (`DxeMain.c`, `VmxExit.c`), so
`git merge` reported **no textual conflicts** in either direction.  That is not
the same as "no semantic conflict", so every overlap was read and checked:

| file | v36 side | thruput side | resolution |
|---|---|---|---|
| `DxeMain.c` | decoder KAT call, before the EFER/LMA assertion | `VmxExitSummary` at EBS/ReadyToBoot, `mVmxPlatformHasSelfStartAps` before `VmxHostPrepare`, `VmxBenchCalibrate` before VMLAUNCH, `VmxBenchStorm` as the first guest-mode code after it | automatic; order verified: KAT -> host prepare -> launch -> calibrate -> storm |
| `VmxExit.c` | `Vm86DecodeDtOperand` + the 12-case KAT + the `VM86 dt:` evidence line; `HandleVm86Privileged` rewritten | per-exit bench slots, `VMX_BENCH_SKIP_*` gates, `mVmxHostStackPoolBase`/`mVmxPlatformHasSelfStartAps`, `VmxExitSummary`, index self-check in the dispatcher | automatic; the VM86 decoder region and the dispatcher tail are far apart, and the v36 KAT sits before `VmxApLifecycleSelfTest`'s neighbour text only |
| `VmxExit.h` | `VmxVm86DtOperandSelfTest` declaration | (untouched) | clean |
| `Vmx.c` | (untouched) | `VmxCpuIndexFromHostStack`, `VmxGetCurrentCpuIndex` split, host-stack pool, `VmxWrite` one resolver, arena sizing | clean by construction |
| `VmxExitAsm.S` | (untouched) | trampoline HOST_RSP fast index replaces the two CPUIDs, storm helper | clean by construction |
| `Internal.h` | (untouched) | bench hooks, fast-index API | clean by construction |
| DSC/DEC/INF | (untouched) | bench PCDs, `-DSSE42HV_EXIT_BENCH=0` gate | clean by construction |

Mechanical audit (`tools\merge_audit.py`, both directions, 16 files touched by
either side): `AUDIT RESULT: clean` in both directions - every added/removed line
of each side's base->branch diff is present exactly once in the other side's
branch->merged diff.  No conflict markers.

Merged tree verified before the Windows arms: prod/lin/diag/s3test/x2 builds
rc=0, 0 compiler warnings; KAT 126/0 plus the v36 decoder KAT 12/12; OVMF 2-CPU
`/init`, Clover 2-CPU `Brought up 1 node, 2 CPUs`, Clover 1-CPU S3 `WAKE-OK`,
x2APIC boot - all green (see `docs/V37_RESULTS.md` for tags and numbers).

## 2. What the combination proves (Windows, WinPE)

Three 1800 s arms (`v37w1..3`, 3 workers, host verified quiet: 0 bochs and 0
build/compiler processes at start and no build during the run).  The guest is
the same media (`55FD134B...84AD`, `diskMode=volatile`, unchanged before/after).

* shell reached in every arm (screenshot of `X:\windows\system32\cmd.exe`);
* `NUMBER_OF_PROCESSORS=2`, typed by the rig's keyboard injector (`set N`) and
  read from the final screenshot - i.e. Windows itself sees two processors;
* **no `GUEST TRIPLE FAULT`** anywhere in any arm;
* the v36 evidence line fired once per arm and names the real defect:

  ```
  [Sse42Hv] VM86 dt: SIPI guest LGDT at rip=0x661 addr32=1 ea=0xC
            -> dsbase+ea=0x100C limit=0x3F base=0x1018
            (16-bit decode would read 0x2000: limit=0x0 base=0x0)
  ```

  The 16-bit decode reads zeros (limit 0, base 0) - exactly the state that made
  `mov ds, ax` #GP and killed the AP.  The merged handler reads the guest's real
  pseudo-descriptor (limit 0x3F, base 0x1018) and CPU1 survives.

The firmware-phase exit histogram at ExitBootServices is identical to the
throughput branch's measurement (`why=ebs total=76934 r0=14694 r10=28841 r12=1
r28=14233 r31=19163 r32=2 sampled0=14694`), i.e. the merge did not change the
guest's exit behaviour.

## 3. Levers (after Job 1 was green and committed as `33f1179`)

### 3.1 Instruction-fetch translation cache (`FetchCache.c/h`) - the big one

`EmulatorFetchGuestInstruction` re-walked the guest page tables for every
emulated instruction: `EmulatorGetPagingState` (6 VMREADs) plus a 3-4 level walk.
Isolated cost on the rig: **30.5 us per exit**, the largest single item in the
204.1 us profile.

The cache is the emulator's TLB: per CPU, direct-mapped on the linear page, keyed
on **guest CR3 + guest CR4 + CPL**, storing only the translation (never bytes, so
self-modifying code is unaffected).  A hit is 4 VMREADs plus one physical copy.

**The invalidation set is enforced, not assumed.**

| invalidation event | how this driver sees it | cache action |
|---|---|---|
| MOV CR0 (PE/PG) | `CR0_GUEST_HOST_MASK` owns PE/PG -> `HandleCrAccess` | flush CPU |
| MOV CR3 | `CR3_LOAD/STORE_EXITING` -> `HandleCrAccess` | flush CPU |
| MOV CR4 (PAE/PGE/...) | CR4 is **in the key**, and OSXSAVE writes exit | key miss |
| LMSW | `HandleCrAccess`, AccessType 3 | flush CPU |
| INVLPG | `PROC_INVLPG_EXITING` requested; dispatcher reason 14 | flush CPU |
| WRMSR EFER (LME/LMA/NXE) | MSR bitmap -> `MsrWriteGuestShadow` | flush CPU |
| INIT / SIPI / VM86 enter-leave / S3 arm-wake | driver reprograms CR0/CR3/CR4 directly | flush all |

The one event the hardware can refuse is INVLPG exiting.  The control is
requested unconditionally and the **VMCS readback decides**: if bit 9 is not set
after masking against `IA32_VMX_PROCBASED_CTLS`, `VmxFetchCacheSetUsable(FALSE)`
keeps the cache off and every fetch walks.  A part that cannot report INVLPG
therefore cannot get a stale fetch translation.  The boot line
`[Sse42Hv] fetch cache: ENABLED ... (INVLPG exiting accepted ...)` is the
evidence, and `exit-summary ... fetchcache=on hit= miss= flush=` shows the
hit rate and the number of invalidations the guest actually asked for.

### 3.2 GPR bracket behind `PcdSse42HvGprBracket` (diagnostic only)

`VmxGprBracketBegin/End/ExpectWrites` check guest state and never change it;
measured **25.5 us/exit, 12.5%**.  The bodies (8 VMREADs + 16 GPR copies) are now
`FeaturePcdGet`-gated: FALSE in the shipped tree, TRUE in
`diag`/`lindiag`/`s3test`/`benchdiag`.

### 3.3 Per-exit diagnostics behind `PcdSse42HvExitDiag`

Flight recorder (`4.2 us`), rip sampler (`3.6 us`) and the write-back
consistency check (`2.0 us`) - **9.8 us/exit, 4.8%** - are gated the same way.
Deliberately **not** gated, because they are semantic rather than diagnostic:

* `VmxPrepareGuestEntryMode` (6.3 us): keeps the IA-32e entry control in step
  with guest EFER; disabling it breaks a guest that leaves long mode;
* FPU snapshot save/restore (5.1 us): the guest's XMM state is the emulator's
  output;
* entry-interrupt-information read/clear (2.7 us): the invariant that an exit
  that injected nothing leaves the field zero is what stops a stale vector from
  being delivered on the next entry.

## 4. Measurement

Same instrument, same rig, adjacent phases (`VmxBenchStorm`): the `base2` phase
is the hot steady state, `nocache` is the same image with the fetch cache
bypassed, and the `benchdiag` image is the same code with both PCDs TRUE.  All
runs single-worker OVMF 2-CPU on a quiet host, host timestamps from
`tools\thruput_markers.ps1`, parsed by `tools\v37_storm_report.py` (20,000 exits
per phase; `null` measures the marker itself, 0.0 ms).

| image | cache | per-exit diagnostics | us/exit (`base2`) | `nocache` | cache saving |
|---|---|---|---|---|---|
| v35 throughput (`docs/V35_EXIT_PROFILE.md`) | none | ON | 204.1 | - | - |
| `benchdiag` (tags `v37s2_diag`) | ON | ON | **201.6** | 217.6 | 15.9 |
| `bench` = shipped shape (`v37s2_prod`) | ON | OFF | **172.3** | 185.5 | 13.3 |

* **total: 204.1 -> 172.3 us/exit (-31.8 us, -15.6%, 1.18x)**;
* **per-exit diagnostics: 201.6 - 172.3 = 29.3 us/exit** (GPR bracket +
  flight recorder + rip sampler + write-back check, compiled out);
* **fetch cache: 13.3-15.9 us/exit.**  Smaller than the 30.5 us isolated fetch
  calibration because that calibration ran in the *original* image, where
  `VmxRead` still cost 2.1 us (CPUID fallback: the host-stack fast index only
  proves root context from a pool stack, and driver-entry code is not on one).
  In the exit handler the same walk is much cheaper, so the cache's saving is
  measured, not extrapolated.  The counters prove the cache is doing the work:
  `paging=48` for 20,000 fetches (48 fills, 19,952 hits) against `paging=20000`
  before the two-copy fix, and `xfetch` section ticks 63.9M -> 27.4M.

Attribution inside the `benchdiag` image (run-time ablations, same image):
GPR bracket 27.0 us (`nobrk`), flight recorder 3.4 (`noflt`), FPU 7.2
(`nofpu`, deliberately retained), prepare-entry-mode 6.1 (`nopre`, retained),
entry-info 2.4 (`noeif`, retained), write-back check ~0 (`nowbc`, below noise),
data-operand page walk +72.2 (`mem`), pre-optimisation CPU index +124.2
(`slowix`).

The two `base2` numbers also show the cache is not free when it is measured
next to its own ablation: 217.6 (bypassed) vs 201.6 (on) is a 7.4% step, and the
same 185.5 vs 172.3 in the shipped image.

## 5. Two further asks: A/D bits and PCMPxSTRx

### 5.1 A/D updates were already conditional

The requested "read-then-conditional-write" is already the implementation:
`GuestMemory.c:95` returns success without an atomic when the entry already has
the bits (`if ((*Entry & Bits) == Bits) return EFI_SUCCESS;`), and it is the only
call site of the atomic OR (the walker's `UpdateEntryBits`; the preflight walk
for writes runs with `UpdateAd = FALSE` and does no update at all).  So the
common case - a page whose A bit is already set - takes no locked RMW, and the
same holds for D on a second write.  Nothing was changed; measuring the data
walk (`mem` phase, +72.2 us for one extra walk) puts the cost in the four
page-table reads and the permission checks, not in the A/D update.

### 5.2 PCMPxSTRx: the early exit was already there; the redundant B read was not

`PcmpxstrAggregate` already breaks its inner scan on the first match
(`EQUAL_ANY`, `RANGES`) and on the first mismatch (`EQUAL_ORDERED`), so the
"first match in 1-3 positions" case was already cheap.  The remaining
redundancy was that the *B* element was widened again for every candidate A
element (`PcmpxstrElement (B, j, ...)` inside the i-loop): loop-invariant work
repeated up to LenA times per position.  It is now widened once per position in
`EQUAL_ANY` and `RANGES` - same comparison, same result, fewer emulated
instructions.

Validated with the differential harness against the Bochs oracle, before and
after, on the same vector set:

| build | vectors | divergent | RESULT |
|---|---|---|---|
| `7fc0bf2` (before, `tmp\pcmpxstr_base.exe`) | 16,384 + 8,192 mode16 | 0 | PASS |
| with the hoist (`tmp\pcmpxstr_diff_new.exe`) | 16,384 + 8,192 mode16 | 0 | PASS |

The boot KAT (whose PCMPxSTRx rows are generated from the same model) is re-run
on the rebuilt image, together with the five rigs.

### 5.3 What this means on hardware, separately from Bochs

The microseconds above are Bochs's cost profile (one emulated instruction ~7 ns),
so they are *not* a hardware prediction.  What carries over is the real work
removed:

* the fetch cache removes a 3-4 level software page walk (and its 6 VMREADs) per
  emulated instruction - on hardware that walk is tens of cycles, not 30 us;
* the PCD-gated diagnostics remove 8 VMREADs + 16 GPR copies per exception exit;
* the PCMPxSTRx hoist removes up to 15 element widenings per position per
  emulated instruction.

None of them changes emulated results (differential PASS, KAT 126/0), which is
why they are free wins rather than trade-offs.


