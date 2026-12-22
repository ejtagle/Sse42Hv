# S3 on VT-x with every AP: the FACS wake chain and the PI boot-script dispatch

**Outcome (current state):** the VT-x S3 cycle with every AP is proved in Bochs
on both resume branches and gated into CI; every S3 test runs three
suspend/resume cycles.  One image carries both back-ends
and the CPU gate selects one at runtime from the CPUID vendor string
(the AMD-V back-end is compiled in unconditionally; no build can drop it).
Current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Scope: the VT-x S3 path (`S3Resume.c`, `VmxExit.c`, the rig variants),
`.github/scripts` and `docs/`.  No `hw/svm` behaviour, no CPUID overlay, no
`Sse42HvRefusal`, no `hw/blobs`, no Bochs patch change.

Every result below is **Bochs 3.1.devel, OVMF/CLANGPDB, Intel VT-x, 2 CPUs,
1 GiB, no disk**, with the committed patch series (no patch was added or
changed).  Nothing here is a board result and nothing here is an OS result.

---

## 1. The cycle, and why it is the same cycle as AMD-V

S3 is a rail-level power-down: DRAM is retained, the CPUs are reset.  On both
backends that destroys every piece of non-architectural state - `EFER.LME`,
`CR4.VMXE`, `IA32_FEATURE_CONTROL`, the APs' VMX state, the host GDT/IDTR - and
keeps only RAM.  So the instruction that wrote `SLP_EN` is gone: the guest must
be **entered** at its own firmware waking vector, in the mode a reset entry has,
not have its `#VMEXIT` advanced.  The contract is backend-neutral and lives in
`S3Wake.h`; only the rebuild differs (`VMXON`/`VMPTRLD`/`VMLAUNCH` here,
`VM_CR`/`EFER.SVME`/`VM_HSAVE_PA`/`VMRUN` on AMD-V).

VT-x has **two** resume mechanisms, and only one of them can ever run on the
target board:

| branch | selected when | what runs before the OS vector |
|---|---|---|
| **legacy FACS wake chain** | the firmware has **no** `EFI_S3_SAVE_STATE_PROTOCOL` - the shipping condition: the board is an AMI legacy BIOS and the product boots through DUET, which has no PI S3 stack | the driver's own `< 1 MiB` stub, entered by the platform reset.  It rebuilds VMX, re-parks the APs and `VMLAUNCH`es the OS's vector as a VM86 guest |
| **PI boot-script dispatch** | the firmware publishes the protocol (OVMF/UEFI) | the firmware's S3 resume replays its boot script and calls a registered `EFI_BOOT_SCRIPT_DISPATCH_OPCODE` entry (`S3VmxReArm`), which rebuilds VMX, re-parks the APs and re-launches the firmware's own script-executor context as a VMX guest; the firmware then transfers control to the FACS waking vector |

Both were measured end to end, on their own firmware.  This matters because the
branch that ships is the legacy one, and it had never completed a cycle.

---

## 2. The rig

Two rig-only OVMF/CLANGPDB variants built by `.github/scripts/prepare-ovmf.ps1`
with the S3 changes, with the driver and `CiLauncher` embedded in
`DXEFV`:

