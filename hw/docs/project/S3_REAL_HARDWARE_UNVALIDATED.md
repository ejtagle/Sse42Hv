# S3 on real hardware is UNPROVEN

> **Historical record.** This document records the state of the project as of 2026-12-12 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


> **2026-12-12 status: the PCDs this record is about no longer exist.**
> `PcdSse42HvS3Enable` and `PcdSse42HvS3TestArm` were deleted because
> `S3Resume.c` had come to read them only to print them: S3 is armed from
> serviceability alone, and a multi-vCPU platform arms too because the resume
> re-parks every AP.  The rule this document states is unchanged and is now
> enforced by construction rather than by a flag: **real-hardware S3 is not
> claimed to work, do not describe it as working, and do not delete the rig test
> that guards it.**  Current status:
> [`docs/CAPABILITIES.md`](../../../docs/CAPABILITIES.md).

Status: **decision record, 2026-12-01; PCD status corrected 2026-12-06; PCDs
removed 2026-12-12.**  Everything below that describes reading or setting
`PcdSse42HvS3Enable` / `PcdSse42HvS3TestArm` is the record of the earlier policy;
those PCDs are gone and S3 has no build switch.  The rigs now assert the
behaviour (`S3 ARMED`, `S3 ENTRY: parking N AP(s)`), and
`.github/scripts/prepare-ovmf.ps1` fails if either PCD comes back.  Real-hardware
S3 is **not** claimed to work.  Do not describe it as working, and do not delete
the rig test that guards it.

## What is verified

* The **1-CPU** suspend/resume cycle on this workspace's two Bochs rigs:
  * OVMF, 1 CPU, `/init` kernel: `S3 ARMED`, `S3INIT: WAKE-OK`.
  * Clover, 1 CPU, S3 image: `S3 ARMED`, `S3INIT: WAKE-OK`, `check_CR0` 0,
    gate 0, resets 0.
* The **2-CPU park layout** is built and armed on the 2-CPU Clover/OVMF
  configurations (one SIPI page per AP, one park slot + park VMCS per AP), and
  the 2-CPU `S3TestArm` rig now completes the suspend/resume with both CPUs
  online: `CPU1 is up`, `S3INIT: WAKE-OK` (`docs/V45_S3_WAKE_AP_AND_X2APIC.md`
  §1.6; `docs/V56_AUDIT_FIXES.md` §6).
* The disarmed/unknown-type refusal paths (drop the SLP_EN write, resume the
  guest) and the S5 path are exercised by the rigs and by KATs.

## What is NOT verified

* **2-CPU S3 on a part whose `IA32_VMX_MISC` bit 8 is 0** (i.e. any VT-x part
  with `VmxMiscWaitForSipiHw == 0`): **UNVALIDATED**.  There is no hardware and
  no rig here that can exercise it.  This is a CAPABILITY, not a part name:
  the audit's reading of a real Wolfdale `IA32_VMX_MISC = 0x403C0` has bit 8
  **set**, so "real Penryn/Wolfdale is a bit-8=0 part" was an unverified
  per-part claim - see the hardware-fact note at the end of this document.
* **Any S3 on real silicon.**  Neither rig is real hardware; both are Bochs.
* **S3 resume on the HLT-park fallback** (the 2-CPU case above).  Both rigs
  report bit 8 = 1, so the branch is inert and the path is unexercised.  The
  first 2-CPU suspend attempt on 2026-12-01 failed for a different reason
  (missing CR0 guest/host masks on the wake launch, fixed in V45 -
  `docs/V45_S3_WAKE_AP_AND_X2APIC.md` §1.5-1.6); the historical failure record
  is kept in the last section of this document.

## Why the HLT-park (bit 8 = 0) path could not be validated here

`H-1` fixed `HandleInit` so that a CPU parked by the HLT fallback is not
swallowed when the S3 wake path INITs it.  The premise of the fix cannot be
exercised end-to-end on these rigs:

* Both rigs report `IA32_VMX_MISC` bit 8 = **1**, so
  `VmxMiscWaitForSipiHw` is true and the HLT-park branch is **inert**.
