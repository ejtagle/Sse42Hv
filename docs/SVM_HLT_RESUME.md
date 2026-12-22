# Guest `HLT` is an idle, not a stop: the section-18 fix

> **Outcome:** a guest `HLT` on the AMD-V path is an idle, not a stop: the
> dispatcher takes the `0x78` exit and lets the guest execute the `HLT` for
> real, resuming at the next interrupt.  Implemented in `hw/svm/Svm.c`
> (`SvmExitDispatch`, the `0x78` case), `hw/svm/Svm.h` (`SVM_VCPU.HltResumable`)
> and `hw/svm/SvmHost.c` (`SvmLaunchGuestPrepare`); proved in Bochs/OVMF with
> the CI launcher's idle-and-wake payload; no board result.  One image carries
> both back-ends and the CPU gate selects one at runtime from the CPUID vendor
> string; current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

**Scope: which machine this can change.**  This is the AMD-V (`SVM`) launch
path.  `SvmExitDispatch` is installed only when the CPU gate selects the AMD-V
back-end (`ShouldRunHereAmd()` returns TRUE, `DxeMain.c`); the shipped profile
carries both back-ends and the gate selects one at runtime from the CPUID
vendor string.  The ASUS **P5G41T-M LX**
with an **E7500** is the Intel rig: it runs the VT-x backend, whose `HandleHlt()`
(`VmxExit.c`) already treats a guest `HLT` as an idle - deliver a queued
interrupt first, then `GUEST_ACTIVITY_STATE = HLT`, with RIP left on the `HLT`
so the instruction is re-executed.  The SVM dispatcher is never executed on that
board, so this defect cannot explain a frozen logo there, and this commit does
not change that board's behaviour.  The defect and the fix are real for an
AMD-V machine running this backend; no K8/K10 board has run either arm (section
5).  The two must not be conflated: the board test that this branch needs is an
AMD-V board, not the E7500.

## 1. The defect, confirmed before it was changed

On `#VMEXIT(HLT 0x78)` the dispatcher used to do exactly three things:

```
Stats->HltExits++;
SvmApIcrSenderHalted (Vmcb);
SvmWriteBackGuest (Vmcb, Guest);
return 1;
```

`SvmWriteBackGuest()` copies `Guest->OrigRip` (still the address of the `HLT`,
because an intercepted instruction does not retire) into `VMCB.Save.Rip`;
nothing advances it and nothing is injected.  `return 1` is the trampoline's
"stop the run" answer, so the launch unwind (`.Llaunch_return` in
`hw/svm/SvmExitAsm.S`) hands control back to `SvmDeferredLaunch()` in host mode:

* `AsmReadCr3() == mSvmPml4Physical` identifies HOST MODE, so the launch is
  treated as a *stopped guest*, `SvmHostRestoreNmiGate()`/`SvmDisable()` run,
  the host CR3 is restored and `SvmDeferredLaunch()` returns
  `EFI_DEVICE_ERROR`;
* `Sse42HvDeferredLaunch()` logs `deferred launch FAILED ... the OS continues
  natively` and returns the error to the `gBS->ExitBootServices` hook, which
  then calls `mOriginalExitBootServices()` **a second time** - from the host -
  on a world the guest had already completed that call in and then booted a
  kernel on.

So the guest does not fault, does not print, and does not stop the machine: it
**ceases to be the guest**.  The last frame (whatever the guest had drawn)
stays on the screen while the host resumes a boot path whose kernel has already
initialised the machine underneath it.  No exception and no message is exactly
what a frozen frame looks like, which is why no earlier diagnostic caught it.

The counterfactual is the VT-x backend, which handles the same event on Intel:
`HandleHlt()` (`VmxExit.c`) advances the RIP and parks the vCPU in
`GUEST_ACTIVITY_STATE = HLT`, precisely so the guest *stops until an interrupt
and continues at the next instruction*.  The SVM path was the outlier.

The alternative hypothesis - "the wrapper resumes natively, so HLT cannot
explain a stop" - is refuted by the code above: the only path to a resume is
the guest's own `VMRUN`, and the terminal HLT exit never reaches it.  What the
machine does *after* the stop is not a resume of the guest; it is the firmware
unwinding from the launch point.

