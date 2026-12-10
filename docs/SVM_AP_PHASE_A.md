# Phase A: every AP under SVM before the OS runs

**Status.** Implemented in `hw/svm/SvmAp.c`, staged by
`SvmApPrepareLaunch()` from `SvmArmDeferredLaunch()` and run from the driver's
`gBS->ExitBootServices` wrapper, after the original `ExitBootServices`
returns.  The proof is Bochs/OVMF only; no K8/K10 board has run it.

This is Phase A of the OS-facing AP path.  Phase B - learning the guest's
SIPI vector so guest APs can be *started* at `VV << 12` and the guest can see
N CPUs - is **not** implemented.  No APIC page is trapped, no ICR write is
intercepted, and no x2APIC platform is faked.  The guest still sees one CPU
(the virtualized BSP) through the MADT pin; that is already sound and already
shipped.

## 1. The property, and why it needs no ICR trap

The BSP is virtualized at `ExitBootServices` and the emulator is the reason
the product exists.  An AP that runs natively would execute POPCNT/CRC32/SSE4.2
for real while the BSP takes `#UD` and emulates them.  A thread scheduled on
that AP would see different results or crash.  So no CPU the OS can run may be
outside SVM.

Phase A enforces the property that matters without seeing the OS's ICR:

* every AP is pre-staged into SVM at driver init (EFER.SVME enabled and read
  back, its own HSAVE and VMCB built and verified);
* at the last firmware point before OS code (the driver's
  `gBS->ExitBootServices` wrapper, after `mOriginalExitBootServices()` returns,
  i.e. after the firmware's own EBS notification and its AP handshake have
  completed), the BSP sends each AP its own INIT-SIPI-SIPI to a stub page
  below 1 MiB.  The vector is the driver's own, so no trap is needed to know
  it;
* the stub enables SVM, programs `VM_HSAVE_PA`, and VMRUNs the AP's VMCB.  The
  guest is real mode at `CR0=0x10` with `vmmcall; hlt` at `CS.base` = the AP's
  code page.  The first entry has VMMCALL intercepted as an in-guest handshake;
  the second has the HLT intercept **clear** and the INIT intercept **armed**,
  so the AP parks halted inside its VMCB;
* an OS INIT to that AP becomes `#VMEXIT(INIT 0x063)`.  The INIT stays
  pending, `#VMEXIT` sets GIF=0, and the stub never executes STGI and never
  calls `SvmDisable()`.  It reads EFER (restored from the HSAVE page with
  SVME still 1), records it, and halts.  Taking the pending INIT would clear
  EFER and reset the core (APM Vol. 2 Table 14-1, section 15.13.4); that is
  the single most dangerous detail of this path;
* the OS's SIPI is dropped: the AP is not in the architectural INIT state, it
  is halted inside a VMCB.  A canary page at a second SIPI vector proves the
  SIPI did not run native code.

## 2. Why the park is at ExitBootServices and not at driver entry

The firmware's own EBS AP handshake (`MpInitChangeApLoopCallback`) sends the
APs an INIT-SIPI and waits for them, and that handshake runs *inside* the
launch guest.  An AP parked before it would swallow the firmware's INIT and
the firmware would wait forever - the failure section 15.12.5 records.  The
pre-staging at driver init is deliberately reversible: the AP's EFER is
restored and `VM_HSAVE_PA` is cleared, so the firmware keeps running that AP
natively until the park.  That part is unchanged and correct.

**Correction: the EBS event queue is LIFO (newest first), not FIFO.**  The
previous revision of this document said a park notification registered after
CpuDxe's would run after it because "edk2 queues same-TPL notifications FIFO".
That is wrong, and it is the exact bug this revision fixes.  `CoreCreateEventEx`
-> `CoreCreateEventInternal` inserts an `EVT_SIGNAL_EXIT_BOOT_SERVICES` event
into `gEventSignalQueue` with `InsertHeadList (&gEventSignalQueue,
&IEvent->SignalLink)` (`MdeModulePkg/Core/Dxe/Event/Event.c:506`), and
`CoreNotifySignalList()` walks from `Head->ForwardLink`
(`Event.c:256-257`) - the head is the **newest** registration.  A driver
notification created after CpuDxe's
therefore runs **before** CpuDxe's handshake, parks the APs, and then the
firmware's INIT is intercepted (`#VMEXIT(INIT 0x63)`) and its SIPI dropped,
so `MpInitChangeApLoopCallback` waits forever.  That was the observed hang.
No ordering of same-TPL registrations in the same event group can put a
notification after CpuDxe's: registering later moves it *earlier*.

