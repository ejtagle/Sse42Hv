# Capabilities: what Sse42Hv does today

This is the single current answer to **"what does this do today?"**.  It is the
authoritative summary; the detailed pages own the evidence and are linked, never
paraphrased.  It was refreshed on 2026-12-09 from commit `240d005` (the last
commit before the documentation refresh) and every number below names the file
or run that measured it.

Nothing here has run on hardware: **no CMOS write, no `rdmsr` confirmation and
no real flash read has been performed.**  The target board has never reached an
OS, and no result below is a board result.

## The three states

| State | What it means |
|---|---|
| **Shipping** | The code is in the released `Sse42Hv_BootUSB.img` / driver profiles and is exercised on the release path. |
| **Emulation-proven** | It executed in Bochs 3.1 and produced the measured bytes or markers.  A model is not silicon. |
| **Unproven on hardware** | It has not run on a real board, or it ran but the observation was not made.  This is the state of every hardware claim. |

A row can be Shipping and Emulation-proven at the same time; it is still
Unproven on hardware.  **No row is proven on hardware.**

## 1. By platform

| Platform | Shipping | Emulation-proven | Unproven on hardware |
|---|---|---|---|
| **Intel VT-x** (Core 2, 45/65 nm; NetBurst admitted by the gate) | **Yes.** `prod`/`lin`/`diag`/`x2`/`s3test` profiles build the VMX backend; the release image boots it through DUET on a legacy BIOS and through OVMF on UEFI. | **Yes.** Driver entry, KAT `174/0`, deferred `VMLAUNCH` inside `ExitBootServices`, guest CPUID vendor leaf, Linux 6.10 to `/init`, WinPE 25H2 console (OVMF), GPT/ESP install/repair/uninstall, Merom model with every emulated instruction trapped.  Evidence: [`README.md` §8](../README.md#8-project-status), [`docs/CI.md`](CI.md). | **Yes.** No board has run the driver to an OS.  The furthest board point is DUET's `WELCOME TO EFI WORLD!`; the PCI-VGA thunk fault is a candidate for the black screen, not an observation. |
| **AMD-V / SVM** (K8 rev F, K10) | **No.** `hw/svm/SvmBuildFlags.h` sets `SSE42HV_SVM_BACKEND=0`; the shipped driver detects usable AMD-V, logs it, and refuses rather than installing an Intel-shaped backend.  The code is merged (`feat/svm-amd-v`, phases 1-4) but is not a shipping backend. | **Partial.** Phases 1-4 and the minimal `VMRUN` test ran in Bochs on the K8/K10 models: CPUID/`HLT` exits (`0x72`/`0x78`), M2 POPCNT+CRC32 through `EmulatorEmulateStream` on 1 and 2 CPUs, M3a guest page-table resolution, `EVENTINJ`, the 100/100 length decoder, M3b CR intercepts and the `CR0.PG` illusion.  No OS has booted on it.  Evidence: [`docs/SVM_DESIGN.md`](SVM_DESIGN.md) §11-§13, [`docs/logs/svm-k8-*.txt`](logs/). | **Yes.** The SVM backend has never run on a K8/K10 board, and no AMD user has booted an OS through it. |

## 2. By component

| Component | Shipping | Emulation-proven (evidence) | Unproven on hardware |
|---|---|---|---|
| **Instruction emulator** (SSE4.1, SSE4.2, POPCNT, XSAVE/OSXSAVE) | **Yes.** The reason the product exists; compiled into every driver profile. | **Yes.** Boot KAT `174 passed, 0 failed` (static floor 170) on Penryn and on the Merom model; 1,048 SSE4.1 oracle rows, 1,049 PCMPxSTRx rows and the 17-row POPCNT table replayed before `VMXON`; guest self-test `15 passed, 0 failed` in VMX non-root; POPCNT/CRC32 through the SVM path in Bochs.  Evidence: [`docs/CI.md`](CI.md), [Emulated instructions](wiki/Emulated-instructions.md). | **Yes.** The emulator has never executed on the target silicon; its answers are oracle-pinned, not board-pinned. |
| **Installer** (`A` on the boot menu) | **Yes.** `hw/install` is compiled into the boot manager and writes the GPT/ESP chain. | **Yes.** Bochs/SeaBIOS arms: install to a zeroed GPT disk, structural read-back, boot from the installed disk with no stick, repair is a no-op, uninstall restores the code area, FAT16 refused, 4K/BitLocker/hybrid refused.  Evidence: [`hw/install/README.md`](../hw/install/README.md), [`docs/CI.md`](CI.md). | **Yes.** No real Windows-created ESP has been installed to; no board has run it. |
| **Boot menu** (`Sse42HvBootMenu.efi`) | **Yes.** `\EFI\BOOT\BOOTX64.EFI` in the release image. | **Yes.** Driver-first fail-closed, `DRIVER FAILED` path, volume/entry table, deep rescan (`ConnectAllDrivers()` + `RemountVolumes()`), `[O]`/`[Y]` hypervisor-bypass override, `[V]` VT-enable screen, configuration round trip.  Evidence: [`hw/release/bootmenu/Sse42HvBootMenu.c`](../hw/release/bootmenu/Sse42HvBootMenu.c), [`docs/CI.md`](CI.md). | **Yes.** Not run on the board; the board's own IGD VGA BIOS return is unobserved. |
| **VT-enable flow** (`[V]`, then `[Y]`) | **Yes.** In the boot manager; the only writer is behind `[Y]`. | **Yes.** CI job `enable-virtualization flow - offer, write, cold reset, next-boot report` passed all 8 arms at run **48290850820** (job `148278215299`, commit `240d005`): offer, one-bit + checksum write, read-back, cold reset, `reverted` report, second-process `took effect` report, checksum-mismatch refusal, `ALREADY_ATTEMPTED`, decline, TOCTOU refusal and failed-read-back restore, all with zero writes on the refusal arms.  Local byte evidence is [`docs/logs/vtx-enable-bochs-local.txt`](logs/vtx-enable-bochs-local.txt). | **Yes.** No board has been written.  The offer is best-effort by design and the firmware may revert it; no CMOS byte and no `rdmsr(0x3A)` has been observed on hardware. |
| **BIOS ROM analyser** (`hw/bios/vtx_rom_analyse.c`) | **Yes.** Compiled into the boot manager for the `[V]` flow; read-only. | **Yes.** 1287 in-scope legacy images / 1288 cores, 10 vendors: **1228 images (95.4%) answer** with a derived CMOS bank/index/bit/mask and checksum status; **59 refuse** for six named reasons (13 evidenced true negatives, 2 defective ORIG images, 44 named gaps); AMI 740/740 checksum-covered, Award 399 covered and 90 checksum-free; 11 hidden-item images classified as `hidden`, not absent.  The K8/K10 batch answers **33 of 34** AMD ROMs.  Evidence: [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §13-§15, [`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md) §0.1. | **Yes.** The derived bit has never been compared with a live setup menu; no ROM here is vendor firmware on the board under test.  The refusal reasons are proved from the images, not from a board. |
| **SPI flash reader** (`VtxReadRom()`, rungs 0-3) | **Yes.** Compiled into the boot manager with `VTX_ROM_READ_ENABLE`; read-only. | **Yes.** Rung 0 alias parser; rung 1 ICH7, rung 2 AMD SB, rung 3 nVidia MCP each executed in Bochs with the **unmodified** reader; each 1 MiB dump is byte-identical to its synthetic flash (`sha256 41fc069c...fdddf`), and a deliberate program opcode is refused.  Evidence: [`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5, [`hw/bochs/README.md`](../hw/bochs/README.md) §0009-0010. | **Yes.** No real ICH7/SB/MCP silicon has been read; the register facts are from flashrom/coreboot and are marked `[unverified]` on any particular board. |
| **Release image** (`Sse42Hv_BootUSB.img`) | **Yes.** Published by `release.yml` from a green `master`, as `.img` and compressed. | **Yes.** Built from the commit, structurally verified by `verify_bootusb.py`, and booted in Bochs/SeaBIOS as OHCI USB mass storage and as ATA before publication. | **Yes.** No physical stick has been written or booted by this project's CI; a user's DD write is not a project measurement. |

## 3. The numbers, and where each one was measured

* **Intel corpus:** 1287 images / 1288 cores from 10 vendors; 1228 images
  (1229 cores, 95.4%) answer; 59 refuse (13 true negatives, 2 defective ORIG
  images, 44 named gaps, 28 of them one conservative AMI width gate).  Source:
  [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §13.
* **Hidden item:** the 11 MSI `NO_ITEM_STRING` images are reclassified
  `Presence=hidden` in round 9; the verdict is unchanged.  Source: same file
  §14.4.
* **Award/Dell/Gigabyte:** Dell `0x44` bit 4, Gigabyte `0x1B` bit 2, derived
  from the ROM alone (the F-segment dump is preferred when supplied).  Source:
  [`docs/VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md) §5.
* **AMD K8/K10 batch:** 33 packages / 34 ROMs; **33 answer**, 1 is a true
  absence (ALiveNF6G-DVI 1.40 has neither title nor CPUID test); the 17
  Gigabyte images moved from a coverage refusal to `REFUSED_AMD_GATE_SHAPE` (no
  bit claimed).  Source:
  [`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md) §0.1/§9.5.
* **The four ASUS AMD images:** M2A-VM 5001/2302, M3A32-MVP Deluxe and
  Crosshair 1207 answer; Crosshair 1103 refuses `AMD_NO_SVM_CPUID`; the three
  HP WPH images refuse `UNKNOWN_CORE`.  Source:
  [`docs/AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md) §4.
* **VT-enable flow:** the synthetic AMI fixture derives extended `0x2A` bit 7
  mask `0x80`; the plan writes `0xAA 0x00->0x80` and the covered checksum
  `0x3F 0x53->0xD3`, reads back, cold-resets, and reports `reverted` in the same
  process or `took effect` in a second process seeded with the persisted NVRAM.
  Refusal arms leave bytes `0x10..0xFF` identical.  Source:
  [`docs/VTX_ENABLE_FLOW.md`](VTX_ENABLE_FLOW.md) §4,
  [`docs/logs/vtx-enable-bochs-local.txt`](logs/vtx-enable-bochs-local.txt).
* **SPI:** all three controllers return the 1 MiB synthetic flash byte for
  byte; the dumps and the flash share
  `sha256 41fc069c235ce57e0a0db6b6d20a81d828adb5e25baecaf65060015541defddf`.
  Source: [`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5.
* **The `usbswap` race:** the deep-rescan arm used to fail with
  `usbswap: ohci port 1: a bulk transfer is in flight` when the debugger stopped
  the guest during a USB read (reproduced on the rerun of `240d005`, `rig` run
  `48290850820`).  Since Bochs patch 0014 the command queues the request instead
  of failing, and the arm retries after the guest finishes its scan; the bounded
  retry and each result are recorded in `RESULT_swap-forward.json` /
  `RESULT_swap-reverse.json` from the `rig` `bootmenu-gpt` job.  The patch is in
  `hw/bochs/patches/0014`.  At commit `071d015` the deep-rescan step is green
  (`rig` run `48311132498`, step 8).
* **The release gate at 2026-12-09:** `verify` (run `48311132535`) and `build`
  (run `48311132297`) are green; `rig` (run `48311132498`) is red only on the
  **gating** `boot-linux-2cpu` arm's framebuffer assertion (step 11), so the
  `release` gate (`48316322826`) refused and published nothing.  That is a
  separate pre-existing failure, not the wiki or the `usbswap` race.

## 4. What "emulation-proven" does not mean

It does not mean the board behaves the same way.  The differences that remain
are named per component: real ICH7/SB/MCP register corners and ROM Armor on the
SPI path; the board's own NVRAM accepting or reverting the bit; the board's IGD
VGA BIOS return; the K8/K10 Kit CPU actually having SVM enabled; and the
firmware's USB stack seeing the same disk the BIOS handed to DUET.  Each is the
experiment of the first board session, not a hidden assumption.

## 5. Read next

* [Project status](../README.md#8-project-status) - the authoritative
  "verified / not verified" tables.
* [The VT-x ROM analyser](VTX_ROM_ANALYSER.md) -the derivation and every
  refusal.
* [The corpus validation](VTX_ROM_CORPUS_VALIDATION.md) - the 1287-image run
  and its limits.
* [The enable-virtualization flow](VTX_ENABLE_FLOW.md) - the decision, the
  write, the reset and the report.
* [The SPI read backends](SPI_ROM_BACKENDS.md) - rungs 0-3 and what the Bochs
  models do not prove.
* [AMD-V (SVM): the second backend](SVM_DESIGN.md) - what is merged, what is
  reused, and what is not shipping.
* [Limitations](wiki/Limitations.md) - the honest list.

---

*Sources:* [`README.md` §8](../README.md#8-project-status),
[`docs/CI.md`](CI.md), [`docs/VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md),
[`docs/VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md),
[`docs/VTX_ENABLE_FLOW.md`](VTX_ENABLE_FLOW.md),
[`docs/AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md),
[`docs/AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md),
[`docs/SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md),
[`docs/SVM_DESIGN.md`](SVM_DESIGN.md).
