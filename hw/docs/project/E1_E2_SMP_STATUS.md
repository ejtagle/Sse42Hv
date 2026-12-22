# E1: LANDED - see docs/E1_AP_BRINGUP_LANDED.md (HEAD be202c7) - the AP reaches start_secondary and Linux reports `smp: Brought up 1 node, 2 CPUs` on OVMF; this document is the earlier blocked-state record.

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


# Batch G - SMP/AP bring-up: E2 bisected and fixed, E1 blocked (honest gap)

Status date: 2026-11-27 (evening).  Repo `work\Sse42HvDxe`, master `f872765`
(one commit on top of `11f4e01`).  Driver verified: `out\Sse42HvDxe_E2.efi`
174,592 B sha256 `CC69A065AC45751FE1A2C59AC48FBFCBFCAACC0C4B2C94B12C92A8D33C3EAAFC`,
container `bochstest\lb_e2.bin` sha256 `5B83210824BC54887ED55C0D860093A59A5F8490D356F61B0754CB49CB78EB23`.

## Verdict

* **E2 is fixed and landed** (`f872765`).  The hang was caused by ONE hunk:
  batch E's rework moved the single `ApicMsrWrite()` call *inside* the
  `if (Msr == 0x830)` ICR branch, so every other x2APIC MSR write
  (TPR, EOI, SVR, LVR, LVT*, timer, self-IPI) still trapped but was never
  forwarded to the real local APIC.
* **E1 is NOT deliverable on this tree.**  The sender-side SIPI launch cannot
  even be exercised by the stock guest any more, and when the guest is forced
  onto x2APIC the launched AP does not survive the protected-mode trampoline:
  it triple-faults and the platform resets.  The switch stays 0.  Details and
  the exact stopping point are below.
* **The batch-E diagnosis of E1 was wrong.**  The "AP deadlocks in
  `cpuhp_ap_sync_alive()` with IF=0" hang was caused by E2, not by the guest:
  with the EOI writes dropped the BSP stops taking timer interrupts, so the
  CPU-up timeout that normally prints `CPU1 failed to report alive state` and
  continues with one CPU can never expire.

## E2 - which hunk, mechanism, fix

Bisect (all with `SSE42HV_SIPI_SENDER_LAUNCH=0`):

| tree | guest sees | result |
|---|---|---|
| master `11f4e01` | no hypervisor leaf used, x2APIC **disabled** by Linux | boots to `/init`, 1 CPU, timeout fires |
| WIP `Msr.c` as delivered (moved write) | forced x2APIC (diagnostic) | **hangs at `Booting SMP configuration:`**, no further com1/com2 output |
| WIP `Msr.c` + forwarding restored | forced x2APIC (diagnostic) | boots to `/init`, timeout fires, 1 CPU |

Why the stock guest hides the bug: with our own CPUID vendor
(`Sse42HvDxe`) Linux leaves `x86_init.hyper.x2apic_available()` at its
default (false) and `try_to_enable_x2apic()` calls `x2apic_disable()`
(`x2apic: IRQ remapping doesn't support X2APIC mode`).  It then drives IPIs
through the xAPIC MMIO page 0xFEE00300, which cannot be trapped here, so
`HandleMsrWrite(0x830)` never runs and the defect is latent.  It becomes
fatal the moment a guest enables x2APIC - which is exactly what the batch E
rig did (that build still advertised `KVMKVMKVM`).

Mechanism: the guest's EOI (`MSR 0x80B`) still causes a WRMSR VM exit (the
MSR bitmap traps 0x800-0x8FF by default; see `MsrBitmapSetup`), but the WIP
dropped it on the floor.  The local APIC's in-service bit is never cleared,
so no further interrupts are delivered; the timer-driven 10 s CPU-up timeout
in `native_cpu_up()` never fires and the boot stops dead at
`Booting SMP configuration:`.  The exit heartbeat stops because no exits
occur (the BSP spins with no timer tick).

Fix (in `f872765`, `Msr.c` only): keep the corrected ordering
`state CAS -> MemoryFence -> ApicMsrWrite(ICR) -> INIT kick`, and add an
`else` branch that calls `ApicMsrWrite()` for every non-ICR x2APIC MSR,
exactly as before the E2 rework.

A/B proof on the OVMF rig (same guest kernel, same firmware, forced x2APIC
only to make the path reachable):

```
buggy  : === Ovmf e2hang: 97.4s wall (budget 150s), hit='stalled',
         stallAt=96.3 lastOutput=41.6s ago  com1 tail:
         [    7.165016] smpboot: x86: Booting SMP configuration:      <- then nothing
fixed  : === Ovmf e2fix_x2: 99.7s wall (budget 150s), hit='Run /init'
         [    7.128762] x2apic enabled
         [   17.646924] CPU1 failed to report alive state
         [   17.651928] smp: Brought up 1 node, 1 CPU
         [   27.262926] Run /init as init process
```

## E1 - what the AP does and where it stops

