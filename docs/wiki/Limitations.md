# Limitations

This page is the honest one.  Most of it is
[`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status)
("Not verified" and "Known limitations") applied to the rest of the wiki; where
this page and §8 disagree, §8 is right.

## 1. Nothing has booted on the board

Only two software stacks have ever run on the target board (ASUS P5G41T-M LX,
G41 + ICH7, AMI legacy BIOS, no serial port), and neither reached an OS:

* **Clover r5176** cleared the screen, printed its `7` stage marker and reset in
  under a second; an instrumented loader printed `Clover revision: 5176` but never
  reached `LoadDrivers`, and no log was produced;
* **plain DUET** reached `WELCOME TO EFI WORLD!` in text mode
  and then went black.  That is the **high-water mark**: the board's boot chain
  reaches DUET's DXE console, not an OS.  The cause of the black screen is
  **not proven**.

The current better candidate is the **PCI-VGA thunk fault**: on this board the
graphics device is a PCI VGA (the G41 IGD), so DUET's `BiosVideoThunkDxe` binds,
calls `INT 10h` through its 16-bit thunk, and without the fix the thunk's return
path would pop an uninitialised `EFLAGS` with `TF=1` and triple-fault BDS.  The
mechanism is confirmed, DUET patch 0007 fixes it, the rebuilt loader is in the
shipped image, and the `slot1=pcivga` rig reaches the menu
([`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md)).
**It has not been observed on the board.**

No photo of the driver-entry banner, the milestone block or the panic screen from
the board is recorded here, and no OS boot on the board is recorded.

### The board observations still outstanding

These are the first things a board session has to write down, in the order the
flow reaches them:

1. **Reset loop or freeze?**  If the POST screen / `WELCOME TO EFI WORLD!`
   **reappears** and goes black again, that is the thunk fault.  If the banner
   stays up and nothing more happens, it is **not** that fault and points at the
   USB path.  The same distinction is in a COM1 capture (the DUET stream
   restarting versus stopping), but the board has no serial port, so the screen is
   the evidence.
2. **Which volumes does the menu list?**  One stick, the stick twice (the CSM
   block driver can expose the same disk twice), an internal ATA disk, or nothing
   but the boot volume.  This single observation decides whether an installer can
   come from a second stick, from the ESP of the hypervisor stick itself, or from
   an internal disk.  The menu's rescan performs a connect-all and a volume
   remount, so a device whose **contents** change in place is seen; whether a
   device **attached after power-on** appears still depends on the firmware's USB
   stack, which is unmeasured on the board ([Installing](Installing) draws the
   line).
3. **Does `A` list the disk the OS installer created?**  The install screen scans
   the block devices **the firmware** publishes; if the SATA disk is not there,
   the firmware's storage stack does not see it and no install to it is possible
   until it does.
4. **Does the BIOS offer the GPT disk as a boot device at all?**  If it does not,
   that is a boot-order/BIOS observation, not a stage-1 defect - stage 1 never
   reads the partition table and does not care about the active flag.
5. **If stage 1 runs and fails**, the `S1:` code on VGA text row 1 names the step.
6. **The board's own IGD VGA BIOS return** has never been observed; if the
   rebuilt image still black-screens, that return differs in a way the rig cannot
   see.

## 2. First-generation VT-x limits

