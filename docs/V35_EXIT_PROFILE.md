# V35/throughput: where the emulated-SSE4.2 exit cost goes, and the fix

> **Historical record.** This document records the state of the project as of revision V35 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Worktree `work\Sse42HvDxe-thruput` (branch `thruput`, from
master `50db1ae`).  Private package `edkenv\edk2\Sse42HvV35T`, built by
`tools\build_v35.ps1` (same private-package scheme as `build_v34.ps1`).

The Windows early boot reaches the WinPE shell but takes 1029-1043 s of wall
time, and the driver's fault sampler ends at `rip-sample#850000` - order 10^6
guest instructions emulated out of `#UD`, dominated by `PCMPISTRI`
(`66 0F 3A 63 C8 41`) at `nt!0xFFFFF806DD47DE49`.  The job was to find out where
that time actually goes before changing anything, then fix what the numbers
name - and to keep the semantics evidence intact.

## 1. How it is measured

Three meters, because no single one answers the question:

| meter | what it is | why it is needed |
|---|---|---|
| **exit storm** | a guest-mode loop of `Count` real `PCMPISTRI` instructions - the exact bytes ntoskrnl executes - each one a `#UD` -> VM exit -> `EmulatorEmulate` -> `VMRESUME`.  One `[THRU]` marker before and after every phase. | it *is* the workload: host wall time between markers / `Count` is the per-exit cost, with no model in between |
| **primitive calibration** | in VMX root before the first launch (BSP VMCS current, no VM exits inside the loop): N iterations of each primitive the exit path uses, one marker per loop | the guest cannot read a host clock (Bochs `rdtsc` returns the *emulated* clock), so per-call host cost must be stamped outside the guest: the par-rig watcher timestamps the serial markers |
| **counters + tsc sections** | per-exit counts of every primitive (`[THRU] OPS`), tsc-timed sections of the dispatcher (`[THRU] SECT`) | turns unit costs into an attributed table, and shows where the *emulated instructions* go |

The instrument is compiled out of a shipped image: the DSC passes
`-DSSE42HV_EXIT_BENCH=0`, so the `VMX_BENCH_*` macros expand to nothing (prod is
+1,952 B over v35: the exit-summary line, the gated fast index, the arena
sizing; the bench build is +7.6 KB).

Two facts make the numbers readable:

* **The guest clock is Bochs's emulated-cycle counter**, not a wall clock: one
  tick per ordinary emulated instruction, *more* for instructions Bochs models
  as slow (CPUID is charged so heavily that the 136 CPUID instructions the old
  resolver issued per exit show up as ~17,000 ticks).
* **Per-instruction host cost spans two orders of magnitude**: a plain `mov` is
  ~5 ns, one `CPUID` 0.47 us, one `VMREAD` 0.23 us, a page walk ~30 us.  "The
  handler is 28,000 instructions long" and "each instruction costs 7 ns" are
  both true and neither alone explains the total.

Everything below comes from `tools\thruput_markers.ps1` (host timestamps of the
markers) + `tools\thruput_report.py` (intervals -> us/call, us/exit), on the
OVMF rig (`core2_penryn_t9600`, `ips=400000000`, 2 vCPUs, quiet machine).

## 2. Primitive calibration (measured)

| primitive | host cost/call |
|---|---|
| `rdtsc` (`AsmReadTsc`) | 0.22 us |
| `CPUID(1)` | **0.47 us** |
| `CPUID(0xB,1)` | 0.47 us (not enumerated on this model) |
| `RDMSR(IA32_GS_BASE)` | **0.55 us** |
| `VMREAD` (raw) | 0.23 us |
| `VMWRITE` (raw) | 0.23 us |
| `VmxRead()` wrapper | **2.19 us** |
| `VmxWrite()` wrapper | **2.04 us** |
| `VmxGetCurrentCpuIndex()` | **1.58 us** = two `CPUID` + call |
| `VmxGetCurrentGuestState()` | **1.16 us** = `RDMSR` + range/modulo |
| `FXSAVE64` / `FXRSTOR64` | 0.39 / 0.39 us |
| instruction-fetch page walk (15 B) | **30.5 us** |
| data-operand page walk (16 B) | **29.6 us** |
| `EmulatorEmulateStream(PCMPISTRI)` | **44.7 us** (Decode + EmulateOne, no walk) |