Two different EDK II ordering mechanisms are easy to conflate, and conflating
them is what produced the hang.  Both matter:

* **TPL ordering.**  `CoreRestoreTpl()` dispatches the highest pending TPL
  first: `PendingTpl = (UINTN)HighBitSet64 (gEventPending)`
  (`MdeModulePkg/Core/Dxe/Event/Tpl.c:142`) then
  `CoreDispatchEventNotifies (gEfiCurrentTpl)` (`Tpl.c:152`).
  A `TPL_NOTIFY` notification therefore runs before any `TPL_CALLBACK`
  notification regardless of registration order - that is why `TPL_NOTIFY`
  beat `TPL_CALLBACK` in the earlier ReadyToBoot/EBS work.  This is about the
  TPL level, not about when an event was created.
* **Event-queue order within one TPL.**  Newest-first, for the
  `InsertHeadList` reason above.  `CoreDispatchEventNotifies()` then walks the
  per-TPL queue in the order the events were inserted, so the newest
  same-TPL notification runs first.

The park must be *after* CpuDxe's EBS handshake, and the EBS event group
cannot express "after" for a same-group event at all.  So the park is not an
event any more: `Sse42HvExitBootServicesHook()` calls `SvmApParkAfterEbs()`
after `mOriginalExitBootServices (ImageHandle, MapKey)` has returned.  At
that point `CoreExitBootServices()` has already run
`CoreNotifySignalList (&gEfiEventExitBootServicesGuid)`
(`MdeModulePkg/Core/Dxe/DxeMain/DxeMain.c:820`) and the notifications it queued
have been dispatched, CpuDxe's handshake included; control is still inside
the wrapper, as the launch guest, before it returns to the OS loader.  The
call is guarded by `mDeferredLaunchSucceeded`, which is only TRUE after
`VMRUN` returned success, so it runs exactly on the launched BSP and never on
the native fallback.

## 3. The invariant, as enforced in code

`SvmApVerifyLaunchInvariant()` runs in `SvmDeferredLaunch()` after
`SvmPinGuestCpuSet()` and before VMRUN.  It refuses the launch unless:

1. `guest_visible_cpus == 1` and that one entry is the BSP's APIC ID (the pin
   already refuses otherwise, and `SvmPinGuestCpuSet` clears every other MADT
   processor entry);
2. every other CPU the firmware exported through MP services was pre-staged:
   its bit is in `mSvmApStagedMask`, its status record has `Staged = 1`, and
   its stage read back `EFER.SVME = 1`;
3. the machine CPU count is within `SVM_MAX_VCPU` and the stub table.

So the launch-time property is:

```
guest_visible_cpus == {BSP}
every other machine CPU is excluded from the guest's visible set (MADT pin)
and was pre-staged into SVM (VMCB/HSAVE built, SVME verified)
```

The invariant is unchanged in meaning from the notification version: it is a
launch-time property, checked after the MADT pin and before VMRUN.  The park
itself cannot be checked before VMRUN because the firmware handshake must run
first.  If any AP fails to park, `SvmApParkAfterEbs()` calls
`SvmApFailClosed()`, which writes `[AP-FAIL]` to COM2 and halts the guest:
the OS never runs with a native AP beside a virtualized BSP.  The same
function verifies the final state (`SvmApAllParked()` is evidence; the halt
is the enforcement).  `SvmApVerifyLaunchInvariant()` and `SvmApFailClosed()`
keep the same logic and meaning as before this revision; only comments and the
caller of the park changed.

## 4. Evidence (Bochs/OVMF, turion64_tyler, 2 CPUs)

**Environment.**  OVMF `OVMF-ci-launcher.fd`, 4,194,304 B, SHA256
`3E1120FE546620872D8A93D1F97D45B0F4F99DB4771B42AE245AC209DC834759`, built from
this branch tip (`867a446`) with `prepare-ovmf.ps1 -Variant launcher
-SvmLaunch` against edk2 `556dcfb466e9f05affeaff881d738807f8156d3c`.  The
staged `SvmBuildFlags.h` is `SSE42HV_SVM_LAUNCH=1`,
`SSE42HV_SVM_BACKEND=0`; the CI launcher was built with its test-only
`CI_LAUNCHER_AP_PROOF=1` (committed default 0) and its banner names the
commit: `Version 0.59 build 867a446`.  Bochs 3.1, local MSVC build,
`BX_SUPPORT_SVM 1`, `cpu: count=2, model=turion64_tyler`.

