# Clover 2 CPUs: the self-started AP parks in WAIT_FOR_SIPI and the OS's SIPI starts it

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: 2026-11-28. Repo `work\Sse42HvDxe`, commit `8159539` on top of
`82af697`. Driver `out\Sse42HvDxe_RELEASE.efi`, 204,768 B, sha256
`9BF688F725C46186FA8392251020D1EA5AE61F142D04AEE9AA824DE91711EC54`
(reproducible: two clean rebuilds produced the same bytes); container
`bochstest\lb_q.bin`, 34,903,024 B, sha256
`7F78378EC85945C853CA8FBF6B832E55E057B1A00D73205D21B3E81696617B4F`.
The only change between this artifact and the earlier `CAD959FC...` one is a
comment in `S3Resume.c` (the build embeds debug line tables), so the runs below
are the same code; the `fin2` rows are the final artifact.

## Verdict

* **Clover: 2 CPUs.** `smp: Brought up 1 node, 2 CPUs` and `Total of 2
  processors activated (800.12 BogoMIPS)` in the guest, `MADT built: 2 type-9`,
  Linux still reaches `/init`, 40/40 KAT, `check_CR0` 0, resets 0, gate 0,
  0 VM-entry failures, 0 triple faults, 0 panics. Four runs (two emulator
  binaries), 100.9-122.9 s wall against a 200 s budget with a `/init` marker
  stop - every run consumed its budget by hitting the marker.
* **OVMF: unchanged and green.** 2 CPUs, 40/40 KAT, x2APIC self-test OK,
  `S3 ARMED`, MADT 2 type-9, `/init` at 81.5-82.4 s wall (budget 200 s marker
  stop), resets 0, VM-entry failures 0, triple faults 0, panics 0. The PI S3
  cycle still runs: suspend -> OVMF resume -> boot-script dispatch ->
  `1/1 AP(s) parked under the hypervisor` -> `BSP re-launched into VMX
  non-root` -> OVMF installs the resume PPI; it then hits the *pre-existing*
  AP1 park-stub `prefetch: EIP [00010000] > CS.limit` emulator panic, exactly
  as documented for 2-CPU PI cycles before this change (P2.7, untouched code).
* The **self-start gate never advertises a CPU it cannot start**: the SIPI
  probe must produce the reason-4 VM exit, or the CPU is dropped from the MP map
  and the MADT and the boot continues single-CPU.

## 1. What actually failed (measured, not inferred)

