# ICR capture with a real clock: PAUSE/RDTSC armed between the AP's INIT and the STARTUP sample

**Outcome:** the sender's ICR yields `VV` when a `PAUSE`/`RDTSC` exit lands
inside the STARTUP-to-next-ICR-write window, and the AP then starts at `VV << 12`.

One image carries both back-ends and the CPU gate selects one at runtime from
the CPUID vendor string.  Current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: worktree `tmp/icr-capture/repo` (branch `task/icr-capture`, from the
`task/ap-park-phase-a` tree that added the EBS-wrapper park), scratch `G:\icr-capture`.
Every number below is Bochs/Bochs-SVM, `turion64_tyler`, `ips=1e9`; no K8/K10
board was used.

**One-line answer.**  The sender's ICR is a usable clock only if the VMM gets
an exit *inside* the STARTUP-to-next-ICR-write window.  The implementation:
the first sender `#VMEXIT` after the parked AP reports its intercepted
INIT arms `PAUSE` (bit 23, `0x077`) and `RDTSC` (bit 14, `0x06E`) in the
sender's launch VMCB; the first such exit after the STARTUP store reads
`0xFEE00300`, classifies delivery mode `110b`, takes `Vector[7:0]` as `VV` under
the architectural mask, publishes it to the parked AP and disarms both bits in
the same exit.  The AP's stub then sets `VM_CR.R_INIT`, clears the INIT
intercept and `VMRUN`s: the pending INIT becomes a guest `#SX` whose real-mode
IVT[30] gate is `VV:0000`, so the started guest executes at `VV << 12` exactly
where a physical SIPI would have put it.  `VV` is taken from the exit that
happened *after* the store, not from code that was already running.

The honest limit: **the arm needs a sender exit between the AP's INIT and the
STARTUP**.  The CI launcher supplies it with a COM1 marker (I/O exits); a real
OS supplies it only if its own INIT-to-SIPI path takes an intercepted exit.
With no such exit the capture is a bounded, named miss and the AP stays parked
(one-CPU pin).  The standalone two-VMCB race test (`docs/SVM_ICR_CLOCK.md`,
sibling round) proves the clock half independently: AP INIT exit `0x63` ->
sender `PAUSE` exit `0x77` at RIP `0xA06F` -> ICR `0x609`/`VV=9` -> AP HLT exit
`0x78`, `RAX=0xBEEF`, RIP 3, `CS.Base=0x9000`.

**Follow-up (same day).**  [`SVM_ICR_NMI.md`](SVM_ICR_NMI.md) supplies that
sender exit with an NMI doorbell from the parked AP's INIT handler: measured
`AP 0x63 -> BSP 0x61 -> BSP 0x6E` and the AP at `VV<<12` in the standalone
model and in the product rig.  It is not deterministic on K8/K10 (a real NMI
can coalesce with the doorbell in the one-deep latch and be lost), so this
document's "opportunistic accelerator" verdict is unchanged.

---

## 1. What is armed, where, and when

### The launch VMCB is the sender

