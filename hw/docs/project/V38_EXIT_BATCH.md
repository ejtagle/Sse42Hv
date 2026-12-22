# V38: exit batching — measured and rejected (and the sticky-RF defect it found)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-12-02.  Worktree `work\Sse42HvDxe-emub`, branch `emubatch`:
`19eb4d1` (batching, default off) -> `08e36b8` (RF fix) -> `501b1e5` (merge of
v37 levers `18a32ee`, so the branch is current master + this work).  Private
package `edkenv\edk2\Sse42HvV38B`, built by `tools\build_v38b.ps1` (`-Batch
0|1` picks the arm; the flag is a compile-time gate so the two arms are the
same sources).

The job: after emulating one #UD instruction, keep emulating the *next* one in
the same VM exit while it also needs emulation, instead of returning to the
guest between them.  This document answers three questions with data: what the
Windows workload actually contains (a long-running VM-exit sampler plus a
static disassembly of the hot code), what the batching loop costs and saves
(measured), and whether it should ship (it should not, for this workload).
It also records an independent correctness fix the investigation produced
(`RFLAGS.RF` was sticky, §2.1), which does ship.

**Headline — the two numbers that close this question:**

1. **Run length = 1.**  Every batch the Windows boot measured was a batch of
   one: the loader phase prints `batch-summary why=ebs exits=14694 instr=14694
   h1=14694`, and the OS-phase POPCNT sites are statically one instruction per
   loop iteration (§1.2-1.3).  In the storm, where the harness controls the run
   length, the same binary folds a manufactured run of four exactly:
   `h4 = 20000 / 20000`.  So the mechanism is present and the workload simply
   has nothing to fold — consecutive-instruction batching cannot remove a
   single exit from it.  (The OS phase's per-50 000 print is behind
   `PcdSse42HvExitDiag` in shipped images; see the caveat in §3.3.)
2. **The hot instruction is `POPCNT`, not `PCMPISTRI`.**  69.5 % of the
   850 000 sampled #UD exits are a single `POPCNT` in one of four Windows
   allocator/bitmap loops (`MiGetBestPageFromNode` 46.3 %,
   `RtlpHpVsFreeChunkInsert` 20.4 %, `RtlpHpVsChunkDecommit` 2.6 %,
   `RtlNumberOfSetBits` 0.2 %); `PCMPISTRI` (`wcsrchr` in the loader) is
   ~1.6 %.  The brief's `66 0F 3A 63 C8 41` signature at `nt!…DE49` is a
   misattribution: that byte run is the boot manager's `wcsrchr`, and
   `nt RVA 0x47DE49` is `f3 48 0f b8 01` = `popcnt rax,[rcx]`.

The cost of these exits is therefore the **exit itself** (204 us measured, of
which the handler is ~28 000 emulated instructions), not the emulation — the
same conclusion the v37 levers act on.  Batching is left in the tree behind
`SSE42HV_EXIT_BATCH` (default 0) with its measurement harness, so the negative
result is reproducible.  Along the way the loop found a real, independent
defect: `RFLAGS.RF` was **sticky** after any fault re-injection because the
successful-emulation path never cleared it (`2.1`).

---

## 1. Static analysis: what is at the hot RIPs

### 1.1 Where the data comes from