* The forced-bit A/B (`Sse42HvDxe_v31hlt` vs `Sse42HvDxe_v31hltbase`, both
  built with the bit forced to 0) produced **identical** results — 1 CPU in
  both arms — because the self-start probe needs a **reason-4 SIPI exit** that
  the HLT park cannot produce.  The AP never comes up in either arm, so the
  arm is not a model of a Wolfdale S3 resume; it is a model of "the probe
  fails and the CPU is withdrawn".

So the code path a Wolfdale would take on resume is **untested**.

## The concrete failure mode if it is wrong

On `bit 8 = 0` hardware with more than one vCPU:

1. The OS writes S3 SLP_TYP/SLP_EN; the hypervisor parks the APs in the HLT
   fallback (the only legal activity state on that part) and suspends.
2. On resume, the wake path INITs every AP and waits for each one to come
   back through the sender-side launch.
3. Every AP stays parked — the INIT does not produce the launch the wake path
   expects — so the OS waits for CPUs that never arrive (hang, or a watchdog
   timeout).  The machine is up in firmware/VMX root but the guest never
   resumes.

A secondary variant: if an AP is re-launched but its park VMCS/context was not
restored, the AP can fault on its first VM exit; the wake path then halts
rather than resume on bare metal (fail-closed), but the guest still does not
come back.

## What is safe by construction

* The unknown-SLP_TYP refusal (`M-7`): an S3-armed platform whose ACPI scan
  learned no `\_S3` value now **drops** the SLP_EN write instead of passing it
  to the chipset.  A silent bare-metal resume is no longer reachable through
  that path.
* The disarmed path and the no-serviceable-wake-vector path already drop the
  write (`S3PerformArmedSleep` returns TRUE -> resume the guest).
* Arming itself is gated: `S3ResumeInit` refuses when the firmware's S3 stack
  is absent/unserviceable, and the S3 PCD is a build-time gate.

None of that makes the bit-8=0 multi-vCPU **resume** work; it only makes the
failure visible instead of a machine that sleeps and wakes on bare metal.

## Why the rig and hardware profiles keep the PCD TRUE

The S3 rigs are **regression guards we actively use** (`S3 ARMED` +
`S3INIT: WAKE-OK`; `CPU1 is up` on the 2-CPU `S3TestArm` arm).  The committed
DSC sets the PCD FALSE because a real-hardware resume is unproven; the profiles
that exercise the cycle (`tools/build_hw.ps1 -Profile hw|s3test`) set it TRUE
at build time.  That keeps the rig regression while the committed default stays
fail-closed.  The correct place to decide real-hardware S3 is hardware
validation, not the shipped default.

## Boot-time visibility

When S3 is armed on a `bit 8 = 0` part, `S3ResumeInit` now prints a
`DEBUG_ERROR` line (WARN is filtered by the firmware mask `0x80400040`):

```
[Sse42Hv] S3 WARNING: IA32_VMX_MISC bit 8 = 0 (no WAIT_FOR_SIPI activity
state) - multi-vCPU S3 resume is UNVALIDATED on this hardware ...
```

The same line is deliberately **not** printed by the 1-CPU rig runs, whose
parts report bit 8 = 1.

## The test-arm split (implemented 2026-12-01)

The option below was taken up with the lead's approval: a **separate**
`PcdSse42HvS3TestArm` (DEC token 0x00000012, `[PcdsFeatureFlag]`), default
**FALSE** in the committed DSC, set **TRUE by the rig builds**.
`PcdSse42HvS3Enable` is **not** repurposed: it is FALSE in the committed DSC
and TRUE only in the builds that exercise S3 (`-Profile hw`/`s3test`).

What the split does, and only this: it decides whether S3 may be **armed on a
platform with more than one vCPU**.  With `PcdSse42HvS3TestArm = FALSE`,
`S3ResumeInit` refuses when `NumCpus > 1` — `S3Armed` stays FALSE, so
`Sse42HvAcpiApplyS3Policy` removes `\_S3` and `HandleIoInstruction` drops an
S3-typed SLP_EN write: the machine keeps running on every CPU instead of
sleeping into a resume that is only validated on the rig.  Single-vCPU arming is
unaffected by this PCD, so a build with `PcdSse42HvS3Enable=TRUE` (the S3 rig or
the hardware profile) still arms the 1-CPU cycle.  With the PCD TRUE (rig
builds) the multi-vCPU arm is allowed, which is what lets the Clover 2-CPU S3 rig
run the regression test at all.

