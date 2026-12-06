# Sse42Hv DUET+CSM ordering fix — defer the VMX launch to ExitBootServices

> **Superseded (2026-12-06):** the final delivered image is
> `out\Sse42Hv_DUET_csm_final.img` (sha256 `C144E6AB…6F02`), which adds the
> VM86 HLT no-op fix while keeping the same EBS-deferred design.  Read
> `out\Sse42Hv_DUET_csm_final_README.md` and
> `out\Sse42Hv_HLT_FIX_AND_ENTRY_ATTEMPT.md` first; this document remains as
> the v57 ordering-fix analysis and the post-VMLAUNCH hang record.

**Write with DD / raw image mode only. This is a complete disk image, not a
filesystem.** Writing it as a file copy destroys the MBR and produces an
unbootable stick.

| | |
|---|---|
| file | `out\Sse42Hv_DUET_csm_ebs.img` |
| size | 639,959,040 bytes (610.3 MiB / 1,249,920 sectors) |
| sha256 | `C8E06D9D5C0985D999AEBFF669C7462AB4F99B6E4BA28E0BA21EC4503EEB79FE` |
| partition | 1 active FAT32-LBA (type 0x0C) at LBA 2048, 1,247,872 sectors |
| clusters | 4 KiB, 155,675 clusters, `HiddSec = 2048` |
| volume label | `SSE42HV` |
| NV store | `\EFIVAR.BIN`, 16,384 B, preallocated at LBA 6618 |
| driver | `Sse42HvDxe_hw_hw.efi`, 573,696 B, sha256 `FEC8AA8505EE5695401D9FB7DCE0FED20B00AFFBB9B00922A78D7066972B8372` |
| firmware | DUET `Efildr20` 483,328 B from the RELEASE FV (includes `BiosBlockIoDxe`) |
| launcher | `Sse42HvLauncher.efi` 9,440 B (loads the driver, then `bootmgfw.efi`) |

This image is the CSM image (`out\Sse42Hv_DUET_csm.img`) with **one change**:
the hypervisor driver now launches its guest at the OS loader's
`ExitBootServices` call instead of at driver entry.  Everything else — MBR/VBR
patches, `BiosBlockIoDxe`, FAT/NV layout, `bootmgfw`/BCD/SDI/WIM payload — is
unchanged.  The driver grew by 2,400 bytes, so `\EFIVAR.BIN` moved one cluster
(LBA 6610 → 6618); it is still found by its 8.3 name and written in place.
Source: `work\Sse42HvDxe_hw` commit `8690d82` (DxeMain.c, S3Resume.c).

## 1. Confirmed cause of the post-`VMLAUNCH` hang

The hypothesis in the task was that the CSM thunk's protected→real transition
is unsupported once the firmware runs as a guest.  The source and a traced
reference build show a more precise mechanism: **the transition itself works;
the BIOS handler reached through it executes `HLT`, and the hypervisor's VM86
HLT handler parks the vCPU in a state the thunk cannot be woken from.**

Exact path, with the old (entry-time launch) driver in `oldref4`:

1. The CSM driver (`DuetPkg\BiosBlockIoDxe\LegacyThunk.c`) calls
   `AsmThunk16` for an INT 13h read.  MdePkg's X64 thunk executes
   `mov cr0, eax` with PE|PG cleared (`0x80010031 -> 0x31`) inside its copied
   16-bit transition code at `CS=0x9E00`.
2. The VMCS CR0 guest/host mask is
   `SSE42HV_GUEST_CR0_HOST_MASK = CR0_PE | CR0_PG | CR0_CD | CR0_NW`
   (`Internal.h`; programmed by `VmxSetupVmcsControls`), so every `mov cr0`
   is a VM exit.  The handler keeps the real CR0 legal for VM entry (PG is in
   `IA32_VMX_CR0_FIXED0`, so the real PE|PG are forced on when shadow paging
   is active) and reports the guest's own value through
   `VMCS_CR0_READ_SHADOW` - that is the `cf7a3da` paging illusion.  A write
   with `(NewCr0 & CR0_PE) == 0` takes the real-mode-thunk branch before the
   illusion block: `VmxEnterVm86RealMode()` snapshots the long-mode state and
   rebuilds a VM86 guest (CR0.PE|PG forced, identity PDPT, `RFLAGS.VM=1`,
   CR4.VME).  Trace:
   ```
   [Sse42Hv] MODE CR0w cpu0 rip=0xCE csb=0x9E000 cr0=0x80010031 ...
   [Sse42Hv] thunk: CR0.PE=0 -> VM86 entry (rip=0xCE rsp=0xF3C0 ...
             VM86Vme=1 TR=0x18)
   ```
