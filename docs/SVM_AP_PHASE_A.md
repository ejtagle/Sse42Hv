# Phase A: every AP under SVM before the OS runs

**Status.** Implemented in `hw/svm/SvmAp.c`, staged by
`SvmApPrepareLaunch()` from `SvmArmDeferredLaunch()` and entered from an
`EVT_SIGNAL_EXIT_BOOT_SERVICES` notification.  The proof is Bochs/OVMF only;
no K8/K10 board has run it.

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
* at the last firmware point before OS code (the `ExitBootServices`
  notification, after the firmware's own AP handshake), the BSP sends each AP
  its own INIT-SIPI-SIPI to a stub page below 1 MiB.  The vector is the
  driver's own, so no trap is needed to know it;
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
natively until the park.

The park notification is registered after CpuDxe's own
`EVT_SIGNAL_EXIT_BOOT_SERVICES` event.  edk2 queues same-TPL notifications
FIFO, so the firmware handshake completes first and the park runs immediately
after it, still inside `ExitBootServices` and before any OS code.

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

The park itself cannot be checked before VMRUN because the firmware handshake
must run first.  If any AP fails to park, `SvmApEbsNotify()` calls
`CpuDeadLoop()` inside the guest: the OS never runs with a native AP beside a
virtualized BSP.  The same notification verifies the final state
(`SvmApAllParked()` is evidence; the halt is the enforcement).

## 4. Evidence (Bochs/OVMF, turion64_tyler, 2 CPUs)

**What the 2-CPU run proves.**  The driver log (`docs/logs`-style COM2 capture)
has, in order: `SVM AP: CPU1 APIC 1 pre-staged - EFER.SVME=1 read back`, the stub
and canary pages at `0x9D000`/`0x9E000`, the pin line `MADT enabled=1 (BSP APIC
ID 0 ...) disabled 1 AP entr(ies); the guest will see 1 CPU(s)`, and then the raw
AP markers

```
HP[AP-OK]I[AP-INIT-63-SIPIDROP][AP-PARKED]
```

`H` is the stub's first VMRUN / `#VMEXIT(VMMCALL)` handshake; `P` is the second
VMRUN (HLT intercept clear); `[AP-OK]` is the BSP seeing `Parked=1`; `I` is the
stub's `#VMEXIT(INIT)`; `[AP-INIT-63-SIPIDROP]` is printed only after the BSP
checked `ExitCode == 0x63`, `EFER.SVME != 0`, and the canary counter unchanged,
so the synthetic INIT was intercepted, the INIT stayed pending with GIF=0, and
the canary SIPI was dropped; `[AP-PARKED]` is the end of the notification.

M2 passes on **both** CPUs before the park (2 `#UD` exits per CPU, guest read
POPCNT=13 / CRC32=0x92A950E4), so every CPU this backend virtualizes has run the
emulator.  M3a/M3b/M3c/EVENTINJ/decode/identity-map also pass on the BSP.

**Gap in this round.**  After `[AP-PARKED]` the BSP did not reach the CI
launcher's COM1 marker; the Bochs process exited after the canary SIPI.  The
park and the synthetic-INIT disposition are proved, but the guest's post-park
handoff to the OS (and therefore the guest-side one-CPU / `#UD` proof in the
same run) was **not** re-established.  The pre-launch M2/M3 and pin results are
unchanged.  A 1-CPU run refuses at the CPU gate (the backend is still
`SSE42HV_SVM_BACKEND=0`), so it does not exercise the launch either.

**Profiles.**  Shipped `prod`: 632,000 B, **0** SVM instructions, 0 `vmrun`.
Launch `prod` (`-SvmLaunch`): 710,976 B, **exactly 8** SVM instructions, 3
`vmrun` - a **+78,976 B** growth over the shipped image for the AP park path.
The blob is `const` data, so `llvm-objdump -d` does not count its embedded
VMRUN bytes.

## 5. Proved vs inferred, model vs silicon

* Bochs proves the mechanism; it does not prove silicon.  In particular the
  APM says a pending INIT is taken at the next STGI and clears EFER, and Bochs
  models that, but no K8 has executed this path here.
* The APM and KVM agree that a SIPI outside INIT state is dropped; Bochs
  models it.  The canary is the model-level proof.
* The firmware EBS handshake completing before the park is measured in Bochs;
  another firmware may order its notifications differently.
* A K8 board must confirm: INIT intercept really fires on an AP halted in a
  VMCB; the pending INIT stays held with GIF=0 across a long idle; a SIPI is
  dropped; `CR0=0x10` real-mode entry works from the AP's reset state; and the
  firmware's EBS notification order.

## 6. What remains for Phase B

Phase B is the sender side: a virtual x2APIC platform, MSRPM interception of
`WRMSR 0x830`, INIT/SIPI decode, withholding the physical ICR write, and a
real-mode launch at `VV << 12` so the guest can see and start N CPUs.  §17
established that `VV` is not recoverable without that trap, and Phase A
deliberately does not attempt it.