The full rationale lives in the DEC/DSC comments next to the PCD and in the gate
comment in `S3Resume.c` (`S3ResumeInit`); this document owns the
"real hardware is unvalidated" half — the bit-8 caveat and the residual risk
below — and deliberately does not repeat it.  The multi-vCPU arm is test-only
because real-hardware multi-vCPU S3 remains unvalidated; the 2-CPU rig itself is
green since V45 (`CPU1 is up`, `WAKE-OK`), so the historical failure in the last
section is not the current reason.

## Options considered (superseded - implemented as the split above)

A test-only PCD (`PcdSse42HvS3Enable` for the rig, a conservative shipped
default) would keep the rig green while making the shipped default honest.  It
was not implemented that way on purpose: repurposing the existing PCD was
rejected as the "two configurations, one of them tested" hazard.  The
implemented split keeps `PcdSse42HvS3Enable` meaning "S3 may be armed at all"
and adds the narrower multi-vCPU gate as its own PCD.  Note that the committed
DSC nonetheless has `S3Enable=FALSE` (V38A P2-4) while the S3 profile builds set
it TRUE, so the S3 rig does run a different `S3Enable` value from the committed
default; that trade-off is recorded next to the PCD in `Sse42HvDxe.dsc`.

## Code map

| what | where |
|---|---|
| PCD definition + comment (`S3Enable`, `S3TestArm`) | `Sse42HvDxe.dsc` (`[PcdsFeatureFlag]`) / `Sse42HvDxe.dec` |
| arming, the multi-vCPU `S3TestArm` gate + the bit-8=0 log | `S3Resume.c` (`S3ResumeInit`) |
| HLT-park gate | `VmxExit.c` (`HandleInit`, `V31 (H-1)` block) |
| park pages/slots | `S3Resume.c` (`S3BuildParkSlots`) |
| SLP_TYP decision + refusal | `VmxExit.c` (`HandleIoInstruction`) |
| rig definitions | `tools/verify_v31.ps1` (Clover 1CPU S3, `bc_v28_clover1.txt`) |
| 2-CPU S3 probe (build + repack + run + verdict) | `tools/s3_2cpu_probe.ps1`, `bochstest/run_master.ps1`, `tools/repack_container.py` |


## 2-CPU S3 attempt (2026-12-01): the BSP resumes, the AP is LOST - historical, fixed in V45

> **Superseded 2026-12-03 by V45.**  The AP loss below was root-caused to the
> S3 wake launch not restoring the CR0/CR4 guest/host masks and fixed in
> `SipiSetupVm86Guest`; the 2-CPU `S3TestArm` rig then resumes with `CPU1 is
> up` and `WAKE-OK` (`docs/V45_S3_WAKE_AP_AND_X2APIC.md` §1.6).  The text below
> is the record of the failure as measured on 2026-12-01, not the current
> state.  The bit-8=0 HLT-park risk remains unvalidated (above).

The required matrix only suspends with 1 CPU.  A 2-CPU attempt was made on the
merged `master` and, for the bisect, on the last pre-merge branch artifact.

Config (both runs): Clover, `bc_v28_clover.txt` (2 vCPUs),
`clover_n_s3_master.img`, `lb_master_s3.bin` / `lb_v31s3.bin`, 420 s budget.

| build | art. sha256 (lin) | hit | wall | KAT | triple fault | guest CPU1 |
|---|---|---|---|---|---|---|
| merged `master` (`20bd9cc`) | `BC9A8D34...` | `S3INIT: WAKE-OK` | 125.0 s | 116/0 | **1** | **lost** |
| `v31-critical` (`59976da`) | `4AA4E7CF...` | `S3INIT: WAKE-OK` | 131.5 s | 113/0 | **1** | **lost** |

Symptom (identical in both, so this is **not** a merge regression):