| variant | firmware | purpose |
|---|---|---|
| `s3legacy` | OVMF with its PI S3 stack, `PcdSse42HvS3ForceWakeChain=TRUE` (rig-only, default FALSE in every shipped build), `PcdSse42HvS3WakeChainPorts=TRUE` (the emulator's private 0x4FA vector channel) | the legacy FACS wake chain |
| `s3launcher` | OVMF with its PI S3 stack, both rig PCDs FALSE | the PI boot-script dispatch |

`CiLauncher` is built with the test-only `CI_LAUNCHER_S3` block (default 0 in
the committed image).  After `ExitBootServices`, **as the hypervisor's guest**,
it:

1. copies its real-mode resume blob into a page it reserved below 1 MiB;
2. writes that address into **both** FACS waking-vector fields - the guest's own
   vector, exactly what an OS does;
3. writes `SLP_TYP=S3|SLP_EN` (`0x2401`) to the FADT's PM1a_CNT port.

The `s3launcher` variant uses the **32-bit** blob (`CiS3Resume32.nasm`) because
OVMF's `S3ResumeBootOs` takes the 32-bit protected-mode transfer
(`AsmDisablePaging64`, `CS=0x10`, paging off) when `X_FIRMWARE_WAKING_VECTOR` is
non-zero; a 16-bit blob is the wrong mode for that entry.  The `s3legacy` variant
uses the real-mode blob (`CiS3Resume.nasm`), because the driver's stub enters the
32-bit FACS field in VM86 itself - the mode a real legacy wake entry has.

Both blobs print, on COM1, `R` (entered at the stashed vector), `V` + the
`CPUID.40000000H` vendor (`Sse42HvDxe` - the leaf exists only when the VMM is
active) and `M` + the `S3GN` magic, and then idle in `hlt`.

Firmware hashes (4,194,304 B each):

* `OVMF-ci-s3legacy.fd` SHA256 `5BD2A7390F51E5458E7B49C801DF74DD8416894133B0A2C30E3F86450FFA7D30`
* `OVMF-ci-s3launcher.fd` SHA256 `33C125EF620EA75CC7746541059F0032A8A13B2808981E33422AD772D022CE6F`

The firmwares assert the compiled PCD set from `AutoGen.h` after the build
(`S3Enable=TRUE`, `S3TestArm=TRUE`, `S3WakeChainPorts` TRUE/FALSE per variant,
`S3ForceWakeChain` TRUE/FALSE per variant, `Verbose=FALSE`, xAPIC).

---

## 3. The legacy FACS wake chain, measured

Guest: `legacy-final`; driver log COM2, guest/loader COM1, Bochs log.  The
kernel sequence, verbatim (committed extract: [logs/s3-vtx-legacy-measured.txt](logs/s3-vtx-legacy-measured.txt)):

| milestone | evidence |
|---|---|
| M0 the guest publishes its own vector in both FACS fields | com1: `CI-LAUNCHER: S3 test - FACS+0x0C=0x000000000009D000 FACS+0x18=0x000000000009D000` |
| M1 the SLP_EN write is trapped and classified armed/S3 | com2: `S3 IO: OUT 0xB004 <- 0x2401 (size 2) SLP_TYP=1 S3=1 S5=0 armed=1 chain=1 slptyp=1/1 class=1 facs=0x3FBFB000 page=0x9F000` |
| M2 the hook reads the guest's vector from the FACS | com2: `S3 wake: FACS=0x3FBFB000 len=0x40 ver=2 guest FWV=0x9D000 X_FWV=0x9D000 page=0x9F000 backend=1` |
| M3 both raw values are stashed and the stub is published | com2: `S3 wake: published stub 0x9F000 - guest FWV 0x9D000 stashed (block+0x68), X_FWV 0x9D000 stashed (block+0x70); FACS+0x0C=0x9F000` (ports 0x4FA..0x4FD written for this emulator).  The publish sets FACS+0x0C to the stub and **zeroes** FACS+0x18, so the firmware takes the real-mode transfer (see `docs/S3_PI_16BIT_TRANSFER.md` §3.1 and `docs/WINPE_VGPU_S3.md` §3.21) |
| M4 every AP is parked **before** the BSP teardown | com2: `S3 ENTRY: parking 1 AP(s) before BSP teardown`, `S3 entry: 1/1 AP(s) parked (0 configuration or IPI failure(s))` |
| M5 the real `OUT` executes; the exit is not resumed | com2: `S3 entry: BSP VMX off, issuing real sleep OUT 0x2401 -> port 0xB004` |
| M6 the platform suspends and restarts at the stub | bochs: `ACPI control: suspend to ram`, `ACPI: S3 resume will start at firmware waking vector 0x0009f000`, `cpu reset: S3 resume, waking vector 0x0009f000` |
| M7 the 16-bit stage runs after the reset | com1: `AMG4PEC3LK` (entered, block magic, descriptor tables, CR4, CR3, EFER, CR0, 32-bit, long mode, calling the C stage) |
| M8 VMX is rebuilt from the reset state | com2: `S3 WAKE: block: vmxon=0x3EDC8000 vmcs=0x3EDC9000 pml4=0x3ED66000 pdpt32=0x3FB61000 cr0=0xE0000031 cr4=0x620 cpu=2` |
| M9 every AP is re-parked under the rebuilt hypervisor | com2: `S3 WAKE: AP1 park slot=0x9E000 flag=0x9E110 vmcs=0x3EDD0000 flag_value=1`, `S3 WAKE: 1/1 AP(s) parked under the hypervisor` |
| M10 the guest is entered at its own vector | com2: `S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = 9D00:0000 (linear 0x9D000), the OS's own wake vector` |
| M11 the guest's resume path runs under the hypervisor | com1: `RV346573534476483200006578M334E4753` (`R`, `V` + `Sse42HvDxe`, `M` + `S3GN`) |
| M12 the guest idles in a VM86 `HLT` | com2: `S3 WAKE: HLT idle at rip=0x52 - VM86 HLT retired as an idle; RIP continues at 0x53 on the next entry` |

The launch invariant, VT-x form: the wake entry requires `Parked ==
Expected` (exactly every AP; a mismatch halts - `S3WakeChainEntry`), and the
guest's `CPUID.40000000H` vendor leaf proves the BSP is inside VMX non-root
while every other CPU is parked under VMX.  That is the same property
`SvmApVerifyLaunchInvariant` checks on AMD-V; VT-x has no separate helper.

---

## 4. The PI boot-script dispatch, measured

Guest: `pi-final`.  The platform publishes no waking vector to the emulator on
this branch (the driver does not write the private ports), so Bochs performs a
cold reset and OVMF detects S3 from its preserved context/boot script (committed extract: [logs/s3-vtx-pi-measured.txt](logs/s3-vtx-pi-measured.txt)):

| milestone | evidence |
|---|---|
| M0 the SLP_EN write is trapped on the PI branch | com2: `S3 IO: OUT 0xB004 <- 0x2401 ... armed=1 chain=0 ... class=1` |
| M1 every AP is parked before the teardown | com2: `S3 ENTRY: parking 1 AP(s) before BSP teardown`, `S3 entry: 1/1 AP(s) parked` |
| M2 the real `OUT` executes; the exit is not resumed | com2: `S3 entry: BSP VMX off, issuing real sleep OUT 0x2401 -> port 0xB004` |
| M3 the platform resets as an S3 resume | bochs: `ACPI control: suspend to ram`, `ACPI: no firmware waking vector reported - S3 behaves as a cold reset` |
| M4 OVMF enters its S3 resume and replays the boot script | com1: `Enter S3 PEIM`, `S3ResumeExecuteBootScript()` |
| M5 the dispatch opcode calls `S3VmxReArm` | com1: `BootScriptExecuteDispatch - 0x3EB761EE`; com2: `S3 RESUME: boot-script dispatch - re-arming the hypervisor` |
| M6 every AP is re-parked under the rebuilt hypervisor | com2: `S3 resume: 1/1 AP(s) parked under the hypervisor` |
| M7 the BSP is re-launched into VMX non-root | com2: `S3 resume: BSP re-launched into VMX non-root - wake vector will run as a guest` |
| M8 the script completes and the firmware transfers to the OS vector | com1: `S3BootScriptDone - Success`, `S3ResumeBootOs() Stack Base: 0x3FF8D3A0`, `Transfer to 32bit OS waking vector - 9E000` |
| M9 the guest's own resume path runs under the hypervisor | com1: `RV346573534476483200006578M334E4753` |
| M10 the guest's 32-bit `hlt` is a normal HLT exit | no dedicated INFO line exists in the shipped debug mask; the guest stops producing output after the marker.  The legacy branch's VM86 idle is the one with an explicit marker (M12 there) |

---

## 5. Defects fixed on the VT-x S3 path

All four were found by the cycle itself; each is fixed, and the
failure evidence is quoted so the fix ships with its counterfactual.

1. **The trap read the wake page from the relocated image's statics.**
   `S3GetArmState` used the file-scope `mS3WakePage`, but the `SLP_EN` trap runs
   from the relocated image copy, where that static is still 0 (only the
   per-CPU context array is published).  The measured failure:
   `S3 wake: no FACS (0x3FBFB000) or no wake page (0x0) at the SLP_EN trap -
   refusing the S3 write`, i.e. a fail-closed refusal and no suspend.  It now
   reads `S3WakePagePhys`/`S3WakePml4Phys` from the context (published by
   `S3ResumeArm`), with the statics only as the pre-arm fallback.
2. **`CR4.PAE` was not host-owned while the PG=0 illusion was armed.**
   `AsmDisablePaging64` clears `CR0.PG`, then `EFER.LME`, then `CR4.PAE`.  PAE is
   an *unmasked* CR4 bit, so the processor applies that write natively (this is
   architectural VT-x, not a Bochs gap - Bochs implements exactly the SDM rule
   `(mask & read_shadow) != (mask & value)`).  The hypervisor forces real
   `CR0.PG=1` for the illusion, so real `PAE=0` with `PG=1` is an invalid paging
   state and the next instruction triple-faulted: measured
   `*** GUEST TRIPLE FAULT *** rip=0x3FF8D39A ... cr4=0x2640` (PAE gone) right
   after the thunk's `mov cr4`.  The illusion now adds `CR4.PAE` to the CR4
   guest/host mask when it arms and restores the guest's own PAE when it
   disarms, so the write exits and `HandleCrAccess` keeps the real bit while the
   read shadow reports the guest's value.
3. **A VM86 `HLT` in the S3 wake guest was skipped, not emulated.**  The legacy
   wake blob's `hlt; jmp $` is a privileged instruction in VM86; the generic
   `#GP` policy "skip one byte and resume" re-executes the HLT on the next
   iteration (the `jmp` goes back to it), and each iteration printed a skip
   line - measured: 46,000+ `VM86: unhandled #GP ... bytes=F4 EB FD` sites and
   no idle.  The wake phase now retires the HLT itself, logs the idle once, and
   resumes ACTIVE.  It must not use the VMCS HLT activity state: VM entry
   validates `SS.DPL == 0` for HLT and a VM86 guest's SS.DPL is 3 (measured:
   doing it anyway produced `VM-entry failure: reason=33 (InvalidGuestState)
   field=7 ... rip=0x53`).  The result is a busy idle: one #GP exit per HLT
   iteration, so interrupts/timers are still delivered, and no serial flood.