### Blocker 1: the guest does not use x2APIC on this tree

`b1c11fe` replaced the `KVMKVMKVM` signature with our own vendor.  Linux's
`try_to_enable_x2apic()` only enables x2APIC when interrupt remapping is in
x2APIC mode or `x86_init.hyper.x2apic_available()` is true, and that hook is
installed only by a recognised hypervisor driver.  Our guest therefore logs
`x2apic: IRQ remapping doesn't support X2APIC mode` and falls back to the
xAPIC MMIO page.  The MADT advertises type-9 Local x2APIC entries only, but
that does not force the OS's hand.

Consequence: on master the SIPI ICR write is an MMIO store to 0xFEE00300.
There is no EPT and no APIC-access virtualization on this target, so the
store lands directly in the physical LAPIC and never reaches
`HandleMsrWrite`.  The sender-side state machine (`ApState`,
`ApLastSipiVector`, `ApicSendInitIpi` kick) has nothing to drive it: the AP
is never launched, and Linux continues with one CPU after its timeout (the
verified baseline).

### Blocker 2: with x2APIC forced, the AP triple-faults in the trampoline

Forcing the guest onto x2APIC (diagnostic build: vendor signature
`KVMKVMKVM` so `kvm_para_available()` returns true) makes the mechanism
fire end to end:

```
[Sse42Hv] IPI: ICR=0x88500        mode=5 (INIT) vector=0x0  dest=0x0 sh=2
[Sse42Hv] IPI: ICR=0x10000C500    mode=5 (INIT) vector=0x0  dest=0x1 sh=0
[Sse42Hv] IPI: ICR=0x100000699    mode=6 (SIPI) vector=0x99 dest=0x1 sh=0
```

and `HandleInit` takes the 2 -> 3 claim and runs `SipiEmulateAndLaunch`.
The AP then stops here - reproducibly, with the E2 fix in place as well:

```
[Sse42Hv] SIPI/VM86: shadow paging ON at the PE transition (guest PG=0, real CR3=0x3FB0E000 stays identity)
[Sse42Hv] SIPI/VM86: CPU1 left VM86 at rip=0x1044 -> protected mode (CR0=0x80050033)
[Sse42Hv] AP1: CR4 access=0 reg=0 value=0xF0 rip=0x9A02E
[Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x9A036 rsp=0x9E020 cr0=0x80050033 cr3=0x3FB0E000 cr4=0x20F0
[Sse42Hv]   faulting insn @0x9A036: 0F 22 D8 ...        (mov cr3, eax)
[Sse42Hv] VM-entry failed; previous exit reason 28, this one 2
```

(`0x9A02E` is the trampoline's `mov %eax, %cr4` with PAE, `0x9A036` the
following `mov %eax, %cr3`; the guest CR4 read shadow already contains
PSE|MCE|PGE and the launch state keeps CR4.VMXE, giving 0x20F0.)  The VM
entry after that CR4 write is rejected by the emulator, the AP's exception
cannot be delivered (IDTR base/limit 0), the guest triple-faults, and our
triple-fault handler resets the platform: one run produces three full boots
(3x `Decompressing`, 3x `[SELFTEST] entry`, KAT 120/120) and the reset loop
repeats until the wall-clock budget expires.

This is a genuine regression with the kick enabled (reset loop + no `/init`),
so `SSE42HV_SIPI_SENDER_LAUNCH` must stay 0.

Note: batch E's trace claimed the AP reached `secondary_startup_64` and
fired D2's "LMA derived" line.  That does not reproduce with the preserved
`docs/BATCH_E_WIP_core.patch`: the AP faults earlier, at the trampoline's
first protected-mode CR4/CR3 step, before the deferred-CR3/LMA commit can
run.  The batch-E trace therefore came from a build that is not identical to
the preserved patch.

### Why the switch is not enabled and what would be needed

1. A supported way for the guest to end up on x2APIC MSRs (accepted x2apic
   availability, or an x2apic-only platform claim such as the
   ARCH_CAPABILITIES/XAPIC-disable lock plus APIC_BASE pre-enable).
2. A working AP path through the 32-bit trampoline's CR4.PAE/CR3 transition
   under the shadow-paging model - i.e. understanding why the emulator
   rejects the VM entry right after the CR4 write, which is the remaining
   investigation.

Both must land before the acceptance `smp: Brought up ... 2 CPUs` can be
claimed; until then the honest state is "mechanism implemented, not enabled".

## Rig results (same binary, switch off, stock vendor)

Driver `out\Sse42HvDxe_E2.efi` 174,592 B sha256 `CC69A065...`,
container `lb_e2.bin` sha256 `5B832108...`.  Private copies only
(`bc_s_*`, `run_s.ps1`, `OVMF_s.fd`/`flash_s.fd`, `clover_s.img`,
`com1_s_*`/`com2_s_*`), shared rig files untouched.