The deferred launch virtualizes the BSP (`SvmHost.c:SvmLaunchGuestPrepare`).
Its VMCB intercept set is deliberately small (HLT, SHUTDOWN, I/O, MSR, CPUID,
#UD).  The ICR capture does **not** add PAUSE/RDTSC at launch: that would
intercept every `pause`/`rdtsc` from ExitBootServices through the OS loader,
which is exactly the cost the task warns about.

Instead the dispatcher calls `SvmApIcrMaybeArm()` on every `#VMEXIT`
(`Svm.c:SvmExitDispatch`).  The first exit observed while a parked AP reports
`InitSeen=1`, `Starting=0`, `StartExitCode=0`, `StartTimeout=0` writes both
bits into `Vmcb->Control.Intercept`:

```c
Vmcb->Control.Intercept |= SVM_INTERCEPT_PAUSE | SVM_INTERCEPT_RDTSC;
```

VMRUN reloads the intercept vector, so the next guest entry has both clock
instructions intercepted.  This is the "between the AP's intercepted INIT and
the first sample" point: the AP has already taken the sender's INIT and no
STARTUP has been sampled.  Any intercepted sender exit can be the trigger; the
rig uses a COM1 marker (each byte is an I/O exit) between its INIT and its
STARTUP.  On a real OS the same code would arm on the first I/O/MSR/CPUID exit
the OS takes in that gap; if it takes none, the bound in section 3 refuses.

`PAUSE` and `RDTSC` are both armed because the HAL's counter choice is not the
VMM's to make: Linux `delay_tsc` uses RDTSC and `rep_nop` (PAUSE), the measured
ntoskrnl loop uses RDTSC (`HalpTscQueryCounter`) with a PAUSE every 22
instructions, ReactOS is a pure RDTSC loop.  The `HalpTscQueryCounter` mapping
(the Windows HAL counter pointer -> the RDTSC loop) is **inferred** from the
symbolised disassembly; what is measured here is that the sender's own
PAUSE/RDTSC exits are the clock and that the ICR read at that moment is a
STARTUP.

### The sample: one exit, one ICR read, then disarm

`SvmApIcrHandleIntercept()` (`SvmAp.c`) owns every PAUSE/RDTSC exit while the
capture is armed:

* reads `0xFEE00300`/`0xFEE00310` on the sender (the local APIC page; per-CPU,
  xAPIC MMIO - this backend does not fake x2APIC);
* masks the low word to bits 19:0 and 31:24 and compares only that.  Bochs
  stores reserved bits where silicon reads zero; the mask keeps a model
  artefact out of the classifier.  Bit 12 (delivery status) is read-only and
  ignored;
* accepts only delivery mode `110b` (STARTUP), shorthand `00`, physical
  destination, level/trigger 0, vector non-zero, and a destination equal to a
  parked AP's `ApicId`;
* on success writes `Vv` and `VvValid=1` into that AP's status page with
  `MemoryFence()`, records the exit code/RIP/TSC in the `[AP-ICR-CAPTURE]`
  line, clears PAUSE/RDTSC from the VMCB (the next VMRUN runs without them) and
  returns TRUE.  The dispatcher still executes the intercepted instruction
  architecturally (PAUSE is a hint; RDTSC writes the TSC to EDX:EAX) and
  advances RIP by the decoded length;
* on a non-STARTUP sample: counts it, and on the first one **narrows the
  arming to PAUSE** (`[AP-ICR-NARROW]`).  The reason is measured: the Windows
  pre-SIPI stall is a pure RDTSC loop, and leaving RDTSC armed there would turn
  its 10 ms into an exit storm at ~200 us of host time per Bochs `#VMEXIT`.
  PAUSE stays because the measured post-SIPI loop executes it every 22
  instructions and Linux's `delay_tsc` has it too.  The trade-off is named in
  section 6: a pure-RDTSC HAL (ReactOS) would be missed after the narrowing.

### Why the AP can be started only after the sample

The AP is halted **inside** its VMCB with the INIT intercept armed (the park
is left in that state; the Phase A synthetic INIT is deliberately not sent in
this configuration, because it would consume the one pending INIT and put the
AP in host mode, where a later INIT produces no exit).  An OS INIT therefore
becomes `#VMEXIT(INIT 0x063)`: the stub publishes `InitSeen`, leaves the INIT
pending with GIF=0 and waits, bounded, for `VvValid`.  It cannot start before
`VV` is known: taking the pending INIT without `R_INIT` resets the core, and
with `R_INIT` it jumps wherever the IVT says - which is exactly the vector the
capture supplies.

## 2. Starting the AP at `VV << 12`

After `VvValid` (`SvmApPark.nasm`, regenerated into `SvmApParkBlob.h`):

1. `IVT[30] = VV:0000` in the AP's status page (offset `0x78`; the page is
   also the real-mode IDT, limit `0x3FF`);