* the BSP suspends, resumes and the guest prints `S3INIT: WAKE-OK`
  (suspend returned 3);
* Linux reports `CPU 1 is now offline`, then on resume
  `Booting Node 0 Processor 1 APIC 0x1` -> `CPU1 failed to report alive state`
  -> `Error taking CPU1 up: -5`; the OS continues with one CPU;
* hypervisor side: `CPU1: SIPI vec=0x8F -> launch`, AP launched in VM86 at
  `0x8F000:0`, leaves VM86 at `rip=0x1044`, then
  `*** GUEST TRIPLE FAULT *** rip=0xFF65 ... cs=10 IDTR base=0 limit=0`, and
  `CPU1 triple fault contained: AP parked, platform NOT reset`.

So the AP is not "parked and never re-launched" (the H-1 concern): it IS
re-launched through the wake chain, but into a context that faults at
`0xFF65` (the bytes there are data, and IDTR is 0).  This is an AP-park /
wake-chain state bug of its own, present on `v31-critical`, and it needs a
dedicated state-machine pass - it is not fixed by this batch and is not caused
by the three-branch merge.

Evidence: `symbols/kd/master_s3_2cpu/` (merged) and
`symbols/kd/master_s3_2cpu_v31/` (pre-merge bisect).

Consequence: the shipped 2-vCPU S3 path is **broken** even on
`IA32_VMX_MISC` bit 8 = 1 hardware; the bit-8=0 risk described above is an
additional, not the only, failure mode.  A guest that needs CPU1 after resume
(e.g. anything expecting the same CPU count) will not get it.

## Hardware fact check: `IA32_VMX_MISC` bit 8 on real Wolfdale (2026-12-01, v32)

This document and three code comments used to state, as a hardware fact, that
"real Penryn/Wolfdale has `IA32_VMX_MISC` bit 8 = 0", i.e. that the
WAIT_FOR_SIPI activity state is a Bochs-only feature.  **That per-part claim is
contradicted by the audit, which reads a real Wolfdale `IA32_VMX_MISC` as
`0x403C0`.**  `0x403C0` has bits 6, 7, 8 and 9 set:
bit 6 = HLT activity state supported, bit 7 = shutdown activity state, bit 8 =
WAIT_FOR_SIPI activity state, bit 9 = IA32_SMBASE read in SMM.  On such a part
the code takes the WAIT_FOR_SIPI park + reason-4 SIPI exit + `ApHltWatch`
path - the path that was being described as "Bochs only".