### 1.1 The capture, and the stronger check

The recovered capture printed `ticks=11` on each wake
line, but read the tick counter **after** the post-HLT COM1 output.  That
proved the timer was running and the guest went on, not that an interrupt had
caused the resume: the timer fires again while the line is printing, so the
number would be nonzero even if the guest had resumed with nothing pending.
The payload reads the counter **immediately after** the `HLT`, before any
output, and fails if it is zero (section 4.1).  The run in section 4 is the
stronger one.

## 2. The mechanism, and why it is the architecture's own HLT

On a K8 there is no `GUEST_ACTIVITY_STATE`, no interrupt-window exit and no
NPT/APIC-virtualization assist.  The SVM twin of the VMX park is simply:
**take the exit, then let the guest execute the `HLT` for real.**

* `SVM_VCPU.HltResumable` is set by `SvmLaunchGuestPrepare()` (the OS-facing
  launch VMCB) and left FALSE by every synthetic M1/M2/M3 test VMCB, where the
  HLT is the test's completion signal and the run must end.  The policy is
  per-vCPU because a future AP VMCB needs its own answer.
* At the top of the dispatcher, `HltResumable` re-arms
  `SVM_INTERCEPT_HLT` in the VMCB control area (latched at the next `VMRUN`).
* On the `0x78` exit for such a vCPU the dispatcher leaves RIP **on** the
  `HLT`, clears the intercept for the one re-entry, counts it and returns 0.
  The re-entry therefore executes the instruction natively: the CPU stops
  until an interrupt is pending and resumes at the following instruction, with
  the guest's own IDT, APIC, TPR and interrupt-shadow state.  Nothing is
  injected, no vector is guessed, and no interrupt is consumed by the VMM.
* The next exit of *any* kind re-arms the intercept, so the next `HLT` that
  follows a `#VMEXIT` is observed exactly once.  A guest that stays in a
  `sti; hlt` loop after that first drop keeps idling natively, with the VMM not
  running at all - which is the point, not an omission: there is nothing for
  the VMM to do while the guest is halted.

Guest-visible semantics are the architecture's: `HLT` with `IF=1` halts until a
maskable interrupt (or NMI/INIT/reset) is delivered, the interrupt is taken
through the guest's own IDT, and execution resumes at `HLT+1`.  `HLT` with
`IF=0` halts until NMI/INIT/reset - also architectural.

**Why not the alternatives.**

| option | why it is not used |
|---|---|
| advance RIP + `EVENTINJ` the next pending interrupt | the VMM does not know that an interrupt is pending (there is no interrupt-window exit on this part) and cannot name the vector; with nothing pending it would have to fabricate an event.  It also consumes the interrupt in the host, so the guest's APIC ISR/EOI state would no longer match what the guest sees. |
| `VMRUN` without advancing, intercept still armed | livelock: the guest re-executes `HLT`, exits again, forever - a 100% host-CPU spin.  (This is the shape the VMX comment calls out: "the guest would re-execute the HLT, exit again, and burn 100% of the host CPU".) |
| advance RIP and arm `V_IRQ` | `V_IRQ` is for a VMM that owns the APIC and knows a vector; this backend does not virtualize the APIC (no AVIC on K8), so the guest owns the real LAPIC and native delivery is already how the firmware's own timers reach it. |
| host-side wait (`STGI` + `STI`/`HLT` + a host IDT gate) | it steals the guest's interrupt, needs the vector re-injected, and disturbs the host's GIF window; far more machinery for a worse guest-visible result. |

**What "idle" costs.**  One `0x78` exit per idle that follows another exit, and
nothing while the guest is halted: the VMM is not running, so there is no
`VMRUN` loop and the host CPU is idle.  Nothing schedules the machine to wake -
the interrupt does, exactly as on bare metal.

**What wakes it.**  The INTR intercept is clear in the launch VMCB and `VMRUN`
sets GIF=1, so a physical interrupt is delivered to the guest itself (APM
Vol. 2 section 15.16/15.17).  That is the same delivery the launched guest
already depends on for the firmware's own timer ticks, and the same disposition
section 16.1.5 relies on for a parked AP (`HLT` intercept clear, INIT wakes it
into `#VMEXIT(INIT)`).