3. The thunk prologue's privileged instructions arrive as #GP and are
   emulated exactly as designed: RDMSR/WRMSR EFER, `mov cr4`, `lidt`, POPFD
   (`EXC#1..#5` in the trace, `LIDT virtualised at rip=0xF7`).  So the
   LGDT/LIDT path is **not** the failure — it is proven working here.
4. The thunk `retf`s to its INT 13h stub; CR4.VME vectors the INT through the
   V86 IVT into SeaBIOS's INT 13h handler, still in VM86.
5. That handler reaches its wait/idle path and executes `HLT` (SeaBIOS's USB
   completion wait).  `HandleVm86Privileged` takes the `B0 == 0xF4` branch:
   it advances RIP, rewrites CS/SS to ring-0 16-bit segments, writes
   `GUEST_ACTIVITY_STATE = HLT`, sets `Vm86HaltParked = TRUE`, and returns.
   The last line of the trace is:
   ```
   [Sse42Hv] VM86: HLT at rip=0x7D6A -> halted (1 halts), rsp=0x96B4
   ```
6. The thunk entered real mode with **EFLAGS.IF = 0** by construction
   (`LegacyThunk.c` sets `ThunkRegSet.E.EFLAGS.Bits.IF = 0`, as Intel's CSM
   does).  The trace's `rflags=0x30046` shows IF clear throughout.  A vCPU in
   the HLT activity state is only woken by an event the guest allows; with
   IF=0 the LAPIC timer cannot be delivered, so the parked vCPU never runs
   again.  There are no further VM exits and no serial output.  The BIOS call
   never returns, `AsmThunk16` never returns, `bootmgfw.efi`'s 2.7 MB read
   never completes, and the boot is frozen exactly where the original probe
   left it (COM1 ends at `starting bootmgfw.efi`; a 620 s repeat was
   byte-identical).

The Bochs log additionally shows an SMM entry/RSM around that point
(`enter_system_management_mode: temporary disable VMX ...` / `SMM Restore:
enable VMX host mode`).  That is not the blocker: the driver's own trace
reaches and reports the HLT park, and the RSM resumes the guest into the same
halted state.  The blocking state is our own `GUEST_ACTIVITY_HLT` park.

Why this is an ordering bug and not a "fix VM86" bug: the CSM thunk only
exists to serve firmware boot I/O.  It has no reason to run after the OS has
taken over.  Launching before all boot-time I/O forces every such thunk
through a VM86 emulation that must model every firmware BIOS handler's private
behaviour (this SeaBIOS handler's HLT; an AMI SMM-assisted handler on the
board would be another).  Launching at the handoff removes the whole class.

## 2. The timing change and everything it touched

**New trigger.** The BSP launch runs from a thin wrapper installed in
`gBS->ExitBootServices` (`Sse42HvExitBootServicesHook`).  The wrapper first
runs `Sse42HvDeferredLaunch(TRUE)` — with all boot services still fully usable
— and then calls the firmware's own `ExitBootServices`.  The standard
`gEfiEventExitBootServicesGuid` notification is still registered; it is a
fallback trigger and the exit bookkeeping, because EDK2 queues it at
`TPL_CALLBACK` and only dispatches on a TPL unwind.  An OS loader calling EBS
at `TPL_APPLICATION` gets that unwind; the Bochs Linux harness calls EBS from
a `TPL_NOTIFY` timer and jumps straight into the kernel, so the notification
is queued and never run (the same fact recorded in commit `722dada`).  The
wrapper is deterministic on both.

