# Phase A: every AP under SVM before the OS runs

> **Outcome:** Phase A is implemented and proved in Bochs/OVMF (no K8/K10 board
> has run it): every AP is pre-staged into SVM at driver init and parked in its
> own VMCB after the firmware's EBS AP handshake.  Phase B - starting the guest's
> APs at `VV << 12` - is implemented in [`SVM_AP_START.md`](SVM_AP_START.md).
> One image carries both back-ends and the CPU gate selects one at runtime from
> the CPUID vendor string; current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Implemented in `hw/svm/SvmAp.c`, staged by
`SvmApPrepareLaunch()` from `SvmArmDeferredLaunch()` and run from the driver's
`gBS->ExitBootServices` wrapper, after the original `ExitBootServices`
returns.

This is Phase A of the OS-facing AP path.  Phase B - learning the guest's
SIPI vector so guest APs can be *started* at `VV << 12` and the guest can see
N CPUs - is implemented in [`SVM_AP_START.md`](SVM_AP_START.md).  Within Phase
A no APIC page is trapped, no ICR write is intercepted, and no x2APIC platform
is faked.  Within Phase A the guest sees one CPU (the virtualized BSP) through
the MADT pin; that is already sound and already shipped.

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

**The EBS event queue is LIFO (newest first), not FIFO.**  `CoreCreateEventEx`
-> `CoreCreateEventInternal` inserts an `EVT_SIGNAL_EXIT_BOOT_SERVICES` event
into `gEventSignalQueue` with `InsertHeadList (&gEventSignalQueue,
&IEvent->SignalLink)` (`MdeModulePkg/Core/Dxe/Event/Event.c:506`), and
`CoreNotifySignalList()` walks from `Head->ForwardLink`
(`Event.c:256-257`) - the head is the **newest** registration.  A driver
notification created after CpuDxe's
therefore runs **before** CpuDxe's handshake, parks the APs, and then the
firmware's INIT is intercepted (`#VMEXIT(INIT 0x63)`) and its SIPI dropped,
so `MpInitChangeApLoopCallback` waits forever - that was the observed hang.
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

The invariant is a launch-time property, checked after the MADT pin and before
VMRUN.  The park
itself cannot be checked before VMRUN because the firmware handshake must run
first.  If any AP fails to park, `SvmApParkAfterEbs()` calls
`SvmApFailClosed()`, which writes `[AP-FAIL]` to COM2 and halts the guest:
the OS never runs with a native AP beside a virtualized BSP.  The same
function verifies the final state (`SvmApAllParked()` is evidence; the halt
is the enforcement).  `SvmApVerifyLaunchInvariant()` and `SvmApFailClosed()`
keep the same logic and meaning as in the notification version; only comments
and the caller of the park changed.

## 4. Evidence (Bochs/OVMF, turion64_tyler, 2 CPUs)

**Environment.**  OVMF `OVMF-ci-launcher.fd`, 4,194,304 B, SHA256
`425AF37362E742C0F90CBF895ACF44557D0BD6836B1EA047B0717F5CCD98AE97`, built from
this branch tip (the tree that also carries the derived stub placement) with
`prepare-ovmf.ps1 -Variant launcher -SvmLaunch` against edk2
at the pinned revision (recorded in History notes).  The
build contains the AMD-V back-end (compiled in unconditionally); the CI
launcher was built
with its test-only
`CI_LAUNCHER_AP_PROOF=1` (committed default 0).  Bochs 3.1, local MSVC build,
`BX_SUPPORT_SVM 1`, `cpu: count=2, model=turion64_tyler`.  The committed logs
record the validated run with the fixed stub at `0x9D000` (firmware fingerprint
`fd` `3E1120FE...834759`) in
[`docs/logs/svm-k8-phase-a-park-com1.txt`](logs/svm-k8-phase-a-park-com1.txt)
and [`docs/logs/svm-k8-phase-a-park-com2.txt`](logs/svm-k8-phase-a-park-com2.txt);
the excerpts below and the new log files are the run with the derived placement.

