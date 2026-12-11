# Guest `HLT` is an idle, not a stop: the section-18 fix

**Status.** Implemented in `hw/svm/Svm.c` (`SvmExitDispatch`, the `0x78` case),
`hw/svm/Svm.h` (`SVM_VCPU.HltResumable`) and `hw/svm/SvmHost.c`
(`SvmLaunchGuestPrepare`); proved in Bochs/OVMF with the CI launcher's idle-and-wake
payload.  No board result.  `SSE42HV_SVM_BACKEND` is still 0 and the shipped
profile still executes zero SVM instructions.

This is the fix for the frozen Windows logo on the E7500/P5G41T-M LX board.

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
**ceases to be the guest**.  The last frame (the logo the guest had drawn)
stays on the screen while the host resumes a boot path whose kernel has already
initialised the machine underneath it.  No exception and no message is exactly
what a frozen logo looks like, which is why no earlier diagnostic caught it.

The counterfactual is the VT-x backend, which boots Windows on the same board:
`HandleHlt()` (`VmxExit.c`) advances RIP and parks the vCPU in
`GUEST_ACTIVITY_STATE = HLT` precisely so the guest *stops until an interrupt
and continues at the next instruction* - it is the same architectural event,
handled.  The SVM path was the outlier.

The alternative hypothesis - "the wrapper resumes natively, so HLT cannot
explain a freeze" - is refuted by the code above: the only path to a resume is
the guest's own `VMRUN`, and the HLT exit never reaches it.  What the machine
does *after* the stop is not a resume of the guest; it is the firmware
unwinding from the launch point.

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
* The next exit of *any* kind re-arms the intercept, so each idle episode is
  observed exactly once.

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

**What "idle" costs.**  One `0x78` exit per idle episode, and nothing while the
guest is halted: the VMM is not running, so there is no `VMRUN` loop and the
host CPU is idle.  The first idle of a Windows boot costs one exit; every later
one is re-armed by whatever exit preceded it.  Nothing schedules the machine to
wake - the interrupt does, exactly as on bare metal.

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
  the old terminal-HLT behaviour bit for bit.
* **Launch ordering**: unchanged (`SvmDeferredLaunch` -> `SvmLaunchGuestPrepare`
  -> `AsmSvmLaunchGuest` -> `VMRUN`), and the policy flag is written in the
  relocated copy by the launch prepare itself.
* **`Sse42HvRefusal` / CPUID overlay / VT-x**: untouched.
* **Profiles**: no new SVM instruction.  Shipped profile (`SSE42HV_SVM_LAUNCH=0`)
  is still 0 `vmrun`/`vmload`/`vmsave`/`vmmcall`/`stgi`/`clgi`; the launch
  profile is still exactly 8 (three `vmrun`, plus `vmmcall`, `vmload`,
  `vmsave`, `stgi`, `clgi`).  The change is C in the dispatcher, so neither
  count can move; the build guard is run anyway.
* `SSE42HV_SVM_BACKEND` stays 0; no Bochs patch is added (the series stays at
  16); the DUET series is untouched.

## 4. The Bochs proof

`tools/hlt-resume/run.ps1` runs the 2-CPU OVMF/CiLauncher rig (`turion64_tyler`,
K8 rev G, SVM, no NPT, 1024 MiB) against a firmware built from this tree with the
driver staged at `SSE42HV_SVM_LAUNCH=1` and the launcher's test-only
`CI_LAUNCHER_HLT_IDLE` block enabled.  The payload runs **as the launched
guest**, after `ExitBootServices` returned, so every HLT in it is a real guest
HLT:

1. it installs one interrupt gate (vector `0x40`) in the guest's own IDT, saves
   the descriptor, and restores it at the end;
2. it reads `IA32_APIC_BASE`, software-enables the LAPIC, sets `TPR=0`,
   divide-by-1, and arms a **periodic LAPIC timer** on vector `0x40`;
3. it proves the timer can reach the guest *before* any HLT (bounded spin), so a
   broken timer reports `SKIP` instead of hanging the rig;
4. six times: `CPUID 40000000H` (an exit, so the driver re-arms the HLT
   intercept), then `HLT`; the line printed after each HLT is reached only
   because an interrupt woke the CPU, the handler ran and `IRET` returned to
   `HLT+1`;
5. it masks the timer, restores the gate and continues with the rest of the
   launcher workload - the completion marker is the "still running" evidence.

The driver's side of the same run prints one bounded `HLT idle` line per resumed
exit, and never prints `deferred launch guest STOPPED`.

### 4.1 The run, verbatim

Firmware `out/rig/OVMF-ci-launcher-hlt.fd`, 4,194,304 B, SHA256
`F0F04741C7362328BAA2628279A71CB6632C1D811066ACF709BB69BF075B9B5E` (the
launcher variant built from this tree with the driver staged at
`SSE42HV_SVM_LAUNCH=1` and the staged launcher's `CI_LAUNCHER_HLT_IDLE` flipped
to 1).  Bochs `E:\ap-bringup\bin\bochs-svm.exe`, `cpu: count=2,
model=turion64_tyler, ips=400000000`, 1024 MiB, `-q`.  Wall 51.7 s to the
completion marker.

