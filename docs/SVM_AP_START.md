# Starting an OS's AP under SVM

> **Outcome:** the OS's own AP starts under SVM - two-CPU Linux 6.10.14 in Bochs
> (`turion64_tyler`; the kernel reports `smp: Brought up 1 node, 2 CPUs` and the
> guest `online=[0-1]`); no AMD board has run it.  Implemented in
> `hw/svm/SvmAp.c`, `hw/svm/SvmApPark.nasm` and the AP branch of
> `SvmExitDispatch()` (`hw/svm/Svm.c`); this completes the Phase B that
> [`SVM_AP_PHASE_A.md`](SVM_AP_PHASE_A.md) described, and it is what the
> `boot-linux-amd` / `boot-linux-amd-s3` arms assert.

## 1. The gap this closes

Phase A parked every AP in its own VMCB and pinned the guest's MADT to the BSP
(`EXPECT_CPUS=1` on the AMD arms).  Nothing was wrong with that - a guest cannot
start a CPU it cannot see - but it meant the OS ran on one CPU while the VT-x
backend ran it on two.  A two-CPU AMD boot needs three things Phase A did not
have:

1. a guest-visible CPU set that includes the APs;
2. a way for the *sender* to learn the OS's SIPI vector `VV`, since SVM has no
   SIPI intercept;
3. a way for the *receiver* to run at `VV << 12` **and stay a guest** - the
   blocked half: the parked stub could `VMRUN` the AP once, but the started
   guest's first intercept ended the run, so a real OS AP (kernel code, its own
   page tables, MSRs, idle HLTs) had nowhere to go.

(2) is provided by the VV cascade (`docs/SVM_AP_CASCADE.md`): it resolves the
vector by scanning the guest's own real-mode trampoline, reusing a boot cache,
or sampling the sender's ICR on a PAUSE/RDTSC window forced by the AP's NMI
doorbell.  (1) and (3) are this arm.

## 2. The design

### 2.1 The CPU set: advertise exactly what is pre-staged

`SvmApGuestCpuSet()` answers with the BSP and every AP that was pre-staged into
SVM at driver entry (its VMCB/HSAVE built, `EFER.SVME` verified, its parameter
table slot installed).  `SvmPinGuestCpuSet()` (`hw/svm/SvmHost.c`) then rewrites
the firmware's MADT: those APIC IDs are left enabled, every other processor
entry is disabled, the checksum is repaired, and the launch refuses unless the
MADT enables exactly as many entries as the set has.  With the AP machinery
unavailable (no MP services, an AP that failed staging) the set is the BSP alone
and the old one-CPU pin applies; the property is "every CPU the guest can see is
one this VMM runs", never "the guest sees one CPU".

`SvmApVerifyLaunchInvariant(GuestVisibleCpus)` demands the visible count equal
the set's count and re-checks every AP's staged bit, so a MADT the pin could not
account for still refuses the launch.

### 2.2 The receiver: the stub hands the CPU to the VMM's 64-bit host loop

VT-x names `HOST_RIP`/`HOST_RSP`/`HOST_CR3` in the VMCS, so an AP's VM exit
returns to the VMM's own trampoline and the resume loop is automatic.  An SVM
`VMRUN` saves whatever context executed it, so on the AMD side the AP has to
*construct* the VMM host context before the guest loop can start.  That is what
`hw/svm/SvmApPark.nasm` does after the AP's first intercepted INIT:

```
real mode entry -> 32-bit protected mode -> VMCALL handshake -> park in HLT
   #VMEXIT(INIT 0x63)  (the OS's INIT; INIT stays pending, GIF=0)
       publish ExitCode / InitSeen / EFER.SVME
       install the identity CR3, CR4.PAE|OSFXSR|OSXMMEXCPT, EFER.LME, CR0.PG|PE
       load the 64-bit GDT and far-jump to the 64-bit block in the same page
       64-bit block: RSP = this CPU's host stack, call SvmApGuestEntry(EntryPa)
```