**The 2-CPU run, in order.**  COM2 (driver, 0x2F8) first proves the emulator on
both CPUs - `SVM M2: PASS on 2 CPU(s)`, each CPU `exits=3 (ud=2 hlt=1
other=0)`, `popcnt=13`, `crc32=0x92A950E4`, HSAVE `rip/rsp/rax -> 1/1/1` - and
M3a/M3b/M3c/CR policy/MSR-IO policy all pass on the BSP.  It then shows the AP
pre-stage (`CPU1 APIC 1 pre-staged - EFER.SVME=1 read back, VMCB=0x3F92C000
HSAVE=0x3F92D000`), the derived stub and canary (`0x9E000`, vector `0x9E`;
`0x9F000`, vector `0x9F`), the pin (`MADT enabled=1 (BSP APIC ID 0 ...) disabled
1 AP entr(ies); the guest will see 1 CPU(s)`), the deferred launch, and then the
raw park handshake:

```
[AP-EBS]
HP[AP-OK]I[AP-INIT-63-SIPIDROP][AP-PARKED][AP-RET]
```

`H` is the stub's first VMRUN / `#VMEXIT(VMMCALL)` handshake; `P` is the second
VMRUN (HLT intercept clear); `[AP-OK]` is the BSP seeing `Parked=1`; `I` is the
stub's `#VMEXIT(INIT)`; `[AP-PARKED]` ends the per-AP loop and `[AP-RET]` is
printed just before `SvmApParkAfterEbs()` returns to the wrapper.  The
loader's own COM1 capture then shows the ordering on one stream - the firmware
handshake's completion line, the park's raw `[AP-PARKED]` marker, and only then
the loader's first post-EBS line:

```
CI-LAUNCHER: ReadyToBoot - calling ExitBootServices (this triggers VMLAUNCH)
MpInitChangeApLoopCallback() done!
[AP-PARKED]
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ebx=0x0000000000010800 ecx=0x0000000000002001 edx=0x000000001789FBFF
CI-LAUNCHER: guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D
CI-LAUNCHER: guest CPUID.1H:ECX=0x00002001 SSE4.2=0
CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the SSE4.2 instructions it executed on that CPU were emulated
CI-LAUNCHER: guest workload done - halting
```

(Full excerpts: [`docs/logs/svm-ap-park-placement-com1.txt`](logs/svm-ap-park-placement-com1.txt)
and [`docs/logs/svm-ap-park-placement-com2.txt`](logs/svm-ap-park-placement-com2.txt).)

That is the property this exercise exists for, measured on the same run: the
guest is told it has **one** CPU (`enabled=1 of 2`, APIC ID 1 `D`isabled), the
guest-visible CPUID hides SSE4.2 (`ECX[20]=0`), and on that CPU the two
instructions a K8 does not implement return the architectural answers
(`13`, `0x92A950E4`) - they were intercepted as `#UD` and emulated.  The exit
fingerprint for the run is `SVM M3: payload CPUID.40000000H reached - launch
exits=4377 (cpuid=30 io=4337 msr=10 other=0), io bytes=4337, guest
eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF`.  The rig stopped on the
launcher's completion marker (not a timeout, not an exception); COM1 contains
no `X64 Exception Type`.  The `4377` is a new baseline: it includes the park's
COM2 marker I/O and the raw `[AP-PARKED]` COM1 marker written before returning
to the loader, so it is not comparable with the pre-park `1171 (20/1142/9)`.

**Stub placement: the EBDA measurement, and the rule used.**  The two pages are
derived from the EBDA and the memory map, never hard-coded.  The firmware's own
BDA was measured in the run:
`BDA[0x40E] = 0x0000` and `BDA[0x413] = 0`, i.e. this OVMF publishes **no EBDA**
at all - and even the conventional `0x9FC00` base would not have overlapped
`0x9D000..0x9EFFF`.  The shipped loader's low-memory image and its boot page
table at `0x93000..0x99000` occupy `0x73000..0x99000` and did not overlap
either; the firmware's own AP wake-up buffers (PEI `0x9F000`, DXE `0x87000`,
from the COM1 `AP Vector` lines) do not overlap the old or the new pages.  So
the EBDA was **not** the cause of the post-park stop; the EBS event-queue order
was (§2).