COM1, the guest (the full capture is
[`docs/logs/svm-hlt-resume-com1.txt`](logs/svm-hlt-resume-com1.txt)):

```
CI-LAUNCHER: HLT idle test - guest HLT must stop until an interrupt and resume at the next instruction
CI-LAUNCHER: HLT idle test - timer live, idling 6 time(s)
CI-LAUNCHER: HLT idle/wake 1 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle/wake 2 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle/wake 3 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle/wake 4 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle/wake 5 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle/wake 6 - resumed after hlt, ticks=11
CI-LAUNCHER: HLT idle test PASS - 6 HLTs each stopped the guest and resumed it from a real interrupt; the guest is still running
... the launcher then completes its normal workload ...
CI-LAUNCHER: AP proof PASS ...
CI-LAUNCHER: AP-start PASS ...
CI-LAUNCHER: guest workload done - halting
```

COM2, the driver
([`docs/logs/svm-hlt-resume-com2.txt`](logs/svm-hlt-resume-com2.txt)):

```
[Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2267 (cpuid=26 io=2231 msr=10 other=0), ...
[Sse42Hv] SVM: CPU0 HLT idle 1 at RIP=0x3ED6A774 - intercept dropped, guest halts natively until an interrupt (exits=6899)
[Sse42Hv] SVM: CPU0 HLT idle 2 at RIP=0x3ED6A774 - ... (exits=7841)
[Sse42Hv] SVM: CPU0 HLT idle 3 ... (exits=8783)
[Sse42Hv] SVM: CPU0 HLT idle 4 ... (exits=9725)
[Sse42Hv] SVM: CPU0 HLT idle 5 ... (exits=10667)
[Sse42Hv] SVM: CPU0 HLT idle 6 ... (exits=11609)
```

### 4.2 What the two sides say together

* **The guest ran to the `HLT` and stopped.**  Each `HLT idle/wake N` line is the
  instruction *after* the `HLT`, so it exists only if the CPU was woken by the
  interrupt and `IRET` returned to `HLT+1`.
* **The VMM saw exactly one `0x78` exit per idle episode.**  Six idles, six
  `HLT idle` lines, all at the same guest RIP (`0x3ED6A774`, the loop's `HLT`),
  and the exit count between consecutive lines is constant (+942: the COM1
  output and the interleaved `CPUID` the payload executes to force the
  re-arm).  No `VMRUN`/`HLT` storm: while the guest was halted the VMM was not
  running and the exit counter did not move.
* **The launch never ended.**  There is no `deferred launch guest STOPPED` line
  and the guest's own workload runs to completion after the idles, including the
  AP proof and the AP-start test that depend on the same launch.
* `ticks=11` is the periodic timer's progress across one iteration's COM1
  output (each byte is an I/O exit), not a count of missed wakes: the wake is
  one interrupt per `HLT`.

### 4.3 The counterfactual

The same launcher payload built against the **pre-fix driver** (the `hw/svm`
sources at the commit before this one, everything else identical; firmware
`out/rig/OVMF-ci-launcher-prefix.fd`, SHA256
`F80F236ECB893297736650F76B3AF8EEC6701771B63736AC771C5C8D35F1678A`) reproduces
the board's symptom in the emulator:

```
COM1 (guest)  ... HLT idle test - timer live, idling 6 time(s)
              <nothing else: no wake line, no marker>
COM2 (driver) [Sse42Hv] SVM: deferred launch guest STOPPED (dispatcher=1)
              after 6836 exit(s); guest rip=0x3EB08C7B cr3=0x3FC01000,
              host CR3=0x3FB60000
```

`dispatcher=1` is the old `return 1`: the `0x78` exit ended the launch, the
guest stopped at the `HLT` (`guest rip=0x3EB08C7B` is that instruction) and
never woke.  That is the frozen logo with no exception and no message, measured.
Excerpt committed as
[`docs/logs/svm-hlt-resume-prefix.txt`](logs/svm-hlt-resume-prefix.txt).

## 5. What the board should do differently

With the fix, a guest `HLT` no longer ends the launch: the CPU halts until the
next interrupt and Windows continues at the instruction after the `HLT`.  The
frozen-logo symptom should be replaced by forward progress past the point where
the logo appears (disk activity, then the next boot phase).

**How to tell success from a different hang.**

* Success: the screen changes again (logo animation/spinner advances, then the
  next phase).  The driver's COM2 log (when a serial port is available) shows
  `HLT idle` lines that keep coming, and no `deferred launch guest STOPPED`.
* A different hang would still stop the screen but with a *different*
  fingerprint: no `HLT idle` line at all (the guest died before its first HLT -
  look at the last COM2 line), or `HLT idle` lines that stop (the guest died in
  an interrupt handler or a later exit), or a `STOPPED` line whose dispatcher
  value is not 1 (an exit that could not be handled, named by the log).
* A `HLT` with `IF=0` and no NMI/INIT source legitimately halts that CPU
  forever; a single-CPU guest that does that is stuck by architecture, not by
  the VMM.