2. `VM_CR.R_INIT = 1` (bit 1) so the pending INIT becomes a guest `#SX`
   (vector 30) instead of a reset;
3. INIT intercept off (bit 3), HLT intercept on (bit 24) so the started
   guest's halt comes back as evidence;
4. VMCB `CS.Base = VV << 12`, `CS.Selector = VV << 8`, `RIP = 0`, IDTR base =
   the status page, limit `0x3FF`;
5. `VMRUN`.  The pending INIT is taken immediately (VMRUN sets GIF=1): with
   `R_INIT` set the core delivers `#SX` to the guest, the IVT[30] gate is
   `VV:0000`, and the guest's first instruction is at physical `VV << 12` -
   the same address a real SIPI would have used.

The started guest in the rig is the launcher's own test payload at `0x8F000`
(`mov ax,0x8F00; mov ds,ax; mov byte [0x800],0xA5; mov ax,0xBEEF; hlt`); its
HLT is `#VMEXIT(0x78)` and the stub records `StartExitCode=0x78`,
`StartRax=0xBEEF`, `StartRip=14`, `StartCsBase=0x8F000`.  A real OS trampoline
would run at `VV << 12` instead; that is the receiver-side shape proved by the
`CR0=0x10` VMCB test in `docs/SVM_DESIGN.md` section 17.5 and by the ICR-chain
model.

## 3. The bounds and the named refusal

| bound | value | where |
|---|---|---|
| arm attempts | exactly one per sender (CPU0) | `mSvmApIcrArmedMask` |
| polled clock exits | 64 | `SVM_AP_ICR_MAX_POLLS` |
| capture window | 4,000,000,000 TSC ticks (~2 s at 2 GHz; 1 tick/ns in Bochs) | `SVM_AP_ICR_TSC_WINDOW` |
| AP stub wait for VV | 0x20000000 host-mode pause iterations, then `StartTimeout=1` | `SvmApPark.nasm` |
| RDTSC narrowing | on the first non-STARTUP sample | `SvmApIcrHandleIntercept` |

On either bound the handler writes `[AP-ICR-MISS polls=... icr=...]`, clears
both bits and **never publishes VV**.  The AP is still halted in its VMCB with
the INIT pending; the guest keeps the one-CPU pin; there is no half-started AP.
If the stub's own wait times out, `StartTimeout=1` is evidence and the stub
halts in host mode with the INIT still held.  `SvmApFailClosed` semantics are
unchanged: a **park** failure still halts the guest (`CpuDeadLoop`) rather than
let the OS run beside a native AP.

## 4. The race, closed - what the evidence has to show

The capture is only meaningful if all of these hold in one run:

1. the AP reports `InitSeen` *before* the arm (`[AP-ICR-ARM]` after the AP's
   `I` marker and before the STARTUP store);
2. the arm happens before the STARTUP (`[AP-ICR-ARM]` precedes the launcher's
   STARTUP marker);