The placement rule is:

* the SIPI vector is `page >> 12`, so both pages stay below `0xA0000` (the
  VGA/ROM hole) and the stub page is real-mode reachable;
* if `BDA[0x40E]` names a plausible EBDA (`>= 0x80000`), the ceiling is that
  base rounded **down** to a page, because a page that merely contains the
  base already overlaps the EBDA; `BDA[0x413]` (base memory in KiB) can only
  lower it further;
* the first 64 KiB (IVT/BDA/real-mode scratch) are never used;
* `0x73000..0x99000` (the shipped loader image and its boot page table) is
  never used;
* among the pages the UEFI memory map still calls `EfiConventionalMemory`
  below that ceiling, the **highest** pair of consecutive pages is reserved
  with `AllocateAddress`, so the address the log prints is exactly the address
  the stub uses.

On this rig that rule chose `0x9E000` (stub, SIPI vector 0x9E) and `0x9F000`
(canary, vector 0x9F).  The log line reports the measured EBDA base, the BDA
memory size, the ceiling, the excluded loader window and both pages:

```
[Sse42Hv] SVM AP: low memory - EBDA base 0x0 (BDA 0x40E=0x0000, BDA 0x413=0 KiB),
usable ceiling 0xA0000; loader image/page tables 0x73000..0x99000 excluded;
park stub at 0x9E000 (SIPI vector 0x9E), canary at 0x9F000 (SIPI vector 0x9F), ...
```

**The park disposition, three ways, in the same run.**
`[AP-INIT-63-SIPIDROP]` is not an unconditional string:
`SvmApParkAfterEbs()` checks each condition and calls `SvmApFailClosed()`
(COM2 `[AP-FAIL]`, then `CpuDeadLoop`) if it fails:

1. `Status->ExitCode != SVM_EXIT_INIT` -> fail closed (`SvmAp.c:1005`;
   `SVM_EXIT_INIT` is `0x063`, `Svm.h:574`), i.e. the last exit really was
   `#VMEXIT(INIT)`;
2. `Status->EferSvme == 0` -> fail closed (`SvmAp.c:1008`), i.e. EFER.SVME was
   still 1 after the exit (GIF=0, no STGI, no `SvmDisable()` on this path);
3. the canary counter changed -> fail closed (`SvmAp.c:1018`), i.e. the SIPI to
   the canary vector did not run native code.

The marker at `SvmAp.c:1025` is printed only after all three; reaching
`[AP-PARKED]`/`[AP-RET]` and the launcher's COM1 lines therefore proves all
three in this run.  Why the drop is the architecture's answer and not an SVM
workaround: there is no STARTUP/SIPI intercept, no SIPI vector in `EXITINFO1`
and no `WAIT_FOR_SIPI` state to park in, so once the INIT is held pending the
follow-up SIPI must be dropped (`docs/SVM_DESIGN.md` section 16.1.6).  Bochs
corroborates the disposition at the model level in `bochs.log`:

```
04622763520  Deliver INIT IPI        firmware EBS handshake (native AP: "Halting until SIPI")
04626784301  Deliver Start Up IPI    firmware SIPI 8700:00000000
04687828579  Deliver INIT IPI        our park INIT to the AP (native: "Halting until SIPI")
04744836196  Deliver Start Up IPI    stub vector 9E00:00000000
04750543748  Deliver Start Up IPI    second SIPI: "not halted at that time"
04750731309  Deliver INIT IPI        synthetic INIT - NO "Halting until SIPI" after it
04764234099  Deliver Start Up IPI    canary SIPI: "not halted at that time" (dropped)
```