## 3. Invariants kept

* **GIF / STGI**: the new path contains no `STGI` and no `CLGI`; it returns 0
  into the existing trampoline, which `VMRUN`s (and `VMRUN` sets GIF for the
  guest anyway).  No new GIF window exists.
* **`EFER.SVME`**: untouched.  `SvmEnable`/`SvmDisable` order at the launch is
  unchanged; the HLT path never executes an SVM instruction.
* **AP park path**: untouched.  `SvmApPark` builds its own VMCB with the HLT
  intercept **clear** and runs its own `vmmcall; hlt` stub; it never calls
  `SvmExitDispatch`, never executes `STGI`, and never calls `SvmDisable`.  The
  new code is in the BSP dispatcher only, and the synthetic test guests keep
  the old terminal-HLT behaviour bit for bit (the M1/M2/M3 lines in the COM2
  log still report `hlt=1` and the launch test still ends on its own HLT).
* **Launch ordering**: unchanged (`SvmDeferredLaunch` -> `SvmLaunchGuestPrepare`
  -> `AsmSvmLaunchGuest` -> `VMRUN`), and the policy flag is written in the
  relocated copy by the launch prepare itself.
* **`Sse42HvRefusal` / CPUID overlay / VT-x**: untouched.
* **Profiles**: every profile builds the one image with the AMD-V back-end
  compiled in unconditionally; it contains exactly 8 SVM instructions
  (three `vmrun`, plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) and the
  VMX instructions.  This change is C in the dispatcher; it adds no SVM
  instruction (section 4.4).
* No Bochs patch is added (the series stays at 16); the DUET series is
  untouched (13).

## 4. The Bochs proof

The rig is the 2-CPU OVMF/CiLauncher one the other SVM rounds use
(`turion64_tyler`, K8 rev G, SVM, no NPT, 1024 MiB), with a Bochs built from
the baseline plus `hw/bochs/patches/0001..0016` and `BX_SUPPORT_SVM=1`.

* Firmware: `out/rig/OVMF-ci-launcher-hlt.fd`, 4,194,304 B, SHA256
  `5D12DBD6FF8D5E6A52E80E34FCD183A490CA69E97D22914657A60944C92AE96D`.
  Built from this tree's `hw/svm` with the AMD-V back-end always compiled in
  and the launcher's test-only `CI_LAUNCHER_HLT_IDLE` block enabled in the
  staged copy (the committed default stays 0).
* Build: `tools/hlt-resume/build_fw.ps1` (after
  `.github/scripts/prepare-ovmf.ps1 -Variant launcher -SvmLaunch` has created
  the rig DSC and staged the package).  Run: `tools/hlt-resume/run.ps1`.

The payload runs **as the launched guest**, after `ExitBootServices` returned,
so every HLT in it is a real guest HLT:

1. it installs one interrupt gate (vector `0x40`) in the guest's own IDT, saves
   the descriptor, and restores it at the end;
2. it reads `IA32_APIC_BASE`, software-enables the LAPIC, sets `TPR=0`,
   divide-by-1, and arms a **periodic LAPIC timer** on vector `0x40`;
3. it proves the timer can reach the guest *before* any HLT (bounded spin), so a
   broken timer reports `SKIP` instead of hanging the rig;
4. six times: `CPUID 40000000H` (an exit, so the driver re-arms the HLT
   intercept), reload the timer, then `HLT`; **the first instruction after the
   HLT reads the wake counter**, which the guest's own handler increments (and
   EOIs the LAPIC) before `IRET`.  A resume with the counter unchanged is
   printed as a FAIL.  This is the assertion that separates "the interrupt woke
   the CPU" from "the guest merely continued";
5. it masks the timer, restores the gate and continues with the rest of the
   launcher workload - the completion marker is the "still running" evidence.

The driver's side of the same run prints one bounded `HLT idle` line per resumed
exit, and never prints `deferred launch guest STOPPED`.

### 4.1 The run, verbatim

COM1, the guest (the full capture is
[`docs/logs/svm-hlt-resume-com1.txt`](logs/svm-hlt-resume-com1.txt)):