3. the sampled exit is a PAUSE/RDTSC exit (`exit=0x77`/`0x6E`, RIP inside the
   launcher's post-SIPI loop), not an exit from code that already read the ICR;
4. the mask/classifier read `0x0000068F` (STARTUP, vector 0x8F) and `VV=0x8F`;
5. no later ICR write intervenes (the launcher has none; its loop only reads
   the marker);
6. the AP then reaches `VV << 12` and its guest writes the marker, which the
   launcher has never written (`AP-start PASS`).

The standalone model round (`docs/SVM_ICR_CLOCK.md`) proves the clock half
without the driver: a two-VMCB test where the sender is a guest with
PAUSE/RDTSC intercepts, the AP is parked, and the host handler reads ICR
`0x609`/`VV=9` on the sender's PAUSE exit at RIP `0xA06F`, then starts the AP
and sees HLT `0x78`, `RAX=0xBEEF`, RIP 3, `CS.Base=0x9000`.  Its measured
controls: HLT-only VMCB = 0 exits in 200 us and a later ICR write `0x45`;
RDTSC-armed = 2 exits in both 200 us and 500 us windows and the same capture.
The unarmed post-SIPI loop has 10,256 PAUSE sites in 200 us.  The standalone
race test is the control for "the exit really is inside the window"; the
product path adds arming, mask, bounds, AP start and fallback.

*(Rig evidence is in section 7; the measured 2-CPU run is 55.8 s.)*

## 5. Cost: what a Bochs `#VMEXIT` does to the rig

A Bochs `#VMEXIT` in this harness costs roughly 200 us of host time, and the
emulated TSC advances at the instruction rate (`ips=1e9`), so the cost model is
brutal: every armed RDTSC in a 10 ms stall would be an exit, and a 10 s AP wait
would be ~2,000 s.  The implementation therefore does **not** arm at launch.  It arms
on the first sender exit after the AP's INIT and disarms in the capture exit
itself:

* before the arm: zero PAUSE/RDTSC exits;
* between the arm and the sample: the launcher's COM1 marker exits (I/O), then
  the post-SIPI loop's first RDTSC - **one** clock exit to the sample in the
  measured run;
* after the sample: zero (the bits are cleared in the same exit);
* if the sample is not a STARTUP: the first one narrows RDTSC off, so a
  pre-SIPI RDTSC loop cannot storm.

The measured wall time of the full 2-CPU run - OVMF boot, driver KAT and
M1/M2/M3 tests, the EBS launch, the AP park, the CI launcher's AP-start arm
and the started AP's guest - is **55.8 s** (`G:\icr-capture\run5`,
`wall=55.8s`, stopped on the launcher's completion marker; the earlier run without the `[AP-START]` report was 52.5 s, the difference is
boot noise).  The capture
itself cost **one** clock exit (`exit=0x6E`, RDTSC) plus the arming I/O exit;
the whole post-INIT window is a few hundred microseconds of emulated time.
For comparison, the task's worst-case estimate for leaving the bits armed
across the 10 s AP wait was ~2,000 s.  If the run had been unusable, the
fallback design is PAUSE-only, which the measured post-SIPI loop supports
(`pause` every 22 instructions); it was not needed.

## 6. Profiles, invariants, and what a K8 board must confirm

### Profiles

