# v32 + v33 hand-merge, and the A1/A2 isolation experiment

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Branches merged: `v32-interrupts` @ `007a641`, `v33-nmi-tsc` @ `fab92de`, both
branched from `master` @ `47a7ba4`.  Merge worktree
`work\Sse42HvDxe-m2` (linked worktree, private package `edkenv\edk2\Sse42HvM2`,
build script `tools\build_m2.ps1`).  Nothing shared was written: no shared
package, no shared DSC, no shared container, and every rig copy carries its own
`*_m2_*` name.

Read "Not exercised" at the end before relying on any of this.

## 1. The merge

    master 47a7ba4
      +-- merge: v32-interrupts    -> 423d5db   (no conflict: master IS the merge base)
      +-- merge: v33-nmi-tsc       -> 6def30b   (the real merge)

`master` was fast-forwarded to `6def30b` and its working tree is clean.  The
tree of `master` is `75d97a9c…`, identical to the verified merge worktree.

### 1.1 The one textual conflict: `VmxExit.c`, dispatcher tail

Both branches rewrote the same `if (Action == ExitActionResume) { … }` block at
the end of `VmxExitDispatch`:

* v32/A1 arms and disarms the VM86 external-interrupt pair there
  (`VmxSetVm86InterruptArming`), and clears interrupt-window / HLT-MWAIT
  exiting once the queue drains;
* v33/P1.1 delivers a pending root NMI there (`VmxDeliverPendingRootNmi`).

Git aligned the two closing braces, so the conflict region held *everything of
each side except that brace*.  Resolution: **keep both blocks**, in this order:

1. VM86 arming / disarming, then
2. NMI delivery.

Why that order is safe, and why it is written down in a `MERGE NOTE` in the
file:

* The two are independent by construction.  `VmxSetVm86InterruptArming()`
  writes only `VMCS_CTRL_PIN` and `VMCS_CTRL_EX`; `VmxDeliverPendingRootNmi()`
  writes only `VMCS_CTRL_ENTRY_INTERRUPT_INFO` and
  `VMCS_CTRL_ENTRY_INSTR_LENGTH`.  No VMCS field is written by both.