OVMF (`com1_s_Ovmf_e2.out` 190,022 B, `com2_s_Ovmf_e2.out` 15,535 B,
`bochs_s_Ovmf_e2.log` 117,620 B): 87.2 s wall, hit `Run /init`
(budget 200 s, process exited by itself; not a timeout), KAT 40 PASS /
0 FAIL, `x2APIC self-test OK`, `S3 ARMED`, MADT 2 type-9, `Decompressing`
-> `Run /init`, panic 0, resets 0 (no `resetting`, no triple fault),
VM-entry failures 0, root NMI 0, guest `smp: Brought up 1 node, 1 CPU`
(E1 acceptance not met).

Clover (`com1_s_Clover_e2.out` 85,565 B, `com2_s_Clover_e2.out` 336,662 B,
`bochs_s_Clover_e2.log` 583,717 B): 105.3 s wall, hit `Run /init`
(budget 200 s), KAT 40 PASS, exactly one `[SELFTEST] entry`,
`check_CR0` message 0, `resetting` 0, `3rd (13) exception` 0,
`gate descriptor is not valid` 0, VM-entry failures 0, root NMI 0,
kernel reaches `Run /init` (guest t=26.2 s).

## Artifacts

* `out\Sse42HvDxe_E2.efi` (verified), `bochstest\lb_e2.bin` (verified container)
* `bochstest\com1_s_Ovmf_e2.out`, `com2_s_Ovmf_e2.out`, `bochs_s_Ovmf_e2.log`
* `bochstest\com1_s_Clover_e2.out`, `com2_s_Clover_e2.out`, `bochs_s_Clover_e2.log`
* diagnostics: `com1/com2_s_Ovmf_e2hang.*` (buggy Msr.c + x2APIC, hang),
  `com1/com2_s_Ovmf_e2fix_x2.*` (fixed, x2APIC), `com1/com2_s_Ovmf_e2bug.*`
  and `..._e2fix.*` (kick ON, AP triple fault), `com1/com2_s_Ovmf_diag_kvm2.*`
  (x2APIC forced), `com1/com2_s_Ovmf_base.*` (batch-F reference)

## New findings

1. `MsrBitmapSetup()` traps all of 0x800-0x8FF by default, so every x2APIC
   MSR the guest writes causes a VM exit - including EOI on every interrupt.
   Dropping one of those writes is fatal and hard to see because the guest
   simply stops taking interrupts.
2. The xAPIC MMIO blind spot is not theoretical: on this tree the guest uses
   it for all IPIs (x2APIC disabled), which is why the sender-side launch
   never runs.  The E2 comment now says so.
3. The batch-E "guest cpuhp deadlock" conclusion was an artifact of the E2
   dropped EOI writes; do not re-open the guest-side theory without first
   checking that EOI forwarding works.
4. The preserved WIP's AP path does not reach `secondary_startup_64` on this
   emulator; it stops at the 32-bit trampoline's CR4.PAE write and the
   following VM entry is rejected.  Any future E1 work starts there.

## Final verification (fresh runs on the committed tree, tag `final`)

Rebuild from clean master `f872765` is byte-identical to the verified
artifacts: driver `out\Sse42HvDxe_RELEASE.efi` 174,592 B sha256
`CC69A065AC45751FE1A2C59AC48FBFCBFCAACC0C4B2C94B12C92A8D33C3EAAFC`,
container `lb_s.bin` sha256
`5B83210824BC54887ED55C0D860093A59A5F8490D356F61B0754CB49CB78EB23`.

OVMF (`com1_s_Ovmf_final.out` 189,873 B / `com2_s_Ovmf_final.out` 15,535 B /
`bochs_s_Ovmf_final.log` 114,631 B): 96.6 s wall (budget 200 s), `Run /init`
hit at guest t=26.65 s, `Decompressing` 1, panic 0, KAT 40 PASS / 0 FAIL,
`x2APIC self-test OK` 1, `S3 ARMED` 1, MADT `2 type-9` 1, `detected 2
logical` 1, VM-entry failures 0, root NMI 0, triple faults 0,
`smp: Brought up 1 node, 1 CPU` + `CPU1 failed to report alive state`
(expected with the switch off; E1 acceptance not met).

Clover (`com1_s_Clover_final.out` 85,055 B / `com2_s_Clover_final.out`
336,662 B / `bochs_s_Clover_final.log` 581,582 B): 117.5 s wall (budget
200 s), `Run /init` hit at guest t=26.17 s, KAT 40 PASS, exactly one
`[SELFTEST] entry`, `check_CR0` 0, `resetting` 0, `3rd (13) exception` 0,
`gate descriptor is not valid` 0, VM-entry failures 0, root NMI 0.

Process accounting: the rig stops the emulator as soon as the `Run /init`
marker appears (the guest keeps running after it), so the bochs process is
terminated by the harness rather than exiting on its own; the run script
process exits 0 and the run header records wall time, budget, whether the
budget was consumed and how long the log had been silent.  The stall runs
above used the same accounting: the buggy build's log grew no more and
`lastOutput` was 41.6 s at the moment the stall detector fired.