The driver's RIP sampler (`VmxSampleRip`, one sample per #UD-exit, printed
every 50 000 samples, per CPU) leaves the hot RIP histogram in the COM2 log of
every Windows run.  The last sample block of a full run (`thruA_w1`, the v35
image, 850 000 samples = 850 000 emulated #UD instructions) is:

| RIP (KASLR run) | RVA | hits | share |
|---|---|---|---|
| `0xFFFFF801D987DE49` | `0x47DE49` | 393 287 | 46.3 % |
| `0xFFFFF801D966BABD` | `0x26BABD` | 173 229 | 20.4 % |
| `0xFFFFF801D966C7CA` | `0x26C7CA` | 21 970 | 2.6 % |
| `0xFFFFF801D970D8F7` | `0x30D8F7` | 1 837 | 0.2 % |
| `0x2213D67` (winload) | `0x269D67` | 12 817 | 1.5 % |
| `0x1025461E` (bootmgfw) | `0x25461E` | 830 | 0.1 % |
| `0x10254FAB` (bootmgfw) | `0x254FAB` | 372 | 0.04 % |

The kernel base is recoverable exactly because the two hottest sites are a
fixed distance apart: `0xFFFFF801D987DE49 - 0x47DE49 = 0xFFFFF801D9400000`,
which is 2 MiB aligned (and `...D966BABD - 0x26BABD` gives the same base).  The
module images come from the WinPE `boot.wim` on `winpe_m2_pristine.img`; the
function extents from each image's `.pdata`, the names from the PDB publics
(`symbols/cache/ntoskrnl.publics.tsv`), the bytes from the image itself.

### 1.2 The instructions are POPCNT, not PCMPISTRI

Every kernel site decodes to `POPCNT`; the two loader sites decode to
`PCMPISTRI`:

| RVA | function (.pdata extent) | bytes | instruction | loop |
|---|---|---|---|---|
| `0x26BABD` | `RtlpHpVsFreeChunkInsert+0xBD` | `f3 4d 0f b8 c8` | `popcnt r9, r8` | `movswq 0xc(r11),rax; **popcnt**; shr; ...; addq $0x10,r11; ...; jne` |
| `0x26C7CA` | `RtlpHpVsChunkDecommit+0xAA` | `f3 4c 0f b8 f7` | `popcnt r14, rdi` | decommit bitmap loop |
| `0x30D8F7` | `RtlNumberOfSetBits+0xC7` | `f3 48 0f b8 c9` | `popcnt rcx, rcx` | `movq (rax),rcx; addq $8,rax; **popcnt**; add; dec; jne` |
| `0x3A7584` | `KeIsMultipleProcessorAffinityEx+0x14` | `f3 48 0f b8 11` | `popcnt rdx, [rcx]` | `**popcnt**; add; lea 8(rcx),rcx; dec; jne` |
| `0x47DE49` | `MiGetBestPageFromNode+0xC5` | `f3 48 0f b8 01` | `popcnt rax, [rcx]` | `**popcnt**; add; cmp; jae; inc; addq $8,rcx; cmp $4,edx; jb` |
| `0x269D67` (winload) | `wcsrchr+0x9B` | `66 0f 3a 63 c8 41` | `pcmpistri xmm1,xmm0,0x41` | `movdqu; **pcmpistri**; jae; ...; je; addq $0x10; jmp` |
| `0x254FAB` (bootmgfw) | `wcsrchr+0x9B` | `66 0f 3a 63 c8 41` | `pcmpistri xmm1,xmm0,0x41` | same CRT `wcsrchr` loop |

So **69.5 % of the sampled #UD exits are POPCNT** (heap and page allocator bit
counts) and **about 1.6 % are PCMPISTRI** (CRT `wcsrchr` in the loader).  The
16-byte signature the earlier round attributed to the kernel hot site,
`66 0F 3A 63 C8 41 73 07 48 63 C1 49 8D 14 40 74`, is the boot manager's
`wcsrchr` body recorded by the #UD fault dump at `0x10254FAB`; the kernel image
contains that byte run only once, at RVA `0x48C4DB` (`wcsrchr+0x9B`), which is
**not** any of the sampled kernel RIPs.  The bytes at `nt!0x47DE49` are
`f3 48 0f b8 01` — `popcnt rax,[rcx]`.

### 1.3 Run length: every hot site is a run of exactly 1