The parameter table slot (`SVM_AP_PARK_ENTRY`) carries the values the trampoline
cannot know: the identity PML4, the host stack top, the address of
`SvmApGuestEntry` **in the relocated copy** (so an AP's exits are dispatched by
the same code as the BSP's, after `ExitBootServices`), and the slot's own
physical address - which is how the C side identifies the CPU from an artefact
it can verify rather than from a guest-writable APIC ID.

From there the AP's state machine is the BSP's, not a second one:

```
  [AP-RUN]     SvmApGuestEntry: wait for VV (bounded, doorbell), build the start VMCB
  [AP-START]   VMRUN: pending INIT -> VM_CR.R_INIT -> #SX -> IVT[30] = VV:0000
               AsmSvmRunLoop(): the BSP's spill/dispatch/resume loop, CpuIndex = AP
  [AP-REPARK]  a later INIT exits as 0x63; the dispatcher sets ApReparkRequested,
               the loop waits for the next VV and starts again at it
  [AP-STOP]    any other unhandled exit: the AP is left halted, named
```

The AP's first exits are recorded in its status page (`SvmApTraceExit`) and
printed by the **sender's** exit path (`[AP-EXIT]`), because the AP and the BSP
share one UART and the AP's own bytes are measurably lost under the BSP's DEBUG
stream.

### 2.3 The start state is the architecture's SIPI reset state

`SvmApBuildStartVmcb()` builds the VMCB the OS's STARTUP would have produced, so
on AMD the AP executes the OS's *real* trampoline - no interpreter, which is the
difference from the VT-x side (`hw/guest/Sipi.c` needs the VM86 machinery
because an unrestricted-guest-less VMCS cannot enter `CR0.PE=0`; a VMCB can):

| state | value |
|---|---|
| `CS.selector` / `CS.base` | `VV << 8` / `VV << 12`, 16-bit code, limit `0xFFFF` |
| `DS/ES/SS/FS/GS` | selector 0, base 0, limit `0xFFFF`, 16-bit data |
| `CR0` | `0x60000010` (ET, CD, NW; PE=0, PG=0) |
| `CR3` / `CR4` | 0 / 0 |
| `EFER` | `SVME` only (LME=0, LMA=0) |
| `RFLAGS`, `RIP`, `RSP` | `2` (IF=0, VM=0), `0`, `0xFFFE` |
| `GDTR` / `IDTR` | base 0, limit `0xFFFF` / the status page, limit `0x3FF` |
| `TR` | a zeroed busy-TSS image in the per-CPU spare page |
| intercepts | I/O, MSR, CPUID, HLT, SHUTDOWN, `#UD`; INIT is **clear** on this entry |

Two details are the whole trick:

* **The pending INIT is disposed of by the architecture, not by us.**  With
  `VM_CR.R_INIT` set (bit 1) an INIT that is not intercepted becomes a guest
  `#SX` (vector 30) instead of a core reset, and the *real-mode* vector table is
  reached through the IDTR - so `IVT[30] = VV:0000` and the first instruction
  the started guest executes is the SIPI vector's entry point.  Taking the INIT
  for real would clear `EFER.SVME` and reset the core (APM Vol. 2 Table 14-1,
  section 15.13.4).
* **The INIT intercept is clear on that entry and armed on the first exit.**
  With it set, `VMRUN` would immediately `#VMEXIT(INIT)` again instead of
  delivering the `#SX` - an endless re-park.  Every later exit re-arms it
  (`SvmExitDispatch`, the `ApGuestActive` branch), so the next INIT re-parks the
  AP as it must.

### 2.4 The doorbell samples the ICR directly

The sender's ICR cannot be trapped on a K8 (no NPT, so no MMIO intercept), so
the vector is learned when the sender takes an exit.  With an AP's INIT landing
milliseconds before its STARTUP, the old PAUSE/RDTSC window is the wrong tool on
a real OS: a 10 ms `udelay` is hundreds of thousands of PAUSE exits.  So the AP
rings the sender's NMI doorbell again and again, bounded, and at each ring the
sender's host reads the ICR once (`SvmApSampleIcr`): one host read per
millisecond-scale ring instead of a PAUSE storm, and the scan tier still runs
first.  The clock capture is kept as the fallback for a sender whose NMI gate is
not available, and is never armed when the doorbell is (a named miss there would
suppress the doorbell's own samples).

A resolution is *stamped into every AP's status page*, not just the AP whose
INIT triggered it: the OS's trampoline does not move during a boot, so a second
bring-up of the same AP (or the next AP) needs neither the ICR nor the doorbell.
The NMI intercept itself is never dropped: it stays armed for the guest's whole
life, so a ring in flight at resolution time is consumed in the host rather than
delivered to the guest (dropping it bugchecks the WinPE AMD-V guest with
`NMI_HARDWARE_FAILURE`; the marker is `[AP-VV-DB] keep`).

## 3. What was measured

The local reproduction of the `boot-linux-amd` arm (OVMF `linuxlegacy` shape
built from this branch, the pinned Bochs with the seventeen-patch harness series, `turion64_tyler`, 2 vCPUs,
`guest-normal.bin`) reaches, end to end:

```
[Sse42Hv] SVM: guest CPU pin - MADT enabled=2 of 2 virtualized CPU(s) ...
[Sse42Hv] SVM AP invariant: launch allowed - guest_visible=2 ...
HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET]...
[AP-VV] source=Scan origin=Scan vv=0x00000097 ap=0x00000001 ...
[AP-VV-DB] keep resolved=0x00000002 cpus=0x00000002
[AP-START] cpu=0x00000001 vv=0x00000097 csbase=0x00097000 starts=0x00000001
[AP-VECTOR] vv=0x00000097 0xFA 0x0F 0x09 0xEA 0x08 0x10 0x00 0x96
[AP-EXIT] #1 code=0x00000072 rip=0x00001076 cs=0x00096000 ...
   (16 recorded exits)
smp: Bringing up secondary CPUs ...
smp: Brought up 1 node, 2 CPUs
GUEST: cpuinfo processors=2
GUEST: online=[0-1]
GUEST: SMP-OK
GUEST: DONE
```

The NMI intercept stays armed and the line reads `[AP-VV-DB] keep`; the
committed capture retains the earlier `drop` form (see History notes and
`docs/SVM_ICR_NMI.md`).

The committed capture is `docs/logs/svm-ap-start-2cpu.txt` (with the pre-fix counterfactual), and `docs/logs/svm-ap-s3-2cpu.txt` is the S3 cycle.  `[AP-VECTOR]` is Linux's `trampoline_start` byte for byte (`cli; wbinvd; ljmpw
$0x9600,$0x1008`), so the scan's vector and the state the AP starts in agree
with the OS's own image.

## 4. The four defects this arm found

None of them is visible on a one-CPU guest, and each was diagnosed from the
markers above:

1. **`MSR_IA32_APICBASE.BSP` was dropped from the guest's view.**  The SVM MSR
   policy stored the guest's write to `0x1B` verbatim, so firmware that wrote
   the base without bit 8 left CPU0 unmarked.  Linux 6.10's topology parser then
   printed `Enumerated BSP APIC 0 is not marked in APICBASE MSR` / `Assuming
   crash kernel. Limiting to one CPU to prevent machine INIT` and never brought
   CPU1 up - with a perfectly valid two-CPU MADT.  The handler now keeps the
   base/enable bits the guest's and takes bit 8 from the live MSR on every read
   and write (`SvmHandleMsrExit`).  The VT-x backend already routed the MSR
   through its APIC policy, which is why the Intel arms never showed it.
2. **The start VMCB's INIT intercept has to be clear on the entry that consumes
   the pending INIT** (see §2.3), and armed on the first exit.  With it set, the
   AP would `#VMEXIT(INIT)` immediately on every entry.
3. **The AP's constructed host context lacked `CR4.OSFXSR|OSXMMEXCPT`.**  The
   stub set only `CR4.PAE`; the driver's own `AsmSvmRunLoop` XMM restore then
   faulted in *host* mode (`[CPU1] exception(): 3rd (13) exception with no
   resolution` at the `movdqu` of the spill block), which resets the whole
   machine - the observed reset loop.
4. **The APIC-ID -> CPU-index table was not published into the relocated copy.**
   `VmxInitApicIdMap()` fills it *after* `SvmHostPrepare()` made the copy, so the
   copy's table is all-INVALID.  The BSP never notices (an unresolvable id
   returns the out-of-range sentinel, and the sentinel slot is effectively CPU0's
   for the BSP's work), but an AP's CPUID/MSR answers were written into the
   sentinel GPR file instead of its own: Linux's `verify_cpu()` saw "max basic
   leaf = 0", printed nothing and took `no_longmode: hlt` - the AP's first two
   exits were a CPUID at `0x1076` and that HLT at `0x104C`, with `CS.base =
   0x96000` and `CR0 = 0x60000010`.  `SvmApSyncDoorbellState()` now syncs the
   table (`SvmHostSyncScalar`).

## 5. The S3 arm

The S3 cycle re-parks every AP after the package reset (`SvmApS3Repark`) and
asks the invariant about the set the guest was given, not the old BSP-only pin
(`SvmHostGuestCpuCount()`), re-installs the NMI gate before the re-park and arms
the NMI intercept in the wake VMCB, so a re-parked AP's post-resume INIT can
still give the BSP the exit that runs the resolution (the VV cache is
invalidated with the sleep).

One defect this arm found, again only with a started AP: **the re-park must
rebuild the AP's park VMCB, not patch the one in RAM.**  A cold-boot park VMCB
only needs the VMMCALL intercept and RIP re-armed.  With a started AP the page
holds the *OS-start* state (CS.base = `VV << 12`, the INIT intercept armed, no
VMMCALL intercept), and the stub's handshake never runs: the measured symptom is
`[AP-S3-REPARK]` followed by `[AP-S3-TIMEOUT]` with every status field zero and
`SVM: AP re-park: 0/1 AP(s) back under SVM after the reset` (fail-closed: the
resume is refused).  `SvmApS3Repark()` now calls `SvmApBuildParkVmcb()` for
every AP, which is the same builder the cold-boot park used.

**The arm runs three suspend/resume cycles.**  `boot-linux-amd-s3`
boots `guest-s3.bin` built with `S3_CYCLES=3`: `S3INIT: cycle=N/3`,
`WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N cpu1_online=1`, `GUEST: S3-CYCLES-OK
cycles=3`, and `assert-rig.ps1 -Mode svm-linux-s3` requires every cycle's guest
resume and the driver milestones 3x (`S3-SVM: PM1 write ... 0x2401`, FACS
publish, `S3 WAKE: stage 3`, FACS restore, `post-reset entry` / `SVM re-enabled`
/ `AP re-park` / `VMRUN -> guest`).  The shared wake C stage restores the FACS
to the guest's vectors after each wake, the NMI gate is checked against the
live IDTR on every resume, and the wake page is rebuilt in place at each S3
entry (the OS had overwritten its GDT copy; the rebuild must not zero the page
because the BSP root stack is the wake page's stack after a resume) -
`docs/S3_SVM_AP_RESUME.md` §8.  The rig is green, and the flat WinPE AMD-V
cell does three real resumes (`docs/WINPE_VGPU_S3.md` §3.22).

## 6. What is still model-only, and what a board must confirm

* The whole path is Bochs (`turion64_tyler`) only.  No K8/K10 board has run the
  backend at all (`docs/FEATURE_COVERAGE.md`, "Not proved").
* `VM_CR.R_INIT` -> `#SX` -> real-mode `IVT[30]` is the architecture's INIT
  redirect, but the model is the only execution of it here; a board must
  confirm that the redirect really delivers `#SX` with `CR0.PE=0` and that the
  pending INIT is cleared (that it does not reset the core is the property the
  path depends on).
* The repeated NMI doorbell assumes the sender takes the NMI at its next guest
  entry; a board must confirm an NMI latched while the sender is in host mode is
  delivered (not lost) when it re-enters the guest.
* The AP shares the UART with the BSP: its own serial markers are unreliable,
  which is why the start and exit evidence is recorded in memory and printed by
  the sender.
* `EXPECT_CPUS` media, the `[AP-START]`/`[AP-EXIT]` markers and the `svm-linux`
  assertions are CI-side; see `docs/CI.md`.

## History notes

* WinPE AMD-V run **50348414996** (2026-12-18) hit the NMI race: the capture
  resolved on the first ring while the AP was still ringing, and dropping the
  intercept delivered the pending NMI as `NMI_HARDWARE_FAILURE` (0x80).  The
  committed `svm-ap-start-2cpu.txt` capture predates that fix and shows
  `[AP-VV-DB] drop`; current code emits `[AP-VV-DB] keep`.
* The three-cycle S3 arm (2026-12-21) was green in rig run **50714417895**;
  winpe run **50714417951** recorded three real resumes in the flat WinPE
  AMD-V cell.
* The earlier S3 re-park defect: before a started AP existed, the park VMCB was
  always the cold-boot state, so re-arming the VMMCALL intercept and RIP was
  enough.  A started AP's VMCB holds the OS-start state, which is why
  `SvmApS3Repark()` rebuilds it with `SvmApBuildParkVmcb()`.
* (2) already existed when this work started: the VV cascade was already in
  place and resolves the sender's vector; (1) and (3) are the AP-start arm's
  work.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-18 | bf7baf8 | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-13 | 07f7b3f | docs/logs: the two-CPU AMD-V OS captures (start + S3), with the pre-fix counterfactual |
| 2026-12-13 | ed734da | docs: record the two-CPU AMD-V OS evidence - D13/D14/D16, the S3 arm, SVM_AP_START |
| 2026-12-13 | a7752a4 | hw/svm: rebuild the AP park VMCB on the S3 re-park - the OS's own AP comes back |
| 2026-12-13 | a9d2568 | hw/svm: start the OS's AP as a VMRUN guest - two CPUs on the AMD-V arm |