4. **Rig-only, but worth recording:** modelling "a firmware with no PI S3
   stack" by deleting `S3SaveStateDxe` from OVMF makes `QemuFwCfgS3Dxe` (which
   locates the protocol at `EndOfDxe`) call a NULL interface and the firmware
   takes a `#GP` (`RIP=0`, `RAX=EFI_NOT_FOUND`).  The rig now keeps the module
   and forces the branch with the default-FALSE `PcdSse42HvS3ForceWakeChain`.

Also rig-only: the PI variant needs the 32-bit blob (see section 2); the
16-bit one is entered at `CS=0x10` by OVMF's `AsmDisablePaging64` and is the
wrong mode, which is a property of the entry mode OVMF selects, not a driver
defect.

5. **The 16-bit FACS transfer (a real OS).**  The launcher above
   publishes `X_FirmwareWakingVector`, so OVMF takes the 32-bit
   `AsmDisablePaging64` path and never exercises `AsmTransferControl`.  A real
   Linux guest publishes only `FirmwareWakingVector`, and OVMF's 16-bit
   transfer runs `rdmsr`/`wrmsr`/`mov cr4` at ring 0 in real mode; in a CPL-3
   VM86 guest those instructions `#GP` and are skipped (measured: 721,800 times
   in 550 s; the kernel executed nothing).  The transfer runs in a **ring-0
   real-mode view** built from the same 16-bit protected-mode state
   `VmxLeaveWakeGuest` uses, and its real-mode far jump hands over to the one
   VM86 wake-guest entry both chains share.  Measured with the real
   kernel: `S3INIT: WAKE-OK`; the AP park page
   being reused by OVMF's S3 wakeup buffer (`S3RepublishParkSlots`, plus a
   dummy reservation of the top page below 1 MiB).  The AP half is fixed too:
   OVMF's own `EndOfS3Resume` starts the APs and waits, with no timeout
   (`PeiMpLib.c`), for every relocated loop's `lock dec`; the loop runs under
   VMX, its `mov cr3` is honoured, and its halt is turned into the
   `WAIT_FOR_SIPI` park before the OS resumes, so the firmware's wait completes
   and the OS's own INIT-SIPI-SIPI brings CPU1 back (`S3-OK cpu1_online=1`).
   `boot-linux-s3` is a **required** arm.  Full record, including the
   window design that was measured and reverted, this fix's mechanism and
   measurement, and the audit of this defect class:
   [`docs/S3_PI_16BIT_TRANSFER.md`](S3_PI_16BIT_TRANSFER.md).