**ReadyToBoot is not an alternative (alternative (a) in the task).** EDK2's
BDS signals `gEfiEventReadyToBootGuid` immediately *before loading and
starting the boot option* (`MdeModulePkg/Library/UefiBootManagerLib/BmBoot.c`,
`EfiSignalEventReadyToBoot()`).  In the DUET image the boot option is
`\EFI\BOOT\BOOTX64.EFI` = `Sse42HvLauncher.efi`; `bootmgfw.efi` — the image
whose 2.7 MB load performs the failing INT 13h — is loaded *by the launcher
after that event*.  There is exactly one ReadyToBoot, and it is earlier than
the I/O that must be protected.  Deferring to "the first ReadyToBoot after
bootmgfw has been started" is impossible because no such event exists.

**Entry point (what still runs there).** CPU gate and every KAT (unchanged,
still refuse to continue), debug ring, ACPI scan, APIC map + self-start
provisioning, `VmxHostPrepare` (relocated image, GDT/TSS/IDT, identity page
tables, runtime arena), **AP bring-up** (`StartupAllAPs(ApVmxEntry)` and the
cold-boot INIT-SIPI-SIPI self-start), MADT rewrite, launch gate, AP teardown
sweep, `S3ResumePrepare`, `S3WakeChainPrepare`, `S3ResumeRegisterDispatch`,
runtime-memory-map compatibility hook, boot-services-table repair arm,
protocol install, event registration, `gBS->ExitBootServices` hook install.
Then it returns `EFI_SUCCESS`.

**Deferred launch (what moved).** RaiseTPL(HIGH) → `VmxInitialize()` (VMXON,
VMCS setup: host state, guest state, CR0 read shadow, MSR lists) →
`S3ResumeArm()` (park VMCS build; legacy armed publication) → final
MADT/AP launch gate → `VmxHostCheckCopySync()` → `VmxBenchCalibrate` →
`AsmVmxLaunchTrampoline(0)` (captures this CPU's RIP/RSP/RFLAGS, asks
`VmxLaunchGuestForCpu`/`VmxSetupVmcsGuest` to load the VMCS, then executes
`VMLAUNCH` in asm; the caller resumes at the captured RIP in VMX non-root) →
(guest) `RestoreTPL`, launch milestones, `S3ResumeFinish()` (PI armed
publication), ACPI S3 policy from the final armed state, VM86 policy line,
verbose guest self-test, console hold.

**AP bring-up / SIPI machinery.** Unchanged and still at entry.  This was
already the ordering before the fix: the APs' own `VmxInitializeForCpu` +
`VMLAUNCH` ran *before* the BSP's `VmxInitialize`, so nothing about them
depends on the BSP launch.  They stay parked in the MP-services loop /
WAIT_FOR_SIPI as guests; the OS's SIPI starts them exactly as before.  The
cold-boot self-start probe, park state preservation and teardown sweep are
untouched.

**S3 park logic.** The park slots/wake page are still allocated at entry
(`S3ResumePrepare`), and the FACS is still cached at entry
(`S3WakeChainPrepare`).  What moved is only the VMX-instruction phase:
`S3ResumeArm` now runs in the launch window (it must, since it needs the BSP
VMCS current), and the PI boot-script dispatch `Write` — a firmware call that
may allocate and can no longer run once `CoreTerminateMemoryMap` has run — was
split out to driver entry as `S3ResumeRegisterDispatch`.  If that registration
fails the PI arm is refused (`DispatchOk`), so a resume can never return to
bare metal.  `S3ResumeFinish` now only publishes the armed state.  The ACPI
S3 policy is applied from the final state in the launch; the ReadyToBoot S3
policy pass is skipped while an arm is pending, so a build that is about to
arm cannot have `\_S3` renamed out at ReadyToBoot.  Both S3 rigs still reach
`WAKE-OK` and both park their APs (`S3 entry: 1/1 AP(s) parked`, 1-CPU arm
0 APs).