The old stopping point ("the AP is parked in HLT but never acknowledges an INIT
probe: 8 INIT kicks, 0 INIT exits") was **not** an emulator defect. A private
diagnostic Bochs build (`BX_INIT_DIAG`, see "Rig" below) logged every INIT/SIPI
delivery with the target's event mask, VMX state and activity state, plus every
reason-3/reason-4 exit and any host-mode fault. Baseline driver 58D57D50, Clover:

```
DIAG deliver_INIT: cpu1 in_vmx=1 in_vmx_guest=1 activity=1 masked=0 ...   <- probe 1
DIAG processing INIT: cpu1 activity=1 in_vmx_guest=1
DIAG VMexit: cpu1 reason=3 activity=1 qual=0x0                            <- the INIT DID exit
DIAG host-state: cpu1 rip=0x3f082f60 cs=0x8 rsp=0x3eb7bf00 cr0=0xe0000031
                 cr3=0x3eb17000 cr4=0x2020
DIAG cpu1 resumed after INIT/SIPI exit at rip=0x3f082f60 cr4=0x2020
DIAG HOST-MODE exception cpu1 vector=6 error=0x0 rip=0x3f083086           <- #UD in the host
DIAG deliver_INIT: cpu1 in_vmx=1 in_vmx_guest=0 activity=1 masked=1 ...   <- probes 2-4: dropped
```

So:

* the **first** probe INIT was delivered, latched, woke the halted CPU and
  produced a real reason-3 VM exit - "masked" is not why it failed;
* the AP then died **inside the VM-exit trampoline**: `0x3f083086` is
  `movdqu %xmm1, 0xa0(%r11)` in `VmxAsmHostEntry`'s XMM spill, and the host-state
  readback shows `CR4 = 0x2020` (PAE|VMXE, **no OSFXSR/OSXMMEXCPT**), so the SSE
  instruction raised #UD;
* the private VMX-root IDT turned that into a silent `cli/hlt`, the AP sat in
  VMX root with INIT masked, and probes 2-4 were then dropped **as a
  consequence**, not as the cause.

The root cause is a design defect in the self-start stub: it loaded the BSP's
CR0 and CR3 but set `CR4 = PAE` only. A firmware AP inherits the firmware's
control-register environment (OSFXSR/OSXMMEXCPT/PGE), so its first exit works;
our self-started AP did not. **Real hardware would do the same** - `movdqu`
with `CR4.OSFXSR = 0` is #UD on any x86 - which is why the fix belongs in the
design, not in the emulator.

This also killed the original plan of "wake the HLT-parked AP with an INIT":
with the CR4 fix the first exit works, but HLT is still the wrong park.
`enter_sleep_state(WAIT_FOR_SIPI)` masks INIT (`cpu/event.cc`), the
architectural INIT-SIPI protocol is built around the wait-for-SIPI state, and
the OS's own SIPI is the signal the AP must consume. The redesign below makes
the AP enter WAIT_FOR_SIPI at VMLAUNCH and never execute a guest instruction.

## 2. The design

### Park

`Sse42HvApSelfStart` (S3Resume.c) publishes `SelfStarted` (and the stub's SIPI
vector) in the per-CPU context **before** starting the AP, then sends
INIT-SIPI-SIPI to the low-page stub. The stub now loads CR4 from a new fixed
field (`0x158`, the BSP's CR4 | PAE) as well as CR0/CR3, so the AP enters long
mode in exactly the BSP's environment. The AP runs the normal
`VmxInitializeForCpu` (VMXON, VMCS, host state - the host-state CR4 now carries
OSFXSR/OSXMMEXCPT), and `VmxSetupVmcsGuest` writes
`GUEST_ACTIVITY_STATE = WAIT_FOR_SIPI` for `SelfStarted` CPUs whose raw
`IA32_VMX_MISC` bit 8 is set. VMLAUNCH then suspends the CPU: **no guest
instruction ever executes**, and the only event that can leave the state is a
SIPI.

`VmxInitializeForCpu`'s `ZeroMem` preserves `SelfStarted`/`SelfStartVector`
(the AP reads the original context; the ZeroMem is on the same array).

Fallback: if the hardware does not support WAIT_FOR_SIPI (read from
`IA32_VMX_MISC` bit 8 - a capability, NOT a per-part fact: the audit reads a
real Wolfdale as `0x403C0`, bit 8 SET; see
`docs/S3_REAL_HARDWARE_UNVALIDATED.md`), the activity state stays ACTIVE and the
pre-existing HLT park + INIT kick path remains, unchanged.

### Handshake (the race, made explicit and bounded)

`ApSelfStartPhase` is the BSP<->AP handshake for the start itself:

* the AP sets `SelfStartPhase = 1` from `ApVmxEntry` *after*
  `VmxInitializeForCpu` succeeded and immediately before VMLAUNCH (it runs this
  from the original image, so the BSP reads it);
* `Sse42HvApSelfStart` waits (bounded, `CpuPause`) for phase 1 or 2 instead of
  sleeping, and reports failure if the phase is 2 (`ApSelfStartEntry`'s
  VMLAUNCH-failure path sets it).

That leaves only the few-instruction window between "phase 1" and the VM entry
itself. The gate below closes it with retries that *require* a positive ack,
never with a delay.

### Gate: a SIPI probe that must take the reason-4 exit

`ApSelfStartProbeSipiWake` (DxeMain.c) replaces the INIT probe:

1. raise `ProbeSipiPending` in the CPU's context (both copies) and send one
   real SIPI at the driver's stub vector (`ApicSendSipi`, new helper in Apic.c);
2. the AP's `HandleSipi` sees the probe, increments `SipiAckCount`, writes
   `GUEST_ACTIVITY_STATE = WAIT_FOR_SIPI` again (the probe must leave the park
   exactly as it found it - it does **not** launch the trampoline), clears the
   flag and resumes;
3. the BSP waits (bounded) for `SipiAckCount`. Up to 8 attempts: a SIPI sent
   while the AP is still finishing its VMLAUNCH is harmlessly reported by the
   local APIC as "not halted" and the next attempt finds it parked. If no ack
   arrives, the CPU is removed from the MP map and the MADT and the boot
   continues single-CPU.

A gate pass therefore proves, end to end: VMXON succeeded, the VM entry into
WAIT_FOR_SIPI succeeded, a SIPI to this CPU produces the reason-4 exit, the
handler runs on the AP and the park is re-established. That is exactly the
mechanism the OS's SIPI will use.

### Launch: SIPI, not INIT

Two paths, both ending in `HandleSipi` -> `SipiEmulateAndLaunch(vector)`:

* **xAPIC guest (what Clover actually runs).** The platform stays xAPIC with the
  firmware's IO-APIC. The OS's INIT-SIPI-SIPI writes go straight to the real
  local APIC: the INIT is masked by the WAIT_FOR_SIPI state (architecturally a
  no-op transition), the first SIPI is delivered architecturally and becomes the
  reason-4 exit that launches the OS trampoline, the second SIPI is the
  architectural no-op.
* **x2APIC guest (trapped ICR MSR).** `HandleMsrWrite` still drives the
  sender-side state machine, but the kick for a `SipiPark` CPU is now
  `ApicSendSipi(ApicId, vector)` - the OS's own vector - instead of the old
  `ApicSendInitIpi`. The guest's INIT aimed only at parked CPUs is withheld
  rather than forwarded (the park already is the post-INIT state; forwarding it
  would leave a pending INIT that resets the AP on hardware that latches INIT in
  wait-for-SIPI). HLT-parked firmware APs keep the INIT kick.

`HandleInit` gets the matching transition: an INIT that reaches a `SipiPark`
CPU keeps `WAIT_FOR_SIPI` and the `WaitForSipi` gate instead of turning the park
into HLT. `HandleSipi` clears `SipiPark` when it hands the CPU to
`SipiEmulateAndLaunch`.

### Per-state transitions

| state | INIT | SIPI | notes |
|---|---|---|---|
| not VMXON'd / root | reset (Bochs) | nothing ("not halted") | the self-start INIT+SIPI that brings the stub up |
| `WAIT_FOR_SIPI`, probe pending | (masked; would be no-op) | reason 4 -> ack + re-park | the readiness gate |
| `WAIT_FOR_SIPI`, before the OS | masked (Bochs) / held pending (HW); `HandleInit` keeps the park | reason 4 -> `SipiEmulateAndLaunch(vector)` | the OS's own launch |
| running (`ApState` 3, ACTIVE) | ignored (state 3) | no-op (state 3; second SIPI) | unchanged from E1 |

### Why the platform stays xAPIC on Clover

The earlier plan locked the x2APIC-only platform at driver entry so the guest's
ICR writes would trap for the sender-side INIT kick. The WAIT_FOR_SIPI park does
not need that: the OS's SIPI is the signal, and in xAPIC mode it reaches the AP
through the real LAPIC exactly as on hardware. Locking x2APIC instead drops the
IO-APIC from the MADT (the "disabled placeholder" design), and on this legacy
platform there is no other interrupt controller for the timer: measured, the
guest then logs `Bogus (zero) I/O APIC address found, skipping!` / `Failed to
find ioapic for gsi : 2`, falls back to the LAPIC timer and hangs at
`PM: RTC time` in a timer storm (450k exits, 100k WRMSRs, no progress). Keeping
the firmware's xAPIC + IO-APIC configuration boots, and is the faithful legacy
behaviour.

## 3. What the rigs measured

Guest SMP line (Clover, every accepted run):

```
[    7.586355] smp: Bringing up secondary CPUs ...
[    7.594058] .... node  #0, CPUs:      #1
[    8.006053] smp: Brought up 1 node, 2 CPUs
[    8.008045] smpboot: Total of 2 processors activated (800.12 BogoMIPS)
[   15.819355] Run /init as init process
```

Exit-reason evidence (driver heartbeat, Clover): `4=2` reason-4 SIPI exits (the
probe and the OS's SIPI) and `3=1` reason-3 INIT exit (an INIT that arrived
while the AP was parked - `HandleInit` kept the park, and the latched INIT was
processed after the SIPI launched the CPU, as the architecture describes). No
`VM-entry failure`, no `GUEST TRIPLE FAULT`, no reset.

Diagnostic-Bochs trace of the same sequence (final driver, Clover):

```
DIAG deliver_SIPI: cpu1 vector=84 activity=3 in_vmx_guest=1
DIAG VMexit: cpu1 reason=4 activity=3 qual=0x84          <- probe: reason-4 exit
DIAG host-state: cpu1 rip=0x3f0832d0 ... cr4=0x2628      <- OSFXSR set now
DIAG cpu1 resumed after INIT/SIPI exit at rip=0x3f0832d0
...
DIAG deliver_INIT:  cpu1 in_vmx=1 in_vmx_guest=1 activity=3 masked=0   <- OS INIT, park kept
DIAG deliver_SIPI: cpu1 vector=8f activity=3 in_vmx_guest=1
DIAG VMexit: cpu1 reason=4 activity=3 qual=0x8f          <- OS SIPI -> trampoline launch
```

`cr4=0x2628` = DE|PAE|OSFXSR|OSXMMEXCPT|VMXE: the host-state CR4 fix is what
lets the trampoline run at all.

| run | rig | wall | exit | budget | result |
|---|---|---|---|---|---|
| e5a | Clover (diag exe) | 101.9 s | -1 | 200 s, marker stop | `/init` @15.9 s, **2 CPUs**, 40/40 KAT, MADT 2 type-9, resets 0, VM-entry 0 |
| e5b | Clover (stock exe) | 100.9 s | -1 | 200 s, marker stop | same |
| e5c | Clover (diag exe) | 121.3 s | -1 | 200 s, marker stop | same + the reason-4 traces |
| fin1 | Clover (restored shared exe) | 122.9 s | -1 | 200 s, marker stop | same |
| fin2 | Clover (final artifact, shared exe) | 102.4 s | -1 | 200 s, marker stop | same: `/init` @15.8 s, 2 CPUs, MADT 2 type-9, resets 0 |
| o5a | OVMF (stock exe) | 82.4 s | -1 | 200 s, marker stop | `/init` @11.9 s, **2 CPUs**, 40/40, x2APIC OK, S3 ARMED, MADT 2 type-9, resets 0 |
| o8 | OVMF (stock exe) | 81.5 s | -1 | 130 s, marker stop | same |
| fin2 | OVMF (final artifact, shared exe) | 81.6 s | -1 | 130 s, marker stop | same: `/init` @11.9 s, 2 CPUs, 40/40, x2APIC OK, S3 ARMED, 2 type-9, resets 0 |
| s3t1 | OVMF (S3 test build) | 40.5 s | -1,073,741,819 (emulator panic) | 200 s | PI cycle: suspend -> resume -> re-arm `1/1 AP parked` -> `BSP re-launched` -> OVMF resume PPI; then the pre-existing AP1 park-stub prefetch panic |

`-1` is the harness terminating bochs at the stop marker; the run header records
wall time, exit code, the budget and `marker-stop-within-budget` beside every
log.

## 4. Rig (private files only)

`bochstest\run_q.ps1`, `bc_q_clover.txt`, `bc_q_ovmf.txt`, `clover_q.img`
(fresh copy of `clover_n_s3_master.img`, sha
`7955FD3F...`), `OVMF_q.fd`/`flash_q.fd` (copies), `lb_q.bin`, `lb_s3t_q.bin`,
`com1_q_*`, `com2_q_*`, `bochs_q_*`, `run_q_*`. Shared images/configs were only
read. `PcdSse42HvTestTriggerS3` is FALSE in the tree; the S3 test build
(`Sse42HvDxe_s3t.efi`, sha `C76220DF...`) was made by editing the build-tree copy
only, with a direct ReadyToBoot trigger (the 40 ms timer is not dispatched on
this rig), exactly like the earlier PI-cycle verification.

The diagnostic Bochs build is in `bochstest\qdiag\` (`bochs_diag.exe` built from
env-gated `BX_INIT_DIAG` instrumentation in `cpu/event.cc`, `cpu/vmx.cc`,
`cpu/cpu.cc`, `cpu/exception.cc`; `event.cc.orig`/`vmx.cc.orig` and the stock
`bochs_stock.exe` are kept there). The shared
`edkenv\Bochs\bochs\obj-release\bochs.exe` was restored byte-for-byte
(sha `899EC09D...`) and its sources carry no diagnostics; all acceptance runs
above used that stock binary.

## 5. New findings

1. **A VMX guest's first VM exit needs the guest's CR4 environment in the host
   state.** The exit trampoline spills XMM registers; `CR4.OSFXSR=0` in the
   host-state area makes that `movdqu` #UD, and the private IDT turns it into a
   silent halt. Copying CR4 (not just CR0/CR3) into a self-started AP is
   mandatory; it would fail identically on real Wolfdale.
2. **Bochs drops `deliver_INIT` at delivery time when the event is masked** - it
   does not latch - so an INIT that arrives while the target is in VMX root is
   lost, while one that arrives in non-root / HLT is latched and wakes the CPU.
   Both behaviours were observed in one run.
3. **WAIT_FOR_SIPI is the correct park for a self-started AP, and Bochs models
   its wake correctly**: `deliver_SIPI` takes the reason-4 exit synchronously,
   and the sender's emulated continuation is unharmed by the emulator's
   setjmp/longjmp (the sender's C frames live in emulated memory). HLT cannot be
   woken by INIT here once the CPU is parked in WAIT_FOR_SIPI, which is exactly
   why the OS's SIPI must be the launch signal.
4. **Locking x2APIC on a legacy platform without an IO-APIC replacement is not
   bootable for this guest** (timer storm at `PM: RTC time`). The xAPIC +
   IO-APIC configuration is required for Clover 2 CPUs.