The wrappers cost 9.5x a raw `VMREAD`/`VMWRITE` because each resolves the CPU
index with **two serialising CPUID instructions** - and `VmxWrite` did it twice
in one condition.  On this CPU class `CPUID.1:ECX[21]` (x2APIC) is clear, so the
resolver always takes the legacy path: `CPUID(1)` to test it, then `CPUID(1)`
again for the 8-bit APIC ID.

## 3. What one emulated `PCMPISTRI` exit costs

Storm, 20,000 exits per phase; steady state (the first phase is excluded: it
carries cold-trace-cache and first-touch A/D costs, 276 us and 40,434 ticks per
exit against 204 us and 28,174 ticks):

| quantity | measured |
|---|---|
| **host wall time per exit - before** | **315.2 us** (`slowix` phase: the old CPUID/RDMSR resolver, hot) |
| **host wall time per exit - after** | **204.1 us** (`base2` phase: the new resolver, hot) |
| **saving** | **111.1 us/exit, 35.2%, 1.54x** |
| guest emulated ticks per exit | 45,465 -> 28,174 |
| per-exit primitive counts (after) | 68.0 x CPU-index, 19.9 x guest-state, 22.5 x `VmxRead`, 7.0 x `VmxWrite`, 1 x page-walk fetch, 1 x decode, 1 x execute, 1 x FXSAVE+FXRSTOR |
| raw CPUIDs per exit (after) | **0.0001** (1,405,380 resolutions, 2 CPUID instructions total = the one-time self-check) |
| raw RDMSRs per exit (after) | **0** |