**The 2-CPU run, in order.**  COM2 (driver, 0x2F8) first proves the emulator on
both CPUs - `SVM M2: PASS on 2 CPU(s)`, each CPU `exits=3 (ud=2 hlt=1
other=0)`, `popcnt=13`, `crc32=0x92A950E4`, HSAVE `rip/rsp/rax -> 1/1/1` - and
M3a/M3b/M3c/CR policy/MSR-IO policy all pass on the BSP.  It then shows the AP
pre-stage (`CPU1 APIC 1 pre-staged - EFER.SVME=1 read back, VMCB=0x3F92C000
HSAVE=0x3F92D000`), the stub and canary (`0x9D000`, vector `0x9D`; `0x9E000`,
vector `0x9E`), the pin (`MADT enabled=1 (BSP APIC ID 0 ...) disabled 1 AP
entr(ies); the guest will see 1 CPU(s)`), the deferred launch, and then the raw
park handshake:

```
[AP-EBS]
HP[AP-OK]I[AP-INIT-63-SIPIDROP][AP-PARKED][AP-RET]
```

`H` is the stub's first VMRUN / `#VMEXIT(VMMCALL)` handshake; `P` is the second
VMRUN (HLT intercept clear); `[AP-OK]` is the BSP seeing `Parked=1`; `I` is the
stub's `#VMEXIT(INIT)`; `[AP-PARKED]` ends the per-AP loop and `[AP-RET]` is
printed just before `SvmApParkAfterEbs()` returns to the wrapper.  COM1
(launcher, 0x3F8) then continues, after the wrapper returned:

```
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF
CI-LAUNCHER: guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D
CI-LAUNCHER: guest CPUID.1H:ECX=0x00002001 SSE4.2=0
CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the SSE4.2 instructions it executed on that CPU were emulated
CI-LAUNCHER: guest workload done - halting
```

(Full excerpts: [`docs/logs/svm-k8-phase-a-park-com1.txt`](logs/svm-k8-phase-a-park-com1.txt)
and [`docs/logs/svm-k8-phase-a-park-com2.txt`](logs/svm-k8-phase-a-park-com2.txt).)

That is the property this exercise exists for, measured on the same run: the
guest is told it has **one** CPU (`enabled=1 of 2`, APIC ID 1 `D`isabled), the
guest-visible CPUID hides SSE4.2 (`ECX[20]=0`), and on that CPU the two
instructions a K8 does not implement return the architectural answers
(`13`, `0x92A950E4`) - they were intercepted as `#UD` and emulated.  The exit
fingerprint for the run is `SVM M3: payload CPUID.40000000H reached - launch
exits=3905 (cpuid=30 io=3865 msr=10 other=0), io bytes=3865, guest
eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF`.  The rig stopped on the
launcher's completion marker (not a timeout, not an exception); COM1 contains
no `X64 Exception Type`.  The `3905` is a new baseline: it includes the park's
COM2 marker I/O and the post-EBS path, so it is not comparable with the
pre-park `1171 (20/1142/9)`.

**The park disposition, three ways, in the same run.**
`[AP-INIT-63-SIPIDROP]` is not an unconditional string:
`SvmApParkAfterEbs()` checks each condition and calls `SvmApFailClosed()`
(COM2 `[AP-FAIL]`, then `CpuDeadLoop`) if it fails:

1. `Status->ExitCode != SVM_EXIT_INIT` -> fail closed (`SvmAp.c:798`;
   `SVM_EXIT_INIT` is `0x063`, `Svm.h:574`), i.e. the last exit really was
   `#VMEXIT(INIT)`;
2. `Status->EferSvme == 0` -> fail closed (`SvmAp.c:801`), i.e. EFER.SVME was
   still 1 after the exit (GIF=0, no STGI, no `SvmDisable()` on this path);
3. the canary counter changed -> fail closed (`SvmAp.c:811`), i.e. the SIPI to
   the canary vector did not run native code.

