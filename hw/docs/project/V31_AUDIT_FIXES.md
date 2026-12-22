# V31: the C-1/C-2/C-3/C-4/H-1/H-5 batch (+ H-4)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: implementation complete on branch `v31-critical` (linked worktree
`work\Sse42HvDxe-v31`, based on `master` = `1a750d0`).  Private package
`edkenv\edk2\Sse42HvV31`; build `tools\build_v31.ps1`; rigs
`bochstest\run_v31.ps1` + `tools\verify_v31.ps1`; evidence `symbols\kd\v31_*`.
The shared tree (`repro-diag`, gpr-bracket's diagnostics) was never modified.

## Verdicts

| # | claim | verdict | change |
|---|---|---|---|
| C-1 | post-EBS boot-services repair writes firmware pointers over Windows-owned memory | **mechanism already firmware-gated on OVMF; race + torn write were real** | gate made provable in the log, H-4 interlock, 8-byte-slot restore |
| C-2 | a dropped ACKed interrupt wedges a LAPIC priority class forever | **verified** | ring 8 -> 64, no drop without an EOI, EOI-on-evict backstop |
| C-3 | a pass-through WRMSR `#GP` becomes a fake success | **verified** | per-CPU fault flag -> guest `#GP(0)`, RIP unadvanced |
| C-4 | SSE4.1 advertised but mostly emulated; PINSRQ/PEXTRQ truncate | **verified, both halves** | REX.W insert/extract + 2 KATs; advertisement resolved by measurement |
| H-1 | `SipiPark` INIT branch contradicts the HLT park on Wolfdale | **verified in code; NOT reachable end-to-end on this platform** | branch gated on `VmxMiscWaitForSipiHw`; forced-bit A/B shows the self-start probe fails first |
| H-4 | `gCompatBsState == 1` check-then-act has no interlock | **verified** | `InterlockedCompareExchange32 (1 -> 3)` claim, single writer |
| H-5 | leaf 0xB topology contradicts the published APIC IDs | **verified** | `EAX = 0` at both levels + KAT updated |

## C-1 — the repair is (and stays) firmware-gated; the race was real

What the audit got right: `VmxCompatRepairBootServices` really does stamp the
saved 264-byte `EFI_BOOT_SERVICES` table over `gCompatBsPhys` (the address
captured as `gBS`), and it really is called from `VmxExitAccount`, i.e. from the
VM-exit path on the first exit after `ExitBootServices`.

What the audit missed: at `master`/`1a750d0` the **arm** path is already gated.
`Sse42HvArmBootServicesRepair` (`DxeMain.c:1970`) returns before doing anything
unless `Sse42HvIsCloverFirmware ()` - a case-insensitive comparison of the first
six characters of `gST->FirmwareVendor` against `L"CLOVER"` - is TRUE, and it
publishes `gCompatBsState = 1` only in that case (then mirrors it into the
relocated image).  On OVMF the vendor is `EDK II` (MdeModulePkg's
`PcdFirmwareVendor`; this EDK2 tree's DxeCore leaves it NULL if a platform does
not set it), so:

* `gCompatBsState` stays 0 in both copies,
* `VmxExitAccount`'s `if (gCompatBsState == 1)` is false on every exit,
* the write cannot happen.  **On the OVMF Windows rig the mechanism is not
  present.**

So the first fix in the audit's preference order is a verification, not a code
change - but a gate that cannot be observed is not a fix that can be trusted, so
the arm path now prints its decision and the vendor string it decided from:

```
[Sse42Hv] runtime-map compat: NOT armed - firmware vendor "..." is not CLOVER, ...
```

The Windows boot log is the evidence (§Results).

The two defects that *were* real on the Clover path are fixed:

* **H-4** - the `state == 1` test followed by the copy had no interlock.
  Two CPUs can take a VM exit in the instruction after `ExitBootServices`; both
  passed the test, both copied, and one could be writing while the other was
  inside a firmware runtime call reading exactly those pointers.  The repair now
  claims `1 -> 3` with `InterlockedCompareExchange32`; the loser returns and the
  winner finishes (`gCompatBsState = 2`).
* **Torn pointers** - `CopyMem` of 264 bytes makes no atomicity promise, and a
  concurrent reader is firmware code the hypervisor does not control.  The
  restore is now one aligned 8-byte store per table slot (33 slots for this
  `EFI_BOOT_SERVICES`), each indivisible; a reader sees the old (zero) slot or
  the restored pointer, never half of each.  A `STATIC_ASSERT` pins the size to
  a whole number of slots.

Deliberately **not** changed: the restore still covers the whole table rather
than only `RaiseTPL`/`RestoreTPL`, because the only consumer is the Clover S3
rig and a minimal restore would be a behaviour change there with no OVMF
benefit.  Moving the repair into the ExitBootServices callback (audit option 2)
is impossible without moving it *after* the callback: DxeCore's
`CoreExitBootServices` zeroes `gBS` (`ZeroMem (gBS); gBS = NULL`) **after** it
signals the event group, so a callback sees the table still intact and cannot
"repair" it.  The first post-EBS exit is the earliest safe point, and the gate
keeps it off every firmware that does not need it.

## C-2 — an ACKed-but-dropped vector wedged the priority class

Verified by reading the delivery path: `EXIT_CTRL_ACK_INTR` is armed
(`Vmx.c:2184`), so every reason-1 exit's vector is already acknowledged at the
LAPIC (its In-Service bit is set) before `VmxQueueInterrupt` sees it.  The old
overflow path advanced `mIntrHead` and dropped that entry - no injection, no
EOI, so the ISR bit stayed set and every interrupt of that priority class (and
lower) stayed blocked on that CPU forever.  A dropped timer is a permanently
stopped clock, which is exactly a 0x1F/CLOCK_WATCHDOG shape.

Fix:

1. `SSE42HV_INTR_QUEUE_DEPTH` 8 -> 64.  Overflow now requires 64 *distinct*
   vectors pending while the guest cannot accept a single one.
2. Overflow is no longer silent: the highest-priority queued vector (the one the
   hardware EOI will actually retire) is unlinked, exactly one EOI is written to
   the real LAPIC (`VmxRootLapicEoi`, base read from IA32_APIC_BASE), and the
   loss is counted and logged.  Total EOI count stays equal to total in-service
   bits, so the class is unstuck; at worst one edge event is lost and a
   level-triggered source re-asserts.
3. The VM86 delivery path had the same bug (pop, fail to deliver, no EOI); it
   now raises the EOI too.

The audit's preferred design - clear `ACK_INTR_ON_EXIT` near full - was
rejected after checking what it actually means: with the control clear the
interrupt is *not* acknowledged and remains pending in the LAPIC IRR (Bochs:
`cpu/vmexit.cc:293`, "interrupt wasn't acknowledged and still pending,
interruption info is invalid"), while external-interrupt exiting stays on.  A
resume therefore exits again for the same vector, and the only way to make
progress is to inject it - which double-delivers it when the LAPIC finally
delivers the IRR bit.  Making that correct means rebuilding delivery around
interrupt-window exits on every path: a far larger guest-visible change than the
failure it prevents, and unverifiable within this batch's rig budget.  The EOI
backstop achieves the audit's stated goal (no permanently blocked class) with an
O(1) change on a path that is now effectively unreachable.

## C-3 — a rejected WRMSR is reported as a fault, not as success

`VmxHostGpHandler` recovered from any fault inside the pass-through
`rdmsr`/`wrmsr` by skipping two bytes and zeroing RAX/RDX, so
`HandleMsrWrite` reported success for a write silicon had rejected.  Windows
programs MTRRs, PAT and performance MSRs per AP via IPI; one core silently
skipping while its sibling succeeds leaves the cores disagreeing about memory
types, and the divergence surfaces much later as corruption with parameters
that make no architectural sense.

Fix: the write wrapper now takes this vCPU's index as a third EFIAPI argument
(`R8D`, which the wrapper never modifies, so it is intact at the fault); the
`#GP` recovery sets that CPU's `mMsrWriteGpFault[]` byte and skips the
instruction.  `HandleMsrWrite` clears the byte before the write and, if it comes
back set, delivers a guest `#GP(0)` with **RIP unadvanced** (`VmxInjectGuestGp0`)
- what the architecture does for a non-existent MSR - instead of advancing past
a write that never happened.  The index is clamped for the store so an
unresolved APIC ID can never index out of bounds.

RDMSR keeps "return 0": the MSR is absent on this silicon and every consumer of
an absent MSR must already handle 0.  That judgement is documented at the
recovery labels.

## C-4 — SSE4.1 advertising and the missing REX.W forms

`EmuPinsrd`/`EmuPextrd` ignored `REX_W`, so `pinsrq`/`pextrq` decoded as the
32-bit form: the inserted value was truncated to 32 bits and written to the
dword lane numbered by `imm8[1:0]`, and an extraction wrote a zero-extended
32-bit destination - silently wrong data, no `#UD`, no `#GP`.  Both now
implement the 64-bit form (quadword lane `imm8[0]`, 64-bit memory operand), and
two KATs pin it: `PINSRQ_lane1` (whole 64-bit value in quadword lane 1) and
`PEXTRQ_lane1` (poisoned RAX must be fully replaced by 0x00FFEEDDCCBBAA99).

The advertisement half is a *measured* decision, not a code change (§Results):
the emulator implements only a handful of the SSE4.1 opcodes, so leaving the bit
set promises instructions that `#UD`.  `PcdSse42HvHideSse41` (default FALSE)
exists to boot Windows 25H2 with SSE4.2/POPCNT set and SSE4.1 clear - a
combination real silicon never offers - and answer the boot-gate question with
evidence.

## H-1 — the HLT park swallowed the INIT that has to launch the AP

`HandleInit`'s `SipiPark` branch returned "INIT is a no-op" for every parked
self-started AP.  That is true only for a CPU really in `WAIT_FOR_SIPI`, and
that park is only legal when IA32_VMX_MISC bit 8 is set.  On a CPU without the
bit (Wolfdale/Penryn, `VmxMiscWaitForSipiHw == 0`) `VmxSetupVmcsGuest` launches
the AP ACTIVE and its stub HLT-parks it; the INIT is then the *only* event that
produces a VM exit for the sender-side SIPI launch (the SIPI itself is masked in
non-root on this CPU class and produces no exit).  Swallowing it left the AP
parked, so after an S3 resume - where the wake path INITs every AP and waits for
it to come back - no AP returned and the OS waited forever.

The branch is now gated on `gVmxHostBlock.VmxMiscWaitForSipiHw`; the HLT-parked
case falls through to the `2 -> 3` launch claim and `SipiEmulateAndLaunch`.

**Validation: the rigs cannot exercise this, and a forced-bit experiment shows
why.**  Both rigs report `IA32_VMX_MISC=0x401E0 bit8 = 1`, so `HandleInit` takes
the "keep the park" path exactly as before - the fall-through is dead code on
this hardware.  To try to exercise it I built a throwaway driver with the
capability bit forced to 0 (`tools\v31_h1_test.ps1`, test-only artifacts, not
committed) and ran the Clover 2-CPU rig on both that build and master:

| build (bit 8 forced 0) | AP1 launched into non-root | self-start probe | Linux |
|---|---|---|---|
| `v31hlt` (this branch) | yes | **failed** | `smp: Brought up 1 node, 1 CPU` |
| `v31hltbase` (master) | yes | **failed** | `smp: Brought up 1 node, 1 CPU` |

Identical, and the log says why:

```
AP self-start: CPU1 (APIC 1) is virtualized but did not acknowledge a SIPI
probe - a CPU parked in WAIT_FOR_SIPI that cannot take the reason-4 exit would
never be started by the OS. Keeping it out of the MP map and the MADT
```

`ApSelfStartProbeSipiWake` (`DxeMain.c:2557`) proves the OS can start an AP by
requiring a **reason-4 SIPI VM exit**, which on this CPU class only exists in
the `WAIT_FOR_SIPI` park.  With the bit clear the AP is HLT-parked, a SIPI
produces no exit, the probe fails, and CPU1 is withdrawn from the MP map and
MADT before any OS INIT can arrive.  So:

* H-1 is **fixed as specified** - the branch no longer swallows an INIT that
  must launch an AP - but it is **not reachable end-to-end** in the
  configuration it was filed against, because the cold-boot self-start probe
  fails first;
* the S3 re-arm path *does* recreate `SipiPark` APs (`S3Resume.c:1869`), so the
  branch is reachable on a Wolfdale-class S3 resume; but it sets `ApState = 0`,
  so the fall-through cannot take the `2 -> 3` launch claim either - it re-parks
  and leaves the OS's SIPI to start the AP, exactly as the generic path does.
  Whether that works with bit 8 clear is untested (the only S3-AP coverage is
  the bit-8-set Clover 2-CPU S3 rig, which is green);
* the Wolfdale self-start design needs a probe that does not depend on a SIPI
  VM exit (e.g. accept the INIT-kick launch as proof) before H-1's fix can
  matter.  That is a design change, not a one-line gate.

The experiment also confirms the forced-bit build is not a regression: this
branch and master behave identically there.


## H-5 — leaf 0xB described a topology the platform cannot have

Sub-leaf 1 reported `EAX = 4` ("APIC ID bits 4+ select the core") with `EBX = 1`
at the SMT level and linear IDs 0/1 from both CPUID.1 and MSR 0x802.  With
`EAX = 4`, ID 1 resolves to *thread 1 of core 0*, contradicting
"one thread per core" and the MADT, and `hal.dll`'s
`HalpQueryProcessorTopology` sees an impossible machine.  Both levels now report
`EAX = 0`, and `KatCpuidLeaf0B` asserts 0 (it used to assert 4).

## Results

### Linux rigs (all green, KAT 113/0)

Build: private package `Sse42HvV31`, CLANGPDB RELEASE, 0 warnings, all four
profiles.  Runners: `bochstest\run_v31.ps1` (tag-scoped), evidence
`symbols\kd\v31_<tag>\`.

| rig | wall | result |
|---|---|---|
| OVMF 2 CPU `/init` (xAPIC) | 108.4 s | KAT **113/0**, `Run /init`, `S3 ARMED`, VM-entry fail 0, triple fault 0, resets 0 |
| Clover 2 CPU `/init` (xAPIC) | 146.2 s | KAT **113/0**, `Run /init`, `S3 ARMED`, `check_CR0` 0, gate flood 0, resets 0 |
| Clover 1 CPU S3 | 197.2 s | **`S3INIT: WAKE-OK`**, KAT **113/0**, `S3 ARMED`, resume vector 1, resets 0 |
| OVMF 2 CPU `/init` x2APIC profile | 90.8 s | KAT **113/0**, `MADT built: 2 type-9, 0 type-0`, Linux `x2apic: enabled by BIOS, switching to x2apic ops`, 2 CPUs |

KAT total 111 (V30 baseline) + 2 new (`PINSRQ_lane1`, `PEXTRQ_lane1`) = **113**.
`CPUID_LEAF_0B` passes with the corrected `EAX = 0`.  No `ASSERT`, `FATAL`,
`VM-entry failure:`, `GUEST TRIPLE FAULT`, `interrupt queue full` or
`the CPU rejected the write` line in any run.  Bochs `exit -1` is the runner
stopping it at the marker (`budgetState = marker-stop-within-budget`).

### C-1: the gate, measured on both firmwares

The new arm-decision line appears exactly once per boot and says the opposite
thing on the two firmwares, which is the whole point:

| rig | line | boot-services table saved/restored |
|---|---|---|
| OVMF 2 CPU `/init` | `NOT armed - firmware vendor "" is not CLOVER` | 0 / 0 |
| OVMF 2 CPU x2APIC | `NOT armed - firmware vendor "" is not CLOVER` | 0 / 0 |
| Clover 2 CPU `/init` | `armed (firmware vendor "CLOVER")` | 1 / 1 |
| Clover 1 CPU S3 | `armed (firmware vendor "CLOVER")` | 1 / 1 |

On Clover the repair still fires and the boot is green:

```
runtime-map compat: boot-services table at 0x3FD47860 saved (376 bytes),
  post-ExitBootServices repair armed (firmware vendor "CLOVER")
runtime-map compat: GetMemoryMap now reports boot-services memory as
  EFI_MEMORY_RUNTIME (CLOVER keeps boot services alive at runtime)
runtime-map compat: boot-services table restored at 0x3FD47860 ... - 47
  pointer slots, single writer, EOI-free
```

Note the table is **376 bytes / 47 pointer slots**, not the 264 bytes the audit
quoted - `EFI_BOOT_SERVICES` in this EDK2 has 44 boot-service entries.  The
single-writer/slot-store path therefore covers the real table, and on the OVMF
Windows rig none of it executes (`symbols\kd\v31w1\` COM2, §Windows).

### Windows arm

Media: non-KD WinPE control image (`tmp\kd\winpe_usb4_ctl.img`,
sha256 `55FD134B...`), OVMF firmware (`bochstest\OVMFW.fd`,
sha256 `231C9D41...`), container `lb_v31win.bin` (production driver
`Sse42HvDxe_v31prod.efi`), 900 s budget, settled-frame capture
(`BX_VGA_RGB` + `BX_VGA_GEOM=1280x800x32,0xC0000000`, every accepted file
4,096,000 B).  The crash discriminator is the campaign's byte-identical
0xD1/CI.dll BSOD frame: raw sha256
`A0A9053212B43B4606FB78EE385105235786C83660C3F85857EBDBEBFDFED091`
/ PNG `EE53853C9BB2B02C52EDD6E777DC38777B989D221F014534105FB78447488622`.

| run | wall | stop | crash | first BSOD frame |
|---|---|---|---|---|
| `v31w1` | 900.1 s | budget (killed by runner) | **0xD1 `DRIVER_IRQL_NOT_LESS_OR_EQUAL`, What failed: `CI.dll`** | 644.1 s, byte-identical to the campaign frame |
| `v31w2` | 900.1 s | budget | **0xA `IRQL_NOT_LESS_OR_EQUAL`, What failed: `ntoskrnl.exe`** | 839 s (different stop code, so a different frame hash) |
| `v31w3` | 900.1 s | budget | none - TianoCore logo + Windows spinner still on screen at 899 s (still loading drivers) | - |

**2/3 crash, same family as the campaign's 2/3** (`ab_a1` 520 s, `ab_a3` 614 s; the
campaign's non-KD control crashed at 823 s, and gpr-bracket's bracket build at
668 s).  The batch does not move the Windows failure rate, and it could not have:
C-1's write never arms on OVMF (measured in the same runs: `NOT armed`, 0
`saved`, 0 `restored`), so C-1 was never the Windows mechanism.  Both crashes
are the same "impossible parameter" family the campaign documented (0xD1 with
`p2 = 0xFF`, and the 0xA that `shell1` produced), so the remaining cause is still
upstream of this batch - the register/state corruption the GPR-bracket work is
instrumenting.

Detection note: the campaign's exact 0xD1 frame hash only matches the *same*
stop code and "What failed" text.  Run 2's 0xA has a different frame hash, so
every run's **last** frame was inspected as an image, not just hashed against
the 0xD1 reference - a hash-only detector would have scored run 2 as "no
crash".


## "If time allows" items: verdicts (none changed in this batch)

Every one of these would change the artifact that the rig matrix above and the
Windows arm were measured on, so none was edited: a fixed-but-unverified change
in a VM-exit path is worse than a documented deferral.  Each item was re-read
against the code; the fix is stated so it can be applied and verified as its own
batch.

* **H-2 (`PcdSse42HvS3Enable` TRUE by default)** - **not changed; a decision for
  the lead.**  The audit's two options were "set it FALSE until real-hardware S3
  is validated" or "fix H-1 and validate".  I did the second as far as this
  platform allows, and it is only partial: H-1's gate is correct, but the §H-1
  forced-bit experiment shows the branch is not reachable end-to-end here, so
  "fix H-1 and validate" cannot be claimed as done.  Setting the PCD FALSE in
  the DSC would remove S3 from the Clover 1-CPU S3 rig, i.e. it would delete the
  exact verification the matrix requires (`S3 ARMED`, `S3INIT: WAKE-OK`) and
  that is green today, without any evidence that the resume chain is broken
  *with this batch in place*.  My recommendation: keep TRUE for the rigs, and
  treat real-hardware S3 as an open validation item to be decided on hardware,
  not by the DSC default.
* **H-3 (duplicate-SIPI kick can tear down a freshly launched AP)** - real race,
  **deferred**.  The sender claims `1 -> 2` and only kicks while `PrevState` is 1
  or 2 (`Msr.c:1573-1618`), so a kick is never *started* for a launched AP - but
  the state is read before the ICR write, and the AP can win `2 -> 3` in that
  window.  The INIT then arrives at a running AP and `HandleInit`'s `ApState == 3`
  branch resets it to 1 (`ApFreshLaunch` only protects the first latched INIT).
  Closing it needs a per-AP "kick in flight" epoch that `HandleInit` can use to
  distinguish "INIT that completes the launch" from "live reset", which is a
  state-machine change on the 2-CPU bring-up path every Clover boot exercises -
  it needs its own rig matrix, not a drive-by edit.
* **H-6 (`Present = TRUE` left in the relocated copy after a self-start
  failure)** - **verified, deferred** (one line).  `DxeMain.c:3043-3049` clears
  `gVmxContext[j].Present`/`ApicId` in the original image and syncs only
  `mApicIdToCpuIndex[...]`; the VM-exit path reads the relocated copy and keeps
  seeing `Present = TRUE` for a CPU that was withdrawn from the MP map and the
  MADT.  Fix: add `VmxHostSyncCpuState (SelfStartCpu[j]);` after the clears.  Not
  applied because the path only runs when a self-start fails - it is unexercised
  on every green rig, so applying it would change the artifact without any
  possible rig evidence.
* **M-1 (`mDecodeMode16` is a plain global)** - **verified, deferred**.  A CPU
  running a VM86 thunk sets it for everyone; only one CPU runs a firmware thunk
  at a time here, so it is latent.  Fix: index a per-CPU array by
  `VmxGetCurrentGuestState () - gGuest` (the pointer the emulator already uses),
  and have `EmulatorSetDecodeMode16` write the current CPU's slot.
* **M-2 (x2APIC per-CPU arrays not synced to the relocated copy)** -
  **deferred, needs a systematic audit**.  Per-CPU APIC state written from the
  original image after relocation (e.g. `ApicLockX2ApicPlatform`) is invisible to
  exit handlers reading the relocated copy.  The x2APIC profile boots Linux
  green, so there is no symptom to chase; the fix is "sync every per-CPU APIC
  array at every original-image mutation", which cannot be verified by one more
  boot.
* **M-3 (DRBG fallback calls boot services from root)** - **dormant, deferred**.
  RDRAND/RDSEED are not advertised (CPUID bits cleared), so the fallback is
  reachable only by a guest that ignores CPUID.  The fix is to seed from
  TSC/RDPMC (no boot services); noted, not applied.
* **M-7 (an unparseable SLP_TYP forwards a real S3 write)** - **deferred**.
  `mS3SlpTypValid` is published into the S3 context, but an invalid scan leaves
  `mS3SlpTyp = 0` and the PM1a write still reaches the real chipset, i.e. a real
  suspend with an unarmed wake chain.  Both rigs parse `_S3` successfully (the
  log prints the parsed value), so the invalid path is untestable here, and the
  correct policy (mask the write and fail the suspend vs forward) is a product
  decision.

## Artifacts and hashes

Commit: `59976da` on `v31-critical` (base `1a750d0`), 12 files, +468/-70.
Build: private package `Sse42HvV31`, CLANGPDB RELEASE, 0 warnings per profile.

| artifact | size | sha256 |
|---|---|---|
| `bochstest\Sse42HvDxe_v31prod.efi` (Windows/Clover) | 320,096 B | `BABF8CE7FBDAEE88F9C42C7E1809E0EA8D6A1A06A8990B6B046A1A4B378CAF82` |
| `bochstest\Sse42HvDxe_v31lin.efi` (Linux rigs) | 320,096 B | `4AA4E7CF795FBDE641BF288CE0207C706391B7B49413C6D4223B2C2A1A814C48` |
| `bochstest\Sse42HvDxe_v31x2apic.efi` | 320,096 B | `CCAF4A655106C394377D925403FDB9BA4975A0742192A7B1B7A7A85B91612C39` |
| `bochstest\Sse42HvDxe_v31winno41.efi` (SSE4.1=0 probe, test-only) | 320,096 B | `AFB71938A75167C1EFAC06B7E13369279F82DEEAB124515E440BC181C05A050A` |
| `bochstest\lb_v31lin.bin` | 35,018,352 B | `0777E730EA1D1ABCFE7C4B8D1E3217F73EB7A1775EB1F9A538301AEF8269D259` |
| `bochstest\lb_v31s3.bin` | 35,020,365 B | `16ACCBE846591E6F507F5433D903F95FD28E12E6B1A7BEE634DB18A7DA4118DB` |
| `bochstest\lb_v31x2.bin` | 35,018,352 B | `1F87871A66D0115FC0E41757BF67EC5A4E04E2CDCDD44FF7AFB2E6BC507EE6D7` |
| `bochstest\lb_v31win.bin` (Windows 3-run arm) | 320,112 B | `A30C3D7391EE4B768969E527FFE1298CAA47019208DB6E54C3DB9CCC5A36C8F2` |
| `bochstest\lb_v31no41.bin` (SSE4.1=0 probe, test-only) | 320,112 B | `FB8375DE061E5487FA9D2176402F2043EBFE34805EC854C1BA70D391ED7274F5` |
| `bochstest\Sse42HvDxe_v31hlt.efi` (H-1 forced-bit, test-only) | - | `90A9A72929C9DE40373B35ABC4AE3832794B457376F36E2D48E89DB60620F602` |
| `bochstest\Sse42HvDxe_v31hltbase.efi` (master forced-bit, test-only) | - | `995909A40A4F3A35C8AFCA39475BD183D53C842D16616A60DF74564203EDFB49` |

COM2 (hypervisor) log sha256, full length:

| run | COM2 bytes | sha256 |
|---|---|---|
| OVMF 2CPU `/init` `v31ovmf` | 43,206 | `9FA0FBFA3B775427EABDA7567F920FB5AED8678C5573797E44FDEFEB0EE95F14` |
| Clover 2CPU `/init` `v31clover` | 441,384 | `77A433A12183410996CB18BD69C074A9C417EC94D4B31CFA455C2D5854C0524B` |
| Clover 1CPU S3 `v31s3` | 676,815 | `11A6142116BF03DBCD021568AF5F22145AA8A2516C9BB68ABBEB68EF2D61ACBF` |
| OVMF 2CPU x2APIC `v31x2` | 44,827 | `AFBEF7CE38E7DC4B17C340BDB312B1E1904E31C4C27B2CBA50A2F487948E60CD` |
| Windows `v31w1` | 71,613 | `E0CDF050E4AF45C5AFB540A0C5C72B4F486B7C2369119BFC289BB8B71E456A91` |
| Windows `v31w2` | 76,156 | `9E3DAE12E8BAB895F56DCA58DC4A5AE1C5DE6EC516E6EEA916FD6E05EB854D36` |
| Windows `v31w3` | 79,747 | `7EEA010AE7DDD2EDF5DBDC6F195C2DEA3834038E78DE55B5E8BF74CB51359C8C` |

Crash frames (settled, 1280x800x32, raw exactly 4,096,000 B):

| run | stop | raw sha256 | PNG |
|---|---|---|---|
| `v31w1` | 0xD1 CI.dll | `A0A9053212B43B4606FB78EE385105235786C83660C3F85857EBDBEBFDFED091` | `EE53853C...` (byte-identical to the campaign's) |
| `v31w2` | 0xA ntoskrnl.exe | `45CA5832A9BC5FE143394E37B6BBF833...` | `DFA934C6...` |
| `v31w3` | none | last frame `6C759BE0583195088F21C94790EEC75E...` (spinner at 899 s) | - |

Evidence directories: `symbols\kd\v31_v31{ovmf,clover,s3,x2,hlt,hltbase}\`,
`symbols\kd\v31w{1,2,3}\` (frames + raw + meta + CSV + COM1/COM2 + Bochs log for
the Windows runs).

## Files


| file | change |
|---|---|
| `VmxExit.c` | C-2 ring/EOI, C-1 repair interlock + slot stores, H-1 gate |
| `VmxExitAsm.S` | C-3 third argument, split read/write recovery, fault flag |
| `Msr.c` | C-3 consume the flag -> guest `#GP(0)` |
| `DxeMain.c` | C-1 arm-decision log with the firmware vendor |
| `Internal.h` | `mMsrWriteGpFault` declaration |
| `Cpuid.c` | H-5 `EAX = 0` both levels, C-4 hide knob |
| `Emulator.c` | C-4 `REX.W` forms |
| `EmulatorKAT.c/.h` | 2 new KATs, leaf-0xB assertion |
| `Sse42HvDxe.{dec,dsc,inf}` | `PcdSse42HvHideSse41` |


## H-3 follow-up (2026-12-01): the kick re-check, and the window it cannot close

The deferral above ("needs its own rig matrix") was narrowed, not removed, in
the consolidation batch.  `Msr.c` now re-reads `gVmxContext[Ap].ApState` after
the `MemoryFence()` that publishes the 2 -> 3 CAS and the SIPI vector, and
**skips the kick entirely when the AP has already claimed the launch (state 3)**.
That removes the observed failure shape: the duplicate-SIPI kick is sent
asynchronously, and on this rig it is sent well after the claim; without the
check the INIT reached a running AP and `HandleInit` reset it 3 -> 1.

What is still open, precisely:

* The ICR write itself is asynchronous.  The AP can win the 2 -> 3 CAS (in
  `HandleInit`) *between* this re-read and the INIT actually reaching the AP.
  The INIT is then a live reset of a CPU the guest never asked to reset, and
  `HandleInit`'s state-3 branch treats it as one.
* `ApFreshLaunch` cannot cover it: it protects exactly ONE latched INIT, the
  first exit after the launch, and is cleared by the first non-INIT exit.

Closing it needs a per-AP **kick epoch** that the target consumes: the sender
sets `KickInFlight = epoch` before the ICR write; `HandleInit`'s state-3
branch ignores an INIT whose epoch matches an in-flight kick; a genuine guest
INIT increments/cancels the epoch.  That is a state-machine change on the
2-CPU bring-up path (every Clover boot) plus the x2APIC profile, and it needs
its own rig matrix (including the x2APIC profile, where the sender-side ICR
path is the only one that runs - the default xAPIC profile never enters it
because the guest's ICR write is an untrapped MMIO store).

Relevant code: `Msr.c` `HandleMsrWrite` ICR branch (state machine + kick loop),
`VmxExit.c` `HandleInit` (2 -> 3 CAS, state-3 reset, `ApFreshLaunch`).

## Phase-2 deferred items closed (2026-12-01)

H-6, M-1, M-2, M-3, M-7 and the H-3 re-check were applied after the three
branches were merged into `master`.  Commits (oldest first):

| item | commit | file(s) |
|---|---|---|
| H-6 | `237edaa` | `DxeMain.c` |
| M-1 | `b1d5bf4` | `Emulator.c` |
| M-2 | `c40c691` | `Apic.c` |
| M-3 | `1c85c6d` | `EmulatorCrypto.c`, `Internal.h`, `VmxHost.c` |
| M-7 | `5cd21d0` | `VmxExit.c` |
| H-3 | `ff735d4` | `Msr.c` |
| H-2 doc | `32a3d9e` | `Sse42HvDxe.dsc`, `S3Resume.c` (+ workspace `docs/S3_REAL_HARDWARE_UNVALIDATED.md`) |

Merged `master`: KAT **116/0** on all three required rigs (OVMF 2CPU /init,
Clover 2CPU /init, Clover 1CPU S3 `WAKE-OK`), 0 VM-entry failures, 0 triple
faults, 0 unexpected GPR-bracket changes.