* v33's invariant is that the NMI delivery is the *last* writer of the
  entry-interruption-information field ("after every other handler has decided
  this exit's own injection"), so it goes second.
* The guards are complementary: the arming block arms exactly when
  `GuestVm86Mode || SipiVm86Guest || WakeVm86Phase`, and
  `VmxDeliverPendingRootNmi()` refuses (defers, never drops) on those same
  three flags.  While the intercept is armed an NMI is never injected; while an
  NMI is delivered the intercept is off.
* Cost: each block short-circuits on one compare, so the merged tail adds two
  load-compare branches per resume and no VMREAD/VMWRITE pair.

Neither side's text was retyped: `tools/merge_resolve_vmxexit.py` copies each side
byte-for-byte out of the conflicted file and asserts brace balance.

### 1.2 Auto-merged but verified by hand

`Vmx.c` is where an auto-merge could quietly lose a control, so both controls
were read back in the source and then at runtime:

* `VmxSetupVmcsControls`: v32's pin-based value
  `PIN_NMI_EXITING | PIN_PREEMPTION_TIMER` (**external-interrupt exiting bit 0
  clear**, v32) and v33's `PROC_USE_TSC_OFFSETTING` (**proc bit 3 set**), each
  with its own readback.  Exit controls keep `ACK_INTR_ON_EXIT` (bit 15) clear
  (v32) and the VMCS address fields go through `VmxHostVaToPa` (v32/C2.4).
  The runtime lines confirming the pair are in the rig COM2 logs
  (`symbols/kd/m2_m2kat/com2_m2_m2kat.out`, `diag` build so INFO is visible):

      [Sse42Hv] VMX: pin-ctrls=0x1E (NMI exiting armed; external-interrupt
                exiting disarmed until a VM86 phase arms it)
      [Sse42Hv] VMX: procbased ctrls readback=0x1601E17A (USE_MSR_BITMAPS
                bit 28 = 1, CR3-load bit15 = 1, CR3-store bit16 = 1, …)
      [Sse42Hv] VMX: TSC offsetting ARMED (proc=0x1601E17A, TSC_OFFSET=0x0)

  Read back: pin bit 0 (external-interrupt exiting) = **0**, pin bit 3 (NMI
  exiting) = **1**; proc bit 3 (`PROC_USE_TSC_OFFSETTING`) = **1** with
  `TSC_OFFSET` written and accepted.  Both halves of the requirement hold
  simultaneously in the merged controls.
  One pre-existing note: the VMX-preemption timer (pin bit 6) is refused by the
  Bochs core2 model (`bit 6 not in allowed-1`), so pin reads back `0x1E` rather
  than `0x5E`; the code path already degrades explicitly and it is unrelated to
  this merge.
* `VmxExit.c`: v33's `VmxClearEntryInterruptInfo()` at every park and v32's B3
  instruction-boundary work (clear the STI/MOV-SS shadow, TF `#DB`, RF on a
  fault re-injection) touch different fields on disjoint paths; a park leaves
  `mEntryInfoArmed` FALSE, so the shared tail's entry-info clear still runs and
  `VmxDeliverPendingRootNmi` sees the field free.
* `EmulatorKAT.c` (v32's mode32 tests) and `EmulatorKATPcmpxstr.h` (v33's rows)
  are each touched by one side only: both kept, `EmulatorKATPcmpxstr.h` is
  identical to v33's.

### 1.3 Mechanical audit

`tools/merge_audit.py` is now parameterised (`--base/--a/--b`, file list
defaults to the union of both diffstats).  Run from the merged worktree:

    python tools/merge_audit.py --base 47a7ba4 --a v32-interrupts --b v33-nmi-tsc

20 files audited, both directions, added/removed line multisets compared:

    MISSING from merged-side diff: 0 lines   (both directions, every file)
    UNEXPECTED:                   23 lines   all comment lines of the MERGE NOTE

So nothing from either side was lost, and the only lines the merge introduced
that neither side has are the twenty-three comment lines that document the
resolution.  Stripping those 23 lines and re-running the audit leaves exactly
one `    //` line of difference (the note's own blank comment line); there is
no code difference at all.

The commit messages carry the same statements.

## 2. KAT

Merged total: **126 PASS / 0 FAIL** (rig `m2kat`, OVMF 2-CPU `/init`, `diag`
build so `DEBUG_INFO` is unmasked):

    [KAT] === Summary: 126 passed, 0 failed ===

126 is the right number, not the ~128 that was expected: v32 adds two new
*KAT tests* (`POPCNT32_MEM_ABS_MODE32`, `POPCNT32_MEM_ABS_DSBASE_MODE32`,
124 -> 126), while v33 adds nine *table rows* to `EmulatorKATPcmpxstr.h`
(`PCMPXSTR_KAT_COUNT 1049`) that are executed inside the existing
`PCMPXSTR_*` group tests and therefore add no PASS label.  Row count verified
two ways: the header's `PCMPXSTR_KAT_COUNT` is 1049, the table has 1049
initialiser rows, and the guest logged `… vectors match the oracle` for every
group.

Registration audit (`tools/kat_registration.py`, brace-matched function bodies,
not text greps):

    124 `STATIC VOID Kat*()` definitions, 124 unique
    121 called from the KAT runner
      3 uncalled, and all three report no result: KatDumpXmm,
        KatGuestMemSetup, KatXsaveEvidence  (helpers, not tests)
    no test defined-but-unregistered; no result label shared by two tests

An unregistered KAT is worse than a failing one, so this was checked
separately from the runtime count.

A pre-existing defect was found and **not** fixed (it is v32's, and fixing it
would make the merge non-mechanical): `EmulatorKAT.c` declares
`STATIC UINT32 mKatMem32;` twice (v32 introduced the duplicate; master and v33
have one).  It is a legal duplicate tentative definition, the build is
warning-free, and it is dead text - recommended as a one-line follow-up.

## 3. Rigs on the merged tree

All on `master` = `6def30b` (the merge), i.e. the tree *before* the JOB 2
switch was added.  JOB 1's `lin` driver is
sha256 `597EB0CA…` (463,328 B); the file is preserved as
`out\Sse42HvDxe_m2_job1_lin_preswitch.efi` because `bochstest\Sse42HvDxe_m2lin.efi`
was later rebuilt with the switch (`01EC2BBA…`, §5.2).  The `diag` and `x2`
drivers were never rebuilt after the switch, so those hashes match the rigs.
Verdicts are guest-marker based; wall time is reported because it was asked
for, not as evidence.

| rig | profile | driver | wall | verdict | marker |
|---|---|---|---|---|---|
| OVMF 2-CPU `/init` | lin | `m2lin` | 84.8 s | GREEN | `Run /init`, `Brought up` |
| Clover 2-CPU `/init` | lin | `m2lin` | 91.6 s | GREEN | `Run /init`, `Brought up` |
| Clover 1-CPU S3 | lin | `m2lin` | 90.7 s | GREEN | `S3INIT: WAKE-OK` |
| OVMF 2-CPU KAT | diag | `m2diag` | 85.6 s | GREEN, KAT 126/0 | `Run /init` |
| OVMF 2-CPU x2APIC | x2 | `m2x2` | 84.6 s | GREEN (see caveat) | `Run /init` |

### 3.1 The known-red 2-CPU S3 regression: unchanged

`PcdSse42HvS3TestArm=TRUE`, `bc_v28_clover.txt` (2 vCPUs), 420 s budget, rig
`m2s3t2`, 107.5 s wall:

    S3INIT: WAKE-OK        1
    CPU1 is up             0
    CPU1 failed to report alive state   1
    GUEST TRIPLE FAULT     1
    VERDICT = RED-CPU1-LOST

That is the documented `cf7a3da` signature verbatim (WAKE-OK, CPU1 lost, CPU1
triple fault at `rip=0xFF65`), i.e. the merge does not make it worse and does
not accidentally fix it.  Not addressed, as instructed.

Rigs ran serially, one bochs at a time, each with its own `bc_m2_*` config,
`com*_m2_*` capture and `symbols\kd\m2_*` evidence directory.

### 3.2 The x2APIC profile caveat (important)

The `x2` profile builds (`PcdSse42HvForceX2ApicPlatform=TRUE`, rc=0, 0
warnings) and boots green, **but it does not actually exercise x2APIC on these
rigs**.  The driver cannot find the RSDP in the UEFI configuration table:

    [Sse42Hv] MADT: RSDP GUID not in config table (6 entries)   (x3)
    [Sse42Hv] MADT not found - cannot force x2APIC

and the guest therefore runs the xAPIC profile (`APIC MODE is 1`, identical to
the default-profile run).  The MADT rewrite is reached from `ReadyToBoot`, but
on the Linux lifeboat rigs the driver is loaded by the container's own loader
*after* `ReadyToBoot`, so the retry that would find the table never happens.
The only evidence in this workspace that the rewrite works
(`com2_st.x2apic_ok.out`: `MADT found=… len=0x62`, `MADT rewritten: …`,
`APIC_BASE <- 0xFEE00D00 (x2APIC enabled)`) came from the OVMF rig that loads
the driver as a DXE driver from the firmware volume.

This is **not a merge regression**: v32's own OVMF logs contain the same
`MADT not found` line.  But it does mean the v33 change this profile was meant
to cover - `ApicX2ApicPlatformLocked()` gating - is exercised only in its FALSE
branch here.

## 4. Media verification (the deleted WinPE image)

The photo-finish answer is that the documented hash is **correct and
reproducible**, and the surviving per-tag copy is **not** that image:

| image | sha256 | size |
|---|---|---|
| rebuilt from `C:\WinPE_amd64\WinPE_25H2.iso` | `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` | 538,804,224 |
| documented KD-off control | `55FD134B…` (same) | 538,804,224 |
| `bochstest\winpe_v33_master.img` (and `winpe_v32b1.img`, byte-identical to it) | `D331D601B2E58979045D23EA6D8D6DBAAD1630FE8E410A62EC90C7C22BC13473` | 538,804,224 |

`python tools\mk_winpe_usb.py C:\WinPE_amd64\WinPE_25H2.iso out.img --size-mb 512`
reproduced the documented hash **exactly**, in 8.9 s, on the first try.

What the surviving copy actually is: **the same image after one Windows boot**.
Byte diff against the pristine rebuild is 1452 bytes in 9 sectors (0.0003 %):

* LBA 0, offset 0x1B8: an MBR **disk signature** appeared (`18a42196`);
* both FAT copies gained identical entries for four newly allocated clusters;
* one new directory entry appeared in the FAT root: **`NVVARS`**, with an LFN
  record;
* four clusters contain that file's data - UTF-16 `BootManagerMenu`,
  `BootManagerMenuApp`, `Boot0000`, `MTC`, and a BCD-style GUID.

No payload file changed (the differences are the boot sector, FAT metadata and
one new file).  So the *content* of the media was the right KD-off control, but
its identity was never checked against the documented hash, and it carried one
boot's prior state.  That is exactly the failure mode the warning described,
caught this time before it could invalidate anything.

**For JOB 2 the freshly rebuilt pristine image is used** (`winpe_m2_pristine.img`,
`55FD134B…`), one shared read-only master, `diskMode=volatile` so every run gets
a private journal and the master hash is verified unchanged before and after
each run.

Refuted: `docs/V32_AUDIT_RESPONSE.md` says of the deleted image "there is no ISO
to rebuild it".  The ISO is at `C:\WinPE_amd64\WinPE_25H2.iso` and the rebuild
is deterministic.

## 5. JOB 2 - separating A1 from A2

### 5.1 The build switch

A1 had no build switch (the A/B had compared A1+A2 against a pristine master),
so one was added on branch `job2-a1a2` (on top of the merge):

`gSse42HvTokenSpaceGuid.PcdSse42HvVm86OnlyIntrArming|TRUE` - declared in the
DEC, defaulted in the DSC, listed in the INF `[FeaturePcd]`.

* `TRUE` (default, shipped): the v32 behaviour.  The pair
  (`PIN_EXTERNAL_INTERRUPT_EXITING` + `EXIT_CTRL_ACK_INTR_ON_EXIT`) is moved by
  `VmxSetVm86InterruptArming()` from the dispatcher tail, and only during a
  VM86 phase.
* `FALSE`: the pre-v32 control values verbatim -
  `PIN_EXTERNAL_INTERRUPT_EXITING | PIN_NMI_EXITING | PIN_PREEMPTION_TIMER`
  with `EXIT_CTRL_ACK_INTR_ON_EXIT` armed, the dispatcher tail does not touch
  them, and `VmxSetVm86InterruptArming()` returns early (so the S3 wake path's
  explicit call is a no-op).

A2 needs no new switch: v32 already gates it on
`PcdDebugPrintErrorLevel 0x80000040` (ERROR|INFO, the pre-v32 level) plus
`PcdSse42HvExitStats`/`PcdSse42HvHotPathTrace` TRUE, which is the `diag`
logging configuration.

### 5.2 The four arms

`tools\build_m2.ps1` profiles; every build rc=0 with 0 compiler warnings:

| arm | A1 | A2 (logging) | driver | sha256 | size |
|---|---|---|---|---|---|
| base | off | off (pre-v32 noisy) | `Sse42HvDxe_m2a1off_a2off.efi` | `5CE753989509A7AD…` | 463,392 |
| a1 | on | off | `Sse42HvDxe_m2a1on_a2off.efi` | `547095D7AE090322…` | 463,392 |
| a2 | off | on | `Sse42HvDxe_m2a1off_a2on.efi` | `163D21554CBD2E7D…` | 463,392 |
| both | on | on (shipped) | `Sse42HvDxe_m2lin.efi` | `01EC2BBA2F9912CF…` | 463,392 |

Each arm's binary was frozen into its own loader file
(`lb_m2_win_{base,a1,a2,a1a2}.bin`) and the spec records which one each run
loaded, so the evidence directory proves which arm produced which frames.

One honest limitation: A2 is *almost* the old logging, not exactly it.  The
PCDs restore the heartbeat, the root-RFLAGS sampling and the CR3 trace at the
old levels, but three v32 reductions are not PCD-gated and stay in every arm:
the bounded LGDT/LIDT VM86 trace (`8 + 1/1024`), the suppressed repeat
`GUEST_IA32_EFER` VMWRITE failure log, and the "still skipping" VM86 `#GP`
repeats demoted to INFO.  So "A2 off" is the pre-v32 *production* logging
volume minus those three bounds - the dominant flood (225 heartbeats + 26 CR3
trace lines per boot, and the 2,522-line EFER repeat) is restored.

### 5.3 Method

* WinPE probe, `bc_w_run_shell3.txt` (KD **off**, file COM1/COM2, 2 vCPUs,
  3072 MB, 1280x800x32 VGA capture at `0xC0000000`), 900 s budget per run.
* Media: one pristine master `winpe_m2_pristine.img` (`55FD134B…`),
  `diskMode=volatile`, hash recorded before and after every run.
* `bochstest\par\launch_par.ps1 -SpecFile bochstest\par\specs\m2_ab_n4.json
  -MaxWorkers 3`, N = 4 per arm, 16 runs, interleaved by the pool.
* Scoring: `tools\crash_detect.py` (content-aware) invoked by the runner, one
  verdict per run recorded in `RESULT.json -> frames.crash_verdict`.

### 5.4 The runner's malformed final-frame name - fixed

The runner's always-kept final frame was written with a CSV row that split the
filename, e.g. `…,frame_082_777s_final,.bin`: the raw name landed in the
`raw_file` column *truncated* and `.bin` in the `png_file` column.  Cause: in
`bochstest\par\run_par.ps1` the final row built its argument array with a bare
`$base + ".bin"`.  Inside an array literal `,` binds the elements first, so the
`.bin` became a separate element: 9 values for 8 placeholders, and
`String.Format` silently ignores the extra one.

Consequences: `crash_detect.py --run` could not open the last frame, so the run
scored UNKNOWN and had to be re-scored by hand with `--raw` - which is exactly
the non-uniform scoring the task warned about.

Fixed in two places:

1. `run_par.ps1`: `($base + ".bin")` - parenthesised, so the row has 8 fields.
2. `tools\crash_detect.py`: if the last CSV row's `raw_file` is empty or missing
   on disk, fall back to the newest `raw/*.bin` and record the reason instead of
   returning UNKNOWN.  This makes old evidence directories scorable too.

Verified by re-scoring the three previous v33 directories, which now produce
the same verdicts that were obtained by hand:

    v33w1a  CLEAN  high   (was: manual --raw)   no dominant blue field
    v33w2a  CRASH  high   (was: manual --raw)   known BSOD reference frame
    v33p1   CRASH  high                         98.6% blue field, settled

### 5.5 Results

Pool `m2ab_n4`: 16 runs, **16/16 exit 0**, pool wall **5353.8 s (89.2 min)**, 3
workers on 8 logical CPUs (6 guest vCPUs busy).  Per-run wall is 900 s +/- the
harness stop; it is a contended clock and is *not* used as evidence.

| arm | A1 | A2 | CRASH | CLEAN | UNKNOWN | N | crash rate |
|---|---|---|---|---|---|---|---|
| base | off | off | **3** | 1 | 0 | 4 | 75 % |
| a1 | **on** | off | **0** | 4 | 0 | 4 | 0 % |
| a2 | off | **on** | **0** | 4 | 0 | 4 | 0 % |
| both | on | on | **0** | 4 | 0 | 4 | 0 % |

Per-run verdicts (`tools\m2_ab_fisher.py 4`, `frames.crash_verdict`):

    m2base1 CRASH  m2base2 CRASH  m2base3 CRASH  m2base4 CLEAN
    m2a11   CLEAN  m2a12   CLEAN  m2a13   CLEAN  m2a14   CLEAN
    m2a21   CLEAN  m2a22   CLEAN  m2a23   CLEAN  m2a24   CLEAN
    m2both1 CLEAN  m2both2 CLEAN  m2both3 CLEAN  m2both4 CLEAN

The three baseline crashes are the same signature every time: 98.6 % blue
field, light text over 196 rows, "changed and then stopped changing", settled
243-248 s before the run ended (i.e. the guest died ~652-657 s in).  The one
CLEAN baseline run (`m2base4`) was still changing frames 1.2 s before the end -
it never settled, so it never bugchecked within the budget.

"CLEAN" alone hides an important split, so the settle state was classified too
(a frame that is still changing at the end means the guest is visibly still
running; a static frame means only "no bugcheck appeared"):

| arm | CRASH | CLEAN + still animating at 900 s | CLEAN but screen settled | N |
|---|---|---|---|---|
| base | 3 | 1 (`m2base4`, 1.2 s before end) | 0 | 4 |
| **a1** | **0** | **4** (0.2-2.6 s before end) | 0 | 4 |
| a2 | 0 | 0 | 4 (122-157 s before end) | 4 |
| both | 0 | 0 | 4 (60-74 s before end) | 4 |

So **A1 alone is the only arm that both avoids the bugcheck and still has the
guest visibly progressing at the end of the budget**.  The A2-on arms settle,
which is consistent with A2 doing what it is supposed to do - a 39 % shorter
boot means those runs have finished booting and reached a static screen before
900 s, while the A2-off arms are still mid-boot.  It is *not* evidence of a
hang on its own, but it does mean "still alive at 900 s" cannot be claimed for
the A2-on arms.

Fisher's exact test (two-sided, exact; one-sided is the "fewer crashes"
direction):

| comparison | table | p two-sided | p one-sided |
|---|---|---|---|
| a1 vs base | 0/4 vs 3/4 | 0.1429 | 0.0714 |
| a2 vs base | 0/4 vs 3/4 | 0.1429 | 0.0714 |
| both vs base | 0/4 vs 3/4 | 0.1429 | 0.0714 |
| **any change (a1+a2+both) vs base** | **0/12 vs 3/4** | **0.0071** | **0.0071** |
| **a1 vs a2 (head to head)** | **0/4 vs 0/4** | **1.0000** | **1.0000** |

### 5.6 What it establishes - and what it does not

It establishes:

1. The crash is real and reproduces on the merged tree with A1 and A2 both off:
   **3/4**, the same rate the task quoted for the day's baseline (2/3-3/3).
2. Turning either change on removes it in 4/4 runs, and all three modified
   arms together are **0/12** against **3/4**, which is significant
   (p = 0.0071).  So the v32 result was not a fluke of one arm: something in
   this bundle does suppress the bugcheck.
3. **The experiment does not identify A1 as *the* mechanism.**  A1 alone and A2
   alone are statistically indistinguishable on the crash verdict (0/4 vs 0/4,
   p = 1.0), and each is only p = 0.14 against the baseline on its own.
4. It does distinguish them on a second axis: **only A1 leaves the guest
   visibly alive at the end of the budget** (4/4 still animating), whereas
   A2-on runs settle without a bugcheck.  That is the one piece of evidence
   that favours A1 over A2 - and it is a *health* observation, not a crash-rate
   one, and it is consistent with A2 simply finishing the boot sooner.

It does **not** establish:

* That A1 is the mechanism.  It is not: A2 alone is just as effective.
* A fix.  Nothing here says *why* the guest bugchecks, only that two unrelated
  overhead reductions each move it out of the failing region.

The most economical reading is that this is an **overhead/timing-sensitive
failure**, not a defect in one code path: A1 removes 10.4 % of the exits
(46,700 reason-1 exits in one 900 s boot) and A2 removes ~39 % of the boot's
wall time by cutting serial output.  Either reduction alone changes the timing
enough to hide it.  That is the opposite of the "A1 is the fix" reading the
bundle invited, and it means the next experiment should target the mechanism
directly (e.g. keep A1 off but reduce logging; or keep A2 off but throttle
exits) rather than adding more arms of the same shape.

Caveats, stated plainly:

* **N = 4 per arm is weak evidence.**  Per-arm p = 0.14 is not significant; only
  the pooled 0/12 vs 3/4 reaches p < 0.05.  A 3/4 baseline has too little
  information to separate 0/4 from, say, 1/4.
* **"CLEAN" means "no bugcheck appeared"**, not "Windows reached a healthy
  desktop".  The pool never boots to an instrumented desktop: `m2a21`-`m2a24`
  and every `both` run end on a settled, non-blue screen (last change 122-157 s
  and 60-74 s before the end respectively) rather than an animating one, so a
  hang cannot be excluded from those frames.  Only `m2base4` and the four `a1`
  runs are unambiguously alive at the end.
* Three of the four `both` runs, and `m2both4` in particular, stopped on the
  32 MB **bochs log cap** rather than the time budget (`log-cap` at 877-898 s,
  and 800 s for `m2both4`), so that arm had 2-11 % less exposure.  It is still
  >= 143 s past the point where every baseline crash had already settled, so it
  does not explain the CLEAN verdict, but it is a real asymmetry.
* The A2-on arms (`a2`, `both`) log nothing at INFO, so the pool's guest
  metrics are empty for them (`KAT /`, `cpus 0`, `exits 0`) while the A2-off
  arms report `KAT 126/0` and the exit counts.  That is A2 working as designed,
  not a failed boot - but it does mean guest-side numbers exist only for the
  noisy arms.

## 6. Claims that turned out to be wrong

Named because several recent audit claims were wrong and it matters which:

1. **"There is no ISO to rebuild the WinPE media"** (`docs/V32_AUDIT_RESPONSE.md`,
   §Windows A/B).  False.  `C:\WinPE_amd64\WinPE_25H2.iso` exists, and
   `tools/mk_winpe_usb.py` rebuilds the documented `55FD134B…` image in 8.9 s.
2. **"Same media `55FD134B…`"** in the same document.  The A/B arms actually
   ran on `D331D601…`, which is that image *after a boot* (1452 bytes: MBR disk
   signature, four FAT clusters, a new `NVVARS` file).  The claim was right
   about the media's *content* and wrong about its identity - it was never
   verified.
3. **"KAT total ~128"**.  The merged total is **126**.  v33's PCMPxSTRx work
   adds table rows executed inside existing group tests, not new tests.
4. **"`EmulatorKAT.c` has no problems"** - it carries a duplicate
   `STATIC UINT32 mKatMem32;` introduced by v32 (harmless, unfixed here).
5. **The x2APIC profile verifies x2APIC**.  It builds and boots green, but on
   the Linux lifeboat rigs the forced-x2APIC/MADT rewrite is never reached
   (`MADT not found`), so the gating is only covered in its FALSE branch.
6. **INVLPG exiting** - already refuted by v32 and left refuted here: the
   primary controls read back with bit 10 clear; there is no per-INVLPG exit to
   remove.

## 7. Not exercised

* Real silicon: nothing ran on real hardware.
* The 2-CPU S3 `cf7a3da` regression: not addressed and not expected to be.
  Confirmed **unchanged** (§3.1): same `WAKE-OK` + `CPU1 failed to report alive
  state` + `GUEST TRIPLE FAULT`, verdict RED-CPU1-LOST - not made worse.
* x2APIC forced platform: builds and boots, rewrite path unexercised (§3.2).
* `PcdSse42HvVm86OnlyIntrArming` lives on branch `job2-a1a2`, not on `master`;
  `master` is the verified merge.  Landing it is a follow-up, and the arms
  themselves prove the TRUE build boots Windows.
* A2 is not bit-for-bit the pre-v32 logging (§5.2).
* The Windows probe measures "no bugcheck appeared", not "Windows reached a
  known-good desktop"; a hang cannot be fully excluded from the frames.
* N = 4 per arm is weak evidence (§5.6).