So the brief's estimate ("on the order of half a millisecond per exit") was the
right order of magnitude: this exit cost ~0.3 ms of host time on a quiet
machine, and 850,000 of them (the sampler's count at the shell) is ~250 s of
host time - a substantial share of the 1800 s boot, before counting the
CPUID/MSR/CR/INVLPG exits the sampler does not see.

## 4. The attributed profile (host us per exit, 204.1 us total, after)

Components are mutually exclusive; each is a measured delta between two phases
of the same storm on the same image, except the last row which is the remainder.

| component | us/exit | % | how measured |
|---|---|---|---|
| CPU-index + guest-state resolution (88 calls/exit) | **~4** (was 130.6) | 2% | ablation `slowix` vs `base2`: 111.1 us |
| GPR-bracket diagnostic (8 VMREAD + 16 GPR copies) | **25.5** | 12.5% | ablation `nobrk` |
| `VmxPrepareGuestEntryMode` (EFI/VMREAD/VMWRITE pass) | **6.3** | 3.1% | ablation `nopre` |
| flight recorder | **4.2** | 2.0% | ablation `noflt` |
| FPU snapshot save + restore | **5.1** | 2.5% | ablation `nofpu` |
| rip sampler (16-slot scan) | **3.6** | 1.8% | ablation `nosmp` |
| entry-interrupt-info read/clear | **2.7** | 1.3% | ablation `noeif` |
| write-back sampled VMCS reads | **2.0** | 1.0% | ablation `nowbc` |
| remainder: instruction-fetch walk (~30.5 isolated), decode+execute (~44.7 isolated), trampoline + VMX transition, ordinary handler code (~28,000 emulated instructions at ~7 ns) | **150.8** | 73.9% | total minus the above |
| **total** | **204.1** | 100% | storm `base2` |

The memory-form storm prices the data path directly: the same instruction with
`[rdx]` instead of `xmm0` costs **+58.7 us/exit** - one extra data page walk,
which is ~2x the isolated 29.6 us calibration (the walker runs its A/D and
permission path twice per operand in the real exit flow).

## 5. The fix

### 5.1 The CPU index was a CPUID storm, and the guest-state resolver an RDMSR storm

`VmxGetCurrentCpuIndex()` cost 1.58 us and is called **68 times per exit**; the
VMCS wrappers call it once or twice each, so a `VmxRead`/`VmxWrite` inherited
2-3 CPUIDs.  `VmxGetCurrentGuestState()` cost 1.16 us and is called on *every*
`gGuestCurrent` dereference - 20 times per exit here, hundreds while emulating a
bigger instruction.

Both now derive the index from the **host stack pointer**.  The host stacks are
one contiguous runtime-arena pool with a fixed `VMX_HOST_STACK_SIZE` stride, so
in VMX root (and only there) this CPU's index is
`((UINTN)&local - PoolBase) >> VMX_HOST_STACK_SHIFT` - six instructions, no
serialising instruction, no state to keep in step.  Anywhere else (driver entry,
pre-launch self-tests, guest-mode callers) the local is on the firmware's stack,
outside the pool, and the original CPUID/RDMSR path runs unchanged.  The
trampoline uses the same arithmetic instead of its two `CPUID` instructions, and
`VmxWrite` resolves the index once instead of twice.

Two safety nets, because a wrong index would corrupt another CPU's guest state
silently:

* the first exit on each CPU compares the pointer-derived index with
  `VmxGetCurrentCpuIndexByCpuid()` and, on a mismatch, disables the fast path for
  good and logs one ERROR line (two CPUIDs per CPU per boot); every run prints
  one `index-check` line so the path in use is evidence;
* **the fast path is gated OFF on a platform that self-starts APs**
  (`mVmxPlatformHasSelfStartAps`, Clover/SeaBIOS: MADT 2 CPUs, MP services 1).
  Measured: with the fast path enabled there, the self-started AP's VM entry
  failed `reason=33 field=7` and the entry-repair path resumed into an endless
  repair/retry loop (1,674 failures, guest never got its second CPU); with the
  gate closed the same rig is green (2 CPUs, `/init` at 15.6 s, 0 failures,
  KAT 126/0).  The mechanism was not fully root-caused, so the gate keeps the
  optimisation exactly where it is validated (OVMF/Windows, where MP services
  exposes every CPU) rather than on an assumption.

### 5.2 Two integration defects the rigs found (both fixed)

1. **Arena under-sizing.**  `VMX_HOST_ARENA_PER_CPU_PAGES` was 17 and exactly
   consumed; the pool needed 8 more pages per CPU.  An over-subscribed arena
   fails a *later* allocation, not the pool's - on Clover it was the AP's park
   VMCS, which surfaced as the livelock above.  Now `17 + 8`, named and
   explained (`VMX_HOST_ARENA_STACK_POOL_PAGES`).
2. **Two image copies.**  The exit handler runs from the driver's *relocated*
   reserved-memory copy, so anything root mode reads must be published in that
   copy (`VmxHostGetRelocatedSymbol`), which is what the tree already does for
   `gVmxContext` ("publish in both copies").  The pool base and the benchmark's
   own flags were not, which cost two rig rounds: the first storm measured the
   old resolver in every phase, and the first exit-summary printed `total=0`.

### 5.3 Measured effect

| | before | after |
|---|---|---|
| host us per `PCMPISTRI` exit (hot, quiet) | 315.2 | **204.1** |
| guest ticks per exit | 45,465 | 28,174 |
| CPUIDs per exit | 136 | 0.0001 |
| RDMSRs per exit | 19.9 | 0 |
| Windows WinPE shell-reach (3 x 1800 s, 3 workers) | 1029.2 / 1036.6 / 1043.4 s | see §7 |

## 6. What remains slow (measured, in priority order)

1. **The handler is ~28,000 emulated instructions long** (§4 remainder, 73% of
   the exit).  On real silicon that is ~8-10 us, i.e. already in the "5-20 us an
   exit should cost" band; under Bochs every instruction costs ~7 ns, so the
   same code costs 200 us.  Cutting the exit further means cutting instruction
   *count*, not just the expensive primitives.
2. **Instruction-fetch page walk ~30.5 us/exit isolated** (and the data walk
   +58.7 us/exit when the operand is memory).  A one-entry instruction-page
   translation cache, invalidated on the CR3/INVLPG/MSR exits this driver
   already intercepts, is the obvious next lever (~15% of the exit).
3. **GPR-bracket diagnostic 25.5 us/exit (12.5%)** - it only checks guest state
   and never changes it, so it can be compiled out of a shipped image (a PCD,
   default FALSE, kept TRUE for diagnostic builds).  Not done this round to
   avoid a late change before the Windows arms.
4. **`VmxPrepareGuestEntryMode` 6.3 us + flight recorder 4.2 + FPU 5.1 +
   sampler 3.6 + entry-info 2.7 + write-back check 2.0 = 23.9 us/exit (11.7%)** of
   small, individually-justified per-exit work; each is a candidate for
   "only when the state it guards can change".
5. **INVLPG exiting** (audit item): **measured, and the audit claim is wrong on
   this platform.**  The driver never requests it - `ProcCtrls` =
   `USE_MSR_BITMAPS | USE_IO_BITMAPS | USE_TSC_OFFSETTING | CR3_LOAD_EXITING |
   CR3_STORE_EXITING` - and `VmxReadCtlMsr` masks that against
   `IA32_VMX_PROCBASED_CTLS`'s allowed sets, so a forced bit would appear in the
   readback.  The diag image prints
   `procbased ctrls readback=0x1601E17A`: **bit 7 = 0**, i.e. the part does not
   force INVLPG exiting and it is off.  The behavioural check agrees: the
   `exit-summary` reason histogram of a full Linux boot is
   `r10=1313 r12=1 r28=423 r31=430` - CPUID, HLT, CR access, RDMSR - and **no
   `r14` (INVLPG) at all**.  (On real Wolfdale the same readback line answers
   it in one run; the driver's intent is "off", and if a part forced the bit the
   exit is a no-op that only retires the instruction.)

## 7. Windows: the long boot, before and after

3 x 1800 s WinPE arms, same media (`winpe_m2_pristine.img`, sha256
`55FD134B...84AD`, `diskMode=volatile`, unchanged before and after every run),
same pool shape as the before-arm (3 workers, 3 guests x 2 vCPUs, no builds
running).  Before = master `50db1ae` (v35 `v35wL1..3`); after = this branch
(`thruA_w1..3`).

| tag | wall | first shell | wpeinit done | final screen | exit 0 |
|---|---|---|---|---|---|
| `v35wL1` | 1810.8 s | 1043.4 s | 1273.7 s | WinPE prompt | yes |
| `v35wL2` | 1811.2 s | 1036.6 s | 1261.1 s | WinPE prompt | yes |
| `v35wL3` | 1811.1 s | 1029.2 s | 1253.3 s | WinPE prompt | yes |
| **`thruA_w1`** | 1810.6 s | **976.5 s** | **1201.0 s** | WinPE prompt | yes |
| **`thruA_w2`** | 1810.5 s | **981.8 s** | **1195.7 s** | WinPE prompt | yes |
| **`thruA_w3`** | 1810.5 s | **983.8 s** | **1198.0 s** | WinPE prompt | yes |

* **shell-reach 1036.4 s -> 980.7 s mean (-55.7 s, -5.4 %); wpeinit done
  1262.7 s -> 1198.2 s (-64.5 s, -5.1 %).**  3/3 in both arms; the final screen
  hash is identical (`85ADDF52BF548A59...`) and so is the first-shell screen
  (`BF54C7B1E192BD5F...`), i.e. the same milestone was reached.
* The guest emulated clock at the end of the 1800 s is unchanged within noise
  (before 979.6 / 992.2 / 1009.3 s, after 981.9 / 990.3 / 988.6 s).  That is
  expected, and it is why the guest clock is *not* the yardstick for this
  change: the same exit now costs **fewer emulated ticks** (45,465 -> 28,174),
  so equal guest progress registers a smaller guest-clock value.  The
  workload did not change - same media, same sampler count (850,000 emulated
  exceptions), same screens - the host time to do it did.
* Predicted vs measured: 850,000 sampled exits x 111.1 us = 94 s of host time
  on a quiet machine; measured 55.7 s of wall time in a 3-way contended pool.
  The model over-predicts by ~1.7x, which is consistent with (a) contention
  scaling all per-exit costs and the deltas alike, and (b) not every one of the
  850,000 sampled exits being a PCMPISTRI with the full handler.
* Exit accounting at ExitBootServices (first time it has been measurable):
  `why=ebs total=76934 r0=14694 r10=28841 r12=1 r28=14233 r31=19163 r32=2
  sampled0=14694` - the *firmware + loader* phase is only 77 k exits; the OS
  phase that follows is where the 850 k exception exits live.  For comparison, a
  complete OVMF Linux boot to `/init` is 2,167 exits to ReadyToBoot.
* The contained CPU1 triple fault (`*** GUEST TRIPLE FAULT *** rip=0x675`,
  `AP parked`) is still present in all three runs - it is the separate defect
  another round owns, unchanged by this work, and the BSP still reaches the
  shell.


## 8. Rig evidence (all exit code 0, final images)

Final images (RELEASE CLANGPDB, private package `Sse42HvV35T`, 0 compiler
warnings):

| profile | sha256 | container |
|---|---|---|
| prod | `2B5F2EAA6A13C9894CE55441C52609E998EF662A92C25383035FEAF8DAE11AF4` | `par\lb_thr_win.bin` |
| lin | `D21F02415152F832E89E698130F73B4CE6B850451669F3F076044C79472D74EF` | `par\lb_thr_lin.bin` |
| diag | `F917BBA618FF4386D1EE8F7D747C94F246FF9BB2755E8F28EC407F514EBB99D4` | `par\lb_thr_kat.bin` |
| s3test | `F18F60AD2E9C819667C8DCFAC82D324BD39100FF043F00579CD2ED49B675BB48` | `par\lb_thr_s3.bin` |
| bench | `15B487D15628D4AA60A27E71933837F371C994D44BFDB7480E0A1F6294752A24` | `par\lb_thr_bench.bin` |

| tag | rig | result |
|---|---|---|
| `thru8_storm` | OVMF 2-CPU, bench image, alone | storm profile of this document; 20,660 exits/phase, 12 phases |
| `thruF_kat` | OVMF 2-CPU, diag | **GREEN**: `Brought up 1 node, 2 CPUs`, KAT **126/0**, AP-HLT-park 6/6, EFER fallback 6/6, `/init`; pool 2 slots (fast index ON) |
| `thruF_ovmf` | OVMF 2-CPU, lin | **GREEN**: 2 CPUs, `/init` 12.1 s guest |
| `thruF_clov` | Clover 2-CPU, s3test | **GREEN**: **2 CPUs** (`smp: Brought up 1 node, 2 CPUs`), `/init` 15.6 s, KAT 126/0, **0 VM-entry failures** (gate: fast index DISABLED on this platform - verified red with it enabled, see §5.1) |
| `thruF_s3c1` | Clover **1-CPU** S3 | **GREEN**: `S3INIT: WAKE-OK`, KAT 126/0, 104,000 exits |
| `thruA_w1..3` | WinPE 3 x 1800 s | **3/3 exit 0**, shell reached, media unchanged (§7) |

The emulator's decode/execute model is untouched by this work, so the
differential suites (`scripts/sse41_diff.cc`, `scripts/pcmpxstr_diff.cc`; 1,048
and 1,049 rows) are not affected by construction; KAT 126/0 was re-run on the
final image above.

## 9. Reproducing it

```
powershell -File tools\build_v35.ps1 -Profile bench -BenchCount 20000
python tools\repack_container.py bochstest\par\lb_v35_lin.bin ^
       bochstest\Sse42HvDxe_thrbench.efi bochstest\par\lb_thr_bench.bin
powershell -File bochstest\par\launch_par.ps1 -SpecFile tmp\thru8_storm.json -MaxWorkers 1
# in parallel with the run: tools\thruput_markers.ps1 tails com2_<tag>.out
python tools\thruput_report.py tmp\thru8_markers.csv --log symbols\kd\<tag>\com2_<tag>.out
```

The measurement lives in the repo (`VmxBench.c/.h`, `tools\thruput_*.py|ps1`,
`tmp\thru8_markers.csv`) so a future round can re-run the same profile instead
of re-deriving it.