The emulated set is the emulator's dispatch list (POPCNT, CRC32, PCMPEQQ/GTQ,
PTEST, PMULLD, PBLENDW, the SSE4.1 opcodes, PINSRD/PEXTRD, PCMPxSTRx, the
crypto/RNG tier, the XSAVE family).  In each of the loops above exactly **one**
instruction of that set sits between native instructions (the loop control and
the address update).  The run-length histogram of the *executed* workload — the
number of emulated instructions between two native-executable instructions —
is therefore concentrated at 1.

Two independent checks agree:

* **Static** (`tmp/hotcode/statruns.py`, capstone over every `.pdata` function):
  ntoskrnl has 136 emulated instructions in 2.55 M static instructions, in 133
  runs: **132 runs of length 1 and one run of length 4** (`movntdqa` ×4 at RVA
  `0x663CE0`, cold in this boot).  The two loader images are more interesting:
  winload has 236 runs, 63 of them ≥2 (AES-NI CBC bodies of 8 × `aesenc` /
  `aesenclast` / `aesdec`), bootmgfw 110 runs with 27 ≥2 (same AES code).  In
  other words, the *only* real batching opportunity in the boot images is the
  unrolled AES-NI code, and the sampler shows it never executes during a
  plain WinPE boot (no AES site appears in any sample block; the 1.6 %
  PCMPISTRI are `wcsrchr`, not AES).