```
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF
CI-LAUNCHER: HLT idle test - guest HLT must stop until an interrupt and resume at the next instruction
CI-LAUNCHER: HLT idle test - timer live, idling 6 time(s)
CI-LAUNCHER: HLT idle/wake 1 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle/wake 2 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle/wake 3 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle/wake 4 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle/wake 5 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle/wake 6 - resumed after hlt, ticks=2
CI-LAUNCHER: HLT idle test PASS - 6 HLTs each stopped the guest, each resume had already taken a real interrupt (ticks>=1 read immediately after the HLT), and the guest is still running
CI-LAUNCHER: guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D
CI-LAUNCHER: guest CPUID.1H:ECX=0x00002001 SSE4.2=0
CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the SSE4.2 instructions it executed on that CPU were emulated
CI-LAUNCHER: AP-start test: parked APIC ID 1, vector 0x8F, target 0x0008F000
CI-LAUNCHER: AP-start PASS - the captured VV started the parked AP at VV << 12 and its guest wrote the marker
CI-LAUNCHER: guest workload done - halting
```

COM2, the driver
([`docs/logs/svm-hlt-resume-com2.txt`](logs/svm-hlt-resume-com2.txt)):

```
[Sse42Hv] SVM: CPU0 HLT idle 1 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=6899)
[Sse42Hv] SVM: CPU0 HLT idle 2 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=7825)
[Sse42Hv] SVM: CPU0 HLT idle 3 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=8751)
[Sse42Hv] SVM: CPU0 HLT idle 4 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=9677)
[Sse42Hv] SVM: CPU0 HLT idle 5 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=10603)
[Sse42Hv] SVM: CPU0 HLT idle 6 at RIP=0x3ED6A771 - intercept dropped, guest halts natively until an interrupt (exits=11529)
```

`ticks=2` is two timer interrupts already taken between the `HLT` and the
instruction after it (the handler increments the counter before `IRET`).  The
number is not a count of missed wakes; the point is that it is **at least one
and read before the guest printed anything**.

### 4.2 The exit sequence

| idle | 0x78 exit at | exit count | delta since the previous idle |
|---|---|---|---|
| 1 | `0x3ED6A771` | 6899 | - |
| 2 | `0x3ED6A771` | 7825 | +926 |
| 3 | `0x3ED6A771` | 8751 | +926 |
| 4 | `0x3ED6A771` | 9677 | +926 |
| 5 | `0x3ED6A771` | 10603 | +926 |
| 6 | `0x3ED6A771` | 11529 | +926 |

* **One 0x78 exit per idle, never more.**  A `VMRUN`/`HLT` storm would either
  have produced more `HLT idle` lines (the log is bounded at 8) and no wake
  line, or pushed the exit counter by orders of magnitude.  Six HLT exits for
  six idles, exactly one `ticks>=1` resume each.
* **The +926 is the guest's own work between two idles**: the `HLT idle/wake`
  line's 59 COM1 bytes, each of which costs a THRE poll and a data write
  through the I/O intercept, plus the `CPUID 40000000H` that deliberately
  re-arms the intercept.  It is constant because the line is the same length
  every time and the run is deterministic (the same six counts came out of two
  independent boots).  None of it is an HLT exit: those are exactly the six
  logged lines.
* **The launch never ended.**  There is no `deferred launch guest STOPPED`
  line, and the guest's own workload runs to completion after the idles,
  including the AP proof and the AP-start test that depend on the same launch.
* **The pre-launch test suite is unchanged**: M1/M2/M3a/M3b/M3c all still PASS
  with the same exit breakdowns, and the launch-time `M3` line reports
  `launch exits=2267 (cpuid=26 io=2231 msr=10 other=0)` - the same number the
  recovered capture reported.  The pre-fix build reports 2247 with the same
  `cpuid`/`msr` counts; the guest bytes emitted before that CPUID are identical
  between the two arms, so the 20-exit delta is UART THRE polling on the same
  output, not a different code path.