---

## 6. Proved, inferred, and what a real board/OS must still confirm

**Proved in Bochs (the two milestone tables).**  On the Intel backend, a guest's
`SLP_TYP=S3|SLP_EN` is trapped, every AP is parked, the exit is not resumed and
the real `OUT` is executed; after the reset the FACS wake chain (legacy) or the
PI boot script (UEFI) re-establishes VMX, re-parks every AP and enters the guest
at **its own stashed vector**; the guest runs under the hypervisor (its
`CPUID.40000000H` vendor is this driver's) and idles in `HLT`.  Both branches
were measured with 2 vCPUs, so the multi-vCPU park/re-park path is exercised.

**Inferred, not silicon.**

* That a real chipset/firmware enters at the FACS waking vector: the legacy rig
  substitutes the emulator's private port channel for the chipset's FACS read;
  the FACS itself is written correctly (stub in FACS+0x0C, `X_FWV` zeroed), but
  the *read* is modelled.
* ACPI-NVS restoration racing the patch: the hook stashes the raw values in the
  wake block and never re-reads the FACS after the reset, which is the defence,
  but the race itself only exists on real firmware.
* The post-resume POST state: `IA32_FEATURE_CONTROL` and `CR4.VMXE` are
  re-armed by the code with read-back, but Bochs' reset values may differ from a
  board whose BIOS re-asserts a policy during its resume POST.
* A real OS's wake trampoline (Linux's real-mode `wakeup_start`, Windows'
  `HalpLowStubPhysicalAddress`) and its re-run of AP bring-up: the blob is a
  stand-in that exercises the same contract (real-mode vector below 1 MiB, then
  the OS's own code).  The park is re-established *before* that code runs, so
  the OS's INIT-SIPI to a parked AP must still take the designed
  `#VMEXIT(INIT)` and its SIPI must be dropped - unproved on a real OS.
* Multi-vCPU on real hardware: the re-park is the same INIT-SIPI-SIPI the cold
  boot uses, but real AP reset and firmware EBS timing are silicon questions.

**Release decision.**  S3 is unconditional.  It has both branches measured, the
multi-vCPU re-park measured, the fail-closed refusals exercised (the wake-chain
refusal and the `Parked != Expected` refusal are code paths, not observed
failures), and a required CI gate that rebuilds and re-runs it from the
committed sources.  The unconditional arm is therefore **justified and stays**;
nothing needs to be disarmed on the VT-x path.  What remains is silicon and OS
validation, which this document states rather than claims.

---

## 7. Files

* `S3Resume.c` - `S3GetArmState` reads the context-published wake page/PML4;
  `PcdSse42HvS3ForceWakeChain` branch selection; the HLT-idle breadcrumb.
* `VmxExit.c` - `CR4.PAE` guest/host ownership during the PG=0 illusion (arm and
  disarm); the S3 wake guest's VM86 `HLT` emulated as an idle.
* `Sse42HvDxe.dec`, `Sse42HvDxe.dsc`, `Sse42HvDxe.inf` - the rig-only
  `PcdSse42HvS3ForceWakeChain` (default FALSE).
* `hw/ci/launcher/CiS3Resume32.nasm`, `CiS3Blob32.h`, `gen_ci_s3_blob.py`,
  `CiLauncher.c` - the 32-bit wake blob and the `CI_LAUNCHER_S3_32` selection.
* `.github/scripts/prepare-ovmf.ps1` - the `s3legacy`/`s3launcher` variants.
* `.github/workflows/rig.yml` - `ovmf-s3` (firmware) and `boot-ovmf-s3`
  (required cycle).
* `.github/scripts/assert-rig.ps1` - `vtx-s3-legacy` / `vtx-s3-pi` assertions.

---

## 8. Three suspend/resume cycles

Every S3 test runs **three** suspend/resume cycles and asserts each one
(`S3_CYCLES=3` in `hw/ci/guest/init.c`; three `SetSuspendState` round-trips in
the WinPE ladder; the synthetic blobs re-request S3 in a page counter and print
`S3-CYCLES-DONE` after the third wake).  All four S3 arms are green:
`boot-ovmf-s3` (both
chains), `boot-linux-s3`, `boot-linux-amd-s3`; the WinPE cells are covered in
`docs/WINPE_VGPU_S3.md` §3.22.

| arm | per-cycle evidence (assert-rig mode) |
|---|---|
| synthetic legacy FACS (`vtx-s3-legacy`) | 3x `RVM346573534476483200006578M334E4753`, 3x `S3 ENTRY: parking 1 AP(s)` + `1/1 AP(s) parked` + real sleep OUT + `ACPI control: suspend to ram`, 3x FACS guest-vector read/publish/restore + stage 3 + VMX rebuild + AP re-park + `VMLAUNCH -> VM86 guest` + `cpu reset: S3 resume, waking vector 0x...`, 2x `VM86 wake guest: S3 OUT 0x2401`, `S3-CYCLES-DONE`, HLT idle |
| synthetic PI (`vtx-s3-pi`) | 3x `BootScriptExecuteDispatch`/`S3 RESUME: boot-script dispatch`/`S3 resume: 1/1 AP(s) parked`/`S3 resume: BSP re-launched into VMX non-root`/`Transfer to 32bit OS waking vector`/`RVM...M334E4753`, 3x trapped SLP_EN (`S3 IO: OUT 0xB004 <- 0x2401 ... class=1`), `S3-CYCLES-DONE` |
| Linux PI (`linux-s3`) | per cycle 1..3: `S3INIT: cycle=N/3: writing 'mem' to /sys/power/state`, `S3INIT: WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N cpu1_online=1`; `GUEST: S3-CYCLES-OK cycles=3`; 3x each driver milestone (SLP_EN trap, FACS publish, ring-0 16-bit transfer, VM86 wake guest, `S3VmxReArm`, AP re-park, BSP relaunch) |

Four repeat-path defects are fixed:

* **FACS guest-vector restore.**  The wake C stage (`S3WakeChainEntry`) now
  writes the guest's `FIRMWARE_WAKING_VECTOR` (`FACS+0x0C`) and, when present,
  `X_FIRMWARE_WAKING_VECTOR` (`FACS+0x18`) back after the guest vector has been
  stashed.  Before, cycle 1's publish left **our** stub (`0x9D000`) in the FACS,
  so cycle 2's publish read `0x9D000` as the "guest vector", stashed it and
  chained the stub to itself.  The publish now sees the guest's own vector
  every cycle (`guest FWV=0x9D000`), and `S3WakeChainPublishEx` refuses a 0 or
  >= 1 MiB FWV.
* **The AP is not re-INITed when it is already in the S3 WAIT_FOR_SIPI park.**
  After a resume `S3ReArmApsForOs` leaves each AP in the S3 park VMCS with the
  WAIT_FOR_SIPI activity state (`SipiPark`/`WaitForSipi` set, `ApState == 0`).
  Such an AP absorbs an INIT, and `S3PerformArmedSleep`'s SIPI fallback made
  `HandleSipi` treat the SIPI as a *trampoline launch* at the park-slot vector:
  the park stub then ran as a VM86 guest, its VMLAUNCH failed reason=33
  (InvalidGuestState), the AP state was corrupt and the **next** resume's park
  VMLAUNCH failed reason=34 (MsrLoading), so `AP 1 did not park` and the entry
  refused to sleep (POST 0xE4).  An AP in the `SipiPark && WaitForSipi && ApState == 0 &&
  !ParkRequested` park shape is now counted parked with the park flag published
  and **no IPI**.
* **The PI relaunch re-arms the BSP VMCS.**  After a wake the preserved BSP
  VMCS still carries what the VM86 wake guest left: the IA-32e VM-entry control
  cleared, the EFER MSR-load list at EFER=0, #GP intercept and VM86 interrupt
  exiting armed, and the PG=0 shadow-paging illusion (`ShadowPaging`).  The
  synthetic arm requests the next S3 from that VM86 wake guest, so `S3VmxReArm`
  relaunched the 64-bit firmware context against that state: VMLAUNCH failed
  reason=33 (InvalidGuestState) field=7 (`entry=0x11FB`), then reason=34
  (MsrLoading) at the EFER entry (`SetEFER: attempt to change LME when
  CR0.PG=1`).  `S3VmxReArm` now resets the wake-guest
  bookkeeping (`WakeGuestMode`/`WakeRealMode`/`WakeVm86Phase`), sets
  `GuestEfer` to the live firmware EFER, clears `ShadowPaging`/`ShadowCr3`, and
  calls `VmxSetupVmcsHost`/`VmxSetupVmcsControls` before
  `AsmVmxLaunchTrampoline(0)` - the same rebuild the park VMCS gets.  The 2nd
  and 3rd 16-bit FACS transfers now take the ring-0 real-mode view again
  (`16-bit FACS transfer -> RING-0`, far jump, VM86 wake guest).
* **A VM86 wake guest's S3 write.**  The synthetic blob asks for cycles 2 and 3
  from inside the VM86 wake guest.  The VM86 I/O handler refuses a PM1 write
  (`VM86: REFUSED OUT ... PM1_CNT`); when `WakeGuestMode` is set and the write
  is an S3-typed PM1 write with the S3 path armed it runs the armed teardown
  (`S3PerformArmedSleep`).  Firmware thunks keep the refusal.

The 16-bit transfer's `S3 WAKE: 16-bit FACS transfer -> RING-0 real-mode view`
line is printed while the firmware's relocated AP loop is still printing on the
same COM2 UART, so on some resumes a CPU1 line interleaves into it (cycle 1
clean, cycles 2/3 split).  `assert-rig.ps1` therefore
requires that line at least once and proves each cycle's ring-0 transfer with
the lines emitted after the AP loop is quiet: 3x far-jump handover, 3x VM86
wake-guest entry, 3x forward continuation.

Still Bochs-only: the synthetic arm's PI/legacy chains, the Linux guest and the
2-CPU rig; no board S3 and no fourth cycle has been run here.

## History notes

### Provenance moved out of the body

* 2026-12-11: the task was to prove the VT-x S3 cycle in Bochs to the standard of
  the AMD-V proof (`docs/S3_SVM_AP_RESUME.md`), cover both wake branches, and
  make the cycle a required CI gate.  Base `origin/master`: **`ae8779f`**.  The
  record was dated 2026-12-11 and described the fix as first built; the rig
  variants were built from `ae8779f` + this change.
* 2026-11-23: a 1-CPU log (`out/s3_cycle_pass.log`) recorded M4-M7: the dispatch
  ran and `S3 resume: BSP re-launched into VMX non-root`.  That run had no AP,
  no guest vector and no OS entry.
* `36bd96b`: the publish changed to set FACS+0x0C to the stub and **zero**
  FACS+0x18, so the firmware takes the real-mode transfer.  The original
  measurement wrote both fields and recorded the stub at `0x9F000`.
* 2026-12-12: the 16-bit FACS transfer was measured with a real OS; the same
  round found and fixed the AP park page being reused by OVMF's S3 wakeup
  buffer, and `boot-linux-s3` became a required arm.
* `ae8779f`: S3 was made unconditional before the VT-x cycle had completed.
* 2026-12-20: three suspend/resume cycles were added.  All four S3 arms were
  green on `fd88f7d` (rig run `50714417895`, `rig` success).  The second and
  third cycles exposed the four repeat-path defects.  On the first 3-cycle run
  (`4c69d9f`) both synthetic arms failed at cycle 2's AP park while the Linux
  arms (whose AP the OS had started, so `SipiPark` was clear and the INIT exit
  worked) passed; the measured commits for the PI relaunch failures were
  `453ab58` and `952a94b`.  The COM2 split was measured on `4c69d9f`: cycle 1
  clean, cycles 2/3 split.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | 43c46a1 | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-12 | c162994 | S3: park the firmware's relocated AP at its halt so the PI resume's AP survives |
| 2026-12-12 | d301372 | docs(s3): record why the PI AP-SIPI window cannot work, and two audit limitations |
| 2026-12-12 | ec1b9bc | S3: run OVMF's 16-bit FACS transfer in a ring-0 real-mode view |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-11 | 8f9a9d9 | s3(vtx): prove both VT-x resume branches in Bochs and gate S3 on it |