The marker at `SvmAp.c:815` is printed only after all three; reaching
`[AP-PARKED]`/`[AP-RET]` and the launcher's COM1 lines therefore proves all
three in this run.  Bochs corroborates the disposition at the model level in
`bochs.log`:

```
04618924936  Deliver INIT IPI        firmware EBS handshake (native AP: "Halting until SIPI")
04622945649  Deliver Start Up IPI    firmware SIPI 8700:00000000
04683989870  Deliver INIT IPI        our park INIT to the AP (native: "Halting until SIPI")
04740997535  Deliver Start Up IPI    stub vector 9D00:00000000
04746705135  Deliver Start Up IPI    second SIPI: "not halted at that time"
04746892678  Deliver INIT IPI        synthetic INIT - NO "Halting until SIPI" after it
04760395472  Deliver Start Up IPI    canary SIPI: "not halted at that time" (dropped)
```

The synthetic INIT is delivered by the APIC but the CPU never enters the
architectural INIT state (no reset, no "Halting until SIPI"): it is halted
inside the VMCB and the delivery becomes the intercept that the stub handles.
The canary SIPI is then dropped - "started up ... but was not halted at that
time" is Bochs declining to start a CPU that is not in INIT state - and the
canary counter stayed unchanged.  The INIT stayed pending with GIF=0 and the
stub never executed STGI, so it was not taken later either.

**Profiles (rebuilt from this tree, `build-profiles.ps1`, RELEASE).**  Shipped
`prod`: **632,000 B**, 80,595 disassembled instructions, **0** SVM
instructions, 0 `vmrun`.  Launch `prod` (`-SvmLaunch`): **710,880 B**, 93,197
instructions, **exactly 8** SVM instructions (3 `vmrun`, plus `vmmcall`,
`vmload`, `vmsave`, `stgi`, `clgi`), 3 `vmrun` - a **+78,880 B** growth over
the shipped image for the AP park path.  The previous revision recorded
710,976 B for the launch image; this build embeds a generated build id
(`867a446`), so the byte count is not a stable fingerprint while the
SVM-instruction count is.  `SSE42HV_SVM_BACKEND` is 0 in both
(the CPU gate line in the run says so).  The blob is `const` data, so
`llvm-objdump -d` does not count its embedded VMRUN bytes; the 8 are the
assembled wrappers.

## 5. Proved vs inferred, model vs silicon

**Proved here (Bochs/OVMF, this run).**  The wrapper returns from the original
`ExitBootServices` before the park; the firmware's EBS AP handshake completes
inside that call; the AP parks in the VMCB; a later synthetic INIT becomes
`#VMEXIT(INIT 0x63)` without resetting the AP; EFER.SVME is still 1 and the
canary SIPI is dropped; the BSP returns from the wrapper, the launcher runs the
guest, sees one CPU, and POPCNT/CRC32 are emulated on it.

**Inferred, not silicon.**  The APM says a pending INIT is taken at the next
STGI and clears EFER, and Bochs models the intercept; no K8 has executed this
path here.  The LIFO event-queue order is a property of the pinned EDK2 tree
(`556dcfb`), not of every firmware.

**What a K8/K10 board must confirm.**
* The INIT intercept really fires on an AP halted in a VMCB, and the pending
  INIT stays held with GIF=0 across a long idle (the long-idle case is the one
  Bochs exercises only for the duration of the run).
* A SIPI to a parked AP is dropped on silicon (the canary).
* `CR0=0x10` real-mode entry works from the AP's reset state on that part.
* The firmware's own EBS AP handshake has completed before its
  `ExitBootServices` returns.  The wrapper makes the park independent of the
  EDK2 event-queue order, but it still assumes the handshake is inside
  `ExitBootServices`; a firmware that defers it to a later notification or a
  timer would park too early.  The first board symptom would be the firmware
  waiting after the park (or `[AP-OK]` never printing).
* The board firmware is not EDK2 here (it is a legacy BIOS on the K8 target):
  the LIFO correction explains the EDK2 rig, not the board's boot path.

## 6. What remains for Phase B

Phase B is the sender side: a virtual x2APIC platform, MSRPM interception of
`WRMSR 0x830`, INIT/SIPI decode, withholding the physical ICR write, and a
real-mode launch at `VV << 12` so the guest can see and start N CPUs.  §17
established that `VV` is not recoverable without that trap, and Phase A
deliberately does not attempt it.