What the guest-visible log proves and does not prove.  It proves the
architecture's semantics: the guest stopped at the `HLT` and only continued
because an interrupt had been delivered and its own handler had run, and it
made progress afterwards.  It does not by itself distinguish "the CPU executed
the HLT natively" from "a VMM emulated the stop and injected the interrupt",
because those are architected to be guest-invisible.  That this backend does the
former is a property of the code path (RIP left on the HLT, intercept cleared
for the one entry, nothing injected) and of the Bochs model
(`cpu/proc_ctrl.cc` checks the SVM HLT intercept *before* `enter_sleep_state`,
so a clear intercept runs the instruction natively; `cpu/event.cc` delivers the
wake-up to the guest when the INTR intercept is clear).

### 4.3 The counterfactual

The same launcher payload built against the **pre-fix driver** (`master`'s
`hw/svm`, everything else identical; firmware `out/rig/OVMF-ci-launcher-prefix.fd`,
4,194,304 B, SHA256
`B2FBDABB32FA9786F36E756E6CA7FEF88257B14BEA9421DDEEF7B13C7D34EDAB`) reproduces
the defect in the emulator:

```
COM1 (guest)  ... HLT idle test - timer live, idling 6 time(s)
              <nothing else: no wake line, no PASS line, no marker>
COM2 (driver) [Sse42Hv] SVM: deferred launch guest STOPPED (dispatcher=1)
              after 6836 exit(s); guest rip=0x3EB08C7B cr3=0x3FC01000,
              host CR3=0x3FB60000
```

`dispatcher=1` is the old `return 1`: the `0x78` exit ended the launch, the
guest stopped at the `HLT` (`guest rip=0x3EB08C7B` is that instruction) and
never woke.  That is the frozen-frame symptom with no exception and no message,
measured.  Excerpt committed as
[`docs/logs/svm-hlt-resume-prefix.txt`](logs/svm-hlt-resume-prefix.txt).

### 4.4 Profile counts

Every profile builds the one image with the AMD-V back-end compiled in
unconditionally; `llvm-objdump -d` counts `vmrun|vmload|vmsave|vmmcall|stgi|clgi` as **8**
(three `vmrun`, plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`), and the
VT-x instructions are present too.  The change adds no SVM instruction, only C
in the dispatcher (and the launcher payload is not part of the driver module at
all).  `-SvmSelftest` changes which tests run, not which back-end is built.

## 5. What the board should do differently

**On an AMD-V (K8/K10) machine running this bring-up backend**, a guest `HLT`
does not end the launch: the CPU halts until the next interrupt and the guest
continues at the instruction after the `HLT`.  A frozen frame caused by this
defect should be replaced by forward progress past the point where it appeared
(disk activity, then the next boot phase), with `HLT idle` lines in the driver's
COM2 log and no `deferred launch guest STOPPED` line.

**On the E7500/P5G41T-M LX**, nothing changes: that machine runs the VT-x
backend, whose `HandleHlt()` already implements the idle, and the SVM dispatcher
is never installed there.  A WinPE freeze on that board is not addressed by
this branch.

**How to tell success from a different hang** (AMD-V machine):

* Success: the screen changes again (logo animation/spinner advances, then the
  next phase).  COM2 shows `HLT idle` lines that keep coming, and no
  `deferred launch guest STOPPED`.
* A different hang would still stop the screen but with a *different*
  fingerprint: no `HLT idle` line at all (the guest died before its first HLT -
  look at the last COM2 line), or `HLT idle` lines that stop (the guest died in
  an interrupt handler or a later exit), or a `STOPPED` line whose dispatcher
  value is not 1 (an exit that could not be handled, named by the log).
* A `HLT` with `IF=0` and no NMI/INIT source legitimately halts that CPU
  forever; a single-CPU guest that does that is stuck by architecture, not by
  the VMM.

## History notes

* The first capture of this proof (commit `bb108b4`, 2026-12-11) printed
  `ticks=11` on each wake line but read the tick counter after the post-HLT
  COM1 output; the payload now reads it immediately after the `HLT`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-11 | 22876f4 | fix(svm): resume a guest HLT instead of ending the launch |
| 2026-12-11 | bb108b4 | wip(svm): guest HLT resumable - partial work recovered after sandbox restart |