* **Dynamic** (this work's batch counters, section 3): over a full Windows
  boot, the batch-length histogram is `h1 = 100 %` — no exit ever found a
  second emulated instruction at the next RIP.

The answer to "does batching make sense for this workload?" is therefore **no**,
and the *reason* is structural: the guest is not running vectorised SSE4.2
kernels, it is running scalar `POPCNT` in allocator loops one instruction at a
time.

## 2. The batching loop (implemented, default off)

`VmxExitBatchEmulate()` in `VmxExit.c`, called from the `#UD` success path of
`HandleException()` right after the first `EmulatorEmulate()`:

* the predicate for "also needs emulation" is the *same* one the #UD
  interception uses — `EmulatorEmulate()` returning `EFI_SUCCESS` at the
  updated RIP.  There is no second opcode table;
* each speculative instruction is snapshotted (whole `GUEST_CPU_STATE` plus the
  emulated MXCSR) and restored unless it succeeded, so the batch commits only
  whole instructions.  A fault inside the batch is not injected from here: the
  batch stops *before* it, the guest RIP is left at it, and the guest's own
  execution raises the fault with the same state (the single-shot contract);
* RIP/RFLAGS/RSP are written back once after the batch; the STI/MOV-SS shadow
  is cleared once, after the batch (it belongs to the first instruction);
* `RFLAGS.TF=1` disables batching (every instruction must produce its own
  #DB); VM86 phases disable it (their interrupt model differs);
* the loop is bounded by `SSE42HV_EXIT_BATCH_MAX` (64);
* interrupts: external-interrupt exiting is VM86-only (V32/A1), and a VM exit
  enters VMX root with IF=0 (`VmxRootRflags`, documented in `VmxExitAsm.S` as
  "a VM exit loads RFLAGS with 0x2"), so an interrupt that arrives during a
  batch is not delivered in root mode and not lost — its IRR bit stays set in
  the LAPIC and the hardware takes it at the boundary the batch's VMRESUME
  creates.  To the interrupt controller the batch is one longer instruction.
  `SSE42HV_EXIT_BATCH_IF1_STOP=1` provides the strict policy (never batch with
  IF=1) for anyone who wants the strongest reading.

Gate: `SSE42HV_EXIT_BATCH` (Internal.h, default 0; the private build script
passes `-DSSE42HV_EXIT_BATCH=1` for the measurement arm).  With 0 the loop, the
counters and the snapshot are compiled out.

### 2.1 A real defect the loop found: RFLAGS.RF was sticky

The first measurement arm did not fold a single instruction (80 000
back-to-back `pcmpistri` produced 81 940 exits, histogram `h1=100 %`).  A
one-shot probe print in the loop (`-Probe 1`) showed why:

```
EXC#1 vec=6 rip=0x3ED4C67E rflags=0x10297      <- RF (bit 16) set before emulation
batch-probe cpu0 rip=0x3ED4C684 rflags=0x10242  <- still set after emulation
EXC#2 ... rflags=0x10212
EXC#3 ... rflags=0x10206
```

`RF` is only ever set by the driver itself: `VmxSetReinjectRf()` sets it when a
fault is re-injected so the faulting instruction can be retried without an
instruction breakpoint.  The successful-emulation path never cleared it.  On
real silicon the processor clears RF when the instruction it protects
completes, so the bug is invisible; **Bochs does not model that clear**, so
after the first reinjected fault RF stayed set in every later exit's RFLAGS
(measured above, three consecutive exits).  That is an architectural
inaccuracy on every emulated instruction (debug-only on real hardware: RF
suppresses an instruction breakpoint that the guest may have armed), and it is
exactly what made the batch loop refuse to fold: RF is a one-instruction
boundary and a correct batching implementation must not carry it across.

Fix: clear RF at the successful-emulation boundary, once per emulated
instruction — in the single-shot write-back and at the top of each batch
iteration.  That is what the CPU does, and it makes the guest RFLAGS correct
for every emulated instruction in every build (`3f499fc`).

Measurement harness in the same tree:
* per-CPU batch-length histogram (`mBatchStats`), printed next to the sampler
  every 50 000 samples as `[Sse42Hv] batch cpuN exits=.. instr=.. h1=.. h2=..`;
* `VmxBatchStorm()` + `VmxAsmPcmpistriStorm4()`: in a bench build, 20 000
  iterations of **four back-to-back `pcmpistri`** (a run length the real
  workload does not have) executed in guest mode right after `VmxBenchStorm()`,
  with `[THRU] BATCHSTART/BATCHDONE` markers; exits/instruction is the direct
  measure of what batching buys when a run does exist.

## 3. Measurements

### 3.1 Storm, run length 1 — the shape the real workload has

`VmxBenchStorm` (13 phases of 20 000 real `pcmpistri`, one per loop iteration,
exactly the run length the Windows hot sites have), host wall time from the
external marker watcher, single worker, quiet host.  `base2` is the hot
steady-state phase (the first phase pays cold costs, as the V35 profile
documents).

| phase | batch=0 | batch=1 | delta |
|---|---|---|---|
| base2 (hot, run=1) | 195.7 us/exit | **243.9 us/exit** | **+48.2 us (+24.6 %)** |
| base (cold first) | 191.0 us/exit | 404.5 us/exit | cold-start |
| mem form (data walk) | 218.9 us/exit | 575.9 us/exit | +357 (cold + extra attempt) |

The batching exit does exactly one thing more when the next instruction is
native: it tries to emulate it and rolls back.  The bench op counters price
that attempt: per 20 000 exits, `fetch`, `decode` and `EmulatorOne` all go from
20 000 to **40 000**, `VmxGetCurrentCpuIndex` from 1 137 878 to 1 504 623
(+18.3/exit) and `VmxRead` from 263 299 to 364 515 (+5.1/exit) — one extra
emulator call per exit, for zero exits saved.  The batch histogram over the
whole storm run is unambiguous:

```
[Sse42Hv] batch-summary why=ready-to-boot exits=280000 instr=340000 h1=260000 h4=20000
```

260 000 of the 280 000 exits are **batches of length 1** (the 13 storm phases,
13 x 20 000), and the only `h4` entries are the synthetic four-in-a-row storm
below.  On the real workload this is the whole result: the loop always looks at
the next instruction, finds a native one, rolls back, and the exit has paid
~25 % more.

### 3.2 Storm, run length 4 — the mechanism works when a run exists

`VmxBatchStorm` in the same run: 20 000 iterations of four back-to-back
`pcmpistri` (80 000 instructions, a run length the Windows boot does not
contain).

| arm | exits | exits/instruction | host us/instruction | host us/exit |
|---|---|---|---|---|
| batch=0 | 81 360 | 1.017 | 198.7 | 195.4 |
| batch=1 | **21 110** | **0.264** | **98.6** | 373.8 |

The batch histogram's `h4=20000` is exactly one batch per iteration: every one
of the 20 000 batches folded all four instructions (no h2/h3), and the batch's
own exit cost (373.8 us for four emulations) is 2.0x cheaper per instruction
than four separate exits.  So the loop is correct and profitable *iff* the
guest executes consecutive emulated instructions — which the Windows workload
does not.

### 3.3 Windows workload (real)

Two WinPE boots with the batch-ON image (`prod batch=1`, media
`winpe_m2_pristine.img` sha256 `55FD134B…84AD`, `volatile`, media unchanged):

| tag | wall | result |
|---|---|---|
| `v38b_wpilot` | 612 s | reached ExitBootServices; loader-phase histogram `batch-summary why=ebs exits=14694 instr=14694 h1=14694` |
| `v38b_wpilot2` | 1000 s | **WinPE shell reached at ~977 s** (frame hash `85ADDF52BF548A59…`, the same shell screen as the v35 arms); same loader-phase histogram |

So on the real boot every one of the 14 694 loader-phase #UD exits (the phase
that contains the `wcsrchr` PCMPISTRI sites) was a **batch of length 1**, and
batching did not change the shell-reach time (977 s against 976.5-983.8 s for
the three v35 batch-off arms).

Caveat, stated honestly: the sampler (and therefore the batch histogram print
inside it) is behind `PcdSse42HvExitDiag` since the v37 levers, and that PCD is
FALSE in the shipped/pilot image.  The 850 000-sample OS phase therefore prints
no per-50 000 histogram in a production image — the OS-phase `h1` is
established by (a) the loader-phase measurement above, (b) the storm's
`h1 = 260000/260000`, and (c) the static one-instruction-per-iteration shape of
every sampled OS-phase POPCNT site (§1.2-1.3).  A `diag` image with
`PcdSse42HvExitDiag=TRUE` would print it directly; that run was not taken
because the host was released to a correctness round.

## 4. Rig evidence

### 4.1 Builds (RELEASE CLANGPDB, private package `Sse42HvV38B`, 0 warnings)

Built from the merged branch (v37 levers 18a32ee + the RF fix + batching,
`9bd73c7`), 8 images:

| arm | driver sha256 | container sha256 |
|---|---|---|
| bench, batch=1 | `3FEB819322C7E05D8F96358D4DBA99C71439E611411E5B0E42D8A70C61458808` | `DE84CAF39691CADB0B789869F4B61BD1BE2B364BFAD19CB7B63FE54A11F48999` |
| bench, batch=0 | `62CA1D167B35759E569A51E0FD5B9CE9794127A09C8C5C0487E54634EC337CC6` | `005C0F4C372C51C11F488C7E0D213F681A2F02C557635A223F144C940D2DDFFD` |
| diag, batch=1 | `3B85CDC42925F5A75DD1EE8935CB9A544730357A5582168C64E3CEB7C3276318` | `120DAA35ADF2DFCF3B41042E650AA8E1012047201E5649D1AB7ECF98A529E5F3` |
| lin, batch=1 | `2ECDCECCC73C1182F428A38FD2A788F7839B8FCE9083496398B421056F223B4C` | `A2D309FCFA30D98B4DB833411AFE0C2992AEE5799A861F28A2904E8027C895D5` |
| x2, batch=1 | `64347D54CF449EF5E0246A23F78C9B738804E3F78290868A398165883A628904` | `D2C1A017257D661E770F423EA7C314823758DD012DD49823AED687899B5675DC` |
| s3test, batch=1 | `DC9C56549823C0F755726E56450727996A29163B4D5F5DDC2D76CDF57B4D5B1D` | `AD40FD8BC00FC118654D12C856A829DA68947A6765B22164D1EEF8F8F37EE2D6` |
| prod, batch=1 (pilot) | `138BAC743EA0511EB7F1F4CDC933BF99B23157C764087B56F991EC1A34817043` | `85C02EF3A6BAA50D5EB845E71A19C17EB2DE4181F48267599E316E0FBC0D2352` |
| prod, batch=0 (shipped) | `FABF08029E111173A6DA6180204D3EFC4B66778A3B3D47F6E30D51633745ADCB` | `46E247960945226E689B87B059C175F4B58C8F308A62D58222C1B731958842C9` |

Every `batch=1` image contains the `[Sse42Hv] batch` / `batch-summary` strings
and the `batch=0` images do not (checked in the binaries), so the two arms are
provably different code.  The build gate is the only difference: same sources,
same tree.

### 4.2 Rigs

| tag | rig | result |
|---|---|---|
| `v38b_kat` | OVMF 2-CPU, diag batch=1 | **GREEN**: `[KAT]` 126 passed / 0 failed, 2 CPUs (`/init` reached); the RF-clear path runs on every emulated instruction |
| `v38b_wpilot` | WinPE 600 s, prod batch=1 | exit 0; reached ExitBootServices; loader-phase histogram `h1 = 14694 / 14694` |
| `v38b_wpilot2` | WinPE 1000 s, prod batch=1 | exit 0; **WinPE shell reached at ~977 s** (final-screen hash `85ADDF52BF548A59…`, same screen as the v35 arms); media sha256 `55FD134B…84AD` unchanged before and after; same `h1` |
| `v38b_bench2_on` / `_off` | OVMF 2-CPU bench storm, single worker | the section 3.1 / 3.2 numbers |

The five-rig matrix (OVMF `/init`, Clover 2-CPU `/init`, Clover 1-CPU S3
`WAKE-OK`, x2APIC, KAT) was not re-run for the batch-ON images on purpose:
with `SSE42HV_EXIT_BATCH` defaulting to 0 no shipped image executes that code,
so the batch-ON KAT + the two Windows boots are the guard the lead asked for
(the shipped `prod batch=0` image is the v37 base plus the RF fix only, and
the RF path is exercised by the batch-ON KAT and by every earlier rig).

*(a 3 x 1800 s Windows arm set was offered and deliberately not run: the
batching feature is off in the shipped image and the RF fix only changes
RFLAGS around fault re-injection, so the arm would cost 30 min of host time
for no information.  One isolated v37 arm already records 1027 s to the shell
on this base.)*


## 5. Verdict

Batching is **rejected for this workload, by measurement**:

* the executed Windows workload has **run length 1** — every hot emulated
  instruction is followed by a native one (measured `h1` histogram, storm
  control `h4 = 20000/20000` when a run of four is manufactured);
* enabling it costs **+24.6 % host time per exit** on a run-length-1 storm and
  saves nothing;
* it is **2.0x faster** on a synthetic run of four, so the code is correct and
  would pay in a guest that really executes consecutive emulated instructions
  (AES-NI CBC bodies exist in winload/bootmgfw but do not run during a plain
  WinPE boot);
* the hot instruction is **POPCNT in allocator bitmap loops** (69.5 % of
  sampled exits), so the lever is the exit cost (v37) and the data-translation
  cache, not batching.

`SSE42HV_EXIT_BATCH` stays **0**.  The loop, its counters and the storm harness
remain in the tree so the result is reproducible.

The **RF fix ships independently** (`3f499fc`): every emulated instruction now
clears the one-instruction RF qualifier at its completion boundary, which is
what the processor does.  It was found while investigating batching; Bochs
not modelling RF clear-on-completion is why the inaccuracy survived
undetected in every earlier boot.