| Missing facility | What it costs |
|---|---|
| **EPT** | guest-physical is host-physical: there is **no memory isolation**, and a guest kernel can read or write the hypervisor.  The VM86 thunk map even grants CPL 3 write access to all of 0-4 GiB, including the hypervisor image and page tables, because the firmware's own thunks write low memory.  That is an accepted design constraint, not an accident.  A compatibility shim for a trusted single-tenant guest, not a security boundary |
| **Unrestricted Guest** | a guest cannot run with `CR0.PG=0` or `CR0.PE=0`, so the driver needs the `CR0.PG` illusion ([Architecture](Architecture) §3) and a VM86/nested-PM model for firmware thunks (§6).  A thunk shape the model was not written for is refused loudly (POST `0xE4`) rather than guessed at |
| **VPID** | guest translations are not tagged, so CR3 load/store exiting is requested and every address-space switch is a VM exit |
| **APIC virtualization / APICv** | AP bring-up is a software real-mode trampoline plus INIT/SIPI exits; x2APIC is opt-in and needs a MADT rewrite |
| **No IOMMU** | native x2APIC would make interrupt remapping mandatory for Windows' HAL, which is why the x2APIC profile is opt-in and its measured result was a `0x5C` bugcheck |
| **No hardware XSAVE/SSE4.2/POPCNT** | every emulated instruction is a VM exit; the cost is measured under Bochs in [`docs/V35_EXIT_PROFILE.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/V35_EXIT_PROFILE.md) and is an emulator instruction-count measurement, not a silicon performance figure |

## 3. What is emulated, and what is passed through

| Guest-visible feature | How the guest gets it |
|---|---|
| POPCNT, SSE4.2 (CRC32, PCMPESTRI/M, PCMPISTRI/M, PCMPGTQ) | emulated on every accepted processor - no Core 2 has them |
| SSE4.1 | native on 45 nm Core 2, emulated on 65 nm parts |
| XSAVE / OSXSAVE | emulated, x87+SSE state only (XCR0 mask `0x3`, 576-byte area, XSAVEOPT); AVX and above refused |
| x2APIC | opt-in profile only; the default is the firmware's xAPIC |
| AES-NI, PCLMULQDQ, MOVBE, RDRAND, RDSEED | emulated but **not advertised** - a safety net for software that skips CPUID |
| VT-x | hidden from the guest (the firmware's hypervisor is using it) |
| MTRR, `IA32_PERF_STATUS`/`IA32_PERF_CTL` | **passed through**: a guest `WRMSR` reaches the real MSRs and changes the host's memory types or performance requests.  Documented as a host-integrity exposure in `hw/guest/Msr.c` and accepted on this CPU class |
| Real family/model and brand string | **passed through unchanged** - which is why Windows 11 Setup still refuses the CPU ([Installing](Installing)) |

## 4. The NV-store caveat on a shared ESP

`\EFIVAR.BIN` is DUET's 16 KiB variable store.  The driver's runtime flush walks
its cluster chain into a fixed 8-entry array, which fits the stick's four
contiguous 4 KiB clusters.  On a real Windows ESP (1 KiB clusters, so 16 clusters)
the contiguous-chain check refuses **before any write** and the runtime flush
safely disables: **degraded persistence, not corruption**.  Variables the OS
writes after `ExitBootServices` stay in RAM and are lost at reset; the boot chain
itself is unaffected.  The full wording is in
[`docs/INSTALL_FLOW.md` §6](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md#the-nv-store-caveat-on-a-shared-esp).

## 5. The PCI VGA option-ROM path

DUET contains no CSM `LegacyBiosDxe`, so a legacy VGA ROM is never "executed as an
option ROM" by the firmware; the only way a VGA BIOS runs is
`DuetPkg/BiosVideoThunkDxe`, which binds **only to a PCI VGA device**.  That is
why every ISA-VGA rig was blind to the thunk fault, and why the fault is specific
to the board's topology.  The fix makes the popped `EFLAGS` deterministic;
whether the board's own IGD VGA BIOS would have produced the same fault is
inferred from the mechanism, **not observed**.  Removing `BiosVideoThunkDxe` from
the firmware volume was considered and rejected: it is also the only
`GraphicsOutput` provider on a PCI-VGA machine, and the defect is in DUET's
buffer handling, not in having a VGA driver.

## 6. FAT16 is refused, deliberately

The installer detects a FAT16 ESP (`FATSz16 != 0`) and refuses it by name.  The
reason is concrete: DUET's only FAT16 boot sector loads a file called `EFILDR16`,
which this project does not build or ship, and it uses CHS reads with a cylinder
limit, so it could not address an ESP above cylinder 1023 on a large disk.  The
refusal was *measured*, not asserted: a FAT16 image reaches the VBR and stops in
`bs16`'s own error path, and the installer refuses it with the value that caused
it.  Windows creates FAT32 ESPs, so the Windows story is unaffected; this is the
final answer, not an open TODO.

## 7. Other known limitations

* **No AVX.**  XSAVE is limited to x87+SSE; `XSETBV` of XCR0 bit 2 or 3 raises
  `#GP`.  Software that requires AVX will not run.
* **X64 firmware only.**  A 32-bit UEFI firmware cannot load the module.
* **The half-armed edge if `ExitBootServices` is never called.**  The APs are in
  VMX non-root from driver entry while the BSP is still native, so a loader that
  never calls `ExitBootServices` leaves a split machine.  This is fail-open and
  cannot be detected by a timer.  A *refused or failed* deferred launch is a
  different edge and is handled: the APs are torn down and the machine POST-halts
  (`0xE3`) instead of returning split.
* **Graphics-mode panic is best effort.**  The VBE query describes the OS's mode
  only when the firmware's real-mode BIOS is still callable; the GOP cache can be
  stale if the loader changes geometry later; the active framebuffer probe is off
  by default.  A mode that cannot be described falls through to the VGA text
  screen and the POST toggle.
* **The previous-run record page is best effort.**  It is validated against the
  UEFI memory map, but no persistent storage makes the same page be chosen after
  a cold boot, so a cold boot normally shows no previous record and a warm reset
  usually does.
* **A wedged VM86 device wait spins instead of parking.**  The HLT no-op policy
  retires a thunk `HLT` so the BIOS polling loop can make progress; if the device
  never responds the guest spins at 100% rather than sitting in a park.  This is
  the deliberate trade for the DUET+CSM hang it fixed.
* **Multi-vCPU S3 is armed, but real-hardware resume is unvalidated.**  There is
  no S3 build switch:
  S3 is armed whenever the platform can service it, and the resume re-parks every
  AP, so the arm does not depend on the vCPU count.  The 2-CPU cycle is proved in
  Bochs only.
* **The USB boot path with entry-time launch under Bochs** dies inside Bochs's
  SMM/RSM VMX-restore path, not in driver code; the same driver and image pass
  with an ATA boot disk.  That is an A/B on the emulator, not a hardware
  measurement.
* **The install feature on a real disk** is unproven: `hw/install` was measured
  only in Bochs/SeaBIOS, no real Windows-created ESP has been installed to, and a
  4K-native disk, a BitLocker metadata block that is not at the start of a
  basic-data partition, and the NV-flush consequence on a real shared ESP are
  likewise unproven (the code refuses the first two).

## 8. What is unproven even in emulation

* **The 65 nm Core 2 SSE4.1 `#UD` path on silicon** - the Merom model runs
  the trap -> emulate -> resume path end to end in Bochs, which exercises the
  emulator beyond its KAT; but the model is a reconstruction and no
  65 nm part has run the driver.
* **NetBurst** - any execution at all.
* **A full Windows 11 installation** - the furthest point is the 25H2 WinPE
  console on the OVMF rig.
* **The native UEFI boot of an installed ESP** - a design consequence of the
  files the installer writes, not a measured arm; no UEFI firmware has been
  pointed at an installed disk.
* **The CI Linux and WinPE boot arms** - the 2-CPU Linux arm, the Linux S3
  arms and the x2APIC Linux boot and x2APIC+S3 arms are gating and green; the
  boot-matrix cells remain `continue-on-error`.
* **The VT-enable flow on a board** - no CMOS write and no `rdmsr(0x3A)` or
  `rdmsr(0xC0010114)` confirmation has been made.  The flow is best-effort by
  design: a firmware that rejects the bit reverts it, and the next boot says so.
* **The BIOS analyser against a live menu** - the derived bit is proved from the
  image, not from a board.  For 1228 Intel images and 33/34 AMD ROMs that is a
  statement about the firmware's own bytes; the on-hardware mechanism (live CMOS
  dump, menu trace, MSR read) is unproven for all of them.  The TrustedCore
  images stop at a named refusal and derive no bit, and their token→CMOS map is
  not decoded.