**Two-image / per-CPU VMX requirement.** Yes, every CPU the OS can see must
still be in VMX operation before the OS starts: the APs at entry, the BSP at
the EBS call (before the firmware has even finished `ExitBootServices`, and
therefore before the OS executes its first instruction).  The relocated-image
mechanism is unchanged: `VmxHostPrepare` still runs at entry and publishes the
copy, `VmxInitializeForCpu` still captures the CPU's CR0/CR4/RFLAGS and
publishes the slot with `VmxHostSyncCpuState`/`VmxHostSyncScalar`, and the
S3 fields are published by `S3PublishArmState`.  Deferring changes only *when*
the BSP slot is published (entry → EBS) and makes the captured state more
accurate (the firmware's actual handoff state).  The `COPY_SYNC` manifest
check moved with it and now runs after the BSP's and S3's publishes, before
`VMLAUNCH`; it passed on all rigs.

**The `cf7a3da` invariant is untouched.** No CR0/CR4 guest/host mask, no
VM86 entry/leave code and no shadow-paging logic was changed.  A guest still
cannot escape the paging illusion through `mov cr0`.

## 3. Verification

### 3.1 Six rigs (required after a core-driver change)

Pool `ebspool1`, 2 workers, 8-core host; every wall time is contended and is
recorded, not compared.  Containers are the final builds repacked over the
verified kernel payloads (`lb_ebs2_*.bin`, see hashes below).

| rig | mode | wall | exit | guest progress | KAT | verdict |
|---|---|---|---|---|---|---|
| `ebs_kat` | OVMF 2-CPU diag | 90.0 s | 0 | 12.68 s, 2 CPUs, 70,000 exits | **171/0** | `Run /init` |
| `ebs_lin` | OVMF 2-CPU lin | 79.1 s | 0 | 11.74 s, `Brought up 1 node, 2 CPUs` | – | `Run /init` |
| `ebs_x2` | OVMF 2-CPU x2APIC | 80.4 s | 0 | 11.84 s, `Brought up 1 node, 2 CPUs` | – | `Run /init` |
| `ebs_clov` | Clover 2-CPU `/init` | 66.6 s | 0 | 18.32 s, 2 CPUs, 60,000 exits | **171/0** | `Run /init` |
| `ebs_s3c2` | Clover 2-CPU S3 | 71.8 s | 0 | 21.31 s, 2 CPUs, 60,000 exits | **171/0** | `S3INIT: WAKE-OK`; `1/1 AP(s) parked` |
| `ebs_s3c1` | Clover 1-CPU S3 | 73.0 s | 0 | 23.44 s, `Brought up 1 node, 1 CPU`, 82,000 exits | **171/0** | `S3INIT: WAKE-OK` |

All six exit 0; no VM-entry failure, no triple fault, no kernel panic.
`ebs_kat` and `ebs_clov` COM2 logs contain
`deferred launch: gBS->ExitBootServices hooked`, `launching BSP guest
(VMLAUNCH, deferred)`, `VmxHost: ExitBootServices seen` and the post-EBS exit
counter — i.e. the hypervisor really is engaged after EBS, not merely armed at
entry.  The S3 logs additionally show `S3 ARMED (wake chain)`, `S3 ENTRY:
parking 1 AP(s)` / `parking 0 AP(s)` and the real SLP_EN write, followed by
`WAKE-OK` in the guest.  (The `lin`/`x2` profiles are ERROR-only by PCD
design, so their INFO launch lines are not printed; they use the same code
path as `ebs_kat`, whose log shows it.)

### 3.2 DUET+CSM probe (Bochs 3.1 + SeaBIOS 1.16, stick on OHCI, no DUET OHCI driver)

Probe command (full log in `out\Sse42Hv_DUET_csm_ebs_probe.txt`):

```
powershell -File work\duet\run_csm_probe.ps1 -Tag finalebs1 `
  -Disk work\duet\probe_csm\finalebs.img -UsbDisk work\duet\probe_csm\finalebs.img `
  -Seconds 1000 -BochsExe work\duet\probe_csm\bochs_usb.exe
```

Before (the previous image, `oldref4` reference driver with the diagnostic
build, and the delivered `Sse42Hv_DUET_csm.img`): COM1 stops at
`Sse42Hv launcher: driver entry returned OK (KAT done) - starting
bootmgfw.efi`; the diagnostic COM2 trace ends at the VM86 HLT above.

After: COM1 continues past the old hang to

```
Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi
```

which is the 2.7 MB read that previously never completed, and Windows Boot
Manager then runs and draws its `Loading files...` progress bar and starts
loading the next stage.  (See §3.3 for the exact final-image run.)

### 3.3 Final-image probe and what was not reached

`finalebs1` ran the delivered image (byte copy, same sha256) for 1000.3 s
(COM1 59,270 B, COM2 19,114 B, stop budget).  COM1 shows, in order:

```
Sse42Hv: CPU gate PASS
Sse42Hv: KAT PASS
Sse42Hv: firmware runs natively - VMLAUNCH deferred to ExitBootServices
Sse42Hv launcher: driver entry returned OK (KAT done) - starting bootmgfw.efi
Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi
<Windows Boot Manager screen, "Loading files..." progress bar>
```

The 2.7 MB read that hung before now completes on the delivered image, and
Windows Boot Manager starts.  What the run does **not** reach inside its
budget is winload's `ExitBootServices` (the BIOS USB path is very slow: 900 s
of a pre-final run ended while winload was still reading).  The deferred
`VMLAUNCH` itself is therefore not captured on the DUET path; the identical
launch path is captured on the OVMF/Clover rigs (`launching BSP guest
(VMLAUNCH, deferred)`, post-EBS exit counts, `WAKE-OK`; §3.1).  The full raw
log is preserved under `work\duet\probe_csm\finalebs1\`.

## 4. Alternatives considered, in the task's order

* **(a) Defer to the first ReadyToBoot after bootmgfw is loaded/started.** Not
  possible: EDK2 signals ReadyToBoot immediately before starting the boot
  option (`BmBoot.c`), and in this image the boot option is the launcher;
  `bootmgfw` is loaded *by the launcher*, after the only ReadyToBoot.
* **(b) Start VMX when the OS calls ExitBootServices.** This is what was
  implemented.  The gBS wrapper is preferred over the notification alone
  because the notification is queued and only dispatched on a TPL unwind; the
  harness never unwinds, and an unconsumed notification would leave the guest
  on bare metal (the failure commit `722dada` documented).
* **(c) Make the hypervisor support every protected→real excursion a BIOS
  handler can make.** Not attempted; rough estimate 2–4 engineer-weeks,
  ~1,500–2,500 lines plus new emulation tests: it needs a nesting model for
  VM86 → protected → VM86 transitions inside a thunk (each BIOS's `call32`
  helper differs), a second-level CR0/CR3/GDT/IDT save/restore, emulation of
  HLT/wait paths against a virtual timer while the thunk runs with IF=0, and
  per-firmware validation (SeaBIOS here, AMI's SMM-assisted legacy USB on the
  target board, which cannot be reproduced in Bochs).  Deferral removes the
  need for all of it.

## 5. Hashes

| artifact | size (B) | sha256 |
|---|---|---|
| `out\Sse42Hv_DUET_csm_ebs.img` | 639,959,040 | `C8E06D9D5C0985D999AEBFF669C7462AB4F99B6E4BA28E0BA21EC4503EEB79FE` |
| `bochstest\Sse42HvDxe_hw_hw.efi` | 573,696 | `FEC8AA8505EE5695401D9FB7DCE0FED20B00AFFBB9B00922A78D7066972B8372` |
| `bochstest\Sse42HvDxe_hw_diag.efi` | 575,328 | `A66297A09C04BA2F5905C80856D92CAB98BC2A7859DC77EDA7901289961D1C58` |
| `bochstest\Sse42HvDxe_hw_lin.efi` | 573,632 | `3189F61EC210738E7FC52A35047A4CD3B025210647ACB766E5982957E3319D81` |
| `bochstest\Sse42HvDxe_hw_x2.efi` | 573,632 | `9279EDB3D1ACEBA9BB4A0961972EA8F063BA05B65B9E7D0E3503857FFE2AB65A` |
| `bochstest\Sse42HvDxe_hw_s3test.efi` | 575,328 | `BF2192A68E9EDF38E0264FC249B7E4D474C211E81D4E4617BCD23966D38C6765` |
| `bochstest\par\lb_ebs2_kat.bin` | 35,273,584 | `274A520E5344139C81AB328647102040352BAA64BF86E20776E25ACF1B31A273` |
| `bochstest\par\lb_ebs2_lin.bin` | 35,271,888 | `64507BAC494690994963F627F3B949B970109706D9CECEB7F6C9B5601501299B` |
| `bochstest\par\lb_ebs2_x2.bin` | 35,271,888 | `E938B754E1AB47E812F11EFF9FFBFDA9F88FEB578E283EB7D72BD720C499F671` |
| `bochstest\par\lb_ebs2_s3.bin` | 35,275,597 | `33DCE811FC764EAB3CCCB9AE88F5B8573BA0922CDB1F03CE7D1682FF7C514D2F` |

## 6. Historical-attempt audit

`out\Sse42Hv_EBS_DEFERRAL_AUDIT.md` reconstructs the earlier EBS attempt from
the repository history (`722dada`, `1c3439c`, `4e7f72f`, `34ce8b9`, `1c85c6d`,
and the `PcdSse42HvDeferVmxonToExitBootServices` DEC text), audits every
structure/ACPI read the launch consumes, and analyses the "ExitBootServices
never called" state.  The separate boot-services audit
(`out\Sse42Hv_EBS_BOOTSERVICES_AUDIT.md`) enumerates every EFI service on the
EBS launch path: it is allocation-free (no gBS allocator, protocols, events or
`GetMemoryMap`; only `RaiseTPL`/`RestoreTPL`, `ConOut` and the pre-EBS `Stall`),
so the caller's memory-map key stays valid — measured as
`[SELFTEST] ExitBootServices done` with no retry on all six rigs.  Summary: the old failure was the EBS **notification**
being queued/never delivered (plus gBS allocations after
`CoreTerminateMemoryMap`), not ACPI at EBS; the new wrapper runs before that
teardown and every allocation stays at entry, so neither old failure is
re-created.  A no-EBS legacy handoff is the one remaining fail-open edge
(native BSP, parked virtualized APs); it is not reachable on the supported
chains and no time-based fallback is safe.  The only true guarantee is to
defer AP bring-up into the same pre-EBS hook (1-2 days + full re-verification),
documented as the follow-up in that audit.

## 7. What remains unproven

* **The DUET guest after the Windows Boot Manager stage.** The probe proves
  `bootmgfw.efi` now loads past the previous hang and that Windows Boot
  Manager runs.  It does not reach the WinPE kernel within the Bochs budget
  (the BIOS USB path is very slow); consequently the deferred VMLAUNCH at
  `winload`'s ExitBootServices is not directly captured on the DUET path.  The
  identical launch path is captured on the OVMF/Clover rigs (see §3.1:
  `launching BSP guest (VMLAUNCH, deferred)` + post-EBS exit counts +
  `WAKE-OK`).
* **The target board (ASUS P5G41T-M LX, AMI legacy BIOS).** Its legacy-USB
  INT 13h is SMM-assisted and cannot be reproduced in Bochs; the fix removes
  the class (no firmware thunk after launch during boot), but the board run is
  still the only proof for the board.
* **Real-hardware S3** remains unvalidated, as before (`WAKE-OK` is Bochs).
* **The PI S3 path** is registered at entry but not exercised by the six rigs
  (OVMF's S3 resume crashes natively); only the legacy wake-chain path is
  measured.  The split keeps the PI registration fail-closed but needs a
  PI-S3-capable rig to be measured end-to-end.
* `PcdSse42HvTestTriggerS3` (test-only) is armed from ReadyToBoot from
  `S3Armed`; with deferred arming that PCD's trigger no longer arms at RTB.
  Every shipped/rig profile has it FALSE; not used by these tests.