Every profile builds the one image with the AMD-V back-end compiled in
unconditionally; the shipped image contains **exactly 8** SVM instructions
(three `vmrun`, plus
`vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) and the VT-x instructions
(`docs/CAPABILITIES.md`).  `-SvmSelftest` changes which tests run, not which
back-end is built.

### Guest-visible CPU count

The pin is unchanged: `SvmPinGuestCpuSet()` leaves exactly one MADT processor
entry enabled (the BSP) and clears every AP entry, and
`SvmApVerifyLaunchInvariant()` still refuses unless `GuestVisibleCpus == 1`
and every other machine CPU was pre-staged.  The AP started here is a
**test guest** the launcher starts while the OS-visible set is one; it is not
advertised to the OS.  The invariant the task asks for - *guest-visible CPUs <=
virtualized CPUs, refused if unprovable* - is therefore preserved exactly, and
the capture can only ever *start* a CPU the guest already cannot see.  Exposing
N CPUs to the OS remains the next round: it needs the MADT decision before the
OS reads it, and a miss at that point could not "fall back" to one CPU.

### Proved vs inferred, model vs silicon

| claim | state |
|---|---|
| ICR at `0xFEE00300` reads back a STARTUP with vector in bits 7:0 | **proved in Bochs** (`docs/SVM_ICR_READBACK.md`) and used here |
| a sender PAUSE/RDTSC exit inside the post-SIPI window reads the STARTUP | **proved in Bochs** by the standalone race test and the launcher run |
| arming on the first sender exit after the AP's INIT is possible | **proved in the rig** (the launcher's marker is that exit) |
| a real OS takes such an exit | **not proved**; Windows' pre-SIPI 10 ms `KeStallExecutionProcessor` is an RDTSC loop, not an I/O exit.  The identified extension is a doorbell (NMI or a controlled IPI) from the AP's INIT exit, or owning the SIPI path (x2APIC/MSRPM) - neither is implemented here |
| the AP's INIT stays pending, GIF=0, no reset | **proved by the APM** (Table 15-12, section 15.13.4) and modelled/accepted by the park |
| `VM_CR.R_INIT` turns the pending INIT into guest `#SX` vector 30 | **proved in Bochs** by the ICR-chain model and the launcher run |
| the `#SX` IVT gate starts the guest at `VV << 12` | **proved in Bochs** (model and the launcher run); not measured on silicon |
| reserved ICR bits are stored in Bochs and zero on silicon | **model fact** (`docs/SVM_ICR_READBACK.md`); the mask is the architectural answer |
| the Windows HAL counter pointer -> `HalpTscQueryCounter` | **inferred** from the symbolised disassembly, not measured on a board |

A K8 board must confirm: (a) the ICR read-back is the last write (AMD does not
promise it; Intel explicitly disclaims it); (b) a STARTUP write generates no
exit and the sender's PAUSE/RDTSC exit happens before the next ICR write in
the real HAL; (c) `VM_CR.R_INIT` + pending INIT + `#SX` really reaches the
IVT gate with the VMCB `CS.Base`/IDTR the code sets; (d) `#VMEXIT` really
clears GIF and holds the INIT across the stub's wait; (e) a SIPI to the
parked AP is dropped (the canary in Phase A; here the AP is in guest HLT, so
the same APIC rule applies).  x2APIC must stay off (a K8 has none) or the
MSRPM path must be used instead.

## 7. Reproduction

```powershell
# one image, both back-ends: every profile contains 8 SVM instructions
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\icr-prod -Profiles prod
# the evidence build: same image, M1..M3c cascade enabled
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\icr-launch -Profiles prod -SvmLaunch

# the 2-CPU firmware: OVMF + Sse42HvDxe + CiLauncher (AP-start test on)
.\.github\scripts\prepare-ovmf.ps1 -EdkRoot <edk2> -RepoRoot . `
    -OutDir out\icr-rig -Variant launcher -SvmLaunch

# run it (Bochs-SVM, 2 CPUs, ips=1e9; COM1 launcher, COM2 driver)
.\tools\icr-capture\run.ps1 -Bochs <bochs-svm.exe> `
    -Firmware out\icr-rig\OVMF-ci-launcher.fd -Out G:\icr-capture\run1
```

The AP park stub is regenerated from source with NASM 3.02 from a copy:

```powershell
python hw\svm\gen_ap_park_blob.py --nasm <copy>\nasm.exe `
    --source hw\svm\SvmApPark.nasm --out hw\svm\SvmApParkBlob.h
```

### The measured 2-CPU run

Firmware: `out/icr-rig/OVMF-ci-launcher.fd` (4,194,304 B), built with
`-SvmLaunch` and the launcher's `CI_LAUNCHER_AP_PROOF=1` (rig-only; the
committed default stays 0).  Bochs: `G:\ap-bringup\bin\bochs-svm.exe` - the
**patched** 16-patch tree with `BX_SUPPORT_SVM=1`.  The unpatched Bochs-SVM
build refuses the driver's VMCB with `VMRUN: VMRUN intercept bit is not set!`
(the harness-fidelity patch is load-bearing); that was the first run's failure
and is worth knowing before blaming the driver.

COM1 (launcher):

```
CI-LAUNCHER: ExitBootServices returned
CI-LAUNCHER: guest CPUID.40000000H eax=0x0000000000060F82 ...
CI-LAUNCHER: guest MADT: enabled=1 of 2 processor entr(ies), bsp_id=0 ids=0E,1D
CI-LAUNCHER: guest CPUID.1H:ECX=0x00002001 SSE4.2=0
CI-LAUNCHER: guest SSE4.2 popcnt(0x12345678)=13 crc32c(0x9ABCDEF0,0x11223344)=0x92A950E4
CI-LAUNCHER: AP proof PASS - guest sees 1 CPU (the virtualized BSP) and the ...
CI-LAUNCHER: AP-start test: parked APIC ID 1, vector 0x8F, target 0x0008F000
CI-LAUNCHER: AP-start test: INIT sent, arming marker before STARTUP
CI-LAUNCHER: AP-start PASS - the captured VV started the parked AP at VV << 12
             and its guest wrote the marker
CI-LAUNCHER: guest workload done - halting
```

COM2 (driver; the park I/O log is capped at 64 exits, then):

```
[AP-EBS]
HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET]
[Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2092
          (cpuid=26 io=2056 msr=10 other=0), io bytes=2056 ...
I
[AP-ICR-ARM]SX
[AP-ICR-CAPTURE] icr=0x0100068F vv=0x0000008F exit=0x0000006E rip=0x3ED99921
                 tsc=0x1DA0DC77
[AP-START] vv=0x0000008F exit=0x00000078 rax=0x0000BEEF rip=0x0000000D
           csbase=0x0008F000
```

Reading the sequence:

* `I` is the parked AP's stub after `#VMEXIT(INIT)`: the AP took the
  launcher's INIT and is spinning for `VvValid`.
* `[AP-ICR-ARM]` is the sender arming PAUSE and RDTSC on an I/O exit
  *after* that INIT and *before* the STARTUP.
* `S` then `X` are the stub's start VMRUN and the started guest's exit: the
  AP really entered at `VV << 12` and left through an intercept.
* `[AP-ICR-CAPTURE] icr=0x0100068F` is the architectural decode: low word
  `0x068F` = delivery `110b`, vector `0x8F`; high byte `0x01` = destination
  APIC ID 1.  `exit=0x6E` is RDTSC - the sample came from a clock exit, not
  from code that read the ICR itself.  RIP `0x3ED99921` is in the launcher's
  post-SIPI loop.
* `[AP-START] exit=0x78 rax=0xBEEF rip=0x0D csbase=0x8F000` is the started
  AP's own record: HLT exit, the payload's AX, the HLT's offset 13, and
  `CS.Base = VV << 12`.  The guest really ran at the captured vector.
* the launcher's PASS is based on the `0xA5` byte at `0x8F800`, which only the
  AP's payload writes; the launcher writes it to zero before the test and
  never writes the value.

The APIC ID in the hint is **1**, while the guest MADT reports `0E,1D`
(14/29): the launcher reads the parked AP's ID from a hint page the driver
publishes after the park (the same MP-services value the park's own SIPI used)
instead of trusting the firmware's MADT encoding.  That is a rig detail, not
a product dependency; a real OS would use whatever ID its APIC page uses.

**The wall-time number.**  `wall=55.8 s` for the whole run (the runner stops
on the launcher's completion marker).  The capture window itself is the
launcher's 10 ms INIT delay plus the 200 us deassert delay and the POST-SIPI
loop - a fraction of the run.  One clock exit was enough.

## History notes

* The capture work (2026-12-10) ran on branch `task/icr-capture`, based on
  `task/ap-park-phase-a` `867a446` (the EBS-wrapper park).
* The standalone race test was the control for "the exit really is inside the
  window"; the product path (arming, mask, bounds, AP start, fallback) was
  added after it.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | baf9db4 | svm: arm the ICR capture with an NMI doorbell and forward real NMIs once |
| 2026-12-10 | 48084e0 | svm: capture VV from the sender's ICR on a PAUSE/RDTSC clock, start the parked AP at VV<<12 |