* **Real flash** - the ICH7/AMD SB/nVidia MCP readers have only run against Bochs
  models; real ROM Armor, GPIO routing, part size and timing are unproven.
* **The AMD-V backend** - Bochs-only (runtime-selected from one image); no
  K8/K10 board has run it.  The phased bring-up runs in Bochs only: the deferred
  launch reaches the M3 marker on 1 and 2 CPUs (809 / 1171), and the launch
  VMCB intercepts `#UD`, so the emulator is active on the OS-facing CPU.
  `guest_visible_cpus <= virtualized_cpus` is the invariant: the launch
  advertises exactly the CPUs it pre-staged (the BSP and the parked APs) and
  refuses if it cannot prove it; the OS's own INIT-SIPI-SIPI starts each parked
  AP as a `VMRUN` guest.  The required `boot-linux-amd` arm boots Linux 6.10.14
  to `/init` with 2 CPUs, `boot-linux-amd-s3` completes the full S3 cycle, and
  the WinPE S3 / AMD-V cell is required - all in Bochs.  Unproven: a fourth
  suspend/resume cycle, NMI/SMI delivery beyond the measured timer path, and
  any board result.

---

*Sources:* [`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
[`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md),
[`docs/EMULATED_POPCNT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/EMULATED_POPCNT.md),
[`docs/CI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CI.md),
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
[`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md),
[`docs/V35_EXIT_PROFILE.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/V35_EXIT_PROFILE.md).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* There is no S3 build switch any more: both legacy S3 PCDs were deleted on 2026-12-12.
* The Merom model now runs the trap -> emulate -> resume path end to end in Bochs, so the emulator is no longer exercised only by its KAT.
* The 2-CPU Linux arm first reached `/init` in run 48081617616; after the emulated ACPI PCI-window fix it is gating and green at `a555ded`.
* The black screen was once attributed to DUET's EHCI stack not seeing the USB stick, but that attribution was **never proven**; plain DUET ran before the CSM work.
* The x2APIC/S3 arms remained EXPERIMENTAL (`continue-on-error`) and red or unproven.
* the pre-pin 810/1164 moved, I/O-only boot timing, design §16.5.1.
* The PCI-VGA thunk fault: with `slot1=pcivga`, the `BiosVideoThunkDxe` return path popped an uninitialised `EFLAGS` with `TF=1` and triple-faulted BDS; the mechanism was confirmed by instrumenting the word and a seeding A/B (`0x0102` faults, `0x0202` does not), and DUET patch 0007 fixes it.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-10 | 493c08e | docs: state the launch #UD fix, the OS-AP CPU pin, and the moved fingerprints |
| 2026-12-10 | 1debd79 | docs(svm): record the post-merge 1164 fingerprint, its bisected cause and the SVM limits |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-08 | 11ff91b | docs(wiki): the rescan is connect-all plus remount; the swap verdict is deep-rescan |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