Status of the claim: **second-hand, not verified from this workspace.**  There
is no Wolfdale here and neither rig is real silicon.  Nothing in the driver was
changed on the strength of it (the policy already reads the MSR and implements
both branches; `VmxMiscWaitForSipiHw` follows the real bit).  What WAS wrong and
is fixed is the documentation: a capability question must never be answered by
a per-part assertion, because a future decision (e.g. "multi-vCPU S3 cannot work
on Wolfdale, so the HLT fallback is the only path") would rest on it.

Rules for future work:

* Decide from `gVmxHostBlock.VmxMiscWaitForSipiHw` / `VmxMiscWaitForSipiSupported`
  (read from MSR 0x485 at VmxHostPrepare time), never from a CPU model name.
* If a real Wolfdale is ever available, record its raw `IA32_VMX_MISC` value in
  this document and replace this section with a measured result.
* The H-1/H-2 conclusions that depended on "bit 8 = 0 on real hardware" must be
  re-derived from the capability when hardware is available; until then both
  paths are code-complete and unvalidated on real silicon.

## 2-CPU S3 bisect (2026-12-01, later): the culprit is v21-era, not v28

The 2-CPU S3 loss was bisected on the recorded recipe (`bc_v28_clover.txt` +
`clover_n_s3_master.img` + the S3 initrd of `lb_master_s3.bin`, repacked per
build with `tools/repack_container.py`; `tools/s3_2cpu_probe.ps1` does
build -> repack -> run -> verdict).  Failure signature: guest `S3INIT: WAKE-OK`
but `CPU1 failed to report alive state`, hypervisor `GUEST TRIPLE FAULT
rip=0xFF65` contained.

```
git bisect start 59976da 38f61bb        (bad v31-critical, good 38f61bb)
# good 8992f33  d15300a  ee32b5c
# bad  da8a37f   e22d8e4  248847f
cf7a3da19de638367e0f61d17f34baf606b0a19f is the first bad commit
  fix(vmx): leave the PG=0 illusion coherent across a 64->32-bit mode switch
```

Evidence: `bochstest/com2_master_<sha>.out` + `com1_master_<sha>.out` for each
step, with the artifact sha256 in `com2`-run metadata; the good builds print
`LMA derived from CR0.PG=1 EFER.LME=1` -> `deferred CR3=0x... committed` on the
AP's VM86->protected-mode transition, the bad ones never do.

Two things this rules out, both worth recording:

* ef2173e ("one SIPI page per parked AP") is **not** in `v31-critical`'s
  ancestry, so it cannot be the cause of a failure that reproduces there; the
  v28 park-page change is innocent for this symptom.
* The "inherited shadow-paging arm" theory was tested and **refuted**: a build
  that clears `ShadowPaging`/`ShadowCr3` and the guest EFER at every
  SIPI/VM86 launch (so the wake AP arms the PG=0 illusion exactly like a
  cold-boot AP - the arm line then appears in the wake log, verified) still
  triple-faults the AP at `rip=0xFF65` after the `SPSTK POP` at `0x...05B`.
  So the defect is downstream of the arm: it is in what cf7a3da changed about
  the way the illusion *ends* (`VmxSyncGuestLma`/`HandleCrAccess`/the EFER MSR
  list) versus the pre-cf7a3da "commit at LMA set", and it needs a dedicated
  state-machine pass - not another park/wake-chain patch.

Status: **fixed in V45** (`docs/V45_S3_WAKE_AP_AND_X2APIC.md` §1.6 - the wake
launch was missing the CR0/CR4 guest/host masks, so the AP's `mov cr0` did not
exit).  The shipped default still refuses a multi-vCPU arm entirely
(`PcdSse42HvS3TestArm = FALSE`); the rig (PCD TRUE) keeps the cycle exercised.

### v32 retest on 47a7ba4 + A1/B2/B3/B4 (2026-12-01, evening): still RED, same site

The v32 branch (`v32-interrupts`: VM86-only external-interrupt exiting, field-wise
S3 context publication, instruction-boundary state after emulation, fxsave64)
was rebased onto `47a7ba4` and run through the same 2-CPU Clover S3 recipe
(`bc_v28_clover.txt` + `clover_n_s3_master.img` + S3 initrd; private test-arm
build with `PcdSse42HvS3TestArm = TRUE`).

Result: **RED-CPU1-LOST, byte-for-byte the same failure site.**

```
smp: Brought up 1 node, 2 CPUs          (cold boot: 2 CPUs, so AP bring-up is fine)
S3INIT: writing 'mem' ... -> suspend
CPU1 failed to report alive state       (on resume)
S3INIT: WAKE-OK
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0xFF65 ... CPU1 triple fault contained
```

The `SIPI/VM86: shadow paging ON at the PE transition` arm line appears on the
wake AP (2 occurrences), consistent with the earlier refutation: the arm is not
the missing piece.  So **A1/B2/B3/B4 are NOT the fix** for this regression; the
cf7a3da state-machine finding above stands and the next pass must treat
`VmxSyncGuestLma` / `HandleCrAccess` / the EFER MSR list on the VM86->protected
transition itself.  Evidence: `symbols/kd/v32_s3t2cpu/`, `bochstest/com1_v32_s3t2cpu.out`,
`bochstest/com2_v32_s3t2cpu.out`.

Side effect worth keeping: the A2 log-volume work cut this rig's driver COM2
output from 293,072 B to 52,566 B (the benign `GUEST_IA32_EFER` VMWRITE failure
was logged 2,522 times per cycle and the per-LGDT VM86 trace ~1,000 times; both
are now bounded/one-shot), and the 1-CPU Clover S3 cycle dropped from 150.6 s to
92.1 s wall with the same WAKE-OK passport.