The synthetic INIT is delivered by the APIC but the CPU never enters the
architectural INIT state (no reset, no "Halting until SIPI"): it is halted
inside the VMCB and the delivery becomes the intercept that the stub handles.
The canary SIPI is then dropped - "started up ... but was not halted at that
time" is Bochs declining to start a CPU that is not in INIT state - and the
canary counter stayed unchanged.  The INIT stayed pending with GIF=0 and the
stub never executed STGI, so it was not taken later either.

**Profiles (rebuilt from this tree, `build-profiles.ps1`, RELEASE).**  Shipped
`prod`: **632,000 B**, **0** SVM instructions, 0 `vmrun`.  Launch `prod`
(`-SvmLaunch`): **711,744 B**, **exactly 8** SVM instructions (3 `vmrun`, plus
`vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`), 3 `vmrun` - a **+79,744 B**
growth over the shipped image for the AP park path and the derived placement.
The previous revision recorded 710,880 B for the launch image; the build embeds
a generated build id, so the byte count is not a stable fingerprint while the
SVM-instruction count is.  The blob is `const` data, so `llvm-objdump -d` does
not count its embedded VMRUN bytes; the 8 are the assembled wrappers.

## 5. Proved vs inferred, model vs silicon

**Proved here (Bochs/OVMF, this run).**  The wrapper returns from the original
`ExitBootServices` before the park; the firmware's EBS AP handshake completes
inside that call; the AP parks in the VMCB; a later synthetic INIT becomes
`#VMEXIT(INIT 0x63)` without resetting the AP; EFER.SVME is still 1 and the
canary SIPI is dropped; the BSP returns from the wrapper, the launcher runs the
guest, sees one CPU, and POPCNT/CRC32 are emulated on it.  The stub and canary
pages were also derived from the measured BDA and the firmware memory map with
no EBDA and no loader-window overlap (the old hard-coded pages were already
clear of both).

**Inferred, not silicon.**  The APM says a pending INIT is taken at the next
STGI and clears EFER, and Bochs models the intercept; no K8 has executed this
path here.  The LIFO event-queue order is a property of the pinned EDK2 tree
(revision recorded in History notes), not of every firmware.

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
* `BDA[0x40E]` really names that board's EBDA (or is 0), and the pages the
  UEFI memory map calls free below it are free on that board too; the derived
   placement rule assumes no other low-memory owner outside the map.
* The board firmware is not EDK2 here (it is a legacy BIOS on the K8 target):
  the LIFO ordering explains the EDK2 rig, not the board's boot path.

## 6. Phase B: what it adds

Phase B is the sender side: a virtual x2APIC platform, MSRPM interception of
`WRMSR 0x830`, INIT/SIPI decode, withholding the physical ICR write, and a
real-mode launch at `VV << 12` so the guest can see and start N CPUs.  §17
established that `VV` is not recoverable without that trap, and Phase A
deliberately does not attempt it.

## History notes

* The OVMF environment was built against edk2
  `556dcfb466e9f05affeaff881d738807f8156d3c`; the LIFO event-queue order is a
  property of that pinned tree.
* The park revision kept `SvmApVerifyLaunchInvariant()` and `SvmApFailClosed()`
  unchanged in logic and meaning from the notification version; only comments
  and the caller of the park changed.
* The first validated post-fix run was on branch tip `867a446` with the fixed
  stub at `0x9D000`, firmware `fd` `3E1120FE...834759`; it is kept in
  `docs/logs/svm-k8-phase-a-park-com1.txt` and `-com2.txt`.  The run with the
  derived stub placement (`0x9E000`) is the one excerpted in the body.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-10 | fae0b36 | docs(svm): correct the intercept-word numbering and record why there is no STARTUP exit |
| 2026-12-10 | 9730062 | svm: derive the AP park stub pages from the EBDA and the memory map |
| 2026-12-10 | 2008ea7 | docs(svm): cite the exact EDK2 lines for the LIFO and TPL claims |
| 2026-12-10 | 9a0586d | docs(svm): correct the EBS ordering claim; record the Phase A park run |
| 2026-12-10 | 01ad070 | docs(svm): record the Phase A proof and the post-park gap |
| 2026-12-10 | f22f710 | svm: pre-stage every AP into SVM and park it before OS code |
