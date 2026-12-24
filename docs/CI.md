# Continuous integration: exactly what a green check proves

This repository is a hypervisor for **two families of 2008-era CPU**, each with
its own back-end inside one image: 45/65 nm Core 2 (Intel VT-x - the shipping
target, and the only one a real board has run) and K8/K10 (AMD-V/SVM -
Bochs-only, and selected at runtime from the CPUID vendor string).  Its only
verified execution environment is **Bochs 3.1**, with CPU models that answer
different questions:

* `cpu: model=core2_penryn_t9600` is the **board-target** model: 45 nm Core 2,
  SSE4.1 present.  Every historical result in `README.md` §8 was measured on
  it.  On this model SSE4.1 executes natively, so **the SSE4.1 emulator is
  bypassed and this model does not test it**.
* `cpu: model=core2_duo_merom_t7700` is the **emulator-coverage** model, added
  by `hw/bochs` patch 0006: 65 nm Core 2 with no SSE4.1, no SSE4.2, no POPCNT
  and no XSAVE.  The `boot-merom` job runs the driver here, so every one of
  those features has to come from the emulator.  See "The Merom arm" below.
* `cpu: model=turion64_tyler` (K8 rev G, no NPT) and
  `cpu: model=phenom_8650_toliman` (K10, NPT) are the **AMD-V models**.  On these
  the gate selects the SVM back-end and installs it; the `boot-amd` two-model arm
  asserts that neither back-end runs on the wrong vendor.  There is no real
  K8/K10 board, so these arms are the whole AMD evidence.

The target board has never been recorded running the driver to a booted OS.
CI cannot change that, and it is not meant to.  This page is the contract for
reading a green check.

The short version:

> **A green CI check means the repository is self-consistent, the driver
> compiles, and the driver boots in the emulator.  It does not mean the
> driver works on the board, that S3 works, or that any OS boots.**  The
> 2-CPU Linux guest arm is gating and boots the real 6.10.14 kernel to
> `/init` under VMX, with fbcon painted into the captured framebuffer; the S3
> arm and the x2APIC arms (Linux boot and Linux S3) are gating too.  The
> boot-menu Linux arm is green but stays EXPERIMENTAL/continue-on-error, not
> part of the required gate.  See "The boot matrix" and the gate sections below.

## Current status: the unified DUET volume and one BlockIo per medium

The DUET patch series is **one contiguous thirteen-patch series**: `0001-0007`
unchanged, `0008` the INT13 single path plus the CSM low-memory shrink, `0009`
the legacy-USB handoff PCD, `0010` native USB on request, `0011` ATA/SCSI/NVMe
plus the dedup rule, `0012` the OHCI controller and `0013` the PCI function-0
fix.  The rebuilt volume is
`745AD0476CEFAD627F1729CE938E8C9F1CDAC6CE499BA9F3097470FBBC3130D3`
(**1,048,576 B, 16 x 64 KiB blocks**, 1,033,920 B used by the 54 FFS files
plus the volume header, 14,656 B free) and the committed `Efildr20` is
`CCC5CD41D8B60EA30D1C61D3856FFDF00A2B681DF36B1D62AC1CA28D253FDA99`
(495,616 B).  The **CSM low-memory shrink** is in 0008 (INT13 bounce 17 -> 4
pages, transfer cap `0xFE00` -> `0x3E00`, a 4-page thunk floor; the 8259
redirect is kept), so the kernel gets 13 free sub-1-MiB pages for its real-mode
trampoline - the fix for the `bootmenu-linux` cell below.
The five native USB drivers (86,364 B) and the six ATA/SCSI/NVMe
drivers (110,984 B) do not fit the old 15-block 983,040 B envelope - the used
prefix is 50,848 B over - and **no driver was dropped**: GenFds emitted the next whole
block.  The loader is 495,616 B (12 KiB larger than the 483,328 B nine-patch one):
the boot page table moved from `0x70000` to `0x73000` (`GenPage.c` and the one
immediate pair in each of `St16_64.com`, `St32_64.com`, `Start64.com`) when
OHCI's payload no longer fit under `0x71000`.  `Efildr20Pure` is 469,277 B,
1,763 B under that offset, and the table at `0x93000` still ends at `0x99000`.

**The dedup rule is enforced in the firmware, not in the menu.**
`DuetPkg/Int13BlockIoDxe/Int13Dedup.c` reads sector 0 through INT 13h and from
each of the four legacy ATA channels (IDENTIFY DEVICE + READ SECTORS, the
`NvAtaFindStore` comparison plus the capacity check).  A full match means the
native stack owns the medium, so the INT 13h drive is not published; a drive
with no native match stays exposed through INT 13h.  `tools/fv_block_producers.py`
parses the committed volume's FFS GUIDs and asserts the intended producer set
(INT 13h + native ATA/SCSI/NVMe, the five gated USB drivers, exactly five
policy-GUID depex sections, the dedup strings and the pruned producers'
absence).

**Measured in Bochs 3.1 + SeaBIOS 1.16.0 with the committed loader** (the
`hw/duet/README.md` "Bochs proof" section has the full COM1 extracts):

* two ATA disks -> **two volumes**, `hd0p1` and `hd1p1`, not four; the dedup
  trace is `suppressed=2 exposed=0`;
* the install autotest scans exactly two disks and selects the GPT target with
  `Path : PciRoot(0x0)/Pci(0x1,0x1)/Ata(Secondary,Master,0x0)` (the native
  `ScsiDisk` path, not `VenHw(...81)`), then installs `verified=1` and re-scans
  `verdict=healthy`;
* the same image booted as an OHCI USB stick with no ATA disk stays visible
  (`INT13: DEDUP disk 0x80 no legacy ATA match - INT13 exposes it`,
  `exposed=1`, `volume 0`), so the USB stick is not lost;
* the ATA-only control passes (the install run above is ATA-only);
* a no-media USB LUN is published with a sane block size and DiskIo bound: the
  `[U]` claim-only autotest over a test-only READ CAPACITY(16) fixture reports
  `blk 512B last=0 id=0 mp=0 dio=1` with `read: No Media` and
  `VOLDIAG: BlockIo=4 DiskIo=4 ... Partition=1` (the zero `BlockSize` that
  made DiskIo's `AllocateAlignedPages(0)` fail is fixed), and
  the same build with a 100 MiB FAT32 stick mounts it as
  `FAT32 "USBTARGET" 100MiB` / 104,857,600 B (`DiskIo=5`, `Partition=2`).

**The dedup's status, stated precisely.** Two cases are often
argued from the rule's shape rather than measured. This is where each stands:

* **Two genuinely distinct ATA media stay two.** Measured again on the current
  volume by booting the release-candidate image with the WinPE disk as second
  disk: `INT13: DEDUP disk 0x80 == ATA 1F0:master (527306 sectors) - native
  BlockIo wins`, `INT13: DEDUP disk 0x81 == ATA 170:master (1052352 sectors)`,
  `INT13: DEDUP summary suppressed=2 exposed=0`, and the menu opens exactly two
  volumes (`SSE42HV hd0p1`, `CLOVER hd1p1`) with `VOLDIAG handles: BlockIo=4
  DiskIo=4 SimpleFs=2 Partition=2`. Measured, not constructed.
* **A device visible only through INT 13h keeps its INT 13h view.** The measured
  instance is the OHCI USB stick with no ATA disk (`INT13: DEDUP disk 0x80 no
  legacy ATA match - INT13 exposes it`, `exposed=1`, `volume 0`). That is the
  state the rule exists for: the five native USB drivers are depex-gated until
  the menu's `[U]` action, so no native handle exists when the dedup runs. It is
  **one fixture**, taken before the `[U]` opener landed, and it has not been
  repeated on the current volume because that configuration cannot be re-run in
  Bochs without the SeaBIOS legacy-USB SMI wedge (`AGENTS.md` §9). Measured for
  that fixture; **not** a guarantee for an arbitrary INT-13h-only medium.
* **The rule is transitional, and nothing new should be built on it.** The
  destination is EDK II's own ATA/SCSI/NVMe and USB drivers. Once they work on
  the target hardware, INT 13h becomes obsolete and this rule — together with
  the second case's evidence gap — goes with it. Do not restate these cases as
  "guaranteed by construction".

(There is **no 17-block FV** in this repository: `hw/blobs/duet/fv/DUETEFIMAINFV.Fv`
is 1,048,576 B = 16 x 64 KiB blocks in `origin/master`, in `remotes/hw/master`
and in the worktree this paragraph was measured from.)

**The `[U]` opener is in this tree**: `hw/release/bootmenu/Sse42HvUsbProbe.c` installs `gSse42HvUsbNativePolicyProtocolGuid` from the menu's `[U]` action, which is what makes the five depex-gated USB drivers dispatchable, and `Sse42HvBootMenu.c` carries the `[U]` key and its one-way-door handling.  The USB stick in the proof below is served by INT 13h; the board's `[U]` run is recorded in `docs/USB_NATIVE_HARVEST.md` and `docs/CAPABILITIES.md`.  **NVMe is present; the boot driver is proved in Bochs (patch 0017), not on a board.**  The DUET `NvmExpressDxe` binds, the namespace enumerates, and the installer writes and reads back through it (`hw/bochs/nvme/README.md`, and the section below); that is a model-backed proof, not a board result.  The BAR0 diagnostic extension (walk every
`PciIo` handle, print vendor:device/class and every BAR type/base/length,
compare with the root bridge's `Configuration()` descriptors) is still the
**board follow-up**; until it runs on the board, "NVMe works on the board" is
not claimed.  The `[U]` native USB
board test is **done**: the board's `[U]` mounts the stick - the volume is
listed after the claim, and a WinPE 25H2 stick swapped in is enumerated and
lists its two bootable entries.  That is the board re-test of the no-media
`BlockSize=0` bug the first board run exposed (`docs/USB_NATIVE_HARVEST.md`;
`docs/HARDWARE_RUN.md` Stage 6).  The selected entry reaches the Windows logo
and then hangs (the logo freeze, `docs/HARDWARE_RUN.md` §4.1).

### The USB boot arm in CI

`rig.yml`'s `bochs` job configures Bochs with `--enable-usb` (UHCI),
`--enable-usb-ohci` and `--enable-usb-ehci` (plus the rest of the committed
`hw/bochs/config.h` feature set), and a new startup step runs the binary with
all three controller directives and requires its own
`USB support: UHCI OHCI EHCI` line.  The cache key is `v5`, which names the
emulator built with the USB models (not the USB-less binary).

The USB arm of `bootmenu-gpt` runs **without `--allow-skip`** and **PASS**es -
`SSE42HV-BOOTMENU: begin` and
`driver ACTIVE - KAT passed` on COM1 (41,104 bytes) from the image attached as
an OHCI USB mass-storage device, with both ATA channels disabled
(`RESULT_phase0-usb.json`, stick sha256
`3b7f5ebc04a9ad7b4f78cd32e36e78cddcb656bf08dec526cc473f5257580aad`).  The ATA
arm passes in the same job (25.6 s, 42,158 bytes) and the USB arm takes 32.3 s;
the whole `bootmenu-gpt` job takes 3 min 45 s.  The cold Bochs build
(configure+make) takes **39 s** on the runner; the five USB controller objects
compile in **4.4 s** of the build (first `usb_uhci.cc` at 01:50:28.9,
`ar libusb.a` at 01:50:33.4).

If the model were missing the arm does not skip: `probe_gptboot.py`
looks for the emulator's measured rejection of the `usb_ohci` directive and
fails with that line, the exit code and the USB/log excerpts it saw; a silent
early exit is also a failure, not a skip.

The other gates are green: `verify` and `build`; the overall `rig` run is
green, with only the known EXPERIMENTAL Linux guest arms failing (they are
`continue-on-error`).

### TSC calibration in the rig

The rig's virtual TSC advances at the emulated instruction rate, not at a CPU
frequency, so the calibration correctly rejects it and keeps the conservative
default.  Observed in the `rig` run:

```
[Sse42Hv] TSC: no usable reference (no ACPI PM timer, no CPUID.15H/16H)
          - keeping the conservative 5 GHz default (top of the band, 5000000 ticks/ms)
[Sse42Hv] TSC: ACPI PM timer measurement (dPm=17898 dTsc=1999935)
          implies an implausible TSC rate - reference rejected
[KAT] PASS TSC_CALIBRATION
```

`dPm=17898` over the 5 ms window (3.579545 MHz) and `dTsc=1999935` is
~100 MHz, outside the 0.5-5 GHz acceptance band, so the reference is rejected
instead of trusted.  On the 2.93 GHz target the PM-timer path is accepted and
the band-top default is replaced by the measured rate.


## The workflows

| workflow | runner | trigger | target | what a green check proves | what it does **not** prove |
|---|---|---|---|---|---|
| `verify.yml` | `ubuntu-latest` | every push + PR | < 2 min | Bochs 19-patch and DUET 13-patch series still apply to their pinned upstream commits; `MANIFEST.sha256` parses with no duplicate paths; every KAT definition has a call site; every hand-written `.S` declares the x86-64 ABI it is written for; SPDX/licence files are present; the pushed range has no whitespace defects; the wiki sources are one page set and, on a push to `master`, the live wiki clone is the byte-exact render of `docs/wiki/` (a source-only edit that was never republished fails) | nothing is compiled or executed |
| `svm-profiles.yml` | `windows-2022` | any push/PR touching `hw/svm/**` (and the files that wire it in) | ~10 min | **one image, both back-ends**: the AMD-V backend is compiled in unconditionally (no build switch; the old `SSE42HV_SVM_LAUNCH` flag is removed), `SSE42HV_SVM_SELFTEST` defaults to 0, and the arm fails if a backend switch is re-introduced; the shipped image compiles warning-free and contains **exactly 8** SVM instructions (3 `vmrun`, `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`) plus `vmxon`/`vmlaunch`; the `-SvmSelftest` evidence build contains the same 8 and the M1..M3c markers the shipped image does not (the cascade is compiled in but not run) | nothing is booted here; the runtime half ("neither back-end executes on the wrong vendor") is the `boot-amd` arm of `rig.yml` |
| `build.yml` | `windows-2022` | pushes to `master` + PRs | < 20 min | the driver compiles warning-free as **prod, lin, diag, x2, s3test**; every built `.efi` is grepped for the identity-banner strings (project name, Ko-fi URL, copyright holder, ASCII or UTF-16LE); the five `.efi` files and their SHA256s are archived; the DUET firmware volume is rebuilt from the thirteen-patch series with Python 2.7 + MSVC 14.29 + NASM 3.02 and must equal the committed blob (gating; not EXPERIMENTAL/`continue-on-error`) | the images are never booted; no PCD combination is exercised; the DUET *image* (EFILDR20 + FAT32 + boot sectors) is not assembled here |
| `rig.yml` | `ubuntu-latest` | pushes to `master` + PRs | < 20 min (warm cache) | Bochs is built from the pinned baseline + the nineteen patches with `configure && make`, and the binary is proven to contain the UHCI/OHCI/EHCI USB controller models and the ICH7 SPI model; the boot-spi arms read the whole flash through the modelled controllers: the raw arm dump must be byte-identical to the shipped SeaBIOS romimage, and the unmodified VtxReadRom() ladder reaches rung 1 (ICH7), rung 2 (AMD SB) and rung 3 (nVidia MCP) against a synthetic 1 MiB AMI flash, each dump byte-identical to that file (the rungs are exercised by patches 0009/0010); the remote debugger channel is smoke-tested over the POSIX Unix socket; OVMF (built here, CLANGPDB) loads the driver as a DXE driver; the KAT battery reports its total with **0 failed**; the verbose guest self-test passes in VMX non-root; the driver reaches its deferred launch; the `ExitBootServices` handoff VMLAUNCHes the BSP; a post-VMLAUNCH guest CPUID returns this hypervisor's own `Sse42HvDxe` signature; no triple fault / VM-entry failure / reset marker appears; the `bootmenu-gpt` arms boot the GPT/ESP chain with no stick over ATA **and** OHCI USB, write and structurally verify the installer's bytes, reboot the installed disk, refuse a FAT16 ESP, show that the rescan's connect-all + volume remount re-reads a swapped USB backing file - the label **and** the FAT entry list follow the new medium, forward booting the swapped-in entry and reverse dropping the stale one - measured `deep-rescan` (patch 0007), and the `bootmenu-pcivga` arm boots the release image on the target board's PCI-VGA topology; the `boot-merom` arm boots the launcher and the shipped image on a CPU that has no SSE4.1/SSE4.2/POPCNT/XSAVE, so those emulators are exercised instead of bypassed; the `boot-amd` two-model arm boots **one** firmware (`OVMF-ci-amd.fd`) on `core2_penryn_t9600` (VT-x selected, SVM entry counter **0**, KAT + VMLAUNCH + guest CPUID), on `turion64_tyler` with 3 vCPUs (SVM selected, **0** VMX initialisation/VMLAUNCH, install + AP park + VV scan/cache tiers) and on `p4_prescott_celeron_336` (no VT-x and no SVM: the named `no usable virtualization backend` refusal, native boot) | **real silicon**, S3 resume, a real OS, WinPE, the release gate's own USB arms (`usb-release`/`usb-payload`; the required `rig` gate boots the GPT/ESP chain over OHCI USB, but that is not the release-gate transport), or the DUET/CSM image |
| `winpe.yml` | `windows-2025` | **push (master) + `workflow_dispatch` + nightly** | measured in "Cost, measured"; up to the 120 min job cap | the Windows ADK and its WinPE add-on are installed **at run time**, `copype` builds a WinPE image on the runner, a disk-marker `startnet.cmd` is injected, the FAT32 boot disk is assembled and booted headless in Bochs with an OVMF that embeds the driver and **no launcher**; the driver KAT runs with 0 failures, OVMF's BDS starts the Windows Boot Manager from the emulated ATA disk, the **Windows OS loader** reaches `ExitBootServices` under the hypervisor, and WinPE user mode is on the **corrected framebuffer** (`console.png`: the WinPE desktop with its console window, read from the real VBE BAR `0xC0000000`) with the guest's own marker written into the boot disk image. The same job then boots the **release-candidate boot image** as the legacy-BIOS boot disk with that same WinPE disk as a second disk (the boot-menu cell, see "The boot matrix") | real silicon, S3 or a full Windows installation; it is **emulated**, and the image is deleted with the job |

Job and step names deliberately say "emulated" and "compiled, not booted" so a
green check cannot be mistaken for a board result.

## The boot matrix

The matrix exists because the project supports **three** boot environments and
had only ever tested two of them: OVMF (UEFI) in `rig.yml`/`winpe.yml`, and the
release-candidate boot image's own external boot path only as far as its own
menu.  The question this section answers is the one thing the release gate
could not: **does the release-candidate image, as the boot medium, enumerate a
second disk, start the loader on it, and fire the deferred VMLAUNCH inside that
loader's `ExitBootServices`?**

> **Every cell in this matrix is emulated hardware.**  No runner has a board
> attached.  A green cell proves the behaviour in Bochs 3.1 with
> `cpu: model=core2_penryn_t9600` (board-target arms) or
> `cpu: model=core2_duo_merom_t7700` (the `boot-merom` coverage arm); it proves
> nothing about the target board, a real BIOS, or S3 on silicon.
> `README.md` §8 remains authoritative.

| boot environment | Linux payload | WinPE payload |
|---|---|---|
| **OVMF (UEFI)** | **status: green for `boot-linux-2cpu`, `boot-linux-x2apic`, `boot-linux-x2apic-s3` and `boot-linux-s3`.**  `rig.yml` `boot-linux-2cpu` / `-x2apic` / `-x2apic-s3` / `-s3`.  The arms boot the real 6.10.14 kernel from the pinned tarball through `harness/SelfTest.c`.  `linux-2cpu` reaches `GUEST: DONE`, `linux-s3` completes the S3 cycle, and `linux-x2apic` / `linux-x2apic-s3` prove the x2APIC profile and its S3 cycles; all are required (see "The Linux guest arms" below).  The local rig *has* booted 6.10 to `/init` (`README.md` §8) - that is not this cell's evidence | **status: green to stage 4** (`workflow_dispatch`, nightly and push).  `winpe.yml` `winpe`.  Asserted on every gate run: driver KAT 0 failed, OVMF BDS starts the Windows Boot Manager from the emulated ATA disk, the **Windows OS loader** calls `ExitBootServices` under the hypervisor, and WinPE user mode is on the **corrected framebuffer** (the WinPE desktop + console window at the real VBE BAR `0xC0000000`) with the guest's own **disk marker** in the boot image.  See "The Windows guest" |
| **Clover legacy BIOS** | **status: not run.**  The Clover S3/`boot7` work exists only as local rig evidence (`hw/duet`, `hw/docs`); no CI cell boots Clover.  It was left out of this round: its only benefit over the cell below is a different legacy chain, and it is not the release candidate | **not run** (no Clover WinPE arm has ever existed) |
| **boot-menu image (patched DUET legacy BIOS, release candidate) as the boot medium** | **status: green** (EXPERIMENTAL, continue-on-error; history below).  `rig.yml` `bootmenu-linux`.  The image builds (the `bootusb-image` artifact); SeaBIOS boots it; the menu loads `Sse42HvDxe.efi` (`driver ACTIVE - KAT passed`), **enumerates the second volume** (`volume 2 label=LINPAY`), `entries=1`; the 10 s timeout selects entry 1; `LoadImage`+`StartImage` starts `harness/SelfTest.efi` from that disk; the loader calls `ExitBootServices`; and the driver's `exit-summary why=ebs total=52` proves the deferred VMLAUNCH fired inside it.  The prod profile also prints the backend gate, KAT summary, `initialising VMX` and `launching BSP guest` milestone lines, and this arm asserts them.  The **real 6.10.14 kernel is entered** at its physical entry `0x10000000` and reaches `Run /init as init process` at 2.34 s and `GUEST: DONE` (75.4 s wall, `RESULT_linux.json` pass=true, zero assertion errors).  The loader's handoff log proves the command line (`earlyprintk=serial,ttyS0,115200` + `earlycon=uart8250,io,0x3f8` + `console=tty0 console=ttyS0`), the initrd (`ramdisk_image`/`ramdisk_size`, 0x95e bytes, no `initrd=` needed), 35 sane e820 entries (base/len/type; `boot_params` reserved at `0x3F8F6000`), and that the kernel is entered with `EFER=0xD01` (the loader programs it natively first, and the kernel's own `Setup EFER` write is then skipped).  The CSM shrink in patch 0008 is the fix, not `SelfTest.c`: the INT13 bounce 17 -> 4 pages freed 13 NVS pages below 1 MiB, and the handoff e820 carries a 10-page usable window at `0x86000` plus `0x93000`, enough for `reserve_real_mode()`.  The INT 13h path still works (DEDUP suppressed=2 exposed=0).  The arm stays EXPERIMENTAL (continue-on-error, not required). | **status: green for the handoff** (required `winpe` job; history below).  `winpe.yml` `winpe`, the boot-menu cell.  The release image's menu enumerates the WinPE disk (`volume 2 label=CLOVER hd2p1 512M`), lists **two** entries (`\EFI\BOOT\BOOTX64.EFI` generic and `\EFI\Microsoft\Boot\bootmgfw.efi` Windows), the 10 s timeout selects entry 1 and starts the **Windows Boot Manager** from it (`Loading driver ... bootmgfw.efi`); Windows prints its own `Loading files...` progress.  COM2 records the driver's `exit-summary why=ebs total=2` - the **Windows OS loader's own `ExitBootServices`** inside the hypervisor, and the only component in that chain that can call it.  The boot-menu chain is required: the menu markers, the boot of `\EFI\BOOT\BOOTX64.EFI`, and the driver's `ExitBootServices` handoff (`exit-summary why=ebs`, which is also the stop marker, so the cell reports the handoff instead of burning its budget on a dead guest).  The WinPE console is **not** reached: the guest writes the ACPI PM1a control (port `0xB004`, SLP_TYP=0) and the boot ends there; the guest dies after the handoff on this legacy DUET chain (see "The boot-menu chain's guest dies after the handoff").  The `BX_VGA_RGB` frame is blank (`bootmenu-console.png`, 4,783 B), so **no WinPE console screenshot is claimed**.  The console observations - the framebuffer signature and the guest's disk marker - are captured as **evidence only**, never required: a required console would be a red control that can never go green.  The probe still watches the framebuffer live (`--console-settled`), so a console that ever appears stops the run early; making the console required on this cell is a one-line flag once the post-EBS death is fixed.  The OVMF cell above keeps the required console (stage 4 under `REQUIRE_CONSOLE`); the dead `REQUIRE_BOOTMENU_CONSOLE` dispatch input stays gone.  **Updated 2026-12-22 (retraction):** the guest **does reach WinPE user mode** past the handoff - the cell now runs past `exit-summary why=ebs` and requires the guest's own disk marker (`WINPE-CONSOLE-REACHED-...`, run 51171561174); the earlier "dies after the handoff" reading was a print-cap/ACPI/OOM artefact (see "The boot-menu chain's WinPE guest reaches user mode"). The framebuffer console frame stays evidence only (this chain has no GOP framebuffer). |

**Why the second disk is on ATA, not USB.**  The release image's USB path is
already the release gate's `usb-release`/`usb-payload` arms.  In the boot-menu
arm the image is the **BIOS boot disk** (drive `0x80`), and the payload is on
the secondary ATA channel: measured, DUET's ATA stack exposes the primary master
(the boot disk, which is why the menu reports the boot volume twice) and the
secondary master, but not the primary slave - and a payload disk whose MBR
partition extends past the end of the image is silently not mounted at all.
`hw/release/mk_payload_disk.py` exists to make both of those failures
impossible: it pads the image so the partition ends exactly at the disk end and
it refuses a boot file that is not an x86-64 EFI PE image.

**What each new cell proves, and what it does not.**

* `bootmenu-linux` proves the release candidate boots a **real Linux kernel**
  *through its own boot manager* and that the hypervisor was loaded by that
  menu rather than by firmware BDS.  The kernel is downloaded at the pinned tag
  and never committed; the loader reads it through the emulator's `BX_LOADFILE`
  test hook (the same mechanism every Linux arm uses), so the *disk* carries
  the loader, not the kernel.  It does not prove the board, the USB transport,
  a USB payload, S3, or that a real distribution's GRUB/shim payload works.
* The boot-menu cell of `winpe.yml` proves the release candidate hands control
  to the **Windows Boot Manager** from a second disk and that Windows' own loader
  calls `ExitBootServices` under the hypervisor.  It does not prove a full Windows
  installation, S3, or anything about silicon; the WinPE media is built on the
  runner, booted there, and deleted there (the licence boundary in "The Windows
  guest" is unchanged).
* **S3 is deliberately absent from the boot-menu cells.**  The boot-menu image
  is a one-vCPU configuration (the menu reports one logical CPU: DUET publishes
  no MADT), and the project's rule is that an S3 arm must be the 2-vCPU
  configuration.  The S3 cycle's gates are `boot-ovmf-s3` (required, below) and
  the OS-level `linux-s3` arm (`docs/S3_PI_16BIT_TRANSFER.md` section 7.8).
* **S3 is unconditional, and the S3 build switches are gone.**  There is no
  `PcdSse42HvS3Enable` or `PcdSse42HvS3TestArm`: every build arms S3 whenever
  the platform can service it, and the arm allows multiple vCPUs because the
  resume re-parks every AP (`docs/S3_SVM_AP_RESUME.md`).  The rig asserts the
  **absence** of either PCD: `prepare-ovmf.ps1` throws if the driver package
  re-declares them, and the S3 arms assert the behaviour (`S3 ARMED`,
  `S3 ENTRY: parking N AP(s)`).
* **The unconditional arm is justified by a measured VT-x cycle, not by an
  intention** (`docs/S3_VTX_AP_RESUME.md`).  Both resume mechanisms the driver
  implements were measured end to end in Bochs: the FACS wake chain (the
  legacy-BIOS board's real condition) and the PI boot-script dispatch.  That is
  why `boot-ovmf-s3` is required: S3 is a feature the machine had before the
  hypervisor, and a machine that boots but cannot suspend is a regression, not a
  success.  `boot-linux-s3` adds the OS half of the same cycle on top: a real
  Linux guest through OVMF's 16-bit transfer, which only a kernel that publishes
  `FIRMWARE_WAKING_VECTOR` alone (Linux does) takes.  **The S3 arms are
  required** (`docs/S3_PI_16BIT_TRANSFER.md` sections 7.5 and 7.8): the
  firmware's own relocated AP loop runs under VMX, its halt becomes the
  `WAIT_FOR_SIPI` park before the OS resumes, and the OS's own INIT-SIPI-SIPI
  brings CPU1 back (`S3-OK cpu1_online=1`).

**Budgets.**  `bootmenu-linux` is on the per-push path: the image build runs on
`windows-2022` in parallel with the existing jobs and reuses `build.yml`'s edk2
cache; the boot itself measured **117 s** on the development host at 1 GIPS
(menu + timeout + loader + the loader's 5 s ReadyToBoot fallback).  The job cap
is 20 min, the probe's hard cap 600 s, and the run stops as soon as the guest
prints `GUEST: DONE`/`Kernel panic`.  The boot-menu cell is the last Windows
boot in the `winpe` job (the four WinPE S3 cells run first), and the cap is
120 min; its own budget defaults to 25 min.  It runs on push together with the
OVMF cells and asserts the boot-menu chain - the menu markers, the boot of
`\EFI\BOOT\BOOTX64.EFI`, the driver's `ExitBootServices` handoff
(`exit-summary why=ebs`) and then the guest's own disk marker
(`WINPE-CONSOLE-REACHED-...`), which proves the guest reaches **WinPE user
mode** on this legacy DUET chain.  The framebuffer console frame is **evidence
only** here: the chain has no GOP framebuffer (VGA text console), so the
1280x800 frame score cannot be met; the OVMF cell keeps the required console
(stage 4, `REQUIRE_CONSOLE`).  The assertion proves user mode from the marker
the guest itself wrote to its disk.  The earlier "guest dies after the handoff"
finding is retracted - see "The boot-menu chain's WinPE guest reaches user
mode" below.

**What is published, and where.**

| artefact | where | what it shows |
|---|---|---|
| release-candidate image + `bootusb_verify.json` | `bootusb-image` artifact, both workflows | the exact bytes the arm booted (sha256 in `RESULT_*.json`) |
| COM1 capture (`com1_bootmenu.out`) | `bootmenu-linux-output` artifact | the menu marker stream, the loader's progress, the kernel console (`console=ttyS0`) |
| COM2 capture (`com2_bootmenu.out`) | `bootmenu-linux-output` artifact | DUET's console echo and the driver's `exit-summary why=ebs` |
| `RESULT_linux.json`, `bochsrc_linux.txt`, `bochs_linux.log` | `bootmenu-linux-output` artifact | the invocation, timings, stop reason and the image/loader/BIOS hashes |
| console PNG (`bootmenu-console.png`) | `winpe-output` artifact | a real `BX_VGA_RGB` framebuffer capture of the boot-menu chain's screen, converted with `tools/raw2png.py`.  On the boot-menu cell it is **evidence, not a gate**: this legacy chain has no GOP linear framebuffer (VGA text console), so the frame score cannot be met there; the user-mode proof is the guest's own disk marker (`WINPE-MARK.TXT`) |
| small text logs + provenance | [`docs/logs/`](logs/README.md) | the local validation run that tuned the assertions **and** the CI COM1/COM2 extracts, indexed for the wiki |

**There is no Linux PNG, and that is a measurement, not an
assumption.**  `hw/ci/guest/x86_64_ci.config` builds the framebuffer console
(`CONFIG_FB`, `CONFIG_FB_VESA`, `CONFIG_FRAMEBUFFER_CONSOLE`, EFI-free) and the
loader fills `boot_params.screen_info` instead of leaving it zeroed.  What is
still missing is a *linear framebuffer to paint on*: the loader's own new
`screen_info:` line reports what each chain actually has, and both report
`VGA text 80x25 (no GOP linear framebuffer)` - the boot-menu chain's VGA BIOS
refuses the VBE mode query outright (`[Gfx] VBE 4F03 refused: AX=0x4F03`), and
this OVMF build's console is VGA text too.  A `BX_VGA_RGB` capture there is a
blank frame, so none is published.  The OVMF Linux arm's runner now captures
the VBE framebuffer and converts it with `tools/raw2png.py`
(`rig/vga.rgb` -> `rig/vga.png` in the arm's artifact), so a booting kernel on a
graphics-console firmware produces the PNG without further work; that is the
one line of the screenshot task that is wired but unproven.  Linux evidence
remains the COM1/COM2 text.


## What each workflow actually does

### `verify.yml` - the fast invariant gate (no build)

1. **Bochs patches.** A fresh `git init` + `fetch --depth 1` of
   `github.com/bochs-emu/Bochs` at commit
   `8012eb41ac32fbab381307a0f2debe75a59902d9`; `sha256sum -c` on the patch
   files; the nineteen patches from `hw/bochs/patches/series` are applied with
   `git -c core.autocrlf=false apply -p1` (the README records that
   `core.autocrlf=true` silently rewrites the patched files to CRLF); the
   result must touch exactly thirty-six existing files and add three, as
   `hw/bochs/README.md` section 2 documents (thirty-nine files, 4111/15).
2. **DUET patches.** `edk2-stable201808` at `cb5f4f45`; the thirteen patches from
   `hw/duet/patches/series` are applied the same way.
3. **`MANIFEST.sha256`.** Every line is parsed, duplicate paths are rejected,
   and every entry that *is* present in the checkout is SHA256-verified.  The
   89 large artifacts are intentionally not in git, so absent entries are
   reported and counted but do **not** fail the job.  A tracked artifact whose
   hash drifts does fail.
4. **KAT registration.** `tools/kat_registration.py` asserts that every
   `STATIC VOID Kat*()` definition with a `KAT_PASS`/`KAT_FAIL` result is
   called from `EmulatorKAT()`.  This encodes a past incident: an unregistered
   KAT silently reports green.  It also rejects duplicate definitions, calls
   to undefined tests, and two tests owning the same result label.
5. **Emulated-form coverage.** `tools/kat_form_coverage.py` cross-examines
   `hw/emu/EmulatorKATForms.h` - one row per (instruction, operand form, KAT label) -
   against the emulator's own dispatch: every handler called by `EmulateOne()`,
   every opcode each handler matches, the 43-row `mSse41Table[]`, and the
   17-row POPCNT table.  A new instruction or opcode fails the gate until it
   has a manifest row with an encoding that matches its declared operand form
   and a KAT that is registered and passes at boot (`KatFormCoverage()`).
   This encodes the v61 audit finding: MOVBE's 16/64-bit forms, RDRAND's and
   RDSEED's 16/64-bit destinations and the AES/PCLMULQDQ m128 forms were
   implemented and untested.
6. **SPDX / licence.** `LICENSE`, `LICENSE-Sse42HvDxe` and `NOTICE` must
   exist; every C / assembly / header file in the driver must carry an
   `SPDX-License-Identifier`.  The two generated Bochs-derived KAT headers are
   accepted **only** while `NOTICE` §5 still records them as an open item.
7. **ASM ABI.** `tools/asm_abi_check.py` reports, per `.S`, which x86-64
   calling convention it is written for and which ABI argument registers it
   uses, and fails on a wrong-ABI register (the audit L-7 shape).  It is
   build-free; `docs/ASM_ABI.md` is the inventory and the rule.
8. **Whitespace.** `git -c core.whitespace=cr-at-eol diff --check` on the
   pushed range only.  The repository stores sources with CRLF; `cr-at-eol`
   makes that convention invisible while real trailing blanks and
   space-before-tab defects still fail.  `*.patch` files are exempt from the
   gate: a unified diff represents a blank context line as a single leading
   space, so a patch file is full of whitespace that is actually protocol.
   The patches are instead pinned byte-for-byte by SHA256SUMS.

**The GfxPack round trip** is a second job in this workflow (`tools`, "gfxpack
round trip").  It builds the author's packer (`hw/fonts/gfxpack`) and the host
reference decoder (`hw/fonts/gfxunpack-demo`) with the runner's gcc and make,
then `make -C hw/fonts roundtrip` re-packs the four supplied faces and requires
each blob to be **byte-identical** to the committed one in `hw/fonts/data`, and
decodes it with `hw/fonts/gfxdecode/gfxdecode.c` - the same source the boot menu
links - requiring every glyph (advance, box, origin, pixels) to be
pixel-identical to the source font.  A separate step compiles that decoder
freestanding (`-ffreestanding -Wall -Wextra -Werror`), because in the firmware it
has no libc.  `docs/FORMAT_gfxpack.md` is the format and
`docs/fonts/README.md` the provenance of the faces and the vendor sources.

That freestanding step is also a recorded incident.  It once carried a literal
backslash-backtick-n where a line continuation belonged, so bash handed gcc the
two characters as an input file; gcc said `linker input file not found: \`n` and
the job died **before** `make roundtrip` ever ran.  A red check that never
reaches the assertion is worse than a failing one: it says "the encoder is
broken" when nothing was tested.  The command is now real newlines with trailing
backslashes (the step's comment says why), so a green `tools` check means the
encoder, the committed blobs and the firmware's decoder still agree.

### `build.yml` - compile all five profiles

The profile table is a deliberate copy of `tools/build_hw.ps1` lines 97-157:
`prod`, `lin`, `diag`, `x2`, `s3test`.  It is kept in
`.github/scripts/build-profiles.ps1`; if you change the table in
`tools/build_hw.ps1`, change it there in the same commit.

* EDK II is pinned to **`edk2-stable202611`**
  (`556dcfb466e9f05affeaff881d738807f8156d3c`), the stable tag contemporary
  with the `RegisterFilterLibNull` / `StackCheckLibNull` library set the DSC
  uses.  It is not "latest".
* BaseTools are built once and cached by that commit; profile outputs are
  deleted before the cache is saved so a restored cache can never contain
  object files newer than the sources of a different commit.
* The repository is staged as the EDK II package `Sse42Hv/` (module in
  `Sse42Hv/Sse42HvDxe`, serial library in `Sse42Hv/Sse42HvSerialLib`), the
  same private-package shape `tools/build_v*.ps1` uses.
* The build fails on a build error, a missing `.efi`, `- Failed -`, **or any
  compiler warning** (`warning:` / `warning C----`).  A warning in a shipping
  profile is a defect.
* It archives `Sse42HvDxe_<profile>.efi` and `SHA256SUMS`.  Nothing is booted.
* `assert-banner.ps1` then scans every built `.efi` for `Sse42HvDxe`,
  `ko-fi.com/ejtagle` and `Eduardo Jose Tagle`, in both ASCII and UTF-16LE
  (the driver's `ConOut` banner lines are `CHAR16`; its DEBUG mirror and the
  boot manager's strings are ASCII).  This is a byte-presence check, not a
  rendering check: it exists so a refactor cannot silently delete the banner
  from a release.  `release.yml` runs the same script over both shipping PE
  images (`Sse42HvDxe_prod.efi` and `Sse42HvBootMenu.efi`).

One toolchain reality: the project pins **VS2019 14.29**.  The GitHub
`windows-2022` image defaults to **VS2022 14.44**, while EDK II's 2018
BaseTools makefiles use `/W4 /WX`, and the newer compiler's C4311/C4312
warnings become errors.  CI therefore builds those host tools with `/WX`
removed and fails if `GenFw.exe` is not produced.  The image also carries the
**v142 toolset (MSVC 14.29.30133)** inside the VS2022 installation; the DUET
firmware job selects it with `vcvarsall -vcvars_ver=14.29`, which is what makes
the firmware volume byte-reproducible.  The driver itself is compiled by clang
and remains warning-gated.

**Toolchain scope.** The five profiles are CLANGPDB X64 module builds against
the modern edk2 tree and use Python 3; MSVC only builds BaseTools.  The
pinned **Python 2.7.18 / Strawberry Perl / VS2019 (14.29.30133) / NASM 3.02**
set in `hw/toolchain/README.md` belongs to the **edk2-stable201808 DUET /
GenFds** path.  CI covers that path with the `duet-fv` job
(below): Python 2.7.18 and NASM 3.02 are installed at run time, the 201808
BaseTools are built from source, and the rebuilt firmware volume must equal
the committed blob.  What remains out of scope is the shipped DUET *image*:
it needs WinPE (`BOOT.WIM`, proprietary).

### `svm-profiles.yml` - the one-image gate

This workflow is path-filtered to `hw/svm/**` (plus `Sse42HvDxe.inf`,
`hw/platform/DxeMain.c`, `hw/vmx/Vmx.c`, `hw/platform/Sse42HvBackend.h`,
`hw/vmx/VmxHost.c` and `build-profiles.ps1`) and runs on any push or pull
request that touches them.  One image carries both back-ends; the CPU gate
selects one at runtime from the CPUID vendor string
(`hw/platform/Sse42HvBackend.h`, `ShouldRunHere()`).  What the workflow asserts,
with the same `build-profiles.ps1` warning gate:

* the AMD-V back-end is compiled in unconditionally: there is no build switch
  for it (the old `SSE42HV_SVM_LAUNCH` flag is removed), `SSE42HV_SVM_SELFTEST`
  defaults to 0, and the arm fails if a backend switch is re-introduced;
* the shipped image contains **exactly 8** SVM instructions - three `vmrun`
  plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi` - and at least one
  `vmxon`/`vmlaunch` (the VT-x backend is still there);
* the `-SvmSelftest` evidence build contains the same 8, and the M1..M3c
  markers are present **only** in that build, so "compiled in" and "run on
  every AMD boot" stay separate claims.

A re-introduced backend switch, a ninth SVM instruction without a re-measured
invariant, or a selftest that silently runs in the shipped image all fail the
job.  It boots nothing: the runtime half is `rig.yml`'s `boot-amd` arm.

### `build.yml` `duet-fv` - rebuild the DUET firmware volume

This is the CI gap that `verify.yml` (patch application only) could not close,
and it used to be described here as "needs Python 2.7/VS2019, out of scope".
It is now a job, because the 201808 tree can be built without the pinned
machine image:

* **Python 2.7.18** is installed at run time (`choco install python2`) - the
  2018 GenFds/PostBuild are Python 2 and the frozen `GenFds.exe` cannot import
  its own package under a modern Python, so the job runs the scripts directly.
* **NASM 3.02** is the same pinned archive the driver build uses.
* **MSVC 14.29.30133** comes from the windows-2022 image's own v142 component
  (inside the VS2022 installation), selected with `-vcvars_ver=14.29`; no
  VS2019 download is needed.
* `hw/duet/build_fv_ci.ps1` does the rest: create `Conf/` from the templates
  with the discovered tool paths, remove `/WX` from the 2018 BaseTools
  makefiles (the host-tool sources emit C4311/C4312 under 14.29, which `/WX`
  turns into build failures; the firmware modules keep their own `/WX`), build
  `Pccts`' `antlr`/`dlg` first, build the BaseTools C tools, add `Trim`/`GenFds`
  Python entry points, and run `build.py` with Python 2.7.  `build.py` compiles
  the modules and runs GenFds + PostBuild.

The job then **fails unless the rebuilt `DUETEFIMAINFV.Fv` is byte-identical**
to the committed blob.  It publishes the rebuilt pair (`DUETEFIMAINFV.Fv`,
`Efildr20`, `Efildr20Pure`, `SHA256SUMS`) **before** that comparison, so a
legitimate re-pin can take the bytes from the artifact even on the round that
turns the job red.  After the thirteen-patch unification (master 0001-0009 +
native USB 0010 + ATA/SCSI/NVMe and the dedup rule 0011 + OHCI 0012 + the
PCI function-0 scan 0013) and the CSM low-memory shrink in 0008, the pinned
volume is
`745AD0476CEFAD627F1729CE938E8C9F1CDAC6CE499BA9F3097470FBBC3130D3`
(**1,048,576 B, 16 x 64 KiB blocks**), with `Efildr20`
`CCC5CD41D8B60EA30D1C61D3856FFDF00A2B681DF36B1D62AC1CA28D253FDA99`
(495,616 B) and `Efildr20Pure`
`66B9E128CA5B965D767EFA84736DBACDB9D2899347BC782020F388B856C04160`
(469,277 B).  The unified set does **not** fit the old 15-block envelope: the
used prefix is 1,033,920 B, 50,880 B over the 983,040 B of blocks, and no driver
was dropped to close that gap.  The loader is 12 KiB larger than the
nine-patch one because the extra compressed payload needed the boot page table
moved from `0x70000` to `0x73000` (patch 0011 carries that offset in `GenPage`
and in the three `St*_64.com` boot stubs; the loader stays inside its 1 MiB
window and the table at `0x93000` still ends at `0x99000`).  That is the property the release
needs: the shipped loader `Efildr20` is a PostBuild wrapper around that
volume, and the wrapper is not byte-stable because PostBuild LZMA-compresses
the standalone `DxeCore.efi`/`DxeIpl.efi`, whose PE headers carry build-time
state.  The job uploads the FV, the loader and the build log as the
`duet-fv` artifact.

It is a **gating** job: every step passes and reproduces the volume on
`windows-2022`, and there is no `continue-on-error`.  The same script reproduces
the unified volume byte-for-byte on the development host (VS2019 14.29, two
clean trees; the second build is the reproducibility proof in
`hw/duet/README.md`).  A failure here means the patch series, the toolchain
paths or the pinned blob has drifted - the job prints the rebuilt hash and the
log tail in its annotations.

The DUET step extracts each patch from the git object database (byte-exact, so a
runner whose git converts line endings on checkout cannot alter it), checks the
extracted bytes against the committed blob hash, applies it with
`-c core.autocrlf=false apply -p1`, echoes every command's output and throws
with the command and exit code, so the next failure names its own cause.
`edk2-stable201808` stores the `DuetPkg` / `IntelFrameworkModulePkg` files with
CRLF *in the objects* (`DuetPkg/FSVariable/FSVariable.c`: 67,033 bytes, 1,992
CRLF, 0 LF), so the committed patches carry CRLF context lines to match;
`git -c core.autocrlf=false apply -p1` works only with the committed bytes -
the combination `verify.yml` uses, and the one that reproduces the locally
patched tree (536 files compared, 0 differences).

### The ISA baseline guard

`docs/ISA_BASELINE.md` fixes the instruction set the shipped images may use:
Wolfdale/Penryn has SSE4.1 but no SSE4.2/POPCNT/MOVBE/XSAVE/AVX/BMI, and the
driver's root-mode code must also run on 65 nm Core 2 and the admitted
NetBurst family, so it is compiled for plain x86-64.  Two things enforce it:

* `Sse42HvDxe.dsc` and `hw/release/bootmenu/Sse42HvBootMenu.dsc` pass
  `-march=x86-64 -mtune=generic -mno-avx ...` in `[BuildOptions]`.  EDK II's
  X64 toolchain passes **no** `-march` (IA32 is pinned to i586), so without
  this the baseline would be whatever the runner's compiler defaults to.
* `tools/isa_guard.py` (through `.github/scripts/assert-isa.ps1`) disassembles
  every shipped PE image, fails on an instruction outside the baseline and
  prints its address, mnemonic and enclosing function.  The reviewed
  guest-mode probes are allowed by exact encoding only (`--guest-probes`).  It
  runs in `build.yml` (five profiles), `release.yml` (`prod` driver + boot
  menu) and `rig.yml` `bootmenu-image` (the same two images before the
  release-candidate image is assembled).

The ISA baseline audit found no defect in the shipped binaries: the only
non-baseline instructions are the 13 guest-mode probes (VMX non-root) and
`VMX*` itself.  All five profiles are byte-identical with and without the pin,
so the KAT and rig behaviour are unchanged by construction.  The audit table,
the per-address list and what remains unchecked (DUET's 16/32-bit prefix,
`Efildr20Pure`, third-party blobs) are in `docs/ISA_BASELINE.md`.

### `rig.yml` - the emulated boot

The required jobs are `bochs`, `boot-spi` (the ICH7 SPI flash readback arm),
`kernel` (the Linux guest build), `ovmf` (the three firmware variants), `boot` (the original single-vCPU launcher arm),
`boot-merom` (the same launcher plus the shipped image on the Merom model),
`kat-profiles` (shipping vs diagnostic KAT parity), `bootmenu-image` (the
release-candidate image from this commit, built exactly as the release gate
builds it), `bootmenu-gpt` (the GPT/ESP install arm) and `bootmenu-pcivga` (the
target board's PCI-VGA topology).  The Linux guest boot arms are
separate jobs described in "The Linux guest arms" below: `boot-linux-2cpu`,
`boot-linux-x2apic`, `boot-linux-x2apic-s3` and `boot-linux-s3` are required.
The boot-menu
matrix's Linux cell is `bootmenu-linux` (ubuntu-latest - the image as the
legacy-BIOS boot disk with `harness/SelfTest.efi` on a second ATA disk), which
is `continue-on-error` and named EXPERIMENTAL; see "The boot matrix" above.

Each required job is cached by the exact upstream input:

1. **`bochs`** - fetch the same pinned Bochs baseline, verify and apply the
   nineteen patches, then `./configure && make` with the POSIX equivalent of the
   committed `hw/bochs/config.h` (cpu level 6, x86-64, VMX=2, SMP, internal
   debugger, no readline, monitor/mwait, PCI, CL-GD54xx, nogui, and the
   **UHCI/OHCI/EHCI USB controller models**).  The remaining switches match the
   committed config.h's feature set: busmouse and gameport compiled in, CDROM /
   iodebug / USB debugger / assert checks off.  There is no `--enable-usb-uhci`
   in this Bochs version - UHCI is `--enable-usb`; OHCI and EHCI are
   `--enable-usb-ohci` and `--enable-usb-ehci`.  `hw/bochs/config.h` itself is a
   Windows/autotools generated file and is not copied here; `configure`
   regenerates `config.h`, so equality is by feature switch, not by bytes.
   A startup check then runs the new binary with all three controller
   directives and requires its own `USB support: UHCI OHCI EHCI` line, so the
   USB arm cannot mistake a missing model for a boot failure.
   The job then runs `.github/scripts/dbg-channel-smoke.py` against the new
   `/tmp/bochsdbg` Unix socket: connect, `n`, disconnect, reconnect, `r`, and
   check the `<bochs:0> ` / `<bochs:N> ` framing.  The client is the same file
   the Windows harness uses - only the endpoint argument differs.  The cache
   key is the baseline commit, the patch hashes and a literal that the
   configure line bumps (`v5` today) - `hashFiles()` does not see this
   workflow file, so a configure change without the bump would silently reuse
   the old binary.
2. **`ovmf`** - clone edk2 at the pinned commit, build BaseTools with the
   native compiler, initialise the submodules the package parse needs, and
   build OVMF from `OvmfPkg/OvmfPkgX64.dsc` with **`Sse42HvDxe` and a CI-only
   launcher embedded in `[FV.DXEFV]`**.  The launcher source lives in
   `hw/ci/launcher/` and is never part of a shipped image.
   * The toolchain is `CLANGPDB` (clang + lld-link), the toolchain the
     project's historical rigs used; lld-link emits the PE image directly.
     The GCC-family (`GCCNOLTO`) OVMF build compiles and links - and did
     prove the driver's System V ABI fixes - but its PEI/SEC exception path
     reset-loops in Bochs, so it is not the boot firmware.  GCC 13's
     `-Wmaybe-uninitialized` accommodation is still in the script (it was
     needed to get that compile proof).
   * Why embedded: this Bochs build's OVMF has no working ATA `BlockIo`, so an
     ESP on `ata0` never reaches BDS.  That blocker is documented in
     `hw/docs/project/BOCHS_TEST_RIG.md`.  Embedding the two modules removes
     the disk (and therefore any proprietary media) from the rig.
   * `PcdSerialRegisterBase` is moved to `0x2F8`: the driver logs on COM2,
     the launcher writes markers to COM1, and OVMF's own debug output is off
     the serial ports (`DEBUG_ON_SERIAL_PORT=FALSE`).  The driver's own DSC
     already uses COM2 for the same reason: the guest owns COM1.
   * OVMF's debug PCDs are asserted (INFO enabled, `DEBUG_PRINT+CODE`, no
     ASSERT halt); if a future OVMF changes them the firmware build fails
     instead of quietly suppressing the KAT PASS lines.
3. **`boot`** - a tiny headless Bochs run (no disk, no network, no GUI) with
   * `romimage` = the freshly built 4 MiB `OVMF.fd` at `0xffc00000` (the
     project's OVMF layout), `cpu: model=core2_penryn_t9600`, so the driver
     sees a Penryn-class CPU with SSE4.1 but no SSE4.2/POPCNT;
   * COM1, COM2 and the Bochs log captured to files.
   * Assertions (`.github/scripts/assert-rig.ps1`):
     * `[KAT] === Emulator KAT harness begin ===`;
     * `[KAT] === Summary: <N> passed, 0 failed ===` (the pattern requires
       `0 failed`);
     * the driver banner/entry lines (`[Sse42Hv] detected ... logical CPU(s)`,
       `[Sse42Hv] initialising VMX`, `[Sse42Hv] launching BSP guest
       (VMLAUNCH, deferred)`, `[Sse42Hv] ExitBootServices: host state is in
       reserved memory`);
     * the launcher markers on COM1: DXE entry, ReadyToBoot armed,
       `ExitBootServices` called and returned, the guest CPUID vendor values
       `ebx=0x34657353 ecx=0x44764832 edx=0x00006578` (`Sse42HvDxe`), and
       `guest workload done`;
     * the KAT total is **not hard-coded**: the run reports `N`, and the job
       asserts `N >=` the number of `KAT_PASS` call sites in `hw/emu/EmulatorKAT.c`
       (the static floor) while requiring `0 failed`.  At the time of writing
       the measured total is **269** and the static floor is **265**: the
       `KAT_PCMPXSTR_GROUP` macro is one call site that expands to six runtime
       labels, so the runtime total is legitimately higher than the call-site
       count.  A new KAT raises the floor automatically; removing a test or
       skipping a row lowers the measured total below the floor and fails.  The
       per-encoding POPCNT table is not one of those: it is one call site and
       one PASS (`POPCNT_ENCODINGS`, 17 rows), and its rows are diagnostics,
       not extra summary counts.
     * the verbose guest self-test must print `=== GUEST SELF-TEST PASSED ===`
       and no `GUEST SELF-TEST FAILED` line may appear.  The check is part of
       the gate, not an extra: it is what proves the CPUID.0BH topology and
       the XGETBV/OSXSAVE contract in VMX non-root.
     * forbidden markers: launch-gate refusal, `BSP launch failed`,
       `VmxInitialize failed`, copy-sync drift, `GUEST TRIPLE FAULT`,
       `VM-entry failure`, `FATAL-HALT`, and Bochs `>>PANIC<<`.

   The launcher is a `DXE_DRIVER` whose Depex is `gSse42HvProtocolGuid`, so
   it is dispatched only after the hypervisor driver has completed its entry
   path and installed the protocol.  Its entry point registers a ReadyToBoot
   notification and returns.  EDK II signals event notifications LIFO
   (`CoreSignalEvent` inserts at the head), so this later-registered callback
   runs *before* the driver's ACPI/S3 policy pass if it calls
   `ExitBootServices` directly - measured on the local rig: KAT 171/0, but the
   launch gate refused because the ACPI sleep state was still untrusted.  The
   launcher therefore arms a 10 ms one-shot timer at ReadyToBoot and calls
   `ExitBootServices` from the timer notification, after the whole ReadyToBoot
   dispatch (driver callback included) has drained.  That is the same phase an
   OS loader uses.  After the handoff the launcher is a guest: it uses only
   CPU instructions and COM1 port I/O, runs a bounded CPUID/RDTSC workload and
   halts; the workflow kills Bochs after the completion marker.
6. **`boot-merom`** - the same two-arm job structure on
   `cpu: model=core2_duo_merom_t7700` instead of Penryn:
   * Arm 1 downloads the `ovmf` launcher firmware and runs the same
     `run-rig.sh --mode launcher` invocation with `--cpu-model
     core2_duo_merom_t7700`, then asserts it with the same
     `assert-rig.ps1 -Mode launcher` contract: KAT begin, the measured total
     against the source floor with `0 failed`, the driver entry path, the
     deferred VMLAUNCH, the guest CPUID vendor signature and no crash marker.
   * Arm 2 downloads the `bootmenu-image` artifact and boots the **shipped
     image** as an ATA disk under the same model, asserting
     `SSE42HV-BOOTMENU: begin`, `driver ACTIVE - KAT passed`, `entries=0` and
     `no bootable media - halting`.
   * Both arms run even if the other fails (`if: always()`), so one run
     reports the firmware path and the shipped-image path independently.  The
     job is required: it has no `continue-on-error`.

### The Merom arm: a CPU that lacks what the driver emulates

**The gap it closes.**  On the Penryn model, `CPUID.01H:ECX[19]` is set and
SSE4.1 instructions execute on the emulated CPU.  A Penryn arm therefore never
takes the `#UD` -> VM-exit -> `EmulatorSse41*` -> `VMRESUME` path for SSE4.1:
the emulator's own KAT vectors run, but the *hardware* path a 65 nm Core 2
guest would take is never executed.  `docs/ISA_BASELINE.md` admits exactly
those 65 nm parts, so the gap was in the evidence, not in the product.

**Why a new model.**  Bochs 3.1 (and 2.5.1/2.6.11/2.7/2.8) ships no Merom
model, and every other stock model is unusable for this driver: Yonah and Atom
are 32-bit, Prescott Celeron has no VT-x, and every model from Lynnfield
onwards has SSE4.1 and SSE4.2 natively.  `hw/bochs/patches/0006` therefore
adds `core2_duo_merom_t7700` (Core 2 Duo T7700, CPUID `6.F.B`): 64-bit, VT-x,
SSE3/SSSE3, no SSE4.1, no SSE4.2, no POPCNT, no MOVBE, no XSAVE, no RDRAND.
`hw/bochs/README.md` §3.7 is the model table and the provenance.

**What it proves, measured on the local rig; the CI job runs the same two
arms on every push.**

| marker | Penryn (control) | Merom | what it means |
|---|---|---|---|
| `[KAT] === Summary` | 173 passed, 0 failed | **173 passed, 0 failed** | the whole battery ran and no KAT assumed a host feature |
| `=== GUEST SELF-TEST PASSED` | 15 passed, 0 failed | **15 passed, 0 failed** | CPUID, OSXSAVE, CRC32, POPCNT, SSE4.1 `PMULLD`/`PCMPEQQ`/`PEXTRD+PINSRD`, MOVBE, XGETBV and RDRAND all work through VMX non-root |
| guest CPUID.1 ECX | `0x84B8639D` | `0x84B8639D` | the overlay is host-independent: SSE4.1/SSE4.2/POPCNT/XSAVE set on a host that has none of them |
| `exit-summary why=ebs` | `total=92 r0=7` | **`total=96 r0=11`** | four extra exception exits: the SSE4.1 groups the Penryn ran natively were `#UD`-emulated on Merom |
| shipped image | `begin`, `driver ACTIVE`, `entries=0`, the three `diag ...` markers, `no bootable media - the timeout expired` | the same markers | the boot chain, the driver, the diagnostics and the non-halting empty list do not need a 45 nm CPU |

**The sentence that changes how a green Penryn run should be read:** on
Penryn the SSE4.1 emulator is bypassed; the Penryn arm does not test it.  A
green `boot` or `bootmenu-*` job says the Penryn guest's SSE4.1 instructions
worked, not that our SSE4.1 code works.  The `boot-merom` Arm 1 is the job
that proves the emulator handles them.

Both columns are the same local firmware build (a tree slightly older than the
current tip, hence 173); the CI job builds both arms from the pushed tree and
asserts the measured total against the source floor.

**What it does not prove.**  No silicon: this is a reconstructed Bochs model,
not a T7700 (no SMX/TXT, approximate cache/performance leaves), and the board
is still unvalidated (`README.md` §8).  It also does not replace the Penryn
arm: the board-target claim needs the model that matches the board.

### The two-model arm: one image, both back-ends

`boot-amd` is the runtime half of the one-image invariant.  `svm-profiles.yml`
proves what is **compiled in**; this arm proves that the right half **executes**
on each vendor and that neither half executes on the wrong one.

It boots **one firmware** - `out/ci-rig/OVMF-ci-amd.fd`, the `launcher` variant
built with the test-only `CI_LAUNCHER_VV_CASCADE=1` payload, which skips itself
on a non-AMD CPU (`CiVvIsAmd`) - three times:

| `cpu: model=` | vCPU | what runs | what the log must show |
|---|---|---|---|
| `core2_penryn_t9600` | 1 | the VT-x path | `backend: gate SELECTED=VMX`, `backend: launch SELECTED=VMX`, `SVM-entry-calls=0`, KAT complete, `initialising VMX`, deferred `VMLAUNCH`, the post-launch guest CPUID and `guest workload done`; **no `[Sse42Hv] SVM` line at all** |
| `turion64_tyler` | 3 | the AMD-V path | `backend: gate SELECTED=SVM`, `VMX-entry-calls=0`, `the SVM backend is INSTALLED`, `SVM: deferred launch ARMED`, `SVM identity map: PASS`, `SVM: ExitBootServices handoff`, `SVM M3: payload CPUID.40000000H reached`, `[AP-PARKED]`, `[AP-VV] source=Scan`, `[AP-VV] source=Cache`, `[AP-VV-DB] keep`, both launcher tiers `PASS`, `guest workload done`; **no `initialising VMX` / `VMLAUNCH` / `VmxInitialize` line** |
| `p4_prescott_celeron_336` | 1 | neither | the named `CPUID.1H:ECX.VMX=0` refusal, then the `no usable virtualization backend` summary; no VMX init, no SVM install, no launch, and the guest workload never runs |

Three vCPUs on the AMD model, not two: the cache tier is the **second** parked
AP's proof (`CiVvParkedAp(1)`); with two vCPUs it is skipped and the arm would
claim a tier it never ran.

**The AMD row's launch evidence is the M3 line, not `SVM: deferred launch
returned SUCCESS`.** On the AMD path the guest *is* the launcher:
`hw/ci/launcher/CiLauncher.c` prints `guest workload done - halting` and then
`CpuDeadLoop()`s, and the arm kills Bochs at that marker, so `VMRUN` never
returns to `hw/platform/DxeMain.c` and its post-launch success line is unreachable by
design. The M3 line comes from the `CPUID.40000000H` `#VMEXIT` handler while the
guest is running (`hw/svm/Svm.c`), so it is positive evidence that the launch
reached the payload. The assertion in `rig.yml` carries the same note; do not
re-add the unreachable marker.

**Local measurement (Bochs 3.1.devel with `BX_SUPPORT_SVM=1`,
driver built from this tree, one firmware file sha256
`48DB4FBA35AE50D1961A651E8A409ADFF83D0A8C85ECB5CA8E5E85F649B68FDA`):**

* Penryn: `backend: gate SELECTED=VMX VMX-entry-calls=0 SVM-entry-calls=0`,
  `KAT === Summary: 215 passed, 0 failed`, `initialising VMX`, `launching BSP
  guest (VMLAUNCH, deferred)`, guest self-test `14 passed, 0 failed`,
  `VV cascade SKIP - not an AMD CPU`, `guest workload done`; **0 lines matching
  `[Sse42Hv] SVM`**.  Logs: [`docs/logs/two-model-penryn-com1.txt`](logs/two-model-penryn-com1.txt),
  `-com2.txt`; the committed COM2 record says **215** passed, 0 failed
  (`two-model-penryn-com2.txt` line 306), which is what this run measured.  The
  current source has **265 `KAT_PASS` sites -> 269 runtime labels**; no
  committed log of this run shows 269 - do not attribute the current total to
  it.
* Turion: `backend: gate SELECTED=SVM VMX-entry-calls=0 SVM-entry-calls=3`,
  install, identity map `PASS`, `[AP-PARKED]`, `SVM M3: payload CPUID.40000000H
  reached - launch exits=1416 (cpuid=35 io=1371 msr=10 other=0)`,
  `[AP-VV] source=Scan ... vv=0x9C ap=1`, `[AP-VV] source=Cache ... ap=2`, and
  the launcher's `scan tier ... PASS` / `cache tier ... PASS` / `guest workload
  done`; **0 `initialising VMX`, 0 `VMLAUNCH`, 0 `VmxInitialize`**.  Logs:
  [`docs/logs/two-model-tyler-com1.txt`](logs/two-model-tyler-com1.txt),
  `-com2.txt`.
* Prescott: `CPU gate: REFUSE - CPUID.1H:ECX.VMX=0`, then `no usable
  virtualization backend: GenuineIntel CPU with no usable VT-x ... the Intel
  VT-x path cannot run on an AMD part`; `refusal record published (stage 1)`;
  no launch, and BDS proceeds to its no-bootable-option path (native boot).
  Logs: [`docs/logs/two-model-prescott-com2.txt`](logs/two-model-prescott-com2.txt).

**What the arm would catch.**  A dispatch that selected the wrong backend (the
backend line and the cross-counter disagree), a back-end whose entry point is
reached without its selection (the `SVM: REFUSE` / `VMX: REFUSE` line plus a
missing milestone), the AMD install regressing while the Intel path stays green
(the AMD arm's install/park/cascade markers), an Intel regression hidden by the
AMD arm (the KAT/VMLAUNCH/CPUID markers), and a CPU with neither backend
half-launching instead of refusing.

**What it does not prove.**  Emulated hardware only: the AMD-V path has still
never run on a K8/K10 board, and the Prescott arm proves the *refusal*, not
that any real BIOS exposes the same CPUID words.  The three models are Bochs
models, not silicon.

### The AMD-V real-OS arms - required

**The gap they close.** Every real-OS test in this project was VT-x. The AMD-V
backend had the synthetic `boot-amd` launcher and a synthetic S3 cycle in which
the rig asserted the AP park itself; nothing had ever booted an operating
system on `turion64_tyler`. Two required arms now try, with the same firmware
shape and the same pinned Linux 6.10.14 payload as the Intel arms:

| arm | machine | backend | guest | mode |
|---|---|---|---|---|
| `boot-linux-amd` (control) | `core2_penryn_t9600`, 2 vCPUs | VT-x | `guest-normal.bin` | `linux-2cpu` |
| `boot-linux-amd` (AMD) | `turion64_tyler`, 2 vCPUs | SVM | `guest-normal.bin` | `svm-linux` |
| `boot-linux-amd-s3` | `turion64_tyler`, 2 vCPUs | SVM | `guest-s3.bin` | `svm-linux-s3` |

Both AMD arms boot `OVMF-ci-linuxlegacy.fd`: the `linux` platform shape (xAPIC,
S3 armed, the wake-chain port channel) with
`PcdSse42HvS3ForceWakeChain=TRUE`, the branch `SvmS3.c` owns.  The AMD WinPE arm
in `winpe.yml` boots the same ADK media and the same firmware on the AMD model
(`assert-winpe.ps1 -Backend SVM`); the Intel arm in that job is its control.

**The AMD guest is a two-CPU guest, and the OS starts its own AP.** The
SVM launch advertises every CPU it pre-staged (`SvmApGuestCpuSet()`, the MADT
rewrite in `SvmPinGuestCpuSet()`), the OS's own INIT-SIPI-SIPI is intercepted,
the VV cascade resolves the vector the OS wrote, and the parked AP is `VMRUN` as
a guest at that vector - then dispatched by the same `SvmExitDispatch()` the BSP
uses (`docs/SVM_AP_START.md`). The arms therefore boot `guest-normal.bin` /
`guest-s3.bin` (the `EXPECT_CPUS=2` media) and assert the OS's own report:
`smp: Brought up 1 node, 2 CPUs`, `GUEST: cpuinfo processors=2`,
`GUEST: online=[0-1]`, `GUEST: SMP-OK`, plus the driver's `[AP-PARKED]`,
`[AP-START] ... csbase=0x...` and `[AP-EXIT]` evidence. The old `-1cpu` media and
its `EXPECT_CPUS=1` pin are gone from the arms; `assert-rig.ps1` no longer
accepts a one-CPU answer, so a rig that silently fell back to the BSP-only pin
goes red instead of hiding the feature.

**Measured locally (same firmware shape, same Bochs build, turion64_tyler, 2
vCPUs, `guest-normal.bin`).** The run reaches:

```
[Sse42Hv] SVM: guest CPU pin - MADT enabled=2 of 2 virtualized CPU(s) ...
[Sse42Hv] SVM AP invariant: launch allowed - guest_visible=2 ...
HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET]...
[AP-VV] source=Scan origin=Scan vv=0x00000097 ...
[AP-VV-DB] keep resolved=0x00000002 cpus=0x00000002
[AP-START] cpu=0x00000001 vv=0x00000097 csbase=0x00097000 starts=0x00000001
[AP-VECTOR] vv=0x00000097 0xFA 0x0F 0x09 0xEA 0x08 0x10 0x00 0x96
[AP-EXIT] #1 code=0x00000072 (CPUID) rip=0x1076 ...
...
smp: Bringing up secondary CPUs ...
smp: Brought up 1 node, 2 CPUs
GUEST: cpuinfo processors=2
GUEST: online=[0-1]
GUEST: SMP-OK
GUEST: DONE
```

The four defects that had to be fixed to get there - the `MSR_IA32_APICBASE.BSP`
shadow, the INIT intercept on the start entry, the missing `CR4.OSFXSR` in the
AP's constructed host context, and the APIC-ID table not published into the
relocated copy - are named with their evidence in `docs/SVM_AP_START.md` §3 and
§4. Each one was found by this arm; none is visible on a one-CPU guest.

**The S3 arm, measured the same way (`guest-s3.bin`).** The OS brings its AP up,
suspends (`S3INIT: writing 'mem' to /sys/power/state`), the SLP_EN write is
trapped, the package resets, the wake entry rebuilds SVM, **re-parks the AP with
the same builder the cold boot used**, resumes the guest at its own FACS vector,
and then the OS brings its AP back up under SVM:

```
[AP-S3-REPARK] HP [AP-S3-OK]
S3-SVM: AP re-park: 1/1 AP(s) back under SVM after the reset (0 failure(s))
S3-SVM: invariant holds - guest_visible_cpus=2 ...
S3-SVM: VMRUN -> guest at CS:IP 971D:0000 (linear 0x971D0), real mode
[AP-START] cpu=0x00000001
CPU1 is up
S3INIT: WAKE-OK (suspend returned 0x0000000000000000)
GUEST: S3-OK cpu1_online=1 online=[0-1]
GUEST: DONE
```

The re-park defect this arm found is the fifth in the list above and is named in
`docs/SVM_AP_START.md` §5: with a *started* AP the VMCB holds the OS-start
state, so the re-park has to rebuild the park VMCB instead of patching it.

**Measured progress on `turion64_tyler` (local, the seventeen-patch Bochs series).** The arm gets
through: driver entry and KAT (`269 passed, 0 failed`), the AMD-V gate, the
identity-map self-test (`SVM identity map: PASS ... cpuid=1 hlt=1 other=0`),
`SVM: deferred launch ARMED`, the ExitBootServices handoff, `VMRUN` into the
grub-less `harness/SelfTest` loader (first `#VMEXIT 0x72`), the loader's
container/boot_params/e820 handoff, and the jump to the kernel entry.

**The `VMRUN PDPTR check failed` blocker is diagnosed and fixed.** The branch's
own next step was to log the guest's `RAX:RDX` and the `Written` value of every
`WRMSR EFER` plus the VMCB state at the refused launch.  Done
(`hw/svm/Svm.c`, `SvmHandleMsrExit` and the invalid-exit diagnostic); the run
that used to stop at the kernel entry now prints, in order:

```
[Sse42Hv] SVM: CPU0 MSR exit #1 RDMSR msr=0xC0000080 at rip=0xFFFFFFFF90027BBD
[Sse42Hv] SVM: CPU0 RDMSR EFER at rip=0xFFFFFFFF90027BBD -> 0x0 lme=0 lma=0 (view) / Save.Efer=0x1D01
[Sse42Hv] SVM: CPU0 MSR exit #2 WRMSR msr=0xC0000080 at rip=0xFFFFFFFF90027BDE
[Sse42Hv] SVM: CPU0 WRMSR EFER at rip=0xFFFFFFFF90027BDE rax=0x801 rdx=0x0 written=0x801 lme=0 lma=0
           | view 0x0 -> 0x801 | Save.Efer 0x1D01 -> 0x1801 | Save.Cr0=0x80010033 pg=1 cr3=0x10DBC000
[Sse42Hv] SVM: CPU0 unexpected #VMEXIT 0xFFFFFFFFFFFFFFFF at rip=0xFFFFFFFF90027BE0 cpl=0 cr3=0x10DBC000 cr0=0x80010033
[Sse42Hv] SVM: CPU0 refused-VMRUN state: Save.Efer=0x1801 lme=0 lma=0 | Save.Cr0=0x80010033 pg=1
           | Save.Cr4=0xF0 pae=1 | Save.Cr3=0x10DBC000 | CS=0x10 attrib=0xA9B L=1 | MsrEferView=0x801
# bochs.log:
[CPU0  ] SVM: VMRUN PDPTR check failed !
```

What that establishes, exactly:

* **Which write set LME.**  The guest's, and only the guest's: `RAX:RDX` was
  `0x801:0x0` at `0xFFFFFFFF90027BDE`.  That is Linux 6.10.14's
  `common_startup_64` block verbatim (`arch/x86/kernel/head_64.S`: `movl
  $MSR_EFER,%ecx; rdmsr; movl %eax,%edx; btsl $_EFER_SCE,%eax; btsl
  $_EFER_NX,%eax; cmpl %edx,%eax; je 1f; xor %edx,%edx; wrmsr`) - a
  read-modify-write of the **low 32 bits only**, so it preserves LME *if the
  RDMSR that fed it returned LME*.  It did not: the RDMSR one instruction
  earlier answered `0x0` while the VMCB held `0x1D01`, so the guest's own
  arithmetic produced `0x801` (SCE|NXE) and LME was never in it.
* **Whether it was applied.**  It was, correctly: `Save.Efer 0x1D01 -> 0x1801`.
  The VMCB then described a 32-bit PAE guest (`LME=0`, `CR0.PG=1` with a
  firmware `CR0=0x80010033` and a **kernel PML4** in `CR3=0x10DBC000`), which is
  precisely the state the architecture refuses.
* **Whether something later cleared it.**  No.  Nothing rewrites `Save.Efer`
  between that write and the refused `VMRUN`; the value the VMRUN rejected is
  the value the guest's write produced.
* **The ordering question, answered the other way round.**  The `CR0` write that
  enables paging is *not* part of this failure, and cannot be on this VMCB: the
  OS-facing launch sets no CR intercepts (`intercept=0x99040002` - I/O, MSR,
  CPUID, HLT, SHUTDOWN, #UD only), so the guest's CRs are its own and
  `Save.Cr0`/`Save.Cr3`/`Save.Cr4` are whatever the CPU wrote back at the last
  exit.  The ordering error is entirely inside EFER: **LME was lost on the read,
  not on the write, and it was lost one instruction before the write.**

**Why the read was wrong, and the fix (`hw/svm/Svm.c`).**  On SVM the guest's
EFER *is* `VMCB.Save.Efer`: VMRUN loads that field and every `#VMEXIT` writes the
guest's live value back into it.  `Vcpu->MsrEferView` is only a copy of it, and
that copy lives in the image's BSS - this backend runs the OS-facing guest from a
**relocated copy** of the driver, so which of the two `gSvmVcpu[]` arrays the
answering dispatcher reads decides the answer.  The RDMSR path answered from the
mirror; the VMCB's architectural field was right the whole time.  The read now
derives from `Save.Efer` (`SvmMsrEferVisible (Vmcb->Save.Efer)`, SVME masked as
the host's bit) and refreshes the mirror, so no answer can depend on which
image's mirror is live.  The write path keeps deriving `LMA = LME & CR0.PG` from
the previous round's fix.

**A correction to this section's earlier claim.**  Bochs does *not* derive the
guest's `EFER.LMA` as `CR0.PG & EFER.LME` at VMRUN.  `svm_vmrun` does
`BX_CPU_THIS_PTR efer.set32(guest.efer.get32())` - a bit-for-bit copy of the
VMCB field, LMA included - and `long_mode()` tests `efer.LMA`; the
`CheckPDPTR` under `CR0.PG && CR4.PAE && !long_mode()` then runs whenever that
bit is clear.  Both halves therefore have to be right in the VMCB: LME as the
guest wrote it, and LMA derived from it.  The model's behaviour is the
architecture's: a VMCB that describes a 32-bit PAE guest with a kernel PML4 in
CR3 is invalid, and refusing it is the check doing its job.

**Two defects this arm already found and fixed in the round before (`hw/svm/`).**

1. *The emulator's guest-paging provider was missing on the deferred launch.*
   `EmulatorGetPagingState()` falls back to the VT-x machine model when no
   provider is registered, and this backend never fills that model in.  The
   pre-EBS self-tests registered the VMCB-backed provider; the OS-facing launch
   and the S3 wake VMRUN did not.  Symptom: once Linux installed its own page
   tables, the first emulated instruction was fetched at a kernel *virtual*
   address read as if physical, outside the 0..4 GiB host identity map, and
   the host took `#GP` inside `EmulatorFetchGuestInstruction` (RIP resolved to
   that function in the relocated copy).  Fixed by
   `SvmPagingStateProviderOn()/Off()` around `AsmSvmLaunchGuest`
   (`SvmHost.c`) and the S3 wake `AsmSvmRunLoop` (`SvmS3.c`).
2. *The EFER write path dropped the read-only LMA bit from the VMCB.*  The
   handler stored the guest-visible EFER view - which never carries LMA -
   into `Save.Efer`; the write now derives `LMA = LME & CR0.PG`, the same rule
   the paging walker uses (`SvmPagingStateFromVmcb`).

**Two more defects the same run then exposed, and their fixes.**

3. *The per-CPU VMCB/HSAVE/IOPM/MSRPM/host-stack block was allocated as
   `EfiRuntimeServicesData`.*  The Linux boot protocol's e820 hand-off reports
   that type as usable RAM (this tree's loader maps it to E820 type 1), so the
   OS is entitled to allocate over the hypervisor's per-CPU block.  Measured:
   Linux 6.10.14's early memory init reused `0x3F945000` - the HSAVE page - and
   the model caught the host state-save page no longer holding what VMRUN wrote
   (`VMEXIT: HSAVE-PAGE-CORRUPTED`); the host then resumed on a clobbered frame
   and the machine triple-faulted and reset, in every boot, at t=1.28 s.  The
   block is now `EfiReservedMemoryType`, which is what the VT-x backend
   allocates its per-CPU VMX-state arena as for the same reason, and which also
   survives `ExitBootServices`.
4. *`SvmEnable()` left its `SavedEfer` out-parameter unwritten when it refused.*
   A caller that unwinds with `SvmDisable (*SavedEfer)` then wrote an
   arbitrary stack value into `EFER`: measured as `WRMSR EFER=0x0` with
   `CR0.PG=1`, a `#GP` inside the host's fail-closed IDT copy - a silent machine
   reset with no serial trace at all.  The out-parameter is now written on every
   path (the live EFER, which is what the caller must restore), and
   `SvmDisable()` refuses by name a restore whose LME=0 would fault with paging
   on, instead of letting the `#GP` land in the host's IDT.

5. *The AMD arm's one-CPU initramfs was not an archive.*  The local media had
   been assembled through a host-side text pipeline, and PowerShell 5.1's `>`
   re-encodes a native command's stdout as UTF-16LE: the Intel containers
   carried `initrd 2399 bytes, 1f 8b 08 00`, while
   `guest-normal-1cpu.bin` carried `initrd 4770 bytes, ff fe 1f 00`: a UTF-16LE
   BOM, every second byte zero where the text pipeline wrote a character
   (1244 of 2385), the rest `0xFF` from U+FFFD replacements, and the gzip magic
   gone.  The kernel named it exactly: `Initramfs unpacking failed: invalid magic
   at start of compressed archive`.  The Linux recipe in `build-guest.sh` was
   already binary-safe; nothing proved the media it produced.  `build-guest.sh` now
   checks each stream (`1f 8b`, `gzip -t`, newc `070701`) and
   `mk-container.py` refuses a non-gzip initrd or a non-ELF kernel, so a text
   pipeline fails at build time by name.  The rebuilt media has `initrd 2502
   bytes, 1f 8b 08 00`; the kernel reports `RAMDISK: [mem ...]` and `Freeing
   initrd memory: 4K` with no unpacking error.
6. *The launch's stop-unwind read the caller's stack after the guest had used
   it.*  `SvmDeferredLaunch`'s C frame lives on the caller's stack; on a capture
   launch the caller's continuation is the guest, so from the first `#VMEXIT`
   that frame is guest stack and an OS reuses it.  Measured: `SvmEnable` logged
   `live EFER=0xD01`, the stop read `SavedEfer=0x0` from the same frame,
   `SvmDisable` refused (LME=0 with `CR0.PG=1`), and the host then returned
   through the relocated copy with the guest's CR3 installed - a `#GP` with no
   handler, the silent reset the arm kept showing (`SecCoreStartupWithStack`
   in COM1).  The EFER restore value, the "guest ever ran" bit and the last exit
   code are now copied into the relocated copy's BSS before `VMRUN`;
   `AsmSvmLaunchGuest`'s unwind branches on that bit, returns normally only
   when the guest never ran (a prepare failure, frame intact), and otherwise
   calls `SvmHostStopRefuse()` on the host stack.  That function reads only
   VMM-owned state, restores EFER from the saved `0xD01` (`0x901`, LMA masked),
   keeps the identity CR3 installed and halts - it never returns to the
   clobbered frame.  Measured after the fix: `STOP-UNWIND REFUSED - dispatcher=1
   last exit=0x78`, `STOP-UNWIND VMM state: saved EFER=0xD01 ...`,
   `SvmDisable restores EFER=0xD01 -> 0x901`, and **no reset**.

**Where it stops now (measured, with 1-4 fixed).**  The kernel boots through
`Linux version 6.10.14`, e820/memblock, the firmware ACPI tables, PCI, ttyS0,
i8042 - and now **into user mode**: `Run /init as init process`.  That last
step needed one more fix:

* *The HLT policy keyed on a per-VCPU BOOLEAN the exit dispatcher did not see.*
  The launch printed `live EFER=...` and the guest reached i8042, then the
  dispatcher read `hltresumable=0` while the launch was active, treated the
  kernel's `hlt` in `msleep`/idle as a stop and unwound.  The dispatcher now
  also asks `SvmHostLaunchGuestActive()` - a flag `SvmDeferredLaunch` sets in the
  same relocated copy the dispatcher runs from - so a launch guest's HLT is the
  architectural idle.  Measured: `HLT exit ... hltresumable=0 launchactive=1`
  then `HLT idle 1 ... intercept dropped`, and the boot continued from
  t=2.09 s to `Run /init` at t=2.40 s.

**The remaining blocker was NOT the model's task-state handling.**  The guest
reached `Run /init` and then double-faulted, which an earlier round attributed
to Bochs' SVM not saving/loading TR/FS/GS in `VMRUN`/`#VMEXIT`.  That
attribution is wrong on the architecture and was disproved by measurement:

* **The architecture.**  `VMRUN`/`#VMEXIT` load/save the ES/CS/SS/DS segment
  records plus GDTR/IDTR, EFER, CR0/2/3/4, DR6/7, RFLAGS, RIP/RSP/RAX and CPL
  - they do **not** touch FS, GS, TR, LDTR, KernelGsBase, STAR, LSTAR, CSTAR,
  SFMASK or SYSENTER_CS/ESP/EIP.  Those are the VMSAVE/VMLOAD set: AMD64 APM
  Vol. 2 section 15.5.2 says those instructions "transfer additional guest
  register context ... complement the state save/restore abilities of VMRUN
  instruction and #VMEXIT" and lists exactly that state, and the VMCB layout
  figure marks those fields as VMSAVE/VMLOAD state.  KVM's entry path is the
  executable proof that silicon behaves this way: `arch/x86/kvm/svm/vmenter.S`
  does `vmload` of the guest VMCB before `vmrun` and `vmsave` of it after
  `#vmexit`, while `svm_copy_vmrun_state()` copies only the fields VMRUN
  handles.  QEMU's TCG SVM draws the same line (`helper_vmrun`/`do_vmexit` vs
  `helper_vmload`/`helper_vmsave`).  Bochs 3.1.devel is therefore faithful
  here; teaching its `VMRUN`/`#VMEXIT` to load those fields would fabricate
  behaviour silicon does not have, and would hide a real defect.
* **The measurement.**  The double fault was traced in a diagnostic build that
  logs the long-mode IRET frame, every CPL3->0 delivery and the TSS.RSP0 read.
  The ring-3 -> ring-0 transition works: the user-mode #PFs are delivered
  through the TSS (TR=0x40, valid, base `0xfffffe0000003000`, `RSP0` = the
  entry-stack top), the kernel handles them and `iretq`s back to CPL3 with the
  right frame.  The failure is the **first `syscall`**: the guest's `syscall`
  lands at CS=0:RIP=0 because STAR/LSTAR are still zero, the instruction fetch
  at 0 takes `#PF(0x10)` at CPL0 on the user stack, and the resulting recursion
  is the double fault.  `liveTR=0x40 vmcbTR=0x0` was a symptom of the same
  split, not the cause: on the model, TR is never clobbered, which is why the
  guest's TSS kept working up to that point.

**The fix (`hw/svm/Svm.c`).**  The SVM backend intercepts STAR/LSTAR/CSTAR/
FMASK and SYSENTER_CS/ESP/EIP, shadows them into the VMCB and relied on VMRUN
to load them - which the architecture does not do.  The handler now also
writes the guest's value through to the live MSR, which is exactly the VT-x
backend's own choice for the same MSRs (`hw/guest/Msr.c`: "the guest's
SYSCALL/SYSRET/SWAPGS execute against the hardware MSR ... Write it through",
and nothing in the VMM uses them).  This is not a workaround for a model gap:
it is the architecture's own VMSAVE/VMLOAD state, applied without the
instructions this backend does not call yet.

**Measured after the fix (local, the full seventeen-patch Bochs series, `turion64_tyler`).**  The
AMD guest boots to user mode and completes:

```
[    2.408463] Run /init as init process
GUEST: entry build=1cpu
GUEST: cpuinfo processors=1
GUEST: SMP-OK
GUEST: DONE
```

`GUEST: DONE` is the guest's own completion marker after its first syscalls
(mount, syslog, /proc and /sys reads).  `bochs.log` contains **zero**
`fetch_ss_descriptor: SS.AR byte not writable data` lines and **zero** double
faults, against hundreds of the former and a double fault on the pre-fix run
of the same media.  `.github/scripts/assert-rig.ps1 -Mode svm-linux` passes on
that run's captures.

**S3 on AMD: the full cycle now runs.**  `boot-linux-amd-s3` uses the same
kernel and the same `linuxlegacy` firmware.  After the MSR fix the guest
reached `/init`, printed `PM: suspend entry (deep)` and wrote `mem` to
`/sys/power/state`; that exposed one more driver defect, and one more fix:
`SvmHandleIoExit` treated the S3 hook's `EFI_UNSUPPORTED` ("a PM1 write, but not
a sleep write") as an error, because `EFI_ERROR()` is true for it.  The guest's
first write is SLP_TYP alone (`0x0401`, no SLP_EN), so the run stopped on it
(`STOP-UNWIND REFUSED ... last exit=0x7B`) before the SLP_EN write.  The
handler now forwards `EFI_UNSUPPORTED` exactly as the contract above says.
Measured on the local `turion64_tyler` run, the whole cycle executes:

```
S3-SVM: PM1 write port=0xB004 size=2 value=0x401 ... class=0 armed=1
S3-SVM: PM1 write port=0xB004 size=2 value=0x2401 ... class=1 armed=1
S3 wake: FACS=0x3FBFB000 ... guest FWV=0x971D0 X_FWV=0x0 page=0x9D000 backend=2
S3 wake: published stub 0x9D000 - guest FWV 0x971D0 stashed (block+0x68) ...
S3 WAKE: stage 3 (C) entered
S3-SVM: post-reset entry - wake page 0x9D000, guest vector 0x971D0 ...
S3-SVM: SVM re-enabled from the reset state - EFER=0x1500 (SVME=1), VM_HSAVE_PA=...
AP-S3-REPARK ... AP re-park: 1/1 AP(s) back under SVM after the reset
S3-SVM: VMRUN -> guest at CS:IP 971D:0000 (linear 0x971D0), real mode
S3INIT: WAKE-OK (suspend returned 0x0000000000000000)
GUEST: S3-OK cpus=1 online=[0]
GUEST: DONE
```

That is the SLP_EN trap, the FACS stash/patch, the AP park, the real OUT (the
platform restarted at the published stub), the SVM re-arm from the reset state,
the re-park and the entry at the guest's own waking vector.  `assert-rig.ps1
-Mode svm-linux-s3` passes on that run's captures; four of its AP/sleep
patterns were corrected to the messages this backend actually emits
(`[AP-PARKED]`, `AP re-park: 1/1 AP(s) back under SVM`, `S3 WAKE: stage 3 (C)
entered`), which the VT-x launcher's text had masked.

**The KAT evidence gap, resolved honestly.**  The AMD entry path returns before
the VT-x machine-model KAT and must: calling `EmulatorKAT()` there was measured
to stall the arm (13 min vs 26 s) because the battery is written against the
VMX-backed paging provider.  Requiring its line on the AMD arms was an
assertion that could never pass, so `assert-rig.ps1` no longer asks for it in
`svm-linux`/`svm-linux-s3`; it asserts the AMD path's own evidence (gate
SELECTED=SVM, identity map, deferred launch, VMRUN, and the guest's execution)
and reports the KAT as `n/a` instead of a total.  The instruction-level KAT
remains the VT-x arms' evidence; this is stated, not papered over.

**The VT-x S3 legacy leg's wake chain.**  The FACS wake chain is always compiled
in and armed whenever the PI protocol is absent and the FACS is usable; there is
no build switch.  `s3launcher` takes the PI boot-script path, which does not use
the wake chain.  This is independent of the AMD back-end: both VT-x S3 legs pass
(`armed=1`, 1/1 AP parked and re-parked, the real OUT, the guest entered at its
vector).
**Not proven.**  Any AMD silicon (no AMD board has ever run this driver), a
fourth suspend/resume cycle, and the VT-x LAPIC-base assumption.  WinPE on AMD
is a *passing* required cell: WinPE S3 / AMD-V passes all five stages with
three cycles per arm.  Two CPUs on AMD and the Linux
AMD S3 cycle pass too: `boot-linux-amd` and `boot-linux-amd-s3` are required
and pass their assertions - the OS brings its own AP up under SVM (`smp:
Brought up 1 node, 2 CPUs`, `GUEST: online=[0-1]`) and the S3 arm completes the
package-reset/resume cycle (`S3INIT: WAKE-OK`, `GUEST: S3-OK cpu1_online=1`).
S3 works in WinPE on both back-ends in the flat 2-CPU cells; the ramdisk cells
gate the ladder and their `SetSuspendState` returns rc=0 without sleeping (see
"The WinPE S3 cells").  The board remains the open question for every AMD row.



**A local-build trap that cost a round.** The shared local MSVC Bochs tree did
not carry `hw/bochs/patches/0011-svm-harness-fidelity.patch` and
`0016-svm-iopm-all-cpl.patch`.  On that build the AMD install's identity-map
test fails (`SVM identity map: FAIL ... cpuid=0 hlt=0 other=1`) and the driver
fail-closes; the same firmware on the full seventeen-patch build reports
`cpuid=1 hlt=1 other=0`.  A local AMD result is meaningless unless the
emulator is the full series.

### The four-cell S3 matrix

The real-OS S3 evidence is **four required cells** for two backends x two real
guests, plus the gating VT-x x2APIC-profile Linux cell (`boot-linux-x2apic-s3`,
below).  Each cell has its own assertion and fails the gate on its own evidence;
none of them is a hardware result.

| cell | backend | guest | required, gated evidence |
|---|---|---|---|
| **`boot-linux-s3`** (`rig.yml`) | VT-x | Linux 6.10.14 `guest-s3.bin`, 2 vCPUs | `assert-rig.ps1 -Mode linux-s3`: **three cycles** - per cycle `S3INIT: cycle=N/3`, `S3INIT: WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N cpu1_online=1 online=[0-1]`, then `GUEST: S3-CYCLES-OK cycles=3`; each cycle: the SLP_EN write is trapped and not resumed, the AP is parked, OVMF's PI resume runs, the firmware's S3 SIPI is parked, the guest resumes, the ring-0 16-bit transfer and VM86 wake guest run, and the OS brings CPU1 back; KAT 0 failed.  `docs/S3_PI_16BIT_TRANSFER.md` §7.8, `docs/S3_VTX_AP_RESUME.md` §8 |
| **`boot-linux-amd-s3`** (`rig.yml`) | SVM | Linux 6.10.14 `guest-s3.bin`, 2 vCPUs, `turion64_tyler`, `OVMF-ci-linuxlegacy.fd` | `assert-rig.ps1 -Mode svm-linux-s3`: **three cycles** (`S3INIT: cycle=N/3`, `WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N cpu1_online=1 online=[0-1]`, `GUEST: S3-CYCLES-OK cycles=3`); per cycle the SLP_EN write is trapped, the FACS is stashed, the AP is parked/re-parked (`[AP-S3-REPARK]`, `[AP-S3-OK]`, `SVM: AP re-park: 1/1 AP(s) back under SVM after the reset`), `S3-SVM: invariant holds - guest_visible_cpus=2`, `S3-SVM: VMRUN -> guest at CS:IP 971D:0000`, `S3INIT: WAKE-OK`, `[AP-START]` after the resume, `GUEST: S3-OK cpu1_online=1 online=[0-1]`; `GUEST: DONE`.  `docs/SVM_AP_START.md` §5, `docs/S3_SVM_AP_RESUME.md` §8 |
| **WinPE S3 / VT-x** (`winpe.yml`) | VT-x | WinPE 10.0.26100.1, 2 vCPUs, 3072 MB, `BX_VIRTIO_GPU=1` | `assert-winpe.ps1`: KAT, `NPROC=2`, BDS -> Windows Boot Manager, the Windows loader's `ExitBootServices`, console frame + disk marker, **plus stage 5** - the guest's own S3-ladder journal (`-S3Journal` + `-RequireS3`) carries the **nine** markers: `VGPU-LADDER-START`, `VGPU-BEFORE-SLEEP cycle=1/2/3`, `VGPU-AFTER-SLEEP rc=0 cycle=1/2/3`, `VGPU-LADDER-DONE` and `=== powercfg /a ===` (three cycles, read from a clean one-pass `VGPU-FINAL-START` snapshot).  This is a ladder and a sleep *call*, not a sleep: `powercfg /a` still refuses S3 and no `SLP_EN` is written (`docs/WINPE_VGPU_S3.md`, §3.22) |
| **WinPE S3 / AMD-V** (`winpe.yml`) | SVM | WinPE 10.0.26100.1, 2 vCPUs, 3072 MB, `BX_VIRTIO_GPU=1`, `turion64_tyler` | the same stages, plus the SVM-specific required needs: `SVM identity map: PASS`, the launch record (`VMX-entry-calls=0 SVM-entry-calls>=1`), `SVM: deferred launch ARMED`, `SVM: ExitBootServices handoff`, `SVM: guest CPU pin - MADT enabled=2 of 2`, `SVM: launch guest's first #VMEXIT code=0x...`, and the stage-5 journal.  `docs/SVM_IDENTITY_MAP_PDPT.md` §5 |

On the VT-x x2APIC profile, `boot-linux-x2apic-s3` adds a fifth gating real-OS
S3 cell: the same Linux S3 guest on the `x2` firmware, asserted with
`assert-rig.ps1 -Mode linux-x2apic-s3` (the x2APIC evidence plus the same
three-cycle S3 milestones as `boot-linux-s3`).

The two WinPE cells' step names in `winpe.yml`:

* boot: `REQUIRED: WinPE S3 / VT-x: 2-CPU WinPE on core2_penryn_t9600 (VT-x + virtio-gpu S3, merged)`
  and `REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on turion64_tyler (AMD-V + virtio-gpu S3, merged)`;
* assert: `REQUIRED: WinPE S3 / VT-x: assert the merged 2-CPU cell (KAT, EBS, console, marker, NPROC, S3 ladder)`
  and `REQUIRED: WinPE S3 / AMD-V: assert the merged 2-CPU AMD-V cell (SVM gate, EBS, console, marker, NPROC, S3 ladder)`.

Both WinPE cells pass `-S3Journal` and `-RequireS3`; a missing journal or a
missing marker is a red cell, not a warning.  `VGPU-S3-BEFORE` and
`VGPU-S3-AFTER rc=0` are **not** journal rows - they are the screen/root-file
channel (`VGPU-S3-BEFORE.TXT` / `VGPU-S3-AFTER.TXT`), and they also appear as
FAT residue inside the raw 64 KiB journal read-back window.

`boot-ovmf-s3` (the synthetic 2-vCPU launcher on both VT-x chains, above)
remains the hypervisor-side proof for VT-x and is not one of the four real-OS
cells; the SVM synthetic S3 proof (`docs/S3_SVM_AP_RESUME.md`) is local-rig
evidence, not a required cell.  The four cells prove the real guest's own
suspend path for **Linux**; for **WinPE** the ramdisk cells prove the ladder and
the guest's refusal, and the two flat cells (below) prove the real
suspend/resume path.

**The S3-in-WinPE cells (required).**  The two flat
(non-ramdisk, `winpe off` + offline `Control\MiniNT`) WinPE cells in
`winpe.yml` are the WinPE legs' real S3 cycle: `REQUIRED: WinPE S3 / flat ...`
(2-CPU VT-x) and `REQUIRED: WinPE S3 / flat AMD-V ...` (2-CPU SVM), each with
its own assert (`assertion_flat.txt`, `assertion_flatamd.txt`) and
`if: always()` so both run.  They prove `powercfg /a` offers Standby (S3), a
real `SLP_EN` (`OUT 0xB004 <- 0x2401`, `SLP_TYP=1`), the platform reset, the
hypervisor re-arm and a completed guest resume (`VGPU-AFTER-SLEEP rc=0`,
`VGPU-LADDER-DONE`) on both back-ends (`docs/WINPE_VGPU_S3.md` §3.20, §3.21).
The ramdisk rows above remain the required ladder/device cells.

What the matrix does **not** prove: real hardware on either backend, a
fourth-or-later suspend/resume cycle, or AMD silicon.  **Three cycles per cell
are proved in Bochs** (rig: Linux VT-x, Linux AMD-V and the synthetic VT-x
legacy/PI arms; `winpe`: all four WinPE cells; `docs/S3_VTX_AP_RESUME.md` §8,
`docs/S3_SVM_AP_RESUME.md` §8, `docs/WINPE_VGPU_S3.md` §3.22).  The ramdisk WinPE cells
do not prove a Windows `SLP_EN`/resume (the WIM-boot guest will not request
S3); the flat cells do (`docs/WINPE_VGPU_S3.md` §3.20, §3.21).
The two `EXPERIMENTAL, not required` rig arms are outside the matrix.

**Every S3 arm runs three suspend/resume cycles.**  Each
S3 test asks for S3 three times and asserts each round: the Linux guest's
`S3_CYCLES=3` (`S3INIT: cycle=N/3`, `WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N`,
`GUEST: S3-CYCLES-OK cycles=3`), the synthetic VT-x blobs' three wake entries
(`RVM...M334E4753` 3x) and `S3-CYCLES-DONE`, and the WinPE ladder's
`VGPU-BEFORE-SLEEP cycle=N` / `VGPU-AFTER-SLEEP rc=0 cycle=N` (cycle 1..3) +
`VGPU-LADDER-DONE` (stage 5 requires nine journal markers).  All four rig S3
arms (`boot-ovmf-s3` legacy + PI, `boot-linux-s3`, `boot-linux-amd-s3`) and all
four WinPE cells are green with the nine-marker journals and three real resumes
on the flat cells.  The repeat paths are handled in the wake C stage (FACS
restored to the guest's vectors), the AP park (an AP already in the S3
WAIT_FOR_SIPI park is not INIT/SIPIed), the PI BSP re-arm (host state/controls
+ live EFER, PG=0 illusion dropped), the VM86 wake guest's S3 write, and the
AMD-V wake page (rebuilt in place at each S3 entry without zeroing the BSP root
stack).  Counterfactuals, evidence and file list:
`docs/S3_VTX_AP_RESUME.md` §8, `docs/S3_SVM_AP_RESUME.md` §8,
`docs/WINPE_VGPU_S3.md` §3.22.

### The ICH7 SPI flash readback arm

**The gap it closes.**  The firmware's BIOS-ROM read path has two rungs
(`docs/ROM_SELF_ANALYSIS.md` section 2.1): the `4 GiB - size` memory alias
(rung 0) and the legacy ICH7 SPI controller at `RCBA + 0x3020` (rung 1).
Rung 1 was the only part of the project that could not be executed under
Bochs: a 440FX/PIIX3 machine has no device at `0:1f.0`, no RCBA register and
no SPI controller, and that document's section 6 says so explicitly.
`hw/bochs/patches/0009` removes the excuse: an ICH7-style LPC bridge at
`0:1f.0` with the legacy SPI register file behind it, **read-only**, backed by
the `romimage` Bochs already loaded or by an explicit `BX_ICH7_SPI_FLASH`
file.

**Two arms, one job.**  `boot-spi` (required, no `continue-on-error`) runs
both:

* **controller arm** (`--mode raw`) - the shipped SeaBIOS image
  (`bios.bin-1.16.0`, the ROM the GPT/ESP arms load) is the flash and the CPU
  ROM; a CI-only floppy payload (`hw/bochs/spi_probe.asm`) performs the
  reference register dance, relocates RCBA, attempts a PAGE PROGRAM cycle and
  an out-of-range read (both must end in `FCERR`), and leaves the dump at
  `0x50000`.  The host asserts the dump's SHA-256 equals the ROM file's.
* **reader arm** (`--mode reader`) - the firmware's own reader,
  `hw/bios/vtx_rom_read.c`, is compiled **unchanged** (`VTX_ROM_READ_ENABLE`,
  i386 freestanding) and runs inside the guest on top of a tiny injected
  platform (`hw/bochs/vtx_probe_adapter.c`: PCI config, volatile MMIO, the
  16550).  Rung 0 is tried first, and its candidate probe always reads the same
  top-of-memory bytes (the `Base + Size - 0x20` expression wraps to
  `4 GiB - 0x20` for every size), so with one image playing both roles rung 0
  always wins.  The arm therefore boots SeaBIOS as the CPU ROM (no AMI/Award
  marker at its top: rung 0 refuses) and gives the controller a separate
  synthetic **1 MiB AMI-marked flash** through `BX_ICH7_SPI_FLASH` (the
  committed synthetic AMI95 fixture at offset 0, `AMIBIOSC` at `size-0x16`).
  The reader's own 1/2/4/8 MiB list finds the marker at 1 MiB on rung 1 - **no
  size parameter is passed** - and the dump at `0x200000` must hash-equal that
  flash file.

The controller is enabled with `BX_ICH7_SPI=1` (patch 0009 is compiled
unconditionally but instantiated only when asked).  The opt-in is not
cosmetic: present on every 440FX machine, the extra PCI function shifts the
timing of this workflow's GPT/ESP USB rescan arm enough that its `usbswap` can
meet an OHCI bulk transfer in flight (the `swap-forward` step).  Every arm
other than `boot-spi` runs without the extra PCI function.

Locally measured (MSVC build):

| arm | measurement |
|---|---|
| raw, romimage | `bios.bin-1.16.0`, 262144 bytes, SHA-256 `1f85b9b2d2dcaecffe7a6390387e4c3e948f022054fa9cfd767ba9ea2ede7167` |
| raw, SPI dump | 262144 bytes, SHA-256 `1f85b9b2d2dcaecffe7a6390387e4c3e948f022054fa9cfd767ba9ea2ede7167` (**byte-identical**) |
| raw, controller | `rcba=0xfed1c000`, `spibar=0xfed1f020`; RCBA relocation ok; PAGE PROGRAM and out-of-range reads refused |
| reader, flash | synthetic AMI image, 1048576 bytes, SHA-256 `c7b077af280e9c5f42fb89d75f867961171dc04123813975feaeb97185f71a08` |
| reader, result | `status=OK rung=1 size=0x100000 cycles=0x4001 rcba=0xfed1c000 spibar=0xfed1f020 vendor=8086 device=27b8` |
| reader, dump | 1048576 bytes, SHA-256 `c7b077af280e9c5f42fb89d75f867961171dc04123813975feaeb97185f71a08` (**byte-identical**) |

**What it proves and what it does not.**  The controller arm proves the
emulated controller returns the exact ROM bytes and that the read-only
guarantee holds under a deliberately attempted program cycle.  The reader arm
proves the *unmodified* `VtxReadRom()` ladder completes rung 1 against that
controller - its own fixed candidate sizes and marker validation, no size
parameter - and the dump is the flash.  Neither proves real ICH7 silicon
behaves the same way; the register facts remain unverified on the board and
the reader's first hardware execution is still on the board.  The contract
both sides honour is in `hw/bochs/README.md`, patch 0009.

### The NVMe controller model and its boot-driver arm

`hw/bochs/patches/0017-simple-nvme-controller.patch` adds a small NVMe 1.3
controller (one PCI function, 16 KiB BAR0, admin + two I/O queue pairs, one
512-byte namespace backed by a raw image, no MSI).  It is the first Bochs model
the DUET `NvmExpressDxe` in `hw/duet/patches/0011` has ever run against.

The arm is **manual**, not a `rig.yml` job: the workflow file is another task's
area in this branch, and the additional image/menu build is ~5 minutes.  The
script is `hw/bochs/nvme/run-nvme.ps1`; `hw/bochs/nvme/README.md` records the
measured run and the model's limits.

Measured (local MSVC Bochs 3.1 + patch 0017, Bochs `rombios`):
`autotest begin` -> `scan disk 1: 128 MiB style=GPT ...` with
`Path : PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,...)`, then
`autotest install verified=1 stage1=1 ... 1 written ... read-back verified`,
`verdict=healthy`, `autotest done`; the model logged 91 writes; the backing
image SHA256 changed and the rewritten ESP file and stage 1 were verified from
the image after the run.  With `BX_NVME` unset the same arm logs
`autotest no installable disk` and no NVMe marker - the must-fail.

Two facts this arm measured and did not hide:

* SeaBIOS 1.16 (`bios.bin-1.16.0`) exposes the namespace through its own NVMe
  **INT13h** driver.  That path conflicts with the DUET NVMe driver (the same
  I/O queue pair is driven by both) and, with an SMI in flight, Bochs' SMM/VMX
  path storms.  The arm therefore runs on Bochs' `rombios`
  (`bios/BIOS-bochs-latest`), which has no NVMe INT13h handler.  This is a
  **firmware defect to report**, not a reason to change `hw/duet/patches/`.
* The model is not a controller: no MSI/MSI-X (polling only), one namespace,
  two I/O queues, no resets/async events/log pages/SGL/metadata.  A green arm
  proves the boot driver against this model, not against real silicon.

### The VT-x S3 cycle is a required gate

`boot-ovmf-s3` is a **required** `rig` job.  It boots two firmware variants in
Bochs (2 vCPUs, OVMF/CLANGPDB, the pinned patch series) and asserts the whole
suspend/resume cycle on the Intel backend.  The proof and its milestone table
are in [`S3_VTX_AP_RESUME.md`](S3_VTX_AP_RESUME.md); this section is the gate.

**Why required and not an experiment.**  The machine had S3 before the
hypervisor.  A build that boots but cannot suspend has removed a feature, which
the project forbids unless supporting it is *proved* impossible.  The emulator
now shows the cycle completing on both mechanisms, so S3 is a precondition, not
an option â€” and the unconditional arm (`S3ResumePrepare` no longer reads the two
legacy PCDs) is justified by that measurement.

**The two firmware variants** (`ovmf-s3` job, `prepare-ovmf.ps1`):

| variant | firmware | driver path |
|---|---|---|
| `s3legacy` | OVMF with its PI S3 stack, plus the **rig-only** `PcdSse42HvS3ForceWakeChain=TRUE` | the FACS wake chain â€” the branch the legacy-BIOS board takes (its firmware has no `EFI_S3_SAVE_STATE_PROTOCOL`).  The PCD defaults FALSE in every shipped build and only selects which proved mechanism a rig models. |
| `s3launcher` | OVMF with its PI S3 stack (PCD FALSE) | `EFI_BOOT_SCRIPT_DISPATCH_OPCODE` â†’ `S3VmxReArm` during OVMF's S3 resume. |

Both embed `CiLauncher` built with the test-only `CI_LAUNCHER_S3` block: after
`ExitBootServices`, as the hypervisor's guest, it copies its own resume blob to a
reserved page below 1 MiB, writes that address into **both** FACS waking-vector
fields and writes `SLP_TYP=S3|SLP_EN` to the FADT's PM1a_CNT port.  The PI
variant uses a 32-bit blob (`CiS3Resume32.nasm`) because OVMF's `S3ResumeBootOs`
takes the 32-bit protected-mode transfer (`AsmDisablePaging64`) when
`X_FIRMWARE_WAKING_VECTOR` is non-zero; the legacy network enters the same 32-bit
vector field in VM86 from the driver's own stub.

**What the arm asserts** (failing any is a red required job):

* the SLP_EN write is classified as S3 with `armed=1 class=1`, every AP is
  parked *before* the BSP teardown, and the **real** OUT is issued;
* the platform suspends (Bochs log `ACPI control: suspend to ram`) and the exit
  is **not** resumed (no "wake chain refused", no "platform did not suspend");
* legacy: the guest's FACS vectors are stashed and the stub is published in
  FACS+0x0C with X_FWV zeroed, the stub's breadcrumbs
  (`A M G 4 P E C 3 L K`) appear after the reset, VMX is rebuilt, **1/1 AP is
  re-parked**, the guest is entered at its own vector in VM86, and its VM86 `HLT`
  is retired as an idle (the old skip policy re-faulted once per iteration and
  failed the arm on the resulting #GP flood);
* PI: OVMF's boot script reaches the dispatch entry, `S3VmxReArm` re-arms VMX,
  re-parks 1/1 AP, re-launches the BSP, and OVMF transfers to the guest's own
  FACS vector, where the blob's `CPUID.40000000H` vendor leaf proves it runs
  under the hypervisor;
* in both: the blob prints `RV<Sse42HvDxe vendor>M<S3GN magic>` on COM1, the KAT
  reports 0 failures (floor from source), and no crash/triple-fault/VM-entry
  failure marker appears.

**What it does not prove** (stated in the proof doc too): real firmware/chipset
entry at the FACS vector, ACPI-NVS restoration racing the patch, the post-resume
`IA32_FEATURE_CONTROL`/`VM_CR` state, and a real OS's own wake trampoline and AP
bring-up.  Those are silicon/OS questions; the arm proves the hypervisor's side.

**The OS-level `linux-s3` arm is green and gating.**  The real kernel takes
OVMF's **16-bit** `AsmTransferControl` transfer (Linux publishes only
`FirmwareWakingVector`), which enters the ring-0 real-mode view and hands over
to the wake VM86 guest; the kernel resumes (`WAKE-OK`).  The firmware's
S3-resume SIPI is classified and parked instead of launched as the OS's
trampoline, and the OS's own `INIT-SIPI-SIPI` brings CPU1 back (`GUEST: S3-OK
cpu1_online=1`).  `docs/S3_PI_16BIT_TRANSFER.md` section 7.8 has the
measurement; `boot-linux-s3` is required in `rig.yml`, as are the Linux x2APIC
boot and x2APIC+S3 arms.

### The Linux guest arms (all part of the required gate)

The branch also carries a real Linux guest, because an OS is what makes S3 and
x2APIC observable.  The guest **build** jobs are green and part of the gate;
`linux-2cpu`, `linux-s3` (the real OS S3 cycle through OVMF's 16-bit FACS
transfer, `docs/S3_PI_16BIT_TRANSFER.md`), `linux-x2apic` and `linux-x2apic-s3`
are all **green and gating**.

**What is built and green**

* `kernel` - downloads `linux-6.10.14.tar.xz` from kernel.org (SHA256
  `55e5bcbc68d66776fc46896291f0a24844beb57817345a854d65e3d055fa423e`), merges
  `hw/ci/guest/x86_64_ci.config` over `x86_64_defconfig`, and builds
  `bzImage` + `vmlinux`.  Linux is **GPL-2.0-only**; it is downloaded at a
  pinned tag and is never committed or redistributed.  Two build-copy-only
  accommodations are needed and recorded in `build-kernel.sh`: `-std=gnu11`
  on the boot/decompressor and EFI-libstub Makefiles (6.10.14 predates the
  runner's C23 default), and `CONFIG_PHYSICAL_START=0x10000000` (the default
  0x1000000 is firmware-owned; the symbol only has a prompt with
  `CONFIG_EXPERT`).  The cache key is the tag + fragment + build script.
* the guest payload step (`hw/ci/guest/build-guest.sh`) compiles
  `hw/ci/guest/init.c` twice (normal, S3), packs a deterministic newc cpio
  and gzip initramfs, and writes the `'SSE4' | hv | kernel | initrd`
  containers that `harness/SelfTest.c` reads through Bochs' `BX_LOADFILE`.
  The init is libc-free (raw x86-64 syscalls) and original
  **BSD-2-Clause-Patent** code; there is no BusyBox, no third-party static
  binary, no WinPE and no committed kernel image.
* `ovmf` - three firmware variants from fresh copies of the pristine
  platform: `launcher` (x2APIC + `CiLauncher`, the required arm), `linux`
  (xAPIC + the s3test PCDs + `SelfTest`) and `x2` (x2APIC + `SelfTest`).
  Every variant's compiled PCDs are asserted from `AutoGen.h`, the loader
  must appear both in the EDK II build log and in the uncompressed
  `DXEFV.Fv`, and the firmware hashes are published as run notices.  The
  2-CPU and x2APIC arms use the `x2` firmware; the xAPIC S3 arm uses the
  `linux` firmware; the x2APIC S3 arm runs the same S3 guest on the `x2`
  firmware.

**The boot arms and what they assert**

* `linux-2cpu` (2 vCPU): the kernel boots under VMX, `smp: Brought up 1 node,
  2 CPUs`, the driver banner/KAT, no crash markers.
* `linux-x2apic` (2 vCPU): the kernel's own `x2apic: enabled by BIOS` line,
  a type-9-only MADT (`GUEST: madt type9=2 type0=0`), the driver's
  `MADT-REWRITE: ARMED profile=x2apic`, 2 CPUs online, KAT.
* `linux-x2apic-s3` (2 vCPU): the same x2APIC guest with `S3_ARM=1` on the `x2`
  firmware - the x2APIC evidence above, then three ACPI S3 suspend/resume cycles
  through the PI 16-bit FACS transfer (`S3INIT: WAKE-OK`, `GUEST: S3-OK
  cpu1_online=1` per cycle, `GUEST: S3-CYCLES-OK cycles=3`).
* `linux-s3` (2 vCPU): the guest selects the ACPI `deep` state and writes
  `mem`; the driver parks the AP, the platform resets, OVMF runs its S3 resume,
  the driver re-arms VMX from the boot script and re-publishes the AP park slots,
  OVMF takes the **16-bit** `AsmTransferControl` transfer (`Transfer to 16bit
  OS waking vector`), which must enter the ring-0 real-mode view and hand over to
  the wake VM86 guest at the kernel's own vector, and the guest must print
  `S3INIT: WAKE-OK` and `GUEST: S3-OK cpu1_online=1`.
* All four require the KAT total/0 and the driver entry path, forbid the
  crash/triple-fault/VM-entry-failure/panic markers, and print the measured
  KAT total (floor from source, never a pinned number).  The loader is the
  same `harness/SelfTest.c` the local rigs used; the guest init is the only
  user-space program.

**x2APIC under Linux, including S3.**  `boot-linux-x2apic` is green and gating:
the kernel's own `x2apic: enabled by BIOS`, the rewritten type-9-only MADT
(`GUEST: madt type9=2 type0=0`, `GUEST: X2APIC-OK`), `MADT-REWRITE: ARMED
profile=x2apic`, 2 CPUs online, KAT.  The guest's MADT parser walks the entry
list from offset 44 (ACPI header plus the 8-byte MADT header); it used to start
at 36 and read the Local APIC Address field as an entry, which showed as
`madt type9=0 type0=0` on every arm before the fix.  `boot-linux-x2apic-s3`
runs the same guest through three ACPI S3 cycles on the `x2` firmware and is
gating too.  x2APIC under Windows remains out of scope on this machine: native
x2APIC makes interrupt remapping mandatory for the Windows HAL and there is no
IOMMU.  Nothing here says anything about real hardware, and no screenshot is
claimed (see above).

## The release gate: the legacy-BIOS USB boot image

`release.yml` publishes the bootable USB image described in
[`hw/release/README.md`](../hw/release/README.md).  It is not a fourth
correctness gate - it is the distribution gate - and it is built so that it
cannot publish from a red tree or from an unproven image.

### Trigger and gating: `workflow_run`, not `needs:`

The three gates are three separate workflows, so the release listens to
**`workflow_run: [verify, build, rig]`** and then re-checks the state itself,
instead of being a fourth workflow with `needs:`.  The alternative (one
workflow with `needs:`) would mean moving `verify.yml`/`build.yml`/`rig.yml`
into the release workflow, which changes what those checks are, how their
required statuses are named, and what a "green gate" means for every PR.  The
cost of `workflow_run` is that its event only says *one* of the three finished,
so the `gate` job asks the Actions API for the `verify`, `build` **and** `rig`
runs of that exact commit.

**The gate reads the jobs, not the run's aggregate `conclusion`.**  The
aggregate is not a statement about the jobs a release depends on: a job with
`continue-on-error: true` keeps a failing experimental arm from failing its
workflow, so `rig` reports `success` while the arm is red; and a run can be
non-`success` for a reason that never touches a required job.  So the gate
classifies every job of each of the three runs:

* **required** - everything the workflow does not mark `continue-on-error:
  true` and whose name does not say `EXPERIMENTAL`.  Every required job must
  have completed `success`;
* **ignored / non-gating** - the `continue-on-error: true` jobs and the jobs
  explicitly named `EXPERIMENTAL...`.  Their conclusions are printed and never
  gate.

Nothing was deleted and no `continue-on-error` was removed: the distinction
the repository already carries in `rig.yml` stays visible and stops deciding a
release, and a genuinely required arm is never relaxed to make the gate pass.
The wait is bounded (40 x 30 s) and covers required jobs only - an experimental
arm that is red, or still running, does not hold the release.  The gate refuses
anything that is not `master`, and refuses a commit whose required jobs are
red or missing.  A `workflow_dispatch` run goes through the same check unless
`skip_gate` is explicitly set - and that path sets `publish=false`, so a
bypassed gate can build and probe but never publish.

The log names both sets for every workflow, and the step summary carries the
same table.  The gate reads `success` only for the required jobs; a required
job that is red or still running holds the release, while a red or still-running
ignored job does not.  The gate asks the jobs API for `filter=latest` and keeps
only the newest `run_attempt` per job name, so a re-run's attempt-1 `failure`
cannot shadow the attempt-2 result.

The release notes name the commit the image was **built from** - the gated
commit from the `gate` job, not `GITHUB_SHA`, which is the workflow ref (the
default-branch tip on `workflow_run`, the selected ref on `workflow_dispatch`)
and can be newer than the released commit.

### The probe is a hard dependency of the publish job

```
gate -> image -> probe -> publish        (needs: [gate, image], needs: [gate, image, probe])
```

`publish` has `needs: [gate, image, probe]` and a `if:` on the gate output, so
a failed build **or a failed probe** means the job never starts: no release is
created and no asset is uploaded.  The publish job also re-verifies the
`sha256` of the image it is about to attach, and that image is the artifact the
probe job downloaded, probed and re-uploaded - the bytes that were booted are
the bytes that are published.

### What `publish` attaches, and how it checks it

The `probe` job stages exactly the nine release assets into one directory and
uploads that directory as the `bootusb-probed` artifact: the image, its
`.sha256`, the `.zip` and `.xz` copies with a `.sha256` each, the release
notes, and the two JSON evidence files.  The staging is flat, so the image
arrives at the artifact root as `Sse42Hv_BootUSB.img` (not under `art/`).
Bochs opens a flat image read-write while DUET writes its NV variables
(`\EFIVAR.BIN`) back into the FAT volume during boot, so each arm boots a
byte-identical copy under `boot/`; `art/` stays pristine and the staging step
re-runs `sha256sum -c` after the arms, so a future regression is a red run, not
a bad release.

The compressed assets are the answer to "the download is 257 MiB and 255 MiB
of it is empty FAT32 clusters".  Measured on a published image (sha256
`24ea4424...`): `zip -9` 1,087,866 B (248x
smaller) and `xz -9` 804,804 B (335x smaller).  They are built from `art/`
after the pristine check, each one is decompressed and hashed again, and the
comparison with `.img.sha256` is a **hard failure**: Rufus writes the
decompressed stream straight to the stick, so an archive that does not
round-trip is worse than no archive.  `publish` repeats that proof on the
bytes it uploads.  The archives are reproducible (the zip's stored mtime is
pinned, `xz` stores none), so "already attached" is decided by comparing the
attached `.sha256` files, and a release that carries the image but a stale
archive is re-uploaded rather than reported as up to date.  `publish` now

* finds the payload in the flat layout **or** under `art/`, and prints the
  file list if neither holds the image, so a different upload layout can
  never make it publish nothing;
* asserts each of the nine files exists **and is non-empty**, then re-runs
  `sha256sum -c Sse42Hv_BootUSB.img.sha256` - the same check the probe job
  ran on the bytes it booted - and re-proves both archives' round trip;
* creates the release (`gh release create --target <sha>`) or updates it in
  place: `gh release upload --clobber` replaces an existing asset instead of
  failing on the duplicate, and the tag is never moved;
* re-reads the release through the API and requires every asset name and size,
  and the asset's `sha256:` digest when GitHub reports it, to match the staged
  file.  A publish that attaches nothing is red, not green.

### What the probe is

Bochs 3.1 built here with **`--enable-vmx=2`, `--enable-usb` (UHCI) and
`--enable-usb-ohci`**, and **SeaBIOS** as the ROM image - the image is a
legacy-BIOS image, so OVMF would prove nothing about it.  Four arms run on
every release, and the per-push `bootmenu-pcivga` job adds a fifth (the
diagnostics-screen build, `diagauto` below):

| arm | transport | assertion |
|---|---|---|
| `usb-release` | OHCI USB mass storage (the board's path) | the released bytes reach the boot menu, the menu lists the volume it booted from (`volume 0 label=SSE42HV hd0p1` - only possible through the read-write INT13 block driver, which is the only block producer in the FV), the hypervisor reports `ACTIVE`, `entries=0`, the diagnostics print and `no bootable media - the timeout expired` proves the menu kept running |
| `usb-payload` | OHCI USB mass storage | the menu lists `\shellx64.efi`, the 10 s timeout fires, the loader is `LoadImage`+`StartImage`d, and then that loader calls `ExitBootServices`: the deferred VMLAUNCH fires inside the call and the post-EBS `CPUID.40000000H` reports `Sse42HvDxe` (the menu-chain ordering proof) |
| `ata-release` | plain ATA disk | the same bytes through the other transport (control), including the same `volume 0 label=SSE42HV hd0p1` assertion |
| `two-drives` | plain ATA disks, ata0 + ata1 | the image boots from ata0 (drive `0x80`) and a second copy of the probe image is ata1 (drive `0x81`): the menu must list **both** (`volume 0 label=SSE42HV hd0p1`, `volume 1 label=SSE42HV hd1p1`) and `entries=1` comes from the second disk's payload.  This is the assertion that the INT 13h enumeration is not hard-coded to drive `0x80` |
| `diagauto` | plain ATA disk, test-only `-DSSE42HV_BOOTMENU_DIAG_AUTOTEST=1` build | the `D` screen opens with no keyboard, every line it shows is logged (`diag-screen line=...`), page 1 leads with `VERDICT: hypervisor ...` then the CPUID/MSR facts, page 2 carries `EFI_BLOCK_IO`/`SimpleFileSystem`, and `diag-autotest PASS` closes the run; `diag line too long` and `Halted` are forbidden |

The USB arms disable both ATA channels, so a passing USB run cannot be the ATA
path in disguise; the two-drive arm is the only arm that populates both ATA
channels.  `BX_VGA_DUMP` text snapshots are attached when the host's display
backend produces them; the assertions read the COM1 capture, which carries both
the `SSE42HV-BOOTMENU:` marker stream, the firmware console echo of the same
screen rows and the INT13 driver's own `INT13: disk 0x80 ... RW` line (in a
headless run the VGA snapshot hook can stay blank - that is a property of the
display backend, not of the image).

### The [D] visibility check

**A black screen here is BDS switching video modes, not a hardware fault and not
an app crash:** `BdsSetConsoleMode(TRUE)` moves the ConSplitter virtual GOP to
the 800x600 VBE mode at t=1.405 s, after which `0xB8000` is no longer scanned
out, so the diagnostic report keeps sampling and reaches `FINAL` on COM1 at
25 s with no visible surface (the fix also paints the same rows on the active
GOP, and its final paint runs inside the timer callback before the freeze).

The COM1 markers above prove the screen **model** was built, paged and logged.
They do not prove the pixels reached the surface an operator is looking at,
and that gap was a real board defect: `ShowDiagnostics()` ended the graphics
mode first and painted only the 80x25 text buffer, so on a VBE menu the page
went to a buffer nothing scanned out while the `diagauto` arm stayed green.

`ShowDiagnostics()` now keeps whatever mode the menu is in and paints through
`InstallPaint()` (the installer's painter: `InstallPaintGfx()` for a GOP/VBE
mode, `InstallPaintText()` for the console).  The graphics painter also had a
row filter that skipped every line whose first character was a space, i.e.
almost every indented `[D]` line; it now skips only rows that are entirely
blank.

The block table itself now lists every `EFI_BLOCK_IO` handle (`MENU_DIAG_BLOCK_MAX`
32, two rows per handle, paged by the same 21-row pager, with an overflow
reported by name instead of silently dropped at row 8): the geometry
(`BlockSize`, `LastBlock`, `MediaId`), the sector-0 verdict
(`mbr=55AA|none|RDFAIL|NOMED|BADSZ`), the partition count and the `same=blkN`
cross-check between the INT 13h view and the native view, then the media
flags (`ReadOnly`/`Removable`/`MediaPresent`/`SimpleFs`/`LogicalPartition`/
`DiskIo`), sector 0's first four bytes and the producer.  A handle with **no
medium is read anyway**, so an empty slot (`read: No Media`) is told apart
from a transport error instead of being assumed, and MBR entry 0 is printed
(`mbr0: start= size= type= boot=`) for a whole disk only - a partition
handle's LBA 0 is its own boot record, not an entry.

The CPUID block is labelled in three parts because two of them used to look
like one: `host CPUID.1:ECX=0x...` is the **menu's own** answer (read before any
guest exists), `guest CPUID.1:ECX=0x...` is the word the **driver published**
through `hw/cpuid/Sse42HvCpuidEvidence.h` (or the page says it is not published yet, and
never substitutes the host word), and `guest policy (target, not a decode)` is
the driver's target vocabulary with each bit's target value.  `x2APIC=` in that
policy line, and in the COM1 `diag emulator-guest-policy` line, is taken from the
published guest word - it used to print `x2apic=faked` unconditionally, which is
false in the shipped xAPIC profile and made a host word with bit 21 clear look
like a contradiction.

The decode itself was wrong as well, which is what produced the eight-name list
in the first place: `MENU_DIAG_BIT.Bit` is a bit **number**, and `DiagFormatBits()`
tested it as a **mask** (`Value & 5`), so almost every entry "matched" and the
page printed the whole vocabulary for any nonzero word.  The host's
`0x0408E3BD` decodes to `VMX SSE4.1 XSAVE`, not to eight capabilities; the
function now shifts (`Value & (1u << Bit)`) and the boot capture shows the
three-name line.  This is the mechanical cause of the misreading that cost an
investigation - the labels above make the two words distinguishable, this makes
each decode true.

The check is a framebuffer read, not a log read:

```powershell
# the test-only camera writes the menu's framebuffer copy at 0x20000000;
# megs must be > 512 so that address is RAM
$env:BX_VGA_RGB   = "...\frame.bin"
$env:BX_VGA_GEOM  = "1024x768x32,0x20000000"
$env:BX_VGA_DUMP  = "...\vga.txt"
python tools/diag_visibility_check.py frame.bin                       # PASS/FAIL
python tools/diag_visibility_check.py frame.bin --width 800 --height 600
python tools/diag_visibility_check.py menu-frame.bin --expect menu
```

The tool asserts the diagnostics header band (`0x8B1A1A`), the key-hint band
(`0x0000A0`) and a minimum number of text rows, and **every coordinate is
derived** from the frame height and the page's own painter constants
(`hw/release/bootmenu/Sse42HvBootMenu.c`, `InstallPaintGfx()`): `Top = 6`,
`Scale16 = min(H*65536/(44*21), 0x9999)`, `Line = ceil(21*Scale16/65536)`,
header rows `0..2*Line+Top-1`, and the key band is page row `ROW_STATUS = 22`,
filled from `Top + 22*Line - 1`.  The `21` is the HelvB14 body cell height,
`44` the rows-per-screen denominator and `0x9999` `SSE42HV_BOOT_SCALE_MIN`
(`Sse42HvBootGfx.h`); `22` is `ROW_STATUS`.  The blue band is then also located
by colour inside the derived rows (a band row is at least 50% `0x0000A0`), so
a painter change fails as a **position mismatch** with both coordinates named
instead of as a missing band.

That distinction was a real false alarm: the first version of the check
sampled `(width // 2, 410)`, the 1024x768 key band's centre.  At 800x600 the
same page puts the band at rows **313..326**, so the old check read black and
printed `the key-hint band (0x0000A0) is missing` on a frame where it was
painted.  A future failure now names the resolution and the derived row, e.g.
`... at the coordinate this 800x600 frame derives: body line height 14 px
(scale 0.649), key row 22 -> rows 313..326 (centre y=320); the nearest
0x0000A0 band is at ..., so this is a position mismatch, not a missing band`.

`--expect menu` remains the A/B baseline: the same arm with the old code
leaves the menu frame (the header band is absent), which is exactly "the page
painted into the void".  The measured from/to pair is committed at
`docs/screenshots/diag-page-gfx-before.png` (old code, menu still on screen)
and `docs/screenshots/diag-page-gfx-fixed.png` (the `[D]` page on the menu's
framebuffer, 1024x768); both stored runs log `diag-autotest PASS pages=3 lines=60` (the v4 build adds the two VOLDIAG producer/PCI lines and logs `pages=3 lines=62`).
`docs/screenshots/diag-page-gfx-800x600.png` is the live 800x600 capture of
the same page (`gfx menu begin mode=800x600x32`, screenshot buffer
`0x20000000`, `h=600 stride=800 bpp=4`).  `tools/diag_visibility_selftest.py`
runs the committed 1024x768 frame, that live 800x600 frame and a 640x480 frame
synthesised from the committed one by re-placing each of the page's 25 row
bands at the 640x480 layout; all three PASS.  It also moves the blue band to
row 300 and asserts the failure message names `1024x768`, `rows 401..418` and
`y=300`; the same negative at 800x600 (band moved to the old hard-coded row
410) asserts the message names `800x600`, `rows 313..326` and `y=410`.  The old
row-410 check fails the live 800x600 frame with
`FAIL: the key-hint band (0x0000A0) is missing`; the resolution-independent
check passes it.

### The hypervisor-required gate arm

Every arm above boots with a driver that installed.  `rig.yml`'s
`bootmenu-gate` job is the negative case: `bootmenu-image` builds the same prod
driver with `PcdSse42HvCpuGateFault=1` (TEST ONLY, never shipped), so the entry
point returns `EFI_UNSUPPORTED` after publishing its refusal record; the
release-candidate menu is assembled with that driver and with the probe payload
at `\shellx64.efi`, so there is a real entry the gate must refuse.  The arms:

| arm | input | assertion |
|---|---|---|
| `gate-timeout` | gate-fail driver, shipped menu, at least one entry | the countdown expires and the gate logs `GATE: timeout entry 1 - HYPERVISOR REFUSED: CPU gate` and `the timer will not boot a guest natively`; `timeout - booting entry` and `SSE42HV-PROBE-PAYLOAD: started` are forbidden |
| `gate-enter` | same image, injected Enter after the timeout | Enter is refused (`GATE: refused entry 1 - HYPERVISOR REFUSED: CPU gate`) and the payload is never started |
| `gate-override` | same image, injected `o` then `y` | the deliberate override is armed, states the cost (`WITHOUT SSE4.2/POPCNT/XSAVE emulation`) and only then boots the payload natively; the timeout-boot marker is forbidden |
| `gate-diag` | gate-fail driver + `-DSSE42HV_BOOTMENU_DIAG_AUTOTEST=1` menu | the `D` page carries `REFUSED by the driver: CPU gate`, `VERDICT: hypervisor NOT ACTIVE`, `CPUID.1:ECX=0x...` and `MSR 3Ah=0x...`; `diag line too long` and `Halted` are forbidden |

The first two arms are the regression guard for the board's first boot: a
driver that fails must never leave a timer or an Enter able to start a guest.
The third proves the escape hatch is deliberate and honestly labelled, not an
accidental fallback.  The fourth proves the driver's own refusal record reaches
the screen.

The probe boots the SeaBIOS that the pinned Bochs baseline ships
(`bios/SeaBIOS/bios.bin-1.16.0`, copied into `bochs-bin/` and cached with the
Bochs build, with the distribution copy as a *recorded* fallback); the ROM
mapping address is derived from the image size; a `--boot-deadline` stops an
arm that produced no `SSE42HV-BOOTMENU` marker at all after 90 s; and a failing
arm emits `::error title=PROBE <tag> FAIL::...` plus the COM1 tail as
annotations, so a red probe names its own state in public annotations.
`publish` still needs a passing probe.

### Tag scheme and idempotency

`usb-<YYYY.MM.DD>-<short-sha>`, from the commit's committer date and the commit
itself.  It is monotonic (the date prefix grows), unique per commit, and never
moved: re-running the workflow for the same commit resolves to the same tag, so
the release is **updated in place**

```
gh release upload "$TAG" <files> --clobber
gh release edit   "$TAG" --title ... --notes-file RELEASE_NOTES.md
gh api -X PATCH "repos/$REPO/releases/$RELEASE_ID" -F draft=false -f make_latest=true
```

and only a commit with no release yet goes through `gh release create
--target <sha>`.  A duplicate release for the same commit cannot be created,
and history is never rewritten.  `make_latest` keeps `/releases/latest` pointing
at the newest published image, and the metadata PATCH addresses the release by
id (`gh release view --json databaseId`): GitHub has no
`PATCH /releases/tags/<tag>` endpoint (it answers 404), so a redundant run that
has already replaced the assets must not fail on that last call.  `gh release
create` creates the release as a
draft, uploads the assets and only then publishes it; if that upload fails the
next attempt finds the draft by tag, takes the `--clobber` update path and
publishes the draft through `draft=false` instead of failing on the tag that
already exists.  The `gate`'s already-published check only counts a **published**
release for the same reason: a draft that carries the image is not a release
anyone can download, so it must be finished, not skipped.

The three `workflow_run` triggers of one push reach `publish` within ~15 s of
each other (measured: 04:28:49, 04:29:00, 04:29:15), and two
overlapping `gh release create` / `--clobber` calls are not idempotent even
when they publish byte-identical images.  The job therefore carries its own
`concurrency` group with `cancel-in-progress: false` - the workflow itself has
none (see the header of `release.yml`: a workflow-wide group cancelled the
three triggers of one push).  A redundant run that does execute compares the
three attached `.sha256` assets (image, `.zip`, `.xz`) with its own and skips
the image re-upload, refreshing only the notes, the evidence and the hash
files.

### What the image contains, and what it does not

`\EFILDR20` (the patched DUET firmware), `\EFIVAR.BIN` (DUET's NV store),
`\Sse42HvDxe.efi` (the prod driver profile built by this workflow) and
`\EFI\BOOT\BOOTX64.EFI` (the boot manager).  `hw/release/verify_bootusb.py`
parses the image independently and **fails on any other file**, so a
proprietary payload cannot be added without failing the job.  The DUET firmware
volume is the pinned `hw/blobs/duet/fv/Efildr20` (SHA256-checked by the
builder): rebuilding it needs the edk2-stable201808 `GenFds` path (Python 2.7 +
VS2019), which stays the documented CI gap below - the image provably contains
the firmware built from this repository's patch series, and the step that would
rebuild it is named here rather than implied.

### Permissions

`contents: read` + `actions: read` for the workflow; the `publish` job alone
raises `contents: write`, and it uses `GITHUB_TOKEN`.  No credential is read
from any keystore and no secret is stored.

## The KAT total: why it is measured, not hard-coded

`README.md` §8 records `[KAT] === Summary: 171 passed, 0 failed ===` from the
`fin`/`v57` runs.  The current tree adds two tests (the derived CPUID.0BH
topology for 1/2/4 vCPUs and the TSC-calibration KAT) and the per-encoding
POPCNT table, so `hw/emu/EmulatorKAT.c` contains 195 `Kat*()` definitions, 189 of
which are called from `EmulatorKAT()` (six are helpers), and 265 `KAT_PASS`
call sites; the `KAT_PCMPXSTR_GROUP` macro is one site that expands to six
runtime labels, which is how the run-time total reaches **269**.  The POPCNT
table is not one of those: its 17 rows are walked inside `POPCNT_ENCODINGS`
and do not add 17 summary passes (their names appear only in failure
diagnostics).  The total is
therefore **not a compile-time constant**.  The rig asserts the format,
`0 failed`, and `N >= 265`, and prints the measured `N`; it never hard-codes
269.  `verify.yml` separately proves that every test definition is still
registered.

The same rule applies to the Merom model.  Its measured total is the same as
Penryn's on the same tree, and the `boot-merom` arm asserts the same floor.
That is deliberate: a KAT that quietly skipped itself when the host lacks a
feature (or a table row that was never reached because a probe was gated on a
host CPUID bit) would lower the total below the floor and fail the arm.  The
Merom run is therefore also a test of the *test harness*, not only of the
emulator.

### KAT profile parity: the same test must give the same answer

`rig.yml` used to boot **one** PCD set (the shipping profile).  That is not
enough: `XSAVE_LEGACY_FDP` once passed in the OVMF prod rig and failed
(`fdp=0x55667788`, expected `0x155667788`) on the legacy DUET boot-menu arm.
The failure looked like an XSAVE64 layout defect, but the emulator was correct:
the test installs a known x87 state with `FXRSTOR64` and reads it back with
`XSAVE64`, and a firmware timer interrupt delivered in that window saved and
restored the live FPU with the **32-bit** legacy form, truncating
`FDP[63:32]`.  The same image failed 2/2 under host load and passed when the
window moved.  The test now raises TPL to `TPL_HIGH_LEVEL` for its own body
only (the rest of the battery must stay below it: the RDRAND/RDSEED path calls
`LocateProtocol`, which is not legal at TPL_HIGH), and it reads the live FPU
back immediately before the save so a remaining NMI/SMI-class clobber is
reported as `precondition ... truncated`, never as a layout defect.

A second, independent `XSAVE_LEGACY_FDP` failure appeared on a board run of the
published image (ASUS P5G41T-M LX): 1 of 174 checks.
That one was not a timer race.  The row's final sub-check fed `XRSTOR64` a
non-canonical `FIP`/`FDP` (`0x1122334455667788` / `0x99AABBCCDDEEFF00`) and
required `FXSAVE64` to return the same pattern; in 64-bit mode those fields are
linear addresses, and Intel keeps `FIP` as a 48-bit sign-extended value which is
truncated on restore.  Bochs round-trips any pattern, so the published image was
green there.  The vector now uses canonical addresses above 4 GiB and runs the
restore twice from two different dirty live images, so the result cannot depend
on the preceding FPU state.  The native replay, the audit of the other
residual-state checks and the two-model Bochs proof are in
[`V60_KAT_XSAVE_LEGACY_FDP.md`](V60_KAT_XSAVE_LEGACY_FDP.md).

The recurrence guard is the `kat-profiles` job in `rig.yml`: the `ovmf` job
builds one firmware with the shipping PCDs and one with
`-DSSE42HV_DEBUG_CHECKS=1`, `PcdDebugPropertyMask=0x7`, ERROR|INFO printing and
ExitStats/HotPathTrace/ExitDiag (`OVMF-ci-diag.fd`); the job boots both with the
same Bochs binary and launcher workload and runs
`tools/kat_profile_guard.py` over the two COM2 captures.  The guard fails on
any difference: a missing label, a PASS in one profile and FAIL in the other,
different totals, or any failure on either side.  A test whose result depends
on a build flag is a defect, not a footnote.

One exception is defined, reported and kept short: **`RIP_PROGRESS`**.  The
VM-exit RIP-progress detector and the KAT that proves it ran are compiled only
with `SSE42HV_DEBUG_CHECKS` (`hw/vmx/VmxExit.c`, next to the "deliberately excluded"
exit-reason list), so the shipping firmware has no such label to compare
against.  The guard treats `RIP_PROGRESS` as an expected diagnostic-only label,
prints it with the reason and writes it into the JSON evidence
(`diag_only_allowed`); every other diag-only label still fails, and a label
present in the shipping capture but missing from the diagnostic one is always a
failure - that would mean the diagnostic build dropped a test.

Measured (`KAT parity`): prod 173 passed / 0 failed / 197 labels, diag 173
passed / 0 failed / 198 labels, the only difference being `RIP_PROGRESS`.  The
guard treats `RIP_PROGRESS` as an allowed diagnostic-only label and fails on any
other difference, so a diagnostic-only detector cannot make the `rig` workflow
red while every required job in it is green.

## The Windows guest (`winpe.yml`) - required by the release gate

`winpe.yml` is the only gate that starts a **Microsoft operating system**.  It
runs on pushes to `master`, on `workflow_dispatch`, and nightly, on a
**`windows-2025`** runner, and every step of it happens on that one machine:
the WinPE image is built there from a **run-time Windows ADK download**, booted
there in Bochs, and deleted before the job ends.  It never leaves the runner.

It is on the push path because `release.yml` requires a green `winpe` run for
the release commit, and refuses a release without a green run for the same
commit.

### What it proves, in stages

The OVMF cells are graded in five stages: the four in the table below, plus
stage 5, the guest's own S3-ladder journal (see "The WinPE S3 cells" below).  The `winpe` job requires all five on both
the VT-x and the AMD-V cell.  Every stage that is observed is asserted; the
dispatch inputs `require_loader` / `require_console` (both default `true`) exist
to run a budget-limited diagnostic, not to weaken the gate.  The job's last
Windows boot - the boot-menu cell on the release-candidate image, after the
four S3 cells - requires the menu markers, the handoff (`exit-summary why=ebs`)
and the guest's own disk marker (`WINPE-CONSOLE-REACHED-...`: WinPE user mode
on the legacy DUET chain).  Its framebuffer console frame stays evidence only -
the chain has no GOP framebuffer (see "The boot-menu chain's WinPE guest
reaches user mode" below).

| stage | channel | evidence | what it establishes |
|---|---|---|---|
| 1 driver | COM2 (the driver's log) | `[KAT] === Summary: N passed, 0 failed ===` with `N >=` the KAT_PASS call-site floor, `[Sse42Hv] detected N logical CPU(s)`, `initialising VMX`, `=== GUEST SELF-TEST PASSED`, `launching BSP guest (VMLAUNCH, deferred)` | the driver loads in a firmware built for a real OS boot, the whole battery runs, the entry path reaches the deferred gate |
| 2 boot manager | COM2 (OVMF's console) | `BdsDxe: starting Boot0002 "..." from .../Ata(Primary,Master,0x0)` | the firmware found **this arm's** WinPE disk and gave control to the Windows Boot Manager (`\EFI\BOOT\BOOTX64.EFI`) |
| 3 OS loader | COM2 (the driver's log) | `[Sse42Hv] ExitBootServices: host state is in reserved memory` and `exit-summary why=ebs` | the **Windows OS loader** ran and handed off under the hypervisor |
| 4 WinPE console | the **VBE framebuffer** at its real BAR base, plus the **boot disk** | the frame is the WinPE desktop with a console window painting text (`console.png`), and the disk image contains the run's marker `WINPE-CONSOLE-REACHED-<run_id>-<n>-<n>` written by the guest's own `startnet.cmd` | WinPE user mode started, it is on the screen, and the guest itself wrote to a device it really has |

Stage 3 is the strongest statement the arm can make without a Windows-side
debugger, and it is worth more here than in `rig.yml`: the rig's driver sees
`ExitBootServices` because the **CI launcher** calls it, while this firmware
embeds the driver and **no launcher at all**, so the only component left in the
guest that can call it is Windows' own loader.  Stage 4 is two independent
observations on purpose: the screen alone cannot distinguish "Windows painted
this" from a frame captured at the wrong moment, and a disk marker alone says
user mode ran but not that its console is up.

The three capture defects stage 4 exists to prevent (each one made an earlier
round report a working guest as silent):

* **The framebuffer was read at guest physical 0.**  `BX_VGA_GEOM` is
  `"<w>x<h>x<bpp>,<hex LFB base>"` and the old rig passed `,0`.  Bochs then
  read the IVT/BDA and wrote it out as a "frame"; the noise was guaranteed and
  was never an observation of the guest.  The real VBE BAR is `0xC0000000`
  (Bochs logs `BAR #0: mem base address = 0xc0000000`), and the capture now
  passes it.
* **The media must contain `\BOOT\FONTS`.**  Without them the Windows Boot
  Manager cannot draw its menu and never reaches `ExitBootServices` inside the
  budget (measured locally: no EBS in 1800 s; with them, EBS at 598 s).
  `build-winpe-media.py` now **refuses** to build a media tree without them
  instead of printing "skipped".
* **COM2 is not a marker channel.**  This WinPE image has no COM2 device, so
  `echo >COM2` in `startnet.cmd` wrote nothing; "no marker on COM2" was never
  evidence of anything.  The marker now goes to the FAT32 boot disk and the
  host reads it back out of the image bytes.

The forbidden set is the project's crash vocabulary plus the failure modes this
arm exists to catch: `GUEST TRIPLE FAULT`, `VM-entry failure`, `FATAL-HALT`,
`FAIL-CLOSED`, `MSR-UNKNOWN-GP`, a launch-gate refusal, `GUEST SELF-TEST
FAILED`, any Bochs `>>PANIC<<` other than a guest ACPI power-off (Bochs reports
a guest-issued power-off as a panic; the guest is allowed to power off), and a
reset.

### The WinPE S3 cells

The WinPE S3 cells are two required 2-vCPU OVMF cells; the old 1-vCPU console
cell and the separate virtio-gpu arm are commented out in `winpe.yml`.

| cell | machine | backend | guest run |
|---|---|---|---|
| **WinPE S3 / VT-x** | `core2_penryn_t9600`, 2 vCPUs, 3072 MB | VT-x | the shared WinPE 10.0.26100.1 image with `BX_VIRTIO_GPU=1` |
| **WinPE S3 / AMD-V** | `turion64_tyler`, 2 vCPUs, 3072 MB | SVM | the same image with `BX_VIRTIO_GPU=1` |

Exact step names: `REQUIRED: WinPE S3 / VT-x: 2-CPU WinPE on core2_penryn_t9600
(VT-x + virtio-gpu S3, merged)` and `REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on
turion64_tyler (AMD-V + virtio-gpu S3, merged)`, with `REQUIRED: WinPE S3 /
VT-x: assert the merged 2-CPU cell (KAT, EBS, console, marker, NPROC, S3
ladder)` and `REQUIRED: WinPE S3 / AMD-V: assert the merged 2-CPU AMD-V cell
(SVM gate, EBS, console, marker, NPROC, S3 ladder)`.  Both cells pass
`-S3Journal` and `-RequireS3`; neither has `continue-on-error`.

**The device and the ladder.**  `BX_VIRTIO_GPU=1` makes Bochs register the
patch-0018 virtio-gpu 2D function (`VEN_1AF4&DEV_1050`, 0:05.0).  The shared
`startnet.cmd` contains a ladder **gated on that device** (it scans the PCI
enumeration for `VEN_1AF4`); only these two guests see the device, so every
other cell's guest takes the ordinary marker -> `wpeinit` -> `cmd.exe` path.
After `wpeinit` the ladder:

1. probes `powercfg`, `pnputil`, `rundll32` (present in the injected media) and
   echoes the results;
2. runs `powercfg /a`, `pnputil /enum-devices /class Display`,
   `pnputil /enum-devices /problem`, reads the display-class registry state and
   checks for `viogpudo.sys` / its service key;
3. copies the journal to every lettered volume **before** the sleep attempt;
4. writes `VGPU-BEFORE-SLEEP`, prints `VGPU-S3-BEFORE`, writes
   `VGPU-S3-BEFORE.TXT`, and calls
   `rundll32 powrprof.dll,SetSuspendState 0,1,0`;
5. records `VGPU-AFTER-SLEEP rc=<n>`, prints `VGPU-S3-AFTER rc=<n>`, writes
   `VGPU-S3-AFTER.TXT` and `VGPU-LADDER-DONE.TXT`, and copies the journal again;
6. writes `VGPU-LADDER-DONE`.

**What is gated (stage 5).**  `assert-winpe.ps1` reads the host's read-back of
the guest's journal (`vgpu-s3-journal.txt`, copied per cell as
`vgpu-s3-journal_vtx2.txt` / `vgpu-s3-journal_amd2.txt`) and requires exactly
five literal strings:

```
VGPU-LADDER-START
VGPU-BEFORE-SLEEP
VGPU-AFTER-SLEEP rc=0
VGPU-LADDER-DONE
=== powercfg /a ===
```

A missing journal or marker is `MISSING: stage 5 (S3 ladder) - -RequireS3 was
passed, ...` and fails the cell; `VGPU-S3-BEFORE` and `VGPU-S3-AFTER rc=0` are
**not** required (they are the screen and `*.TXT` channel; the raw 64 KiB
journal read-back window also contains FAT directory/file residue).  The Bochs
log and the host's stop reason are never substituted for the guest's own text.

**What the ramdisk WinPE cells prove and do not prove.**  The five markers
prove that the guest saw the device, the ladder ran inside real WinPE,
`powercfg /a` was executed by the guest, and `SetSuspendState` was **called and
returned rc=0**.  They do **not** prove an S3 sleep or resume: the guest's
`powercfg /a` reports Standby (S3) unavailable (`Windows Preinstallation
Environment does not support this standby state`; `Graphics`), the hypervisor's
COM2 shows only non-sleep PM1a writes (`OUT 0xB004 <- 0x0` and
`OUT 0xB004 <- 0x1`, both `SLP_TYP=0 S3=0 S5=0`, `SLP_EN` clear, `class=0`),
and the Bochs log shows no suspend and no reset.  The flat cells above are the
WinPE legs' real S3 cycle.  The measured state, the guest's verbatim output and
the viogpudo finding are in `docs/WINPE_VGPU_S3.md`; the four real-OS S3 cells
are in "The four-cell S3 matrix" above.

**Current state of the WinPE S3 cells.**  All four required WinPE cells are
green.  The two ramdisk cells pass all five stages - KAT, BDS -> Windows Boot
Manager, the Windows loader's `ExitBootServices`, the console frame + disk
marker, and the five-marker S3-ladder journal - with `viogpudo` bound to the
patched virtio-gpu (`VEN_1AF4&DEV_1050`), the display handoff completed and the
WinPE console on the framebuffer.  Their ladder proves the guest saw the
device, `powercfg /a` was executed, and `SetSuspendState` was called and
returned `rc=0`.  The two flat (`winpe off` + offline `Control\MiniNT`) cells
prove the real S3 cycle on both back-ends: `powercfg /a` offers Standby (S3), a
real `SLP_EN` write (`OUT 0xB004 <- 0x2401`, `SLP_TYP=1`), the platform reset,
the hypervisor re-arm and a completed guest resume (`VGPU-AFTER-SLEEP rc=0`,
`VGPU-LADDER-DONE`).  The journal carries nine markers over three cycles:
`VGPU-LADDER-START`, `VGPU-BEFORE-SLEEP cycle=1/2/3`, `VGPU-AFTER-SLEEP rc=0
cycle=1/2/3`, `VGPU-LADDER-DONE` and `=== powercfg /a ===`.

The single-image early copy is made at the first instruction of entry
(`VmxHostRelocateSelfEarly`): the CPU gate, KATs, protocol installs, event
registrations, AP bring-up, the deferred launch and every VM exit run from the
copy, and the original image is never executed again.  The WinPE-arm image
must keep `SizeOfImage` `<= 0x126000` and `.text` below `0x58000` (the copy
must land at `>= 0xBEAD0000`); the current build is `SizeOfImage` `0x126000`,
`.text` `0x569a8`.  The paging-state provider stays published and the NMI
doorbell intercept stays armed for the guest's lifetime; on the flat AMD-V
path the FACS wake stub is published only at FACS+0x0C with X_FWV zeroed, the
wake VMCB sets `CS.selector = vector >> 4`, and the NMI gate install checks
the live IDTR.  The flat cells' `services.exe` BSOD is fixed by restoring the
offline `Control\MiniNT` marker; the AMD-V journal is read from a pristine
`winpe-amd.img`.  Per-cell evidence and the remaining gaps:
`docs/WINPE_VGPU_S3.md` §3.20-§3.22, `docs/SVM_IDENTITY_MAP_PDPT.md`,
`docs/INT13_BOARD_PROBE.md`.


### What it does not prove

* **Nothing about real hardware.**  The machines are Bochs 3.1 models:
  `core2_penryn_t9600` for VT-x (no SSE4.2, no POPCNT - that is the point) and
  `turion64_tyler` for AMD-V (K8 rev G); no AMD silicon has ever run the
  driver.
* **Not a full Windows installation.**  WinPE is the deployment environment,
  not the installed OS: no setup, no driver store, no servicing stack, no
  desktop.  A full Windows 11 installation is still not covered by CI.
* **No actual S3 sleep, no USB boot path, no DUET/CSM in the OVMF cells.**  The
  two WinPE S3 cells run the device-gated ladder and gate its journal, but the
  guest's `powercfg /a` still refuses S3 and `SetSuspendState` returns rc=0
  without an `SLP_EN` write - no suspend, no resume, no Windows FACS waking
  vector.  Each cell is one boot, one disk; the third Windows boot (the
  boot-menu cell) is the DUET/CSM chain.
* **The console stage is budget-bound, and it is required.**  WinPE's WIM load
  and first boot are what take the time under Bochs; the boot step stops as
  soon as the console is on the framebuffer (plus a settle so the guest's disk
  marker is flushed), so a run that reaches it does not spend the whole budget.
  A run that does not reach it is **red** - the job requires stage 4 - and the
  assertion report says which half was missing (screen or marker).  There is no
  "passed on the stages it saw" mode for the gate.

### The licence boundary: build at run time, use in-job, delete

Microsoft's Windows PE is licensed for use on the machine that has the ADK
installed.  That is exactly what this workflow does, and nothing else:

* the ADK and the WinPE add-on are downloaded from Microsoft **at run time**
  and installed on the runner;
* `copype` builds the media on the runner, a `startnet.cmd` marker is injected
  with DISM, the FAT32 boot disk is assembled from that media, and a Bochs
  process on the same runner boots it;
* the media tree, `boot.wim` and the disk image are **deleted before the job
  ends**, and nothing derived from them is uploaded, cached or committed.

GitHub's servers are a third party, so:

* **Not permitted, and not done:** committing the `.wim`, uploading it as a
  workflow artifact, putting it in the Actions cache, or publishing it
  anywhere.
* **Permitted, and done:** the two **installer bootstrappers** (`adksetup.exe`,
  `adkwinpesetup.exe`; public Microsoft downloads of ~2 MB each) are cached,
  because they are a public download and not a WinPE image.  Nothing else from
  Microsoft is cached - not the installed ADK tree, not the media, not the
  `.wim`, not the disk image.

**Why the built image is never cached, even "privately".**  The restriction is
not about who can download the artifact; it is that the image would be *stored
on a third party's servers at all*.  GitHub's cache lives on GitHub's
infrastructure, so caching the built WinPE would be hosting Microsoft's payload
there regardless of the UI, the permissions, or whether any individual
developer can retrieve it.  There is no GitHub-side mechanism that makes that
acceptable.  A **self-hosted** runner would change that analysis - the disk
would be the user's own - but that is a separate decision and not something
this workflow does.  Caching the image is the "optimisation" this paragraph
exists to stop.

The workflow enforces the boundary mechanically rather than by convention:

1. the upload step names **text captures, the assertion, the RIP trace, the
   marker name and one console screenshot** (`com1.out`, `com2.out`,
   `bochs.log`, `bochs.stderr.txt`, `bochsrc.txt`, `assertion.txt`,
   `assertion-errors.txt`, `kat-audit.txt`, `marker.txt`, `rip.txt` and
   `console.png`) and nothing else, so no artifact path can match a payload;
2. immediately before it, a step fails the job if any `*.wim`, `*.img`,
   `*.iso`, `*.vhd` or `*.vhdx` exists in the artifact directory;
3. after the upload, and **always** (including after a failed boot), a step
   deletes the whole work directory and re-scans the runner's temp dir and
   workspace for `*.wim` / `*.iso` and for any `*.img` outside the `rig/`
   artifact directories, where the release-candidate image legitimately lives.
   That step is `continue-on-error: true` on purpose: a payload that survived
   is a warning annotation and a broken licence obligation, but it is not an
   observation about the guest, and it must not turn a green arm red.  (An
   earlier revision scanned every `*.img` and failed every run at this step on
   `rig/bootusb-image/Sse42Hv_BootUSB.img`, the release image itself.)

The captures that are uploaded contain driver text, OVMF console text and the
`WINPE-*` marker lines.  No base64, no image chunks, nothing that could be
turned back into the media.

### Cost, measured

Numbers from the runs named in the table, taken from their own step timings and
the job summary the workflow writes.  **These are the two-boot numbers**; the
job runs **three** Windows boots - the two WinPE S3 cells (each with the
device-gated S3 ladder) and the boot-menu cell - so the wall time is longer.

| step | wall clock | note |
|---|---|---|
| download the two ADK installer bootstrappers (cache miss / hit) | 2 s / 0 s | ~2 MB each; the ADK's payload download happens inside the install and is not separable from it |
| install the ADK (`OptionId.DeploymentTools`) + the WinPE add-on | **78-237 s** | same pinned installers, three runs; the spread is the payload download and MSI work |
| `copype amd64` | **11-17 s** | media tree ~374 MB |
| DISM mount + `startnet.cmd` + commit | **14-20 s** | `boot.wim` ~340 MB |
| assemble the FAT32 MBR disk | **6-8 s** | 513.8 MB image (geometry 1044/16/63) |
| boot in Bochs to the furthest stage | **budget-bound** | OVMF cell default budget 50 min; boot-menu cell 25 min; job cap 120 min |
| **whole `winpe` job** | **~15 min** when the guest stops early, up to the 120 min cap | |

Job-level costs that come from the other two jobs: the patched Bochs builds in
**100 s** cold (83 s of MSBuild) and restores from its cache in **15 s**; the
OVMF for this arm builds in **80-90 s** (plus ~40 s of cold edk2/BaseTools
work).

Installed footprint, measured on the runner: **2059 MB** for the two features
together.  The WinPE add-on is essentially all of it (**1966 MB**, against
85 MB for Deployment Tools): the user's hypothesis that a selective install is
small is **half right**.  Selective install does avoid the Assessment and
Performance toolkits, USMT, VAMT, ICD and the App-V sequencer, but the WinPE
add-on itself - `winpe.wim`, the optional components and 30-odd localisation
directories - is ~1.9 GB and cannot be trimmed by feature selection.  It fits
comfortably in the runner's free space (the job fails below 8 GB free before it
starts), but it is not "way less" than the ADK.

### Where the 44 minutes actually go

The two-boot arm is **two Windows boots plus one firmware build**.  Step timings
from a green run's job record (**43.8 min** in total):

| step | wall | share |
|---|---|---|
| Boot the release-candidate image with the WinPE disk as second disk (boot-menu cell) | **1503 s** | 57% |
| Boot WinPE in Bochs (OVMF cell; stops as soon as the console is on the framebuffer) | **854 s** | 32% |
| Install the ADK (installer bootstrappers restored from cache, download skipped) | 193 s | 7% |
| `copype` / DISM mount+inject+commit / FAT32 image | 20 / 20 / 8 s | 2% |
| everything else (checkout, KAT audit, assertions, upload, cleanup) | ~20 s | <1% |

The three "cheap" candidates, each with the saving it would really produce:

* **Skip `MakeWinPEMedia` — already skipped, saving 0 s.**  There is no
  invocation of it anywhere in the tree (the only mention is
  `tools/mk_winpe_usb.py`'s docstring) and no ISO is built.  The media path is
  `copype` + **one** DISM mount/copy/unmount + `build-winpe-media.py`, which is
  exactly the "single DISM mount" alternative.  Nothing is redundant except the
  DISM step itself, and its measured replacement is unattractive: an offline
  `wimlib-imagex update` of the same `boot.wim` on a non-elevated host took
  **1.4 s** against the arm's **14-20 s** DISM mount/commit.  That is 13-18 s
  (0.5% of the job) in exchange for a third-party tool in a gated arm that uses
  the Microsoft-supported one on purpose.  Not worth it.
* **A trimmed image — saving ~0 s.**  The payload is a 325.7 MB `boot.wim` plus
  the 3 MB SDI and the fonts, inside a 513.8 MB FAT32 volume (the geometry the
  bochsrc declares).  The guest is emulation-bound, not I/O-bound: 854 s to the
  console at 1 GIPS, while the disk image build is 9.3 s and reading the whole
  payload from the host file cache is under a second.  Shrinking the volume or
  pruning the WIM changes neither the guest's work nor the build by more than
  seconds.
* **Headless Bochs — already headless, saving 0 s.**  The green run's own
  `bochsrc.txt` has `display_library: nogui`, Bochs' cheapest display.  There is
  no window to suppress.

So the arm cannot be made cheap by these levers.  The boot-menu cell's cost is
its run to WinPE user mode: the cell no longer stops at `exit-summary why=ebs`
(676.9 s in run 51171561174) - it runs its budget so the guest can write its
disk marker, which is the user-mode gate.  The old "1503 s dead guest" reading
(run 49076427712, `07f7b3f`) is retracted: see "The boot-menu chain's WinPE
guest reaches user mode".  "Run Windows once per push instead of twice" is not
the lever and not the right frame: both cells boot Windows by design - the OVMF
cell is the required-console frame gate (stage 4), the boot-menu cell proves
the release-candidate chain, the handoff and WinPE user mode - and the second
cell's cost is bounded by its own evidence.

`prepare-winpe-firmware.ps1` stages `hw/{vmx,emu,cpuid,s3,guest,platform,gfx,svm}`
like its siblings and refuses to build if any source named by the staged INF is
missing, listing every missing name.

### The boot-menu chain's WinPE guest reaches user mode

The boot-menu cell's WinPE guest **reaches the handoff and continues into WinPE
user mode**.  The cell asserts the menu chain, the driver's `ExitBootServices`
handoff and then the guest's own disk marker (`WINPE-CONSOLE-REACHED-...` in
`WINPE-MARK.TXT`, written by the workflow's `startnet.cmd`).  The marker is
attributed against the earlier cells' assertion files, so it can only be the
boot-menu guest's.  That is the user-mode proof on this chain: the legacy DUET
chain has no GOP linear framebuffer (its console is VGA text, so the 1280x800
frame score cannot be met) and COM1/COM2 carry no guest text.

The earlier "guest dies after the handoff" finding (run 49076427712, commit
`07f7b3f`) is **retracted**.  Each of its supports was an artefact:

* the 96-line `MODE` trace was the `SSE42HV_MODE_EVT_PRINTS` print cap (94 CR3w
  + 2 EFER = 96; the constant is in the 07f7b3f tree), not the guest stopping;
* the `access_read_linear(): canonical failure` / `XGETBV` lines also occur in
  the healthy OVMF WinPE cells (125 canonical failures there and here);
* `armed=0 ... facs=0x0` was the sub-1-MiB allocation OOM fixed in commit
  `19ed47d` (gfx thunk shrunk to 2 pages): the boot-menu chain now reports
  `S3 wake: page 0x90000 ALLOCATED` and `S3 ARMED (wake chain)`, and the PM1a
  write classifies `class=0` (SLP_EN clear - forwarded, never fail-closed);
* `console_settled_s=null` is structural: the frame score needs a 1280x800
  framebuffer, which this chain does not have.

Re-measured in run **51171561174** (the cell's `why=ebs` stop removed, 45-min
budget, the four S3 cells skipped): after `exit-summary why=ebs` at 676.9 s the
guest wrote `WINPE-CONSOLE-REACHED-51171561174-21512-23912` to the WinPE disk
(`boot-menu disk evidence: boot-menu guest marker(s): ...`).  The first full
`winpe` run with the marker required is **51183879770**: all four S3 cells green,
the boot-menu cell ran its 25-min budget (1,504.9 s) and the attributable marker
was `WINPE-CONSOLE-REACHED-51183879770-13706-2587`.  The evidence chain is in
the history section ("The boot-menu chain's guest dies after the handoff -
evidence chain and retraction").

One caveat the marker scan handles explicitly: **the cells share `winpe.img`**
and the four S3 cells run first, so the disk already carries their markers;
the step reads every earlier cell's assertion file and reports only what they
do not account for.

### The exact commands (a future runner image will need them)

The ADK is version-pinned, not "latest": the two `go.microsoft.com/fwlink` ids
resolve to ADK **10.1.26100.9457 (September 2026)** and its WinPE add-on, the
version that supports Windows Server 2025 hosts and Windows 11 25H2/26H2
payloads.  The install step asserts `adksetup.exe`'s `FileVersion` against the
pin and fails if Microsoft republishes the link, so a version bump is a
deliberate edit here plus this paragraph.

```
adksetup.exe      /quiet /norestart /features OptionId.DeploymentTools
adkwinpesetup.exe /quiet /norestart /features OptionId.WindowsPreinstallationEnvironment
```

Two measured facts that cost this arm two red runs and are easy to get wrong:

* **The base ADK has no WinPE option.**  Its own feature list is
  `OptionId.DeploymentTools`, `Documentation`, `ImagingAndConfigurationDesigner`,
  `ICDConfigurationDesigner`, `UserStateMigrationTool`,
  `VolumeActivationManagementTool`, `WindowsPerformanceToolkit`,
  `WindowsAssessmentToolkit`, `ApplicationCompatibilityToolkit`, `UEVTools`,
  `AppmanSequencer`, `AppmanAutoSequencer` plus infrastructure options.
  Passing `OptionId.WindowsPreinstallationEnvironment` to `adksetup.exe` makes
  setup exit **1001 (0x3E9)** in about five seconds with "The following
  features specified by the /features switch are not available".
* **`copype.cmd` needs the ADK's own environment.**  Run it from the "Deployment
  and Imaging Tools Environment" - or set `WinPERoot`, `OSCDImgRoot` and `DISMRoot` (`%SystemRoot%\System32`) yourself, which is
  what the workflow does.  Without `DISMRoot` it fails in 1.5 s with
  `""\Dism.exe"" is not recognized`; with the variables set it needs
  **administrator** rights, because `copype` mounts `boot.wim` read-only with
  DISM.  The hosted Windows runners run the job as an administrator.

### How far the Windows guest actually gets

The arm records the firmware console as well as the driver log: OVMF's console
is on COM2 (`PcdSerialRegisterBase=0x2F8`) and prints BDS's own boot-option
lines, so the capture shows the guest's progress even before Windows says
anything.  The dated trace, the assertion-step defect and the S3-refusal
measurements are in the history section ("How far the Windows guest actually
gets - dated records").

### Why it is expensive - and why it is on the push path

`winpe.yml` runs on pushes to `master`, on `workflow_dispatch` and nightly.  It
installs a multi-gigabyte ADK and spends tens of minutes inside Bochs WinPE
boots (three boots: the two S3 cells and the boot-menu cell), so it is the long
pole of the gate.  It is on the push path anyway:
`release.yml` requires a green `winpe` run for the release commit, and a
nightly-only arm could not gate a release that names a newer commit (see "The
four-gate release" below).  `workflow_dispatch` is for a Windows-guest question
outside a push.

### This is not a board test

Same rule as everywhere else in this file: a green `winpe` run is an
**emulated** result.  It does not say the target board boots Windows, that the
driver is correct on silicon, or that S3 works.  `README.md` §8 remains the
authoritative list of what is and is not verified.

## The GPT/ESP install arm

The install feature (`hw/install`, `A` on the boot menu) has its own job,
`rig.yml` `bootmenu-gpt`.  It is a **required** job: it boots
GNU/Linux's Bochs against the release-candidate bytes of the same commit, first
on ATA and then through an OHCI USB disk:

| arm | configuration | what it asserts |
|---|---|---|
| Phase 0, ATA | GPT image with a FAT32 ESP as `ata0-master` (drive `0x80`), `slot1=pcivga` | `SSE42HV-BOOTMENU: begin`, `driver ACTIVE - KAT passed`: stage 1 -> ESP VBR -> `\EFILDR20` -> DUET -> the menu, with **no stick** |
| Phase 0, USB | an image with the same ESP content (`esp32-usb.img`) built with the **deferred-launch** prod driver (`-DeferredLaunch`, see below) as an **OHCI USB disk**, both ATA channels disabled | the same two markers **through the other transport**.  The `bochs` job now builds UHCI/OHCI/EHCI and proves the models in the binary at startup, so this arm runs without `--allow-skip`: if the image cannot boot as a USB disk the arm fails with the COM1 markers it did not see, the Bochs exit code and the USB/log lines it did see - never a pass and never a silent skip.  Measured. |
| install | the release-candidate stick (a **test-only** build with `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=1`) as the boot disk, a GPT disk whose ESP is ready but whose MBR code area is zeroes on `ata1-master` | `autotest install verified=1`; the scan refuses the stick (MBR) and installs to the GPT disk |
| structural | `mkgptdisk.py --verify --require installed` | the firmware wrote the **committed** 446 stage-1 bytes, the ESP VBR with `BPB_HiddSec == StartLBA`, and the four files; the GPT CRCs still verify |
| installed boot | the installed disk alone as `ata0-master` | `begin` + `driver ACTIVE - KAT passed` + `stage1=0 vbr=0 files=0`: the disk boots the chain **and** the installer is idempotent |
| content mismatch | a `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=4` stick (test-only) plus the installed disk.  First a verify/repair/verify run aligns the target with that stick's menu.  Then `hw/install/patch_espfile.py` rewrites `\EFI\BOOT\BOOTX64.EFI` with **different content of the same size** (one byte of the image's own file flipped - generated bytes, no proprietary payload) | the pre-repair `[V]` reports `verdict=HYPERVISOR BYPASSED` with the detail `HYPERVISOR BYPASSED - \EFI\BOOT\BOOTX64.EFI was replaced (size/digest mismatch)` and is **forbidden** from reporting `healthy`; `[I]` repairs it (`verified=1 files=1`); the post-repair `[V]` reports `verdict=healthy`.  This is the negative case that catches a verifier which only checks presence or size |
| menu bypass (Arm 12) | the **shipped** menu stick plus the same patched target, booted to the menu | the menu's own check reports `HYPERVISOR BYPASSED: entry 1 ... \EFI\BOOT\BOOTX64.EFI was replaced`, paints the red banner (`bypass banner drawn`), logs `the timeout will not boot one`, and the timeout ends at `timeout - every entry is bypassed`; `timeout - booting entry` is **forbidden**, so a regression to silent auto-boot fails the arm |
| config round trip (Arm 13) | a `-DSSE42HV_BOOTMENU_CONFIG_AUTOTEST=1` stick (test-only) with one extra `\shellx64.efi` loader, booted **twice on the same image file**, target attached so `DefaultEntry=2` resolves | boot 1 plants a deliberately broken file (`Timeout=banana`, empty `DefaultEntry`, unknown key), requires the logged fallbacks and `defaults kept`, then writes `Timeout=4`/`DefaultEntry=2`, reads it back and halts; boot 2 logs `config: loaded timeout=4 default=2 from \SSE42HV\BOOTMENU.CFG` and `DefaultEntry=2 -> entry 2` and asserts `restored ... -> PASS`.  This is the persistent-configuration proof, including the fail-open parse |
| NVF persistence (Arm 14) | a `-DSSE42HV_BOOTMENU_NVF_AUTOTEST=2` stick (test-only), booted **three times in one Bochs run on the same image** | boot 1 writes `NvRtBoots` at boot services, leaves boot services, writes `NvRtCount` at runtime and cold-resets; boot 2 reads `NvRtCount=1` and increments both; boot 3 reports `NVTEST: PROVEN = 2`.  The arm requires `NVF: flush called rt=1` and `NVF: flush dirty=1 raw=[1-9]`, the `NvRtBoots` values 1/2/3 and `NVTEST: PROVEN`, and forbids `ExitBootServices FAILED`, `ResetSystem returned`, `store signature mismatch` and any `INT13: write ... REFUSED`.  `raw` non-zero is the proof that FSVariable's boot-time discovery found the store (in the unified volume through the native `Ata` node, `NVF: dp ... ata=1 int13=0`, because the INT 13h copy is suppressed by the dedup rule) and that the ResetSystem raw-ATA flush ran.  The arm also requires `INT13: DEDUP disk 0x80 == ATA ... native BlockIo wins` instead of the old `INT13: disk 0x80 ... RW` line, which no longer exists by design |
| uninstall | a `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=2` stick plus the installed disk | `restored_mbr=1`, then `mkgptdisk.py --verify --require absent` |
| FAT16 | a FAT16 ESP | the installer refuses it with the `FATSz16` reason and lists no installable disk |

**The NVF gate.**  The INT13 `BlockIo` path is read-write (`AH=43h`, CHS `AH=03h`
fallback, `AH=0Dh`/`AH=00h` after every write): the menu saves its configuration,
the installer writes MBR/VBR/ESP, and FSVariable discovers the store.  Arm 13
(configuration save and reload), the install/installed-boot arms (MBR/VBR/ESP)
and **Arm 14**, the `NVF` gate this section describes, cover it.  A regression
to a read-only device turns Arm 14 red at `raw=[1-9]`.

The autotest builds are **test-only**: the release image is built without
`-Defines`, so it does not contain `InstallAutotest()`, `ConfigAutotest()` or
`NvfAutotest()`, and the job's `bootmenu-image` half is unchanged by them (the
extra `.efi` files are added to the same artifact).

**Bochs SMM/RSM from a VMX guest: harness patch 0019 fixes it, so the three USB
arms boot the shipped entry-time driver.**  The driver launches the BSP at
driver entry on both back-ends and there is no deferred build (`README.md`
§4.4).  SeaBIOS's USB-legacy INT 13h path takes SMIs.  In its emulator build
SeaBIOS also switches between 16- and 32-bit mode by SMM save-state
manipulation ("call32 via SMI", `src/fw/smm.c`: the handler copies a prepared
state over the save area and sets RIP to the target), so what the guest-mode
RSM restores must be exactly what the handler installed.  Bochs used to restore
"VMX host mode" for a guest-mode RSM and then panic
(`check_CR0(0x00010010): attempt to clear CR0.NE in vmx mode !`); measured on
the swap probe: the guest wedged at 56 s with `VOLDIAG handles` as the last COM1
line and the emulator spun on `NOGUI ips = ~2.5G`.  Forcing the SDM's
CR0.PE/NE/PG on the guest-mode RSM is not enough - the save state records the
guest's real-mode-view CR0, so the resumed 16-bit CS meets the real-mode IVT
and the first exception is undeliverable (`gate descriptor is not valid sys
seg (vector=0x0e)`), after which the CPU runs off and a later `mov cr0` trips
`check_CR0(0x00010030): attempt to clear CR0.PE/CR0.PG in vmx mode`; making Bochs
deliver SMI in root instead breaks the call32 handshake (the SMM handler then
reads the root's registers: no switch, HLT loop).  Patch 0019 (`cpu/smm.cc`
only) therefore makes a guest-mode RSM restore the save state verbatim: no
CR0.PE/NE/PG forcing and no vmx-mode check_CR0 (the host-mode branch is
unchanged).  The VMENTER guest-state checks are then relaxed for that PE=0
restart state (`cpu/vmx.cc`: the CR0.FIXED0 rule drops PE/PG/NE, the x86-64
CR0.PG/CR4.PAE checks, the CS-type rule and the vmx-mode check_CR0 rule are
skipped while CR0.PE=0).  The three OHCI-USB arms (`phase0-usb`, `swap-forward`, `swap-reverse`) then boot
the same `out/release-efi/` shipped entry-time driver as the ATA arms.  On
silicon SMM/RSM is coherent; the patch is Bochs-only fidelity.

The job is gating with no `continue-on-error`: a failure fails the required
`rig` gate.  The arm timings on a green tip: phase0 ATA 25.4 s, phase0 USB
33.0 s, install 30.4 s, installed-boot 26.1 s, uninstall 29.3 s, FAT16 18.9 s,
FAT16 negative control 31.3 s.

**What a green `bootmenu-gpt` proves:** in Bochs 3.1 + SeaBIOS, with the
target board's PCI-VGA topology, a GPT disk with a FAT32 ESP boots this
project's chain without a USB stick, **through both transports** - the same
image as an ATA disk and as an OHCI USB disk.  The installer's own writes
reproduce the reference bytes and read back byte-identical; repair is a no-op
on an installed disk; **verify compares the ESP files' size and digest**, so a
same-size rewrite of `\EFI\BOOT\BOOTX64.EFI` is reported as
`HYPERVISOR BYPASSED` (not `healthy`) and repair restores it; the **shipped**
menu reports the same bypass itself and refuses to auto-boot that entry; the
**configuration file survives a power cycle** (write, reboot, restored),
`\EFIVAR.BIN` survives two cold resets through the runtime raw-ATA flush
(`NVF: flush ... raw=1`, `NVTEST: PROVEN`), and a deliberately broken file
falls back to the defaults; uninstall restores the code area; a FAT16 ESP is
refused.  The boot volume itself is listed (`volume 0 label=SSE42HV hd0p1`)
and the INT13 device reports `RW`, so the volume really came through the
read-write INT13 path.  This is a required `rig` job, so a green `rig` check
means this ran and passed.


The content comparison's cost is recorded in every `[V]` line
(`bytes=`, `tsc=`, `ms=`): measured in the local Bochs rig, a 1,216,768-byte
stream took 26,146,664 TSC ticks = 130 ms at the rig's 200 M ticks/s, i.e. the
same read cost as the install's own digest pass.  The negative-case tool is
`hw/install/patch_espfile.py`: it refuses any replacement whose size differs,
so this arm proves the **digest** (not the size) is what catches the break, and
the replacement bytes are generated from the image's own file.

**What it does not prove:** anything about the board, a real Windows ESP
(`MBR2GPT` or Windows setup), the native UEFI boot of an installed ESP (a
design consequence of the files the installer writes; the rig is legacy-BIOS
only - see "One ESP, two boot chains" in `hw/install/README.md`), a 4K-native
disk, or BitLocker (the rig's disk has none).  `README.md` §8 and
`hw/install/README.md` remain authoritative for the unverified list.

**The active-partition convention is not a gap.**  The legacy firmware loads
LBA 0, checks `0x55AA` and executes the MBR code; the "there must be an active
partition" rule is a rule of **MBR programs**, and stage 1 (which replaces that
program) does not look at the active flag - it parses the GPT and jumps to the
ESP's VBR.  UEFI firmware does scan partitions, but to build its own boot-option
list, which is a different mechanism and does not affect the legacy path.  The
only thing left is the trivial board-level requirement that the BIOS choose the
disk at all; that is a board observation, not a code defect.  The full
statement is in `hw/install/README.md`.

**The user-facing procedure** these arms underpin - install an OS in UEFI mode,
then write the chain onto its ESP with `A` and boot the disk without a stick -
is [`INSTALL_FLOW.md`](INSTALL_FLOW.md), which also states what this job does
not cover (a real Windows-created ESP, an OS installer running under the chain,
and real device hot-plug).

## Rescan vs backing-file swap: the `usbswap` experiment

`INSTALL_FLOW.md` section 2 carried an open question.  The menu's `R`/`Esc`
rescan used to re-run `OpenVolumes()` only - no `ConnectController`, no USB
re-enumeration - so the documented guidance was "attach both media at
power-on".  The install flow's "unplug the hypervisor stick, plug the
installer" step is the one case that guidance might be too pessimistic about:
the **device stays enumerated**, only its contents change.  If the rescan
re-read the file system, the menu would see the installer - and the "swap the
stick" step would work even though no hot-plug happened.

Bochs could not express that experiment: the bochsrc image path is read once,
and the UI is not scriptable.  Patch **0007** adds a remote-debugger command,
served by `bx_dbg_user_input_loop()` on the same channel the (`BX_DBG_REMOTE`)
probes already use:

```
usbswap <port> <host path>
```

and `BX_DBG_BREAK=<path>` (one appended byte = one break), because the guest
only reads debugger commands while the debugger owns the CPU.  The command
opens the new image, swaps it into an already-enumerated `usb_msd_device_c`,
rebuilds the `scsi_device_t` (media state, capacity) and leaves the USB
topology alone.  `hw/bochs/README.md` section 3 documents the syntax and the
caveat; `hw/bochs/probe_usbswap.py` is the probe.

### The rescan: two mechanisms, in this order

The first measurement (below) showed the shallow rescan re-read the block
device but kept serving the FAT driver's cached root directory.  The menu's
`R`/`Esc` (and the installer screen's `R`) now runs `DeepRescan()`:

1. **`ConnectAllDrivers()`** - `gBS->ConnectController(handle, NULL, NULL,
   TRUE)` on every handle in the handle database (one bounded pass, at most
   512 handles): what BDS does as "connect all".  This is the only half that
   can bind a driver to a device the firmware has not enumerated yet - a
   hot-plugged port, firmware permitting.
2. **`RemountVolumes()`** - `gBS->DisconnectController(volume, NULL, NULL)`
   then `gBS->ConnectController(volume, NULL, NULL, TRUE)` on every
   `SimpleFileSystem` handle.  `EnhancedFatDxe`'s `Stop()` frees the
   `FAT_VOLUME` it mounted (and the root directory it cached); `Start()`
   allocates a new one and reads the medium again.  This is the half that
   fixes same-device-new-contents - exactly the emulated swap.

The order is deliberate: connect-all first, because it is what can create new
block/partition/file-system handles; remount second, so every volume that
exists afterwards - new ones included - is re-read.  The other order would
remount the known volumes and then discover new devices still mounted from
their driver's own start, with a cache nobody invalidated.

Failure cases are explicit in the COM1 stream (one line per volume plus a
summary), and the probe asserts them:

* `DisconnectController` returning `EFI_ACCESS_DENIED` means a file handle is
  still open on that volume: the volume is left as it was, counted as
  `refused`, and named in the log - never reported as re-mounted.  Every file
  the menu opens is closed before the key loop (`EnumerateEntries()` calls
  `CloseVolumes()`), and the installer closes every file before returning to
  its screen, so the shipped path must log `refused=0`; the arm asserts it.
  Measured on DUET's edk2-stable201808 `EnhancedFatDxe`: with a file
  deliberately left open, `Stop()` answers `EFI_SUCCESS` and abandons the
  volume - `FatAbandonVolume()` marks the open file `EFI_MEDIA_CHANGED`, and
  the still-open handle's next `Read()` fails with `Media Changed` (the
  test-only `SSE42HV_BOOTMENU_RESCAN_PROOF` build measures exactly this).  The
  refusal path is handled and logged for firmware whose FAT driver refuses;
  the abandon path is why closing every handle first matters either way.
  Reproduce the proof: build the menu with
  `-ExtraDefines "-DSSE42HV_BOOTMENU_RESCAN_PROOF=1"`
  (`tools/build_bootmenu_local.ps1`), put it on a stick with `mk_bootusb.py`,
  and boot that stick with `probe_gptboot.py --usb --stop-on 'rescan-proof
  done'`.  Measured: `open=Success file=\EFI\BOOT\BOOTX64.EFI`,
  `with-open-handle disconnect=Success`, `leaked-read=Media changed`,
  `closed disconnect=Success connect=Success`, `reopened read=Success
  bytes=512`, `rescan-proof PASS`.
* `EFI_NOT_FOUND` from `DisconnectController` (nothing was managing the
  handle) is not an error: `ConnectController` is still asked to bind.
* Any other status, or a `ConnectController` that does not bring the volume
  back, is counted as `failed` and logged with both statuses; the volume drops
  out of the list instead of being shown as fresh.
* The boot volume is **not** exempt: the menu is already in memory, so
  re-mounting it is safe, and the forward arm proves a later `LoadImage()`
  still works by booting the swapped-in entry from the volume it just
  re-mounted.

The mechanism is named in the log so a regression is diagnosable:

```
SSE42HV-BOOTMENU: rescan connect-all handles=118 bound=8 already=0 nodriver=110 failed=0
SSE42HV-BOOTMENU: rescan remount 0 label=INSTALL hd0p1 disconnect=Success connect=Success
SSE42HV-BOOTMENU: rescan done volumes=1 remounted=1 refused=0 failed=0
```

### The arms and the measured result

**The arms** are added to `bootmenu-gpt` (they need the same SeaBIOS, the same
release-candidate bytes and the same `bochs-patched` artifact):

| arm | configuration | what it asserts |
|---|---|---|
| `swap-forward` | `stick-empty.img` (label `SSE42HV`, no root candidate: the shipped shape, `entries=0`) booted as an **OHCI USB disk**; the debugger swaps in `stick-payload.img` (label `INSTALL`, one `\shellx64.efi`) with the guest stopped; `r` is typed twice through `BX_KEYINJECT`, then Enter | `media replaced`; post-rescan label `INSTALL`; the post-rescan entry list **contains** `\shellx64.efi`; a clean `rescan connect-all` + `rescan remount ... disconnect=Success connect=Success` + `rescan done ... refused=0 failed=0`; the second rescan is identical; Enter **boots** that entry from the re-mounted volume (`SSE42HV-PROBE-PAYLOAD: started`).  Verdict `deep-rescan`. |
| `swap-reverse` | the two images exchanged, so the old medium has `\shellx64.efi` and the new one does not | `media replaced`; post-rescan label `SSE42HV`; the old `\shellx64.efi` entry is **gone** (the stale-entry bug); the same clean mechanism evidence.  Verdict `deep-rescan`. |

Both images are built by `mk_bootusb.py` to the **same geometry** (same size,
same partition start), so the only thing changing under the guest is content;
the arm checks that equality.  They embed the deferred-launch prod driver
(`-DeferredLaunch`) for the Bochs SMM/RSM reason given in "The GPT/ESP install
arm" above.

After the deep rescan (Windows host, release-candidate menu, profile
`core2_penryn_t9600`):

```
swap-forward: verdict=deep-rescan remounts=1 refused=0
              volumes_before=1 volumes_after=1 entries_before=0 entries_after=1
              changed=True booted=True  (wall 152.9 s)
  volume 0 label=SSE42HV hd0p1 bytes=268932096
  rescan remount 0 label=INSTALL hd0p1 disconnect=Success connect=Success
  volume 0 label=INSTALL hd0p1 bytes=268932096
  entry 1 volume=INSTALL hd0p1 path=\shellx64.efi what=UEFI Shell
  SSE42HV-PROBE-PAYLOAD: started (the boot menu started this image)
swap-reverse: verdict=deep-rescan remounts=1 refused=0
              volumes_before=1 volumes_after=1 entries_before=1 entries_after=0
              changed=True booted=False (wall 169.3 s)
  entry 1 volume=INSTALL hd0p1 path=\shellx64.efi what=UEFI Shell
  rescan remount 0 label=SSE42HV hd0p1 disconnect=Success connect=Success
  volume 0 label=SSE42HV hd0p1 bytes=268932096     (no entry)
```

The hosted `rig` `GPT/ESP install` job is green with both arms: `swap-forward`
**80.6 s** (`stop=booted-entry`) and `swap-reverse` **79.7 s**, and its public
annotations read

```
verdict=deep-rescan mechanism=connect-all+remount remounts=1 refused=0
volumes_before=1 volumes_after=1 entries_before=0 entries_after=1 changed=True booted=True
verdict=deep-rescan mechanism=connect-all+remount remounts=1 refused=0
volumes_before=1 volumes_after=1 entries_before=1 entries_after=0 changed=True booted=False
```

The **old expectation is now a failing test**: re-running the forward pair with
`--expect label-only` exits 1 with

```
measured 'deep-rescan' but this arm asserts 'label-only'
(label_updated=True entries_updated=True remount_ok=True remount_of_new_medium=True
 connect_all=True rescan_done=(1, 1, 0, 0) refused=0)
```

which is how the harness keeps the old stale-entry behaviour from coming back:
if a future change reverts the rescan to `OpenVolumes()` only, the verdict goes
back to `label-only` and the arm goes red saying so.

**The honest scope** - the part that must not be over-read:

* A remount fixes **same-device-new-contents**: the device stays enumerated and
  its backing contents change.  That is exactly the emulated swap, and the
  measured result above is about that.
* Picking up a **NEW device** additionally needs the firmware's USB stack to
  bind it after a connect.  `ConnectAllDrivers()` asks every driver binding,
  and the menu logs what it did, but `usbswap` does not disconnect/connect a
  USB device, so this experiment says nothing about whether the board's
  firmware re-enumerates a freshly plugged port.  That remains **unmeasured on
  the board**.
* The reliable path is still **attach both media at power-on**.  The deep
  rescan makes the "swap the stick's contents and press `R`" step work in the
  emulator; it does not make the product hot-plug capable, and the board may
  not even keep the port alive across the swap.

**What these arms do not say:**

* nothing about a **device** hot-plug (see above);
* nothing about a *different* firmware or a *newer* `EnhancedFatDxe`: the
  verdict is a property of the code in this image, which is why the arms assert
  it on every push rather than stating it in prose;
* nothing about the board: `bootmenu-gpt` is Bochs + SeaBIOS and an OHCI USB
  disk.

## What CI deliberately does not cover

* **Real hardware.** No board is attached to any runner.  The "Not verified"
  rows in `README.md` §8 (driver on the target board, S3 on silicon, a full
  Windows 11 installation, 65 nm Core 2 execution, NetBurst, the USB boot
  path) remain exactly as they are.  CI adds emulated evidence only.
* **Every boot-matrix cell is emulated.**  Including the release-candidate
  image cell: the image is the repository's own bytes, but the machine is
  Bochs + SeaBIOS, not the board.  A green `bootmenu-linux`/`bootmenu-winpe`
  cell does not say a USB stick made from the release boots a real machine.
* **Clover as a CI boot environment.**  The Clover legacy-BIOS chain exists as
  local rig work only (`hw/duet`, `hw/docs`); no CI job boots Clover, and this
  round did not add one (the release-candidate cell is the legacy-BIOS cell
  that matters).
* **S3 on silicon.**  The *cycle* is now a required gate in Bochs
  (`boot-ovmf-s3`, both wake branches, 2 vCPUs - `docs/S3_VTX_AP_RESUME.md`),
  but it is still emulated hardware, not the board.  The OS-level `linux-s3`
  arm now proves the same cycle with a real OS's own wake vector (and is
  required), but the board must still show that its firmware enters at the FACS
  waking vector, restores ACPI NVS without racing the patch, and leaves
  `IA32_FEATURE_CONTROL`/`VMX` usable after the resume POST.
* **A booted OS in the required gate.**  `verify` and `build` have no guest OS;
  `rig` does: it builds a real Linux guest from the pinned kernel.org tarball
  (GPL-2.0, never committed or redistributed), and `boot-linux-2cpu` plus
  `boot-linux-s3` are green and gating: they boot it to `/init` and through an
  S3 cycle; the x2APIC Linux boot and x2APIC+S3 arms are gating too.  A real
  Microsoft OS is
  only reached by the `winpe` arm (on the push path; see "The four-gate
  release"), which builds its WinPE image from
  the ADK at run time and deletes it with the job - no Microsoft payload is in
  the repository, in the Actions cache or in any artifact (see "The licence
  boundary" above).  A full Windows installation is still not covered anywhere.
* **The DUET/CSM firmware build.** The nine DUET patches are verified against
  `edk2-stable201808` on every push, and the `duet-fv` job in
  `build.yml` now rebuilds the firmware volume from source with Python 2.7,
  NASM 3.02 and the runner's v142 toolset, requiring it to equal the committed
  blob (gating).  The shipped DUET *image* (WinPE
  `BOOT.WIM`) is still out of scope; the FV rebuild is the part that matters
  for the firmware and for the PCI-VGA fix (patch 0007), and it is no longer an
  unverified local step.
* **A 2-vCPU launch in the required gate.**  `boot-linux-2cpu` boots the real
  Linux 6.10.14 guest on 2 vCPUs and is gating, and `boot-amd` runs the Turion
  model with 3 vCPUs.  `boot-linux-s3` is required too
  (`docs/S3_PI_16BIT_TRANSFER.md` section 7.8), and the x2APIC Linux boot and
  x2APIC+S3 arms are gating as well.
* **The board's own PCI *VGA* firmware.**  This was the repository's blind
  spot; the topology is now fixed and covered by the required
  `bootmenu-pcivga` job, but the option ROM there is Bochs's VGA BIOS, not the
  board's Intel G41 IGD VGA BIOS, so the board's own return path is still not
  observed.  DUET's `DuetPkg/BiosVideoThunkDxe` binds only to a PCI VGA handle
  and calls the VGA BIOS `INT 10h` through `AsmThunk16`, so the `slot1=pcivga`
  configuration is the only one that runs that return path - and it used to
  triple-fault in it.

  The fix is DUET patch `0007` (writes `0x0202` to the BIOS-video thunk's EFLAGS
  word before every `AsmThunk16`); the mechanism and evidence are in
  [`../hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](../hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md),
  and the dated build and CI records are in the history section.  `rig.yml` has
  the required `bootmenu-pcivga` job: it boots the release-candidate image with
  `pci: enabled=1, chipset=i440fx, slot1=pcivga`, checks the image's `EFILDR20`
  against `hw/blobs/SHA256SUMS`, and requires the menu/driver/KAT markers while
  forbidding `GUEST TRIPLE FAULT`.  The DUET firmware build is in `build.yml`
  `duet-fv`, which fails if a DUET source change stops reproducing the
  committed FV; the committed `Efildr20` remains the artefact the job tests.
  The ISA release gate (`usb-release`/`usb-payload`/`ata-release`/`two-drives`)
  remains the release coverage.

  **What the next board session should look for - no serial port needed.**
  The black screen after `WELCOME TO EFI WORLD!` is now **more likely this
  thunk fault than the USB/EHCI theory**, because the board's IGD is exactly
  the PCI-VGA topology that used to fault at BDS.  The two hypotheses are
  distinguishable by looking at the screen:

  * **reset loop** - the POST screen / `WELCOME TO EFI WORLD!` **reappears**
    and goes black again, repeatedly: that is **this thunk fault** (the triple
    fault resets through the chipset and the BIOS re-posts);
  * **frozen** - the banner stays up and nothing more happens, no re-post:
    that is **not** this fault and points at the USB path.

  The released image now carries patch 0007, so a board test with the rebuilt
  image should not reset-loop; if it still does, the VGA BIOS's return path
  differs in a way this rig cannot see, and the fault document's section 8
  records what remains unproven (the board's own IGD VGA BIOS was never
  observed).

## Limits and maintenance

* Timeouts: `verify` 10 min, `build` 20 min, `rig` 20 min per build job,
  15 min for the boot jobs (`boot-merom` 25 min because it runs two arms),
  `bootmenu-image` 30 min, `bootmenu-linux` 20 min;
  `winpe` 120 min because it runs **three** Windows boots (the two WinPE S3
  cells and the boot-menu cell; the ADK install and the boots are the slow
  parts; the budgets default to 50 min for each OVMF cell and 25 min for the
  boot-menu cell).  Expected warm-cache times are far below that.  A cold `rig`
  run has to build Bochs and OVMF once; a cold Bochs configure+make with the
  USB models measured **39 s** on the runner.  Both caches are keyed by the
  pinned upstream commits and the patch hashes; the Bochs key additionally
  carries the configure-line literal (`v5` today), which must be bumped when
  the configure line changes because `hashFiles()` does not cover the workflow
  file.  Later runs only rebuild the driver/launcher.
* No secrets are needed; `permissions: contents: read` is set on every
  workflow.
* The profile PCD table lives in `.github/scripts/build-profiles.ps1`; change
  it with `tools/build_hw.ps1`.
* The OVMF embedding patch is generated by `.github/scripts/prepare-ovmf.ps1`
  and applied to the pinned edk2 tree at run time; nothing is vendored.  The
  same script builds the Windows CLANGPDB firmware (default) and the Linux
  CLANGPDB firmware (`-Toolchain CLANGPDB -PythonCommand python3`); the
  GCCNOLTO option remains for compile-only checks.
* **A push to `master` queues, it does not cancel.**  The three gates set
  `cancel-in-progress: ${{ github.ref != 'refs/heads/master' }}`: a pull
  request is superseded (correct - the newer commit is the one under review),
  but a push to `master` waits for the run in flight.  Cancelling a
  multi-minute boot verification because a documentation commit landed
  discards exactly the result the gate exists to produce.  The `release`
  workflow is keyed by the commit for the same reason, and its `gate` job turns
  a repeat run of an already-published commit into a no-op.* `assert-rig.ps1` is one cross-platform script, not two copies: it uses only
  .NET file APIs and runs under `pwsh` on the Ubuntu runner as well as under
  Windows PowerShell.
* `tools/asm_abi_check.py` is the build-free ABI tripwire for the hand-written
  `.S` files; `docs/ASM_ABI.md` records the inventory and the failure modes.

## Running the same checks locally

```powershell
# verify (Linux or Git Bash)
python3 tools/kat_registration.py
python3 tools/kat_form_coverage.py
python3 .github/scripts/check_manifest.py
python3 .github/scripts/check_spdx.py
python3 tools/asm_abi_check.py

# build (Windows, after edksetup.bat Rebuild)
powershell -File .github/scripts/build-profiles.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-efi

# rig firmware (Windows, after BaseTools build; CLANGPDB is the default)
powershell -File .github/scripts/prepare-ovmf.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig
```

```sh
# rig firmware (Linux, after: make -C edk2/BaseTools && create edk2/Conf)
# CLANGPDB is the boot firmware; -Toolchain GCCNOLTO is compile-only
pwsh -File .github/scripts/prepare-ovmf.ps1 \
    -EdkRoot edk2 -RepoRoot . -OutDir out/ci-rig \
    -Toolchain CLANGPDB -PythonCommand python3 -Threads 4

# Bochs + the debugger channel (Linux)
cd Bochs && git -c core.autocrlf=false apply -p1 ../hw/bochs/patches/0001-*.patch
# ...then the configure line in hw/bochs/README.md section 5.2, make, and:
BX_DBG_REMOTE=1 ./bochs -q -debugger -f rig.bxrc &
python3 .github/scripts/dbg-channel-smoke.py --path /tmp/bochsdbg
```

`-DebugOnSerialPort` routes the firmware's own DEBUG output (DxeCore's
load/dispatch messages, BDS, SMM) to the serial port and raises the print
mask to include `DEBUG_LOAD` and `DEBUG_DISPATCH` (`0x800800C6`, which also
keeps the driver's one-shot milestone bit so those assertions still have their
lines; `-DebugPrintErrorLevel <hex>` overrides it).  The shipped variants keep
the default `0x80080040` (ERROR | the driver's milestone level | INFO), where
no firmware debug reaches the wire and the driver's COM2 log - including the
backend/KAT/VMX/launch milestones - is what the assertions parse.  That switch is what made
the loader failure in this file visible: without it, a kernel that never
booted looked exactly like a loader that never dispatched.

`README.md` §8 remains the authoritative list of what is and is not verified.
If a CI result ever appears to contradict it, the README is right and the CI
claim is wrong.

## The INT13 board probe

The P5G41T-M LX board run of the release image showed an empty boot-entry table and
the sentence `Only this menu's own loader is present`.  That sentence is the
`self-only` verdict, which requires a published `EFI_BLOCK_IO` handle and a
FAT32 volume with `\EFI\BOOT\BOOTX64.EFI` read through it, so the board's
INT13 enumeration had worked; the empty table lists boot entries (there is no
second loader) and `No media found` was a message that could not name its own
cause.  `docs/INT13_BOARD_PROBE.md` records the proof, the limits
(no hotplug, boot-services-only block I/O) and the new artefacts:

* `VOLDIAG` counts and per-`SimpleFileSystem` device path/`OpenVolume`
  status, on the status line, COM1 and the `[D]` media page;
* the `[D]` `BIOS INT13` page: `DL`, `AH=15h` type, `AH=41h` EDD,
  `AH=48h` sector count/size, `AH=08h` geometry, an LBA 0 read, and the
  readable-drive set before/after `AH=00h`/`11h`/`0Dh`/`15h` resets
  (only drives that were not readable are reset, so the boot volume is never
  disturbed);
* the empty-list text now says a newly plugged medium needs a **reboot** and
  that `R` only re-walks the drives the firmware already exposes.

The release probe requires `VOLDIAG handles: BlockIo=[1-9]` and
`VOLDIAG volumes opened=[1-9]`; the `bootmenu-pcivga` diagautotest arm
requires the `BIOS INT13` page and the before/after sets.

## The boot-menu feature arm

**Status: NOT in `rig.yml` yet - 7 of its 9 scenarios measured green and 2
open.**  The job is on branch `land/all-pending` (PR #9) and is documented below
so the work is not lost, but landing it in the required gate would make a
never-green job required: `release.yml` treats every job without
`continue-on-error: true` as gating, so every release would refuse for up to
160 minutes and then fail.

Measured on the current tree: `screens`,
`config`, `install`, `install-write`, `uninstall`, `verify-only` and
`install-badword` **pass**.  Two do not:

* `usb-kbd` - with `[U]` claimed on a machine whose only USB device is a
  keyboard, the menu logs `USB native result blocks 2->2 new_blocks=0
  volumes 1->1 entries=1` and `USB native FAILED - the native stack published no
  volume`; the keys that follow then reach the countdown instead of the screens
  (`[S]`/`[D]`/`[C]` never open, the timeout boots entry 1), and only 9 of the 12
  keys are delivered.  This is a firmware state machine to fix (or the fixture
  needs a USB mass-storage device so the claim publishes a volume), not a rig
  fault: the injected keys are visible in the same log as
  `timer reset ... by key scan=0x1` / `scan=0x2`.
* `vtx` - never reached, because the job stops at the first failing scenario.

Turn it on when those two are green, in the same commit that makes the job
required.

`rig.yml`'s `bootmenu-features` is designed as a **required** job.  It is the
first arm that drives the boot manager's own screens with keys and asserts what
each action did, instead of letting the 10 s timeout choose for it or booting a
test-only autotest build that bypasses the keyboard.

**How the keys reach the menu.**  Bochs patch 0003 tails a file named by
`BX_KEYINJECT` and types appended bytes into the guest.  The injection map is
letters (the emulator case-folds), digits, space, Enter, Tab, Backspace, Esc,
`+`/`-`, the cursor keys Up/Down/Left/Right/Home/End/PageUp/PageDown, and two
control bytes that select the delivery path (`0x01` = the device dispatcher,
i.e. a USB keyboard if one is attached; `0x02` = the 8042 directly).  The
probe spells them `\\U \\D \\L \\R \\H \\E \\P \\N`, `\\+`, `\\-`, `\\1`, `\\2`.
Patch 0003 also writes one `keyinject-route: key=... usb_handled=N` line per
key to stderr when `BX_KEYINJECT` is set and a removable keyboard is attached,
so a scenario can assert which path took each key.

**Why the menu is in text mode here.**  The menu paints a VBE/GOP graphical
menu when a graphics protocol exists and the 80x25 text console otherwise.
The graphical painter cannot be read from a headless run (no OCR), while the
text painter writes every row to ConOut, which is COM1.  The arm therefore uses
the legacy-only VGA topology (no `slot1=pcivga`, the same `pci:` line as
`bootmenu-gate`): the menu logs `gfx menu skipped - no GOP/VBE graphics mode`
and every row the operator would see is in the capture.  This is the menu's own
text, not a screenshot.

**Scenarios and what each asserts** (`hw/release/probe_menu_features.py`):

| scenario | keys | asserted outcome |
|---|---|---|
| `screens` | `s`, space Ã— pages, `d`, space Ã— pages, `r`, `c`, `3`, Enter, Enter | the **first** key proves the countdown reset (`timer reset to N s ... by key scan=0x0 char=0x73`); `[S]` opens and every page footer `Page k of N` and its `support line=` content is painted; `[D]` pages through **every** page the build reports (`diag screen page=k of=N`, 3 pages / 55 lines measured) and the page text carries `VOLDIAG: BlockIo=`, `VOLDIAG: blockio int13=`, the `same=` media comparison, `BIOS INT13 - live per-drive probe`, `USB CONTROLLERS - PCI config reads only` and the INT13 census/producer lines; `[R]` runs both halves and reports `rescan done ... refused=0 failed=0`, `entries=N after rescan`, `countdown armed after rescan`; `[C]` saves `Timeout=3` through `ConfigSave` (`config: saved ... timeout=3 default=`, `SAVED to \SSE42HV\BOOTMENU.CFG`); the final Enter starts the listed entry (`boot path=\shellx64.efi`) and the **payload's own** marker `SSE42HV-PROBE-PAYLOAD: started` appears.  The timeout path is forbidden, so the boot cannot be the timer's. |
| `config` | `c`, `3`, Enter on boot 1; nothing on boot 2 | the same medium is booted twice; boot 2 must print `config: loaded ... BOOTMENU.CFG (N bytes)` and `config: Timeout=3 s`, and the settings screen must open with `settings begin timeout=3`.  Persistence is asserted across a cold boot, not "a screen said saved". |
| `install` | `a`, `v`, `i` | `[A]` opens the read-only table (`begin (read-only scan)`, `disks=2`), names the boot disk as `not installable` and the GPT target as `stage 1 missing`, prints the write set (`Writes: 446 bytes at LBA 0, the ESP boot sector, four files`); `[V]` verifies the selected disk (`verify-only verdict=`, `contents bytes=`); `[I]` on the boot disk is **refused by name** and `install begin disk=` is forbidden.  The target image is then re-parsed off-line with `mkgptdisk.py --verify --require absent`, so a hidden write would fail the arm. |
| `install-write` | `a`, `\D`, `\U`, `\N`, `\P`, `\D`, `i`, `INSTALL`, Enter, space, `r` | the **operator write path**, driven only by keys.  Each cursor key is asserted against the on-screen `Selected : disk N` row in the capture *after* that key (the row repaints, so a whole-file match would pass on the first paint).  It then asserts the typed confirmation reached `install begin disk=1` (**never** `disk=0`, the stick), `install status=Success verified=1`, `detail=... 2 written ... read-back verified`, and the re-scan row `Verdict : healthy`.  After the guest is killed the target is re-parsed **offline**: stage 1 in LBA 0 equals the committed stage-1 bytes, the protective MBR table is unchanged, the ESP boot sector is this build's GPT VBR with `BPB_HiddSec == ESP StartLBA`, the four ESP files equal the stick's bytes (`\EFIVAR.BIN` keeps its pre-install bytes), the sector-0-33 and ESP-VBR backups equal the pre-install bytes, and `\SSE42HV\backup\files\{Sse42HvDxe.efi,BOOTX64.EFI}` hold the **target's** pre-install bytes - the fixture's target carries this build plus a trailing `STALE`, so a copy taken from the stick is a different hash and cannot pass. |
| `uninstall` | `a`, `\D`, `u`, `UNINSTALL`, Enter, space, `r` | `[U]` restores the pre-install bytes: `uninstall begin disk=1`, `uninstall status=Success verified=1`, `restored MBR yes`, `restored boot sector yes`, `restored files 2`, then `Verdict : stage 1 missing` on the re-scan.  Offline: the MBR code area is zeroes again, the table/VBR/four files equal the pristine input, and `mkgptdisk.py --verify --require absent` passes. |
| `verify-only` | `a`, `\D`, `v` | `[V]` verifies the selected disk (`verify-only disk=1`, `contents bytes=N ... compared=1 differ=0`), prints `VERIFY ONLY (no write was performed)`, and no `install begin`/`uninstall begin` appears.  Offline: the whole target image's sha256 is unchanged (the workflow re-checks it with `sha256sum`, and `mkgptdisk --require absent`). |
| `install-badword` | `a`, `\D`, `i`, `INSTALLX`, Enter, Esc | the guard rejects the word it did not ask for (`confirmation word did not match`), `install begin` is **forbidden**, `confirmation cancelled` records the cancel.  Offline: the whole image sha256 is unchanged and `mkgptdisk --require absent` passes - the must-fail case proves the guard works rather than merely existing. |
| `usb-kbd` | `u`, `y` (8042, opens the depex gate), then `\1`, `\D`, `\U`, `s`, space x pages, `d`, space x pages, `c`, `3`, Enter, Enter | the same menu driven through **`UsbKbDxe` -> `ConSplitter`** instead of the 8042.  The menu's own key trace names the scan code it received (`timer reset ... by key scan=0x2 char=0x0` for Down, `0x1` for Up); `[S]` pages, `[D]` pages, `[C]` saves `Timeout=3`; Enter starts the payload (`SSE42HV-PROBE-PAYLOAD: started`) and the timeout path is forbidden.  The routing record must show `usb_handled=1` for every key after the switch and **zero** `usb_handled=0`, and the emulator log must show the `USB/PS2 Keyboard` device. |
| `vtx` | `v` | `[V]` evaluates a decision and refuses without an offer (`requested without an offer: HYPERVISOR_ACTIVE`, or `screen begin decision=`), and `vtx-enable: WRITE byte` / `COLD RESET now` are forbidden.  The write/read-back/revert/cold-reset NVRAM flow stays with the required `bootmenu-vtx` arm, which needs a synthetic ROM offer. |

Every probe records `keys_sent` and fails if fewer keys were typed than the
scenario sends, so a firmware that silently ignores injection cannot pass by
asserting only what it painted itself.

**The operator write path, and why it needed a cursor key.**  The install
screen's selection starts at disk 0 and moves only on
Up/Down/PageUp/PageDown (`ShowInstall` in `Sse42HvBootMenu.c`; `+`/`-` are the
*main menu's* selection aliases, not the install table's).  On the CI fixture
disk 0 is the boot stick, which the installer correctly refuses to write, so
before patch 0003 carried cursor keys the keyboard-driven arm could only prove
the table, the verify and the **refusal**.  Patch 0003 now injects the cursor
keys, and `install-write` types the operator's real sequence.  It does not
replace the required `bootmenu-gpt` arm: that one calls the same `InstallApply`
through the test-only entry point and covers the repair and content-mismatch
variants.  The two are complementary - one proves the engine, the other proves
the operator path.

**Backup semantics: the target's bytes.**  `BackupBeforeWrite()` copies each
file it is about to replace from the **target's** own volume (still write-once;
a target without the file still gets no backup).  It must not copy from the
volume the menu booted from (the stick): on a disk that already boots Windows,
`\EFI\BOOT\BOOTX64.EFI` there is the Windows Boot Manager, so the backup would
hold *this project's* menu and `[U]` would put our loader back instead of the
file the install displaced - an uninstall that undoes nothing.  The arm asserts
`backup == the target's pre-install bytes`, which the fixture makes
distinguishable (its target files are this build plus a trailing `STALE`); a
regression back to copying from the boot volume fails the same two assertions.

**The USB keyboard.**  `usb-kbd` is the only arm that does not use the 8042 for
the menu keys.  Bochs' `usb_kbd` model registers itself with the device
dispatcher as the removable keyboard, so a key injected after `\1` is consumed
by the USB HID model and never reaches the 8042.  The guest side is therefore
`UsbKbDxe` -> `ConSplitter` -> the menu's `WaitForKey` loop.  Three independent
things are asserted: the menu *acts* on the keys (support/diag/settings/Enter),
the menu's own key trace names the received scan code, and the emulator's
`keyinject-route:` record says `usb_handled=1` for every key after the switch.
The 8042 is still used for the two keys that open `[U]`, because the native USB
stack - `UsbKbDxe` included - is `[Depex]`-gated on the policy protocol that
`[U]` installs (`hw/duet/patches/0010`, `hw/duet/README.md`).  That is a
property of the shipped image, not a test shortcut, and the arm says so.

**Failure evidence for this arm.**  Two runs:

* **It caught a real defect.**  `[D]`'s page builder emitted an 84-column row
  (`diag line too long (84 > 79)`) on the shipped profile: the INT13 skip
  message did not fit `MENU_COLS`.  The arm's `no 'diag line too long' row`
  forbid went red on the release-candidate image.  The row was shortened
  (`Sse42HvInt13Probe.c`, `skipped: no INT13 driver (no BIOS disk view)`), and
  the assertion stays - the next overlong row fails the gate.
* **It goes red when the menu cannot reach the screen under test.**  Booting a
  menu stick with **no** payload entry (`mk_bootusb.py` without `--extra`)
  makes the menu halt at `no bootable media`; the probe never sees `menu ready`
  and the scenario fails with `menu: no 'menu ready' marker within Ns`, not
  with a pass.  An earlier probe revision that evaluated rows before Bochs
  flushed COM1 also failed, which is why every assertion in the probe is
  evaluated against the **final** capture after the emulator exits.

**Failure evidence for the operator write path and the USB arm.**

* **The cursor key was the stated blocker, and the arm proves it.**  With a
  Bochs whose patch 0003 has no cursor mapping (the build that existed before
  this change), `install-write` fails on the very first key:
  `Down moves the selection to disk 1: the screen never repainted 'Selected :
  disk 1' after the key`.  The scenario stops there (`finish_now`, so nothing
  is typed at a confirmation), and the offline re-parse reports stage 1
  zeroes, the unchanged ESP boot sector and no backup: the destructive path
  really was unreachable without the key.
* **The USB arm fails when the USB keyboard is absent.**  The same scenario
  with `usb_kbd` not attached still drives the whole menu - the keys fall
  through to the 8042 - and fails on exactly the two routing assertions:
  `the emulated USB keyboard is attached to the UHCI controller [bochs-log]:
  missing /USB/PS2 Keyboard/` and `OFFLINE the emulator routed every key after
  the switch to the USB keyboard (usb_handled=1 lines=0)`.  That the menu still
  works is the reason the routing assertion exists: without it an 8042 run
  would look exactly like a USB run.
* **The must-fail confirmation case.**  `install-badword` is green with the
  guard and the whole-image sha256 unchanged; the identical flow with the
  accepted word is `install-write`, which writes.  The only difference is
  whether `install begin` appears, so a guard that accepted the wrong word
  turns this arm red on `install begin` and on the offline sha256.

**Measured cost, local, QEMU-free Bochs 3.1, 300 MIPS, text console.**
`screens` 75 s, `install` 44 s, `vtx` 37 s, `config` 83 s (two boots).  The CI
job runs at 400 MIPS and allows 600 s per boot.

**Measured cost of the operator and USB arms (400 MIPS, this host under
load).**  `install-write` 102 s, `uninstall` 161 s, `verify-only`
98 s, `install-badword` 97 s, `usb-kbd` 84 s, all green.  The job allows 900 s
per boot for these because the install itself reads and writes ~1.2 MiB and
re-digests it for the read-back.

## The four-gate release

`release.yml` requires the **four** per-push gates for the same commit:
`verify`, `build`, `rig` (which includes `bootmenu-gpt`, `bootmenu-gate`,
`bootmenu-vtx`, `boot-ovmf-s3` and `boot-linux-2cpu`) and `winpe`.  The gate still reads each run's **jobs** and requires `success` from
the required ones only; a job is non-gating only if its YAML says
`continue-on-error: true` or its name says EXPERIMENTAL.  A missing, red or
still-running required job refuses the release; the wait bound is 280 attempts
(about 2 h 20 min) because the Windows-guest arm is the long pole.

`winpe.yml` therefore also runs on **push to master** (nightly and
`workflow_dispatch` stay).  A nightly-only arm cannot gate a release that names
a newer commit; running it on the push puts it in parallel with the other three
gates and the release waits for it.  **What each Windows cell gates.**  The OVMF cell's gate is stages 1-4 when the workflow passes
`-RequireLoader -RequireConsole` (the job does): driver KAT, BDS -> Windows
Boot Manager, the Windows OS loader's `ExitBootServices`, and the WinPE console
on the corrected framebuffer with the guest's disk marker.  A red WinPE
*console* on that cell blocks a release.  The boot-menu cell asserts the
boot-menu chain on the release-candidate image: the menu markers, the handoff
(`exit-summary why=ebs`) and the guest's own disk marker (`WINPE-CONSOLE-...`
in `WINPE-MARK.TXT`), i.e. WinPE user mode reached past the handoff on the
legacy DUET chain.  Its framebuffer console frame is evidence only (the chain
has no GOP framebuffer, so the 1280x800 frame score cannot be met there).  The
separate `REQUIRE_BOOTMENU_CONSOLE` dispatch input stays gone; `REQUIRE_CONSOLE`
governs the OVMF cell's stage 4.  The boot-menu cell's gate on the
release-candidate image is the menu chain, the handoff and the guest marker.

**Image sourcing is unchanged and still legal.**  The Linux guest is built from
the pinned kernel.org tarball `v6.10.14` (SHA256 in `rig.yml`) with a config
fragment; Linux is GPL-2.0-only, redistributable, and the built `bzImage`/
`initramfs` live only in the Actions cache keyed by tag+fragment+script.  The
Windows guest caches **only** the two public Microsoft ADK installer
bootstrappers (`adksetup.exe`, `adkwinpesetup.exe`, ~2 MB each); `copype` and
the DISM injection build the media on the runner, the BOOT.WIM/disk image are
deleted before the job ends, and the upload step names six text files and fails
if any `*.wim`/`*.img`/`*.iso` exists.  Nothing derived from Microsoft's payload
is committed, cached, uploaded or encrypted.


## History of the gates (dated records)

These sections are the dated record of how the gates got to their
current state.  They are kept because several carry the counterfactual
AGENTS.md section 4 requires (the failing run, not just the passing one);
the current state is above and in the sections below.

### 2026-12-09: the release unblock - the Linux arm's screen

The `release` run **48323377239** was red at its gate: `verify` and `build`
were green, `rig` was red on one gating job, `boot-linux-2cpu` step 11
("Convert the framebuffer capture, and assert it is not a flat frame"; `rig`
run **48311132498**, job `148332809471`), so nothing was published.  The
release was blocked by a **test-harness/emulator defect, not by the driver or
the guest**: the Linux kernel booted to `/init`, fbcon was up, and the capture
hook was reading the adapter correctly, but the emulated ACPI host-bridge
window told Linux to move the VGA BAR away from the address the firmware had
published in `screen_info`.  The kernel then painted into an address nothing
decoded, and the adapter's window still contained the firmware's TianoCore
splash - which is what the capture asserted against.

This batch fixes the cause, and makes the assertion specific rather than weaker
(nothing is deleted, relaxed or made non-gating):

* **Bochs patch `0015`** rewrites the PCI0 `_CRS` 32-bit window in the
  generated DSDT to the aperture OVMF actually uses for the configured RAM
  (`0x80000000` at 1 GB, `0xC0000000` at 3 GB, unchanged), using the same
  power-of-two rule as `PlatformQemuUc32BaseInitialization`, and repairs the
  DSDT checksum.  The full measured cause, the guest log lines and both
  directions are below in "The actual cause was the emulated ACPI window".
* **The arm's screen assertion is now a content assertion.**  `run-rig.sh`
  snapshots the pre-console firmware frame; step 11 requires the final frame
  to contain the kernel's console text below the fbcon logo, requires the
  pre-console frame not to, and requires the two to differ.  `assert-rig.ps1`
  also forbids the kernel's VGA-BAR re-assignment and the adapter's window
  move, and requires the patch-0015 log line.  Nothing was deleted, weakened
  or made non-gating: `boot-linux-2cpu` remains a required job and `release`
  still refuses anything but three green gates on the same commit.

**Measured outcome.**  `release` run **48332428067** is green and published
`usb-2026.12.09-a555ded` with nine assets; `verify`, `build` and `rig` are green
for `a555ded`.  The red release gate **48323377239** above is history, not the
current state.  The three experimental arm groups stay red under
`continue-on-error` and are not part of the required gate.

The local reproduction (Windows build of the pinned baseline + all fifteen
patches, same OVMF firmware, kernel container and `guest-normal.bin` as the
arm) is the measured evidence in the section below; the hosted run that
carries this commit is the `rig` run in the workflow history, and the
`release` run that follows it is the one that can publish.


### 2026-12-09: the USB and wiki gates (fixed at 071d015)

At commit **`240d005`** the required gates were **not** all green:

* `build` was green (run **48290851006**);
* `verify` was red on the wiki-publish check: `docs/wiki/Tools.md` had changed
  without a republish (`verify` run **48290850743**, step 11);
* `rig` was red on `bootmenu-gpt`'s deep-rescan arms with
  `usbswap: ohci port 1: a bulk transfer is in flight; retry when the guest is
  idle`, reproduced on the rerun (`rig` run **48290850820**, attempt 2, job
  `148278154922`);
* the `release` gate therefore failed at its first step ("the three CI gates
  must be green for the same commit", run **48299472526**) and published
  nothing.

This batch fixes both causes in the harness, not in the arm:

* **Bochs patch 0014** makes `usbswap` queue the request instead of failing
  when a bulk transfer is in flight; the deferred packet's DMA buffer lives in
  the SCSI device a swap would destroy, and the debugger owns the CPU so the
  seek timer that would finish it cannot fire.  `probe_usbswap.py` resumes the
  guest, waits for the menu's bypass scan (`bypass check`), breaks again and
  retries, bounded (`--usbswap-retries`, default 8), recording every attempt in
  `RESULT_*.json`.  The arm still requires the swap and the `deep-rescan`
  verdict; it does not skip or weaken either.
* **The wiki sources were refreshed and republished** from the same tree
  (`tools/wiki_publish.py --push`), so the live wiki is the byte-exact render of
  `docs/wiki/` again.

The measured result at commit **`071d015`** (the first batch carrying patch 0014
and the republished wiki) is:

| gate | run | result |
|---|---|---|
| `verify` | **48311132535** | **green** - the then-14-patch series applies, the wiki check passes, all analyser/extractor/fixture jobs pass |
| `build` | **48311132297** | **green** - five profiles and the DUET volume |
| `rig` | **48311132498** | **red**, and **not** on the swap arms: `bootmenu-gpt` step 8 (deep rescan) is green; the only failure is the gating `boot-linux-2cpu` arm, step 11 "Convert the framebuffer capture, and assert it is not a flat frame" (job `148332809471`) |
| `release` | **48316322826** | refused at the gate: `rig` was red for the same commit; nothing published |

The `usbswap` failure is therefore fixed and measured (the deep-rescan step ran
2 min 21 s and passed), and the wiki gate is fixed.  The **release gate was
then blocked by the `boot-linux-2cpu` framebuffer capture** - a separate,
pre-existing failure that this batch fixes at its measured cause (patch 0015,
top of this page).  The arm was **not** made non-gating and the release gate
was **not** relaxed; the arm stays required and the release still refuses
anything but three green gates on the same commit.

Nothing in this section changes the rule that a green check is emulated
evidence, never a board result.


### 2026-12-08: the Linux guest boots

**The Linux guest boots.**  Run **48081617616** (commit `fd871d9`) is the first
hosted run in which the real 6.10.14 kernel booted under VMX to `/init`: the
kernel accepted the loader's `boot_params`, printed its own `RAMDISK:` line,
unpacked the initramfs, brought 2 CPUs up, ran `/init`, and the guest printed
`GUEST: DONE`.  `linux-2cpu` is green and gating as of that run.  The fix that
unblocked it, and the `0x1000004D` red herring the earlier traces ended on, are
below in "The Linux guest booted: `linux-2cpu` is green and gating".
`linux-s3` joined it on 2026-12-12; the x2APIC arm is still
EXPERIMENTAL/`continue-on-error`.


### 2026-12-07: the BMI2 cascade, the observable handoff, and the first boot matrix

**The silence is now explained, and it was never the hypervisor or the
loader.**  Run **47889048264** (commit `3032dd0`) ran the rig firmware with the
bounded post-`ExitBootServices` handoff trace enabled, so COM2 has one line per
VM exit with the guest RIP.  It shows the kernel executing the entry, the CR3
switch, `reset_early_page_tables`, `__early_make_pgtable` (the early `#PF` for
`__va(boot_params)` being handled, i.e. `copy_bootdata` completing),
`load_ucode_bsp` - and then `#UD` at `cgroup_init_subsys+0xca`, whose bytes are
`C4 E2 79 F7 D2` (**SHLX**), followed by `#UD` inside `vsnprintf+0xa9`
(`C4 E2 42 F7 ..`, **SARX**), the printk path the `#UD` handler itself uses,
until the exception frames exhaust the stack.  Both are **BMI2** instructions,
and the guest CPU (`core2_penryn_t9600`) has no BMI2.  The CI kernel contained
them because `CONFIG_GENERIC_CPU=y` (the defconfig default) does not pin
`-march`, so the kernel was built for the runner compiler's default target -
x86-64-v3 on the image's GCC 15.2.  Fixed in `27a2ddc`: `CONFIG_MCORE2=y`
(`-march=core2`, which is also the truthful description of the target this
project is validated on), a build-time check that `CONFIG_MCORE2` survived the
merge, a disassembly check that rejects a `vmlinux` containing any BMI2
mnemonic, and `-march=core2` for the guest init as well.  **Measured after the
fix** (run **47897605161**, job `build Linux 6.10.14 guest`): the kernel builds
with `CONFIG_MCORE2=y`, `CONFIG_GENERIC_CPU` unset, and the scoped disassembly
check passes - `cgroup_init_subsys` and `vsnprintf`, the two functions that
raised `#UD`, contain no BMI2 instruction in the new `vmlinux`
(sha256 in that run's artifact).  **Not yet observed:** the kernel reaching
`Linux version`/`/init`.  That run's boot arms were *skipped* because its
`ovmf` job failed on an unrelated, concurrently pushed change (a new `diag`
firmware variant whose build reports "SelfTest is absent from the EDK II build
log"), so the arms did not execute; a later run has to boot it.  A local
attempt (the same MCORE2 container on the Windows rig, 420 s) did not even
reach the loader, so it proves nothing either way and is not cited.

**New in this round: the Linux handoff is observable end to end, and the
open item is now named precisely.**  Three things changed in run
**47883925461** (commit `4ded1f0`):

1. the loader programs `EFER` itself before `ExitBootServices` (SCE, plus NXE
   when the CPU has NX), so a *raw vmlinux* handoff no longer starts with
   `EFER.NXE=0` - the bzImage path never had that problem because its
   decompressor sets NXE natively.  The driver now logs
   `guest EFER=0xD01` at the MSR-load setup and the kernel's first `mov cr3`
   runs with `efer=0xD01`, and the kernel's own `Setup EFER` write is skipped
   (`cmpl %edx,%eax; je`), so the handoff no longer depends on the
   hypervisor's EFER emulation.  Measured in the boot-menu arm's COM2.
2. the loader prints the whole handoff description on COM1 before the jump:
   `cmd_line_ptr` and the command-line bytes (`earlyprintk=serial,ttyS0,115200
   ...`), `initrd` image/size (passed in `boot_params`, no `initrd=` needed),
   `acpi_rsdp`, all e820 entries with base/len/type (35 from DUET's EFI map,
   96 from OVMF's - the zero page holds 128), and `screen_info`.
3. the guest kernel builds a framebuffer console and `screen_info` is filled
   (see "The boot matrix" for what that measured).

**New in the previous round: the boot matrix.**  Two cells that had never been tested
now have jobs: the **release-candidate boot image itself as the boot medium**
with a Linux payload (`rig.yml` `bootmenu-image` + `bootmenu-linux`, per push)
and with a WinPE payload (`winpe.yml` `bootmenu-winpe`; nightly at the time,
now on the push path with the rest of `winpe.yml`).  First
results: the image builds and the Linux cell's *ordering* half passed in run
**47861236365** (the menu enumerated the second disk, started the loader, and
the driver's `exit-summary why=ebs` proves the deferred VMLAUNCH fired inside
its `ExitBootServices`); the **kernel** half is red - the real 6.10.14 kernel
was entered but printed nothing and did not reach `/init`.  The WinPE cell was
dispatched as run **47861373511**.  Both are EXPERIMENTAL; the matrix's
"current status" column is the record.

These are real runs on the hosted runners, not a design description.  The
first green run was at **`5bb540c`** (PR #1, `ci/workflows`).  The branch was
then rebased onto `master` and carries the correctness fixes this rig and the
N-3/N-4 audits exposed (the CPUID.0BH core-shift derivation, the TSC
calibration and the deferred-gate fail-stop).  The rebased code tip
**`84544ed`** re-ran all three gates green:

| gate | runner | status | evidence |
|---|---|---|---|
| `verify` | `ubuntu-latest` | **green** | run **47748520692** (push run 47748514148): the then-current five-patch Bochs series applied to the pinned baseline, the ASM ABI audit passes, manifest/KAT-registration/SPDX/whitespace pass |
| `build` | `windows-2022` | **green** | run **47748520689**: all five profiles (`prod`, `lin`, `diag`, `x2`, `s3test`) compile warning-free |
| `rig` | `ubuntu-latest` | **green** | run **47748520741**: Bochs (configure/make + POSIX channel smoke test) and OVMF (CLANGPDB) build, the driver boots, and the assertion passes: `RIG ASSERTION: PASS - KAT 173/0, driver entry path, deferred VMLAUNCH, guest CPUID under VMX, no crash markers`.  The verbose guest self-test now runs in VMX non-root and the rig requires its `=== GUEST SELF-TEST PASSED: 15 passed, 0 failed ===` line |

The merge to `master` is the same tree (the only delta is the documentation
edit you are reading); the master push re-ran the three workflows and their
run IDs are in the workflow history for the merge commit.


### The first green rig run, in numbers

Run 47741223648 (workflow `rig`, PR #1), total **3 min 09 s**:

| job | time | result |
|---|---|---|
| `build Bochs 3.1 + 19 patches` | 15 s (warm cache) | baseline + nineteen patches applied, `configure && make`, POSIX channel smoke test passes |
| `build rig OVMF` | 2 min 15 s | OVMF built from the pinned edk2 with `Sse42HvDxe` and the CI launcher in `[FV.DXEFV]` |
| `boot in Bochs and assert` | 49 s | headless boot, assertion PASS |

Observed boot evidence:

* `[KAT] === Summary: 171 passed, 0 failed ===` (static floor 167 at that time;
  the current tree measures 269 with a floor of 265 - see "The KAT total"
  below - and the assertion checks the floor plus the measured value, never a
  pinned figure);
* `[Sse42Hv] detected 1 logical CPU(s)`, `initialising VMX...`,
  `launching BSP guest (VMLAUNCH, deferred)...`, `ExitBootServices: host
  state is in reserved memory - VM-exits remain fully operational`, with
  `exit-summary why=ebs ... cpu-exits 0=59`;
* the launcher on COM1: DXE entry, ReadyToBoot armed, the deferred timer
  handoff, `ExitBootServices returned`, and
  `guest CPUID.40000000H eax=0x0000000040000001 ebx=0x0000000034657353
  ecx=0x0000000044764832 edx=0x0000000000006578` (`Sse42HvDxe`) followed by
  `guest workload done`;
* no launch-gate refusal, VM-entry failure, triple fault or `>>PANIC<<`.

The channel smoke client printed:

```
channel: /tmp/bochsdbg (Unix socket)
controller 1: first prompt b'<bochs:0> '
controller 2: first prompt  b'<bochs:0> '
CHANNEL SMOKE: PASS - re-accept-per-command works and the framing is identical on this platform
```


### How it got there (and what changed on the way)

1. **Windows was red before boot.**  `windows-2022` ships VS2022 14.44 while
   the project pins VS2019 14.29; the 32-bit `GenFfs.exe` built by VS2022
   crashes with `0xC0000005`.  Building host tools 64-bit is blocked by
   `VfrCompile`'s Pccts/antlr.  The rig moved to `ubuntu-latest`.
2. **The debugger channel was Win32-only.**  Patch 0001 was made portable
   (Win32 named pipe / POSIX Unix socket, same protocol); the Bochs job
   proves it over the Unix socket on every run.
3. **The driver's assembly ABI was file-name-selected.**  `hw/vmx/VmxAsmAbi.h` now
   chooses MS x64 vs System V from the toolchain, with an `#error` for an
   unknown toolchain; this exposed and fixed C callees that were missing
   `EFIAPI` and two PIE-unsafe symbol stores.
4. **The GCC OVMF build compiles and links** - that run is the driver's GCC
   compile proof - **but its PEI/SEC exception path reset-loops in Bochs**
   (exception 14 at the handler stack, `DT_TEXTREL` in the link log).  The
   rig firmware is therefore **CLANGPDB**, the toolchain every historical rig
   used; lld-link emits the PE directly.
5. **The launcher's ReadyToBoot callback was starving the driver's, and then its
   timer never fired.**  EDK II signals event notifications LIFO, so a
   later-registered callback runs first; calling `ExitBootServices` there
   skipped the driver's ACPI/S3 pass and the launch gate refused.  The launcher
   moved the handoff to a 10 ms timer - and on the AMD rig that timer never
   signaled: a 100 ms `TPL_CALLBACK` heartbeat timer armed in the launcher's
   entry point logged **zero** notifications over the whole boot, and BDS ends
   in `PlatformBootManagerUnableToBoot()`'s `gBS->WaitForEvent(ConIn)` loop,
   which never unwinds the TPL.  The launcher now drains the notifications
   still queued behind it (`RaiseTPL(TPL_HIGH_LEVEL)` then
   `RestoreTPL(TPL_APPLICATION)`, which runs the driver's callback) and calls
   `ExitBootServices` **directly from the ReadyToBoot notification** - no
   timer, no dependence on a tick arriving after BDS stops unwinding.
6. **The verbose guest self-test runs (and passes) in the rig firmware.**  It
   used to be disabled because its CPUID.0BH.1 check hard-coded `EAX == 4`,
   while the driver correctly returns the core shift (0 for the single-vCPU
   rig); the failure then led into XSAVE instruction checks and a `#UD` before
   the launcher.  The driver now derives the expected shift and count from the
   vCPU set it publishes (`CpuidPlatformCoreShift/CoreCount`), the KAT pins the
   derivation for 1, 2 and 4 vCPUs, and the rig firmware leaves
   `PcdSse42HvVerbose` at its default TRUE.  The rig asserts the guest
   self-test's `=== GUEST SELF-TEST PASSED` line together with the KAT, the
   driver entry path, the deferred VMLAUNCH and the launcher's guest CPUID
   workload.

**No CI result says anything about real hardware.**  A green `rig` check
proves the driver compiles, boots and hands off under emulation with this
Bochs/OVMF pair; it is not a board result, not an S3 result and not an OS
boot result.

### WinPE S3 and the virtio-gpu work (dated development log, moved from the body)

These are the dated records of the WinPE S3 cells and the virtio-gpu work; the
current state is in "The WinPE S3 cells" above.

**Measured state at the time of writing (2026-12-16, before the early-copy
restructure).**

* *WinPE S3 / VT-x:* run **49842423562** (`core2_penryn_t9600`, 2 vCPU,
  3072 MB, commit `3fcf210`) passed stages 1-4 (KAT, BDS -> Windows Boot
  Manager, the Windows loader's `ExitBootServices`, console + marker,
  `NPROC=2`) and its journal carries the five markers; `console_vtx2.png` shows
  the ladder's `[diag]` lines and `VGPU-S3-BEFORE` -> `sleep returned rc=0` ->
  `VGPU-S3-AFTER rc=0`.  That run predates the stage-5 gate.  The first gated
  run is **49913034330** (commit `dc623d3`, 2026-12-16): the VT-x cell passes
  all five stages, including the five-marker journal (`-RequireS3`); the
  `console_vtx2.png` capture shows the WinPE console, and the assertion
  reports `NPROC=2` and the complete journal.
* *WinPE S3 / AMD-V:* **not yet passed.**  Runs **49817971549** and
  **49842423562** died at driver entry - `#VMEXIT SHUTDOWN (0x7F)` at
  `rip=0xBFB4F01C`, `cr3=0xBFB52000`, `cr0=0x80000011` - because the guest's
  PAE tables did not map the block's 1-GiB window (`PDPT[0]` only; block
  `0xBFB48000` is window 2).  The fix is in `hw/svm/Svm.c` and is **CI-verified
  in run 49913034330**: the identity map PASSes and the guest reaches
  `ExitBootServices` (`SVM: ExitBootServices handoff`, `SVM: launch guest's
  first #VMEXIT code=0x72`, `MADT enabled=2 of 2`).  In that same run the
  required cell is **red at stages 4-5**: after the kernel starts, the BSP
  executes `int3` at `nt!RtlpBreakWithStatusInstruction` (resolved against the
  26100.1 PDB; the CI image is 26100.9457), the IDT gate is reported invalid
  and the guest triple-faults (`#VMEXIT SHUTDOWN 0x7F`, `rip=0xFFFFF8057BE88AD0`,
  `cr3=0x1AD000`, `cr0=0x80050033`; 284 `RDMSR EFER` exits precede it); the
  host SHUTDOWN handler then #GPs at `0x9D008` (the S3-SVM wake page error
  code 0x38, run as 64-bit code).  Root cause, counterfactual, guard and local
  evidence: `docs/SVM_IDENTITY_MAP_PDPT.md`.  The cell stays required.

**2026-12-18: the single-image early copy, the WinPE layout boundary, and the
two AMD-V defects that kept the WinPE AMD-V cell red (the paging provider and
the NMI doorbell).**

* **One image, copied at the first instruction of entry.**  Commit `13339be`
  makes the copy at the very start of `Sse42HvDxeEntry`
  (`VmxHostRelocateSelfEarly`: allocate `EfiReservedMemoryType` below 4 GiB,
  CopyMem the whole image, apply the PE/COFF base relocations, jump to the
  copied entry point).  The CPU gate, KATs, protocol installs, event
  registrations, AP bring-up, the deferred launch and every VM exit run from
  the copy; the original image is never executed again.  Commit `adcf029`
  removed the dead late-copy/relocation fallback from
  `VmxHostPrepare()`/`SvmHostPrepare()`: both now refuse to prepare without the
  early copy.  `docs/wiki/Architecture.md` §4 and `README.md` §4.3 describe the
  model; the copy-sync publish sites and the `mCopySyncFields[]` manifest are
  identity operations kept as a record of the fields the launch depends on
  (`SvmHostSyncScalar()`/`SvmHostCheckCopySync()` now compare one image with
  itself).  The remaining two-image comments in `hw/svm/` were rewritten for
  the single-image model in commit `8c1df88`.

* **The WinPE VT-x layout boundary (`SizeOfImage` 0x127000).**  Run
  **50310364969** (commit `13339be`) failed the required VT-x cell in both
  attempts: the WinPE-arm driver image had `SizeOfImage` `0x127000`, the copy
  landed at `0xBEACE000` (original image `0xBEBF5000..`), and stage 4 failed
  (0.1% desktop, 0 text rows, no marker, no journal) with the guest's broadcast
  NMI at the end of COM2 (`root NMI delivered to cpu1 ... rip=0xBEAD0ADF` in
  attempt 1, `...rip=0xBEADC1E7` in attempt 2; both attempts identical).  Every
  WinPE VT-x failure in the saved artifact set (20 of 20, plus these two
  attempts) has `SizeOfImage` `0x127000`; every pass (20 of 20, including
  `efa3661`'s run 50246381044) has `SizeOfImage` `<= 0x126000` and the copy at
  `>= 0xBEAD0000`.  The failing and passing guest logs are identical up to the
  crash (same CR3w loop, same `access_read_linear()` burst, same guest RIPs;
  only host/guest addresses differ) and the crash is at the same guest point
  every time, so this is the layout sensitivity first bisected on 2026-12-17 (a
  CR-exit trace in SVM-only code pushed the image over the boundary and broke
  the VT-x cell; `edc9179` -> `979a95f`), not a defect in the early-copy
  restructure.  Removing the dead late-copy fallback (`adcf029`) shrank the
  WinPE-arm image back to `SizeOfImage` `0x126000` (`.text` `0x56dfb`, `.reloc`
  at RVA `0x125000`; measured from run 50324982783's `ovmf-winpe` artifact),
  the same geometry as the passing runs.  Gating the hot-path traces out of the
  default build (`9de21e0`, see below) shrank the image further: run
  50348414996's `ovmf-winpe` artifact is `SizeOfImage` `0x126000`, `.text`
  `0x56a43` (ends `0x57a43`, about `0x5bd` bytes below the `0x58000` `.rdata`
  start), `.reloc` at RVA `0x125000`; run 50361762297 (`8c1df88`) is
  `SizeOfImage` `0x126000`, `.text` `0x569a8` (ends `0x579a8`, about `0x658`
  bytes of `.text` headroom), `.reloc` at RVA `0x125000`.  The mechanism
  behind the boundary is still unknown; the operational rule is to check the
  WinPE-arm image's `SizeOfImage` after a change (and to keep `.text` below
  `0x58000`).

* **WinPE run 50324982783** (commit `adcf029`, 2026-12-18): the **VT-x cell
  passes** all five stages (`49.9% desktop, 42.1% console client, 1.39% text,
  95 text rows`; marker `...-VTX2-2382-30853`; `NPROC=2`; the complete
  five-marker S3 journal; stage 5 PASS) and the extracted firmware's driver is
  the `0x126000` image.  The **AMD-V cell is red at stage 4**: stages 1-3 pass
  (`SVM identity map: PASS`, `SVM: deferred launch ARMED`,
  `ExitBootServices handoff`, `first #VMEXIT code=0x72`, `MADT enabled=2 of 2`,
  guest CR3 `0x1AD000`) and the first post-launch `#UD` is
  `popcnt rcx, [rdx+0x10]` at `nt!MmGetControlAreaPartition+0x68`
  (`rdx=0xFFFFF80395415280`), with `#UD emulation failed
  status=0x8000000000000011` (`EFI_NO_MAPPING`).

* **The AMD-V POPCNT `#UD`: the paging provider was cleared by the guest's
  first instruction.**  Commit `a3438fb` added bounded, one-shot diagnostics
  (walker state, provider presence, VMCB state at the first `#UD`); run
  **50335905882** printed
  `first #UD state: cr0=0x80050033 cr3=0x1AD000 cr4=0x6F8 cpl=0 efer=0x5D01` and
  `emu: guest-memory read failed No mapping at ...; state cr0=0x80010033
  cr3=0xBFB60000 ... provider=0 pf=0x0`.  The VMCB state was the guest's own;
  the walk used the live host CR3 (`0xBFB60000`, the identity map) because
  `mPagingStateProvider[CPU]` was NULL.  The deferred launch is a capture: on
  success the instruction after the `call AsmSvmLaunchGuest` is the guest's
  first instruction, so the continuation of `SvmDeferredLaunch` runs in GUEST
  mode - and `SvmPagingStateProviderOff()` sat between the call and the
  host/guest mode check, so the guest itself cleared the provider before its
  first emulated instruction.  Commit `0bd941f` moves the `Off()` into the
  HOST-mode branch; the provider stays published for the guest's life.  Run
  **50348414996** (`0bd941f`): VT-x passes all five stages; AMD-V emulates the
  first `#UD`, starts the AP (`[AP-START]`, 16 recorded exits) and boots the
  Windows kernel to a bugcheck screen: **`Stop code: NMI_HARDWARE_FAILURE`**
  (0x80).

* **The second AMD-V defect: the NMI doorbell intercept was dropped too early.**
  Run 50348414996's Bochs log shows 27 `[APIC0] Deliver NMI` in a row while the
  AP's ring loop waited for its `VV`: the capture resolved on the first ring
  while the BSP's scan was still running and the AP kept ringing, the old
  `SvmApVvDoorbellDisarm()` cleared `SVM_INTERCEPT_NMI` once every AP carried a
  `VV`, and the pending NMI was delivered to the guest as a hardware NMI.
  Commit `8c1df88` keeps the NMI intercept armed for the guest's whole life
  (the KVM shape): `SvmApVvDoorbellSettle()` only reports the resolved mask
  (`[AP-VV-DB] keep`), `SvmApHandleNmi()` consumes in-flight/later rings by the
  AP's `DoorbellSeq != DoorbellAck` flag and forwards only a real NMI once
  through `EVENTINJ`; a capture miss no longer clears it either.  Result: run
  **50361762297** (`8c1df88`, 2026-12-18) is **green on both WinPE cells** -
  the VT-x cell passes all five stages (`49.9% desktop, 42.1% console client,
  1.38% text, 95 text rows`; marker `...-VTX2-7988-14737`; `NPROC=2`; the
  five-marker journal; KAT 269/265) and the **AMD-V cell passes all five
  stages** (`49.9% desktop, 42.1% console client, 1.39% text, 95 text rows`;
  marker `...-AMD2-11247-26510`; `NPROC=2`; `[AP-PARKED]` + `[AP-START]`; the
  guest's own journal carries LADDER-START, BEFORE-SLEEP, AFTER-SLEEP rc=0,
  LADDER-DONE and `powercfg /a`).  The AMD-V guest's first post-launch `#UD` is
  emulated with the VMCB state (`first #UD state: cr0=0x80050033 cr3=0x1AD000
  cr4=0x6F8 cpl=0 efer=0x5D01`), the AP's first `#UD` too, and the journal
  marker is `WINPE-CONSOLE-REACHED-50361762297-AMD2-11247-26510`.  The
  **Linux S3 cells** (VT-x and AMD-V) are green in the same commit's rig run
  **50361762326** (`boot VT-x 2-vCPU S3 - FACS wake chain + PI boot script`,
  `boot Linux 2-vCPU S3 guest through the PI resume, AP back online`,
  `boot AMD-V 2-vCPU S3 with Linux - SLP_EN trap, VMRUN re-arm, guest resume`
  all success), so the **four-cell matrix is 4 green / 0 red** on `8c1df88`.
  The two `EXPERIMENTAL, not required` rig arms (boot-menu + Linux payload,
  Linux x2APIC guest) remain red, as they were before; they are not part of
  the matrix.

* **Hot-path traces off the COM port by default.**  The WinPE AMD-V log of run
  50324982783 had 285 `RDMSR EFER` lines, 63 MSR-exit lines, 64 I/O lines, 16
  `CPUID.1` lines and 8 guest-state lines on the BSP exit path alone; at ~9 ms
  per COM2 line (115200 baud, IF=0) that is ~4 s of vCPU stalls, and Windows
  has 200 us-class timeouts in its early kernel/AP bring-up.  Commit `9de21e0`
  puts the per-exit traces (SVM MSR/EFER/I/O/HLT, the VT-x `MODE` print, the
  `CPUID.1` APIC-ID diagnostic) behind `PcdSse42HvHotPathTrace` (FeaturePcd,
  default FALSE, so they compile out of the shipped/WinPE image); the ring
  recording and the triple-fault ring dump are untouched, and the
  circular-buffer transport (`PcdSse42HvDebugTransport=1`, `BX_LOG_RING`, Bochs
  patch 0003) remains the supported way to get a noisy log without COM cost.
  The one-shot failure diagnostics from `a3438fb` stay on COM2.  Measured: the
  WinPE-arm `.text` went from `0x56f18` (`a3438fb`) to `0x56a43` (`0bd941f`).

**The virtio-gpu matches its
INF; the WinPE PnP regression and the S3 reasons are now measured.**  Both
WinPE cells remain green (all five stages), now with the subsystem-ID fix and
the powercfg/pnputil/wevtutil ladder.  Evidence (`docs/WINPE_VGPU_S3.md` §3.4):

* the device enumerates the INF's exact
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01` (the 0x2C/0x2E swap is fixed
  in `71a60e0`; the CI-built Bochs presents `dword[0x2C]=11001AF4`, verified
  locally and on the artifact);
* PnP matches `oem0.inf` / `viogpudo.inf` (Red Hat 100.100.104.26600,
  WHCP-signed, in the guest driver store), but the device is left at Problem
  18 (`CM_PROB_REINSTALL`) / `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`) - the
  documented WinPE ADK 26100+ PnP regression - so `viogpudo.sys` is absent and
  no `VioGpuDod` service key exists;
* `powercfg /a` still refuses S3 for "Windows Preinstallation Environment" and
  "Graphics"; `powercfg /requests` shows `DISPLAY: None` (so "Graphics" is not
  a request); COM2 shows only the two non-sleep PM1a writes (`SLP_TYP=0`), no
  `SLP_EN`;
* the event log is unavailable in this WinPE: the Event Log service is running
  (`net start` lists it), EventLog Start=2, but `winevt\Logs` is empty, so
  `wevtutil qe System/Application` answers "The system cannot find the file
  specified." and Kernel-Boot "The specified channel could not be found.";
* the boot step got slower (VT-x 17:51->18:07, AMD-V 18:07->18:24; 16-17 min
  against 12-13 before) because of the added probes; both stay well inside the
  50-min budget.

The ladder now applies the documented PnP workaround
(`pnputil /remove-device /deviceid "PCI\VEN_1AF4&DEV_1050"` +
`pnputil /scan-devices`, then waits for `viogpudo.sys`) and
`assert-winpe.ps1` requires **stage 5b**: `SUBSYS_11001AF4`, `viogpudo.sys
PRESENT`, the `VioGpuDod` service key, a Display-class binding, the device
`Status: Started` and no Problem Code; a regression of the subsystem ID, the
INF match or the workaround is a red cell.  The S3 policy lever (BCD `winpe`
off) is prepared for the run after that; see `docs/WINPE_VGPU_S3.md` §6.

**The PnP workaround binds
viogpudo; the S3 refusal is unchanged.**  Both WinPE cells pass all five stages
and the new **stage 5b** (the binding is required): the ladder removes the
Problem-18 virtio-gpu node (`pnputil /remove-device /deviceid
"PCI\VEN_1AF4&DEV_1050"`), rescans (`pnputil /scan-devices`), and the device
becomes *Red Hat VirtIO GPU DOD controller*, Display class, `Status: Started`,
`oem0.inf`, with `viogpudo.sys PRESENT` and the `VioGpuDod` service
(`ImagePath=\SystemRoot\System32\drivers\viogpudo.sys`, Owners `oem0.inf`); the
Display class key carries `InfSection=VioGpuDod_Inst` and
`MatchingDeviceId=PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.  `powercfg /a`
still refuses S3 for "Windows Preinstallation Environment" and "Graphics";
`powercfg /requests` is `DISPLAY: None`; the ladder writes no `SLP_EN` (COM2
shows only the two non-sleep PM1a writes).  Binding the virtio-gpu driver did
**not** clear "Graphics".

**Clearing the BCD `winpe`
flag breaks the WinPE boot - red, reverted.**  With `winpe off` on the media's
EFI BCD the guest passes stages 1-3 and then bugchecks before user mode:
`Stop code: RAMDISK BOOT INITIALIZATION FAILED` (0xF8); no console marker and
no journal (stages 4-5 FAIL; stage 5b has no journal).  The WinPE flag is what
makes the ramdisk/WIM boot path valid, so the WinPE power-policy reason cannot
be removed under a WIM boot.  The BCD step is reverted; the ladder now probes
`pnputil /enum-devices /bus ROOT`, `Control\MiniNT` and the Winlogon `Shell`.
The remaining paths are a flat (non-ramdisk) WinPE boot with `winpe off`, and
the "Graphics" reason (the Basic Display boot display, not the virtio-gpu
driver); see `docs/WINPE_VGPU_S3.md` §3.6, §6.

**Green, with the
display-stack probes.**  The BCD step is reverted; both WinPE cells pass
stages 1-5 and **stage 5b** (stage 5b PASS: `SUBSYS_11001AF4`, `viogpudo.sys
present`, `VioGpuDod` bound to the Display class, device `Status: Started`).
The probes show `ROOT\BasicDisplay\0000` (Microsoft Basic Display Driver,
`basicdisplay.inf`) **Started** alongside the started viogpudo device, the
runtime `Control\MiniNT` key present (empty) and the Winlogon `Shell` =
`cmd.exe /k start cmd.exe`.  So "Graphics" coexists with both display drivers
started and is not cleared by binding viogpudo; the remaining paths are a flat
(non-ramdisk) WinPE boot with `winpe off` (to remove the WinPE policy reason)
and a D3-capable primary display / the Basic Display question; see
`docs/WINPE_VGPU_S3.md` §3.7, §6.  The four-cell matrix is 4 green / 0 red on
`52cb41c` (rig **50409122399**, winpe **50409122606**; build 50409122404, verify
50409122465).

**Disabling MSBDD at run time
does not work; the display stack is being changed to a virtio-vga.**
The MSBDD disable experiment in the ladder answered "System reboot is needed
to complete configuration operations!", left `ROOT\BasicDisplay\0000`
`Status: Started`, did not change `powercfg /a` (WinPE + Graphics) and the
sleep attempt still wrote no `SLP_EN`; `pnputil /enable-device` then said
"Device is already enabled".  WinPE cannot stop the boot display without a
reboot.  The next attempt therefore changes the display stack: patch 0018 is
now a **virtio-vga** (1AF4:1050, class 0x030000, BAR0 16 MiB linear
framebuffer, BAR1 virtio MMIO, BAR2 Bochs VBE DISPI), the WinPE cells drop
`slot1=pcivga`, OVMF's `QemuVideoDxe` drives it as "QEMU VirtIO VGA" (the
Bochs VBE DISPI + linear framebuffer OVMF already expects; `Virtio10Dxe`
skips VGA-class 0x1050), and viogpudo (VGA-class -> `IsVgaDevice()`) can take
the POST display over from MSBDD.  The firmware path was validated locally
(`QemuVideo: QEMU VirtIO VGA detected`, BochsID accepted, VBE 640x480 then
1280x800, BDS console captured from the VBE framebuffer).  The ladder now
snapshots the console before the PnP workaround (`VGPU-CONSOLE-SNAPSHOT`),
journals `ROOT\BASICDISPLAY` before and after it, and captures through the
new `BX_VIRTIO_GPU_RGB` hook (VBE framebuffer, then the virtio-gpu scanout
resource).  See `docs/WINPE_VGPU_S3.md` §1.4, §6.

**The virtio-vga handoff
clears "Graphics"; the black console frame exposed a broken virtio-gpu
emulation.**  OVMF bound the virtio-vga ("QEMU VirtIO VGA", BAR0 0xc0000000,
BAR2 0xc1004000, VBE 640x480 then 1280x800), viogpudo bound it as the
VGA-class primary display (Red Hat VirtIO GPU DOD controller, Display,
Started, `oem0.inf`), and `powercfg /a` now lists `Standby (S3)` with **only**
"Windows Preinstallation Environment does not support this standby state" -
the "Graphics" reason is gone (so are S1/S2's).  `ROOT\BasicDisplay\0000`
still shows `Status: Started`; the sleep attempt still writes no `SLP_EN`, so
the remaining blocker is the WinPE power policy under the WIM boot (BCD
`winpe`, which `winpe off` breaks for the ramdisk boot, run 50403529153).  The
stage-4 screen frame was solid black: the Bochs log has no `virtio-gpu: queue
N enabled` / `DRIVER_OK` in any run, because the device's `queue_size` read
returned 0 before the driver wrote it (viogpudo's
`vio_modern_query_vq_alloc` -> `STATUS_NOT_FOUND`), and the presentation path
was also wrong (`ATTACH_BACKING` capped at 16 entries vs viogpudo's 4096
pages; `TRANSFER_TO_HOST_2D` read guest physical `offset` instead of the
attached pages; the capture preferred the scanout resource while the driver,
with `UsePhysicalMemory=0` in the INF, renders into its own memory and only
presents through the scanout, leaving the VBE LFB black).  Fixed in the same
commit: QueueSize maximum 128, select-aware feature word, 64 descriptors /
128 KiB commands / 4096 attach entries, `backing_read()` transfer, dual
`BX_VIRTIO_GPU_RGB` (VBE LFB) + `BX_VIRTIO_GPU_SCANOUT_RGB` (scanout)
capture, journal-driven snapshots (COM2 carries no guest cmd echoes), frame
selection by content, and stage 5b requiring the queues and `DRIVER_OK`.
See `docs/WINPE_VGPU_S3.md` §3.8, §6 item 7.

**The console frame passes;
the PCI status Capabilities List bit was missing.**  The journal-driven early
snapshot landed inside the ladder's 15 s wait, the stage-4 frame was taken
from the pre-handoff VBE framebuffer (`console_vtx2_pre.rgb`, 58% content:
49.9% desktop, 42.8% console client, 1.22% text, 94 text rows) and stage 4
**passed**; `powercfg /a` again listed S3 with only the WinPE reason.  The
new stage-5b check failed and caught the real defect: the Bochs log still had
no `virtio-gpu: queue N enabled` / `DRIVER_OK`.  Root cause: the device's PCI
status register (0x06) was 0 - `init_pci_conf()` memsets it and devices with
a capability list set the Capabilities List bit (0x10) themselves; viogpudo's
`find_first_pci_vendor_capability()` needs it, so it found no vendor caps,
`vio_modern_initialize()` answered `STATUS_DEVICE_NOT_CONNECTED` and the
driver fell back to the legacy path (BAR0 = the framebuffer), never setting a
modern queue, `DRIVER_OK` or a scanout.  Fixed with `pci_conf[0x06] = 0x10`.
See `docs/WINPE_VGPU_S3.md` §3.9, §6 item 7(f).

**The modern virtio path is
reached; the config-vector probe and a zeroed `num_scanouts` stop it.**  The
Bochs log now shows `virtio-gpu: status=0, full reset` followed by
`virtio-gpu: FAILED, tearing down` - no `queue N enabled`: the PCI status fix
worked, and `VioGpuAdapterInit` failed on the next step.  Two device defects:
(1) viogpudo probes the config vector with `vdev_get_msix_vector(-1)` = vector
0 (not NO_VECTOR), writes `msix_config=0` and reads it back; the device's
`0xffff` read-back became `STATUS_DEVICE_BUSY`; (2) `full_reset()` (the
driver's status=0 at init) zeroed `config[]` and did not rebuild
`num_scanouts`.  Fixed: a `msix_config` register, `build_config()` in
`full_reset()`, plus one-shot init logging.  See `docs/WINPE_VGPU_S3.md`
§3.10, §6 item 7(g).  Direction for S3 in WinPE: a flat
(non-ramdisk) WinPE boot with `winpe off` - the kernel and drivers stay
genuine Windows; userland is free to adapt (§6 item 8).

**The virtio-gpu works; the
guest stalls after the display handoff.**  The msix_config/build_config fix
completed the driver's init: status 0x01/0x03/0x0b/0x0f, both queues enabled,
`DRIVER_OK`, `num_scanouts` = 1; the VGA handoff ran and the scanout resource
was painted - `console_vtx2_late.png` shows the WinPE desktop with the console
window.  But the ladder then stops right after `pnputil /scan-devices` (the
PnP workaround that installs viogpudo): the journal ends at `Scan complete.`,
no `powercfg /a`, no `VGPU-BEFORE-SLEEP`/`LADDER-DONE`, and the boot step runs
out `ebs+1500s` (stage 5/5b red).  Device-side logging of ctrl/cursor
commands, used-ring pushes and ISR reads is committed to see where the
driver/OS stops.  See `docs/WINPE_VGPU_S3.md` §3.11, §6 item 9.

**The WinPE VT-x cell is
green; the AMD-V step failed on a PowerShell self-copy.**  VT-x passed stages
1-5 and 5b ("virtio queues enabled and DRIVER_OK"; the console frame from
the pre-handoff LFB; the five S3 markers; powercfg /a S3 with only the WinPE
reason; no SLP_EN).  This run's DOD created no scanout (no ctrl commands) and
the ladder completed; the previous run (`e320212`) created and painted the
scanout (`console_vtx2_late.png` = the desktop/console) and then the guest
stalled after the handoff - the DOD bring-up is racy and must be pinned down
before the flat-boot S3 work.  AMD-V: the ladder completed, but the boot step
failed on `Copy-Item $altSrc ... console_amd2_late.rgb` (the `late` candidate
is that file: "Cannot overwrite the item ... with itself"); fixed by
skipping the copy when source == destination.  The AMD-V Bochs log is 60 MB
of Bochs SVM debug lines (every #UD/I-O exit), a nuisance only.  See
`docs/WINPE_VGPU_S3.md` §3.12, §6 items 10.

**The stall root cause is
the vring_desc flags/next offsets.**  The VT-x boot ran 30 min (ebs+1500s)
and produced a 1 GB Bochs log: a partial read shows 5,478,166
`used push q=0 head=0 len=0` lines at one emulated timestamp and no
`ctrl cmd`.  `ring_pop` read the descriptor flags/next at +10/+12 instead of
+12/+14: chains stopped at the head, responses were never written, the
AttachBacking data descriptors were ignored (so the scanout capture never
existed - the earlier `console_vtx2_late.png` was the late LFB candidate)
and the driver's response commands retried in a loop (the stall).  Fixed
(flags +12, next +14); next run must show the real resource/scanout path
and a clean dual-cell green.  See `docs/WINPE_VGPU_S3.md` §3.13.

**The flood persists; the
ring offsets were not the loop.**  The artifact is 1,047 MB and the VT-x
boot ran 1824 s: 5,477,712 `used push q=0` lines at one emulated timestamp,
no `ctrl cmd`, heads 2310/31992 then 0.  The emulator is spinning inside the
notify handler; the heads are not the driver's command, so the device is
reading avail-ring bytes that are not the driver's ring.  This commit dumps
the q0/q1 state and the raw avail/desc/used bytes, logs the first 24 pops,
caps the ctrl drain at 16 per kick and skips malformed heads without a used
push.  See `docs/WINPE_VGPU_S3.md` §3.14.

**The root cause - the
queue-address byte masks.**  With the bounded drain the VT-x cell finished
and passed (stages 1-5, 5b) - hollow: the new dump shows q0 `desc=avail=
used=0xbfee0000`, all three addresses collapsed because the `_LO + 2` byte
cases masked with `0xffff00ff00000000ULL` (clearing bytes 0-2) instead of
`0xffffffff00ffffffULL`: the low 16 bits of every queue address were lost,
so the device read an unrelated guest page as the ring and its used writes
landed on the same page's "avail" fields - the self-sustaining loop, the
1 GB log, the never-processed commands and the missing scanout.  Fixed.
The AMD-V cell (run 50456890810) booted green but stage 5b failed: the
AMD-V log has **no virtio-gpu register access at all**.  That was later found
to be the host stopping the AMD-V guest on the stale VT-X journal read-back,
not the driver: see the run 50508833570 update below and
`docs/WINPE_VGPU_S3.md` §3.15, §3.18, §6 item 11.

**The command path works;
the handoff does not run yet.**  The ring dump is right (desc=0xbfeea000,
avail=0xbfeea800, used=0xbfeea940), `avail->idx` 1, head 0, and the first
`ctrl cmd 0x0100` (GET_DISPLAY_INFO) is answered (`resp 0x1101`) and its ISR
read; VT-x is green (stages 1-5, 5b).  The response layout was wrong (20-byte
entries / 324 bytes instead of the driver's 24-byte `GPU_DISP_ONE` / 408);
fixed.  Only that one command arrives: no CreateResource/AttachBacking/
SetScanout, so the DOD's CommitVidPn never runs and MSBDD stays the active
display.  `SET_SCANOUT` now raises the display event (previously unraised).
AMD-V: still no virtio-gpu register access at all; BAR0 low-offset (legacy
window) and VBE access logs added.  (Later found to be the host stopping the
AMD-V guest on the stale VT-X journal, §3.18.)  See
`docs/WINPE_VGPU_S3.md` §3.16.

**The `winpe off` S3 route.**
The BCD `winpe` flag is what makes the ramdisk/WIM boot valid (`winpe off`
on it = STOP 0xF8, run 50403529153), so the WinPE power-policy reason cannot
be removed under a WIM boot.  This commit adds the **flat** route: an
`EXPERIMENT` step builds a fixed 3024 MiB VHD (ESP + MSR + NTFS), applies
the same injected `boot.wim` with `dism /Apply-Image`, runs `bcdboot` for a
real flat BCD, sets `winpe off` with `bcdedit`, strips the VHD footer and
pads to 6144*16*63*512; a second `EXPERIMENT` cell boots it (2-CPU VT-x,
OVMF-winpe + virtio-vga, the same ladder) and a third asserts it
(`continue-on-error`).  The ramdisk cells are untouched.  First run pending;
see `docs/WINPE_VGPU_S3.md` §3.17.

**The flat disk builds and
boots; the flat kernel BSODs `CRITICAL_PROCESS_DIED`.**  The flat image build
succeeded (3,024.0 MB, sha256 `3FAF5DD0...`), bcdboot's BCD had `winpe Yes`
-> `winpe No` on `{default}` with `device`/`osdevice partition=W:` and
`path \Windows\system32\winload.efi`.  The flat cell ran after the AMD-V
cell (`if: always()`), the hypervisor handed off at ExitBootServices (+197 s)
and armed S3, but the guest screen is the bugcheck
`Stop code: CRITICAL_PROCESS_DIED`: no console, no ladder, no journal.  The
flat assert crashed on `[int]$fs.Length` (3.17 GB); fixed to `[int64]`.
See `docs/WINPE_VGPU_S3.md` §3.17.

**The flat
`winpe off` S3 gate is gone - S3 entry works (`OUT 0xB004 <- 0x2401`,
`SLP_TYP=1`, `SLP_EN=1`) and the resume fails in the hypervisor's AP1 park;
the flat journal read-back only saw a 575-byte prefix.**  The flat cell
reached the desktop and ladder with `JOURNAL=X:\vgpu-s3-journal.txt`; its
`com2_flat.out` shows the real S3 entry (`S3 IO ... SLP_TYP=1 S3=1 ...
class=1`, `S3 ENTRY: parking 1 AP(s)`, `BSP VMX off, issuing real sleep OUT
0x2401`) and `S3 RESUME: boot-script dispatch - re-arming the hypervisor`;
then `S3 resume: AP1 (APIC 1) did not park`, `0/1 AP(s) parked`,
`S3-REARM-FAIL step=6 detail=0x1 ... halting (fail-closed, marker in the S3
wake block at +0x260)`, `Gfx panic painted`; the cell stopped on `boot-death`
at 1,123.3 s.  So `winpe off` + the offline MiniNT key no longer refuses S3 at
the kernel; the assert's `FORBIDDEN: fail-closed refusal (pattern:
FAIL-CLOSED)` is a **real** hypervisor refusal, not a false positive, and
`AFTER-SLEEP`/`LADDER-DONE` were never written because the guest never
resumed.  The 64 KiB read-back text stops after a 575-byte prefix (`Status:
Started`; `Driver Name: basicdisplay.inf` absent) because the flat OS volume
`X:` is NTFS and the raw window only covers the file's first cluster;
`powercfg /a` and `VGPU-BEFORE-SLEEP` are beyond it.  Fix: mount the FAT32 ESP
at `S:` in the flat boot (startnet entry + ladder; no-op when `C:` exists), use
`JOURNAL=S:\vgpu-s3-journal.txt` (fallback `%SystemDrive%`) so the journal and
marker are on FAT; include `X:` in every `for %%d in (...)` marker/copy/S3
loop and the `[vols]` scans (the flat wrote **no** `WINPE-MARK.TXT`: the loops
omitted `X:`, its only lettered volume, so the marker the assert found was the
journal's first line); `assert-winpe.ps1`'s `Find-DiskMarker` now scans for the
`marker NPROC=<n>` occurrence (falling back to the first hit).  Next flat run
must show `[diag] S: mounted`, `[vols] X: PRESENT` and `S: PRESENT`, the full
journal with `=== powercfg /a ===` (S3 offered, no WinPE line) and
`VGPU-BEFORE-SLEEP`; stage 5 will still fail on `AFTER-SLEEP`/`LADDER-DONE` +
FAIL-CLOSED until the hypervisor AP1 resume park is fixed.  See
`docs/WINPE_VGPU_S3.md` §3.19.

**The four-cell matrix is green; the AMD-V virtio-vga passes; the
flat boot reaches the ladder.**  The AMD-V cell's first real virtio-vga test
is green (stage 5b: queues enabled, DRIVER_OK; the pristine `winpe-amd.img`
and this-cell markers fixed the stale-journal stop).  The flat cell boots to
the desktop/console and runs the ladder with `JOURNAL=X:\...`; its stage 4
screen + marker pass.  Flat stage 5 fails only on the journal read-back (the
flat journal's text stops after ~380 B; `powercfg /a` is still unmeasured);
the flat marker's NPROC and a FAIL-CLOSED pattern are also open.  See
`docs/WINPE_VGPU_S3.md` §3.19.

**The flat WinPE S3 cycle
passes (VT-x); the flat AMD-V cell is added.**  Flat `winpe off` + MiniNT:
`powercfg /a` offers **Standby (S3)** (no WinPE line); `SetSuspendState`
writes `SLP_EN`+`SLP_TYP=1` (`OUT 0xB004 <- 0x2401`); the AP parks; the
hypervisor resumes (rebuilt + VMCLEARed 1 park VMCS: `S3RebuildParkVmcs`;
`1/1 AP(s) parked`, `BSP re-launched`); the guest resumes and the ladder
reaches `AFTER-SLEEP rc=0` / `LADDER-DONE`; `assertion_flat.txt`:
`WINPE ASSERTION: PASS` (stage 4/5/5b).  The flat journal now lands on the ESP
at `S:` (`39eb04e`).  `winpe` and `rig` success: four-cell matrix holds.  The
flat AMD-V cell (pristine `winpe-flat-amd.img` on `turion64_tyler`, `_flatamd`
evidence, own assert) runs next.  See `docs/WINPE_VGPU_S3.md` §3.20.

**The flat WinPE AMD-V S3 cycle passes after two
post-wake fixes; the four-cell matrix plus the two flat S3-in-WinPE cells are
green and the flat asserts are required.**  `36bd96b` made the FACS publish
write the stub only into FACS+0x0C and zero X_FWV; the flat AMD-V cell then
reached the OVMF 16-bit transfer (`Transfer to 16bit OS waking vector - 9D000`),
the stub (`AMG4PEC3LK`), the C stage, SVM re-enable, the AP re-park 1/1 and
`VMRUN` at 0x1000 - and the guest triple-faulted (`#VMEXIT 0x7F` at
`rip=0x675`, `GDTR 0x0/0x0`).  `d24a76c`: the wake VMCB set `CS.base=0x1000`
but `CS.selector=0`, so the OS trampoline's DS-from-CS derivation made its
`addr32 lgdt [0xC]` read the zeroed IVT, GDTR stayed 0x0/0x0 and the
protected-mode far jump faulted; `CS.selector = vector >> 4` fixes it.  The
required-assert commit (`43c46a1`) also adds `-SvmMode` to the flat AMD-V
assert (the capture had all SVM evidence; without the switch the assert
demanded the VT-x KAT/VMX/VMLAUNCH lines) and drops `continue-on-error` from
both flat asserts - and its run **still failed**: the guest resumed (VMRUN
0100:0000, PM1 `0xB004<-0x1`, `[AP-RUN]`, Windows idle on both CPUs) but the
host triple-faulted in the AP's NMI doorbell: `AsmSvmStgi`'s `ret` at host
RVA 0x129C with the live IDTR = the wake stub's `0/0xFFFF`, because
`mSvmHostNmiReady` (RAM) survived S3 and `SvmHostInstallNmiGate()` returned
early.  `10b8e22`: the gate install now checks the **live IDTR** (not just the
RAM flag), accepts the wake stub's base-0/limit-0xFFFF sentinel and rebuilds
the self-contained gate copy, so the doorbell NMI is delivered through the
host gate as on cold boot.  On `10b8e22` (winpe run 50643103693) the flat
AMD-V cell completes the cycle: journal `VGPU-LADDER-START` /
`VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` / `VGPU-LADDER-DONE` /
`powercfg /a`, `assertion_flatamd.txt` `WINPE ASSERTION: PASS`; the flat VT-x
cell (`23d23d4`) and both Linux S3 arms stay green, and both flat asserts are
required.  See `docs/WINPE_VGPU_S3.md` §3.21.

**The flat boot reaches the
desktop with the `Control\MiniNT` marker; the flat powercfg evidence was
lost, so the "S3 still refused" lines are the VT-X ramdisk cell's.**  The
flat cell booted to userland and ran the ladder (stage 4 screen PASS).  Its
journal was never written: the ladder sets `JOURNAL=C:\vgpu-s3-journal.txt`,
the flat boot's OS volume is `X:` and `C:` does not exist (flat console:
`[diag] journal MISSING on disk`); the job log says `no S3 journal in the
disk image`, and `vgpu-s3-journal.txt` is byte-identical to
`vgpu-s3-journal_vtx2.txt`.  So the WinPE `powercfg /a` lines and
`VGPU-LADDER-DONE` came from the ramdisk (`winpe on`) cell.  Gate read from
the WIM kernel: `PoInitSystem` (`0xbfa42d`/`0xbfa443`) logs
`PopLogSleepDisabled(0x10, 0xF)` only when `InitIsWinPEMode`; that flag is
set only from `strstr(LoadOptions, "MININT")` (`0xba7282`), and `winload`
emits `/MININT` only for BCD `BcdOSLoaderBoolean_WinPEMode` (0x26000022),
which the flat build sets to `winpe No`.  `winpe off` therefore clears the
WinPE sleep reason; the MiniNT key is not read by the power path.  The flat
ladder's `SetSuspendState` still did not write `SLP_EN`; why is unmeasured
until the flat `powercfg /a` is captured.  Fix: the ladder journal falls back
to `%SystemDrive%` when `C:` is absent, and records `SystemStartOptions` +
`SystemSetupInProgress`.  Two wiring bugs from `d784673` are also fixed:
`assert-winpe.ps1`'s marker scan still had an `[int]$fs.Length` (3.17 GB
image), and the flat/VT-x `S3Journal` paths were swapped.  AMD-V was skipped
this run.  See `docs/WINPE_VGPU_S3.md` §3.17 (follow-up).

**The flat BSOD is `services.exe` (SCM) terminating
itself; the fix restores the offline `Control\MiniNT` marker.**  The WIM's
`services.exe` probes the WUDF platform in its auto-start init: in WinPE
mode (`IsWinPE()` = `RegOpenKeyExW(HKLM, "System\CurrentControlSet\Control\MiniNT")`
succeeds) it returns `ERROR_NOT_SUPPORTED` (0x32) and skips;
without the key it `LoadLibraryW("WudfPlatform.dll")` + calls
`GetAndInitializePlatformObject` - and the WIM has no `WudfPlatform.dll`, so
SCM's error path `TerminateProcess(GetCurrentProcess(), 0)` runs after SCM
marked itself critical -> `CRITICAL_PROCESS_DIED`.  The kernel only creates
`Control\MiniNT` when `InitIsWinPEMode` is set (`CreateMiniNtBootKey` from
`Phase1InitializationDiscard`; `InitIsWinPEMode` from `MININT` in the load
options), so `winpe off` removes it.  Fix: `Build the flat WinPE disk` now
`reg load`s the applied `W:\Windows\System32\config\SYSTEM`, adds
`ControlSet<Current>\Control\MiniNT` (empty), unloads and reloads to prove
it is in the hive file.  The kernel stays non-WinPE and the S3 refusal
(`PoInitSystem` -> `PopLogSleepDisabled`, only when `InitIsWinPEMode` is
set) is unaffected.  Next run must show the marker/journal and `powercfg /a`
offering S3; see `docs/WINPE_VGPU_S3.md` §3.17.

**The AMD-V "driver never
touches the virtio-gpu" is the journal read-back, not the driver.**  The
AMD-V `vgpu-s3-journal_amd2.txt` capture is the VT-X journal after its first
~300 bytes: the VT-X cell runs first and leaves its journal in the shared
`winpe.img`'s freed clusters, and the host's raw 64 KiB window from the AMD-V
anchor returned `-VTX2-... VGPU-LADDER-DONE`.  The job log shows the AMD-V
cell stopped at `+829 s` (`stop=ladder-done-disk`), two seconds after the
early snapshot at `+827 s` and during the ladder's 15 s wait - before
`pnputil /remove-device`/`scan-devices`, before `viogpudo.sys` existed and
before the driver could touch the device.  The "bound, Started, `oem0.inf`,
`viogpudo.sys PRESENT`" evidence was that stale VT-X journal; the AMD-V
`bochs_amd2.log` has no rescan after 92.8 s and ends at 140.1 s emulated.
Fix: a pristine `winpe-amd.img` copy for the AMD-V cell (made before the VT-X
cell boots `winpe.img`), this cell's expanded marker on every stop-condition
and journal match, and a stage-5b own-cell `VGPU-POWERCFG-DONE` gate; the
assert now reports foreign `-VTX2-`/`-AMD2-` bytes as a note and never counts
them.  Next run must show the AMD-V rescan and the driver's `virtio-gpu:`
accesses.  See `docs/WINPE_VGPU_S3.md` §3.18.

### Linux guest bring-up and gate history (moved from the body)

These dated records cover the Linux guest arms and the early gate runs; the
current state is in "The Linux guest arms" above.

**Blockers recorded on the branch, and what they actually were (2026-12-07)**

The two blockers this section used to list were re-read against run
`47797032809`'s own public annotations, and both attributions were wrong.
What the run actually shows:

1. **The DXE dispatcher does start the guest loader.**  The `ovmf` job's
   `DXEFV.Fv` check is not a file-name false positive: the only ASCII
   `SelfTest` bytes in the volume are the CLANGPDB PDB path inside the
   module's own PE image.  The S3 arm's COM1 capture ends with
   `[SELFTEST] kernel LoadImage -> 0x8000000000000003` (EFI_UNSUPPORTED),
   so `SelfTestEntry` ran, printed, read the container and tried to boot its
   kernel.  The Depex (`gSse42HvProtocolGuid`), the module type and the load
   address were never the problem, and changing the Depex could not have
   helped.
2. **The loader could not boot the kernel, so `ExitBootServices` was never
   called.**  `harness/SelfTest.c`'s `IsElf64()` tested `e_machine` at file
   offset `0x3A` - that is `e_shentsize`, `0x40` in every real ELF64 - and
   compared it with `0x3E` (`EM_X86_64`).  A raw vmlinux was therefore never
   recognised, and the loader fell through to `gBS->LoadImage`, which only
   accepts PE/COFF, returning `EFI_UNSUPPORTED`; BDS then printed
   `No bootable option or device was found`.  `e_machine` is at `0x12`.
   On top of that, `BootVmlinux()` jumped to the kernel without calling
   `ExitBootServices` at all, so even a recognised vmlinux would have left
   the BSP native while the driver's APs were already in VMX non-root - the
   split machine the driver's fail-stop exists to prevent.  Both defects are
   fixed.
3. **The S3 refusal was the copy-sync gate, not a machine-description/N-3
   refusal - and it was right.**  Reproduced on the 2-vCPU S3-armed local
   firmware, the gate names its own condition:
   `COPY-SYNC DRIFT: cpu1 ParkVmcsPhys differs (original 0x3EB84000 copy
   0x0)`, the same for `ParkSlotAddr` (0x9F000) and `ParkFlagAddr`
   (0x9F110), then `[KAT] FAIL COPY_SYNC (3/44 field(s) drifted)`,
   `COPY-SYNC: 3 field(s) drifted - refusing the deferred guest launch`,
   `FAIL-CLOSED (deferred launch gate refused)` and POST `0xE3`.
   `S3ResumeArm()`'s PI branch built the AP park VMCS/slot and returned
   without publishing the three park addresses into the relocated image the
   VM-exit path runs from; the publish only happened in `S3ResumeFinish()`,
   after the launch.  The AP's own park path reads those fields from the
   copy, so the gate was protecting a real half-armed S3 state.  The fix
   publishes them in `S3ResumeArm()` and leaves the gate, `S3Armed` and the
   fail-close untouched.  The `ReadyToBoot: S3 DISARMED ... Multi-vCPU S3 is
   refused while PcdSse42HvS3TestArm = FALSE` line that pointed the
   investigation at the PCD was a logging bug: on the PI path "not armed
   yet" is the normal state at ReadyToBoot, and the line now names the
   condition that actually applies.

4. **The kernel was never entered: the loader jumped to an address that does
   not exist.**  With the two defects above fixed, run `47809771183`'s Linux
   arms reached the handoff and stopped there.  COM1 ends with the loader's
   own progress, COM2 with a triple fault:
   ```
   [SELFTEST] vmlinux: entry=0x0000000010000000 phnum=0x0000000000000005
   [SELFTEST] acpi rsdp -> 0x000000003fb7e000
   [SELFTEST] e820: 0x0000000000000062 entries from the EFI memory map
   [SELFTEST] ExitBootServices done
   [SELFTEST] vmlinux: boot_params ready, jumping to the kernel entry (paging on)
   ```
   ```
   [Sse42Hv]   GDTR base     = 0x3ED84000
   [Sse42Hv]   GDTR limit    = 0x17
   [Sse42Hv]   IDTR base     = 0x3BF3BE58
   [Sse42Hv]   IDTR limit    = 0xFFF
   [Sse42Hv] FATAL-HALT: code=0xEE reason=2 field=0 (POST 0x80)
   ```
   (the full record is in the job's `rig/com2.out`; the arm's annotation only
   publishes its last five lines, which is the panic screen's `GDTR/IDTR`
   tail).  A Linux x86-64 vmlinux is linked with `ENTRY(phys_startup_64)` and
   `phys_startup_64 = ABSOLUTE(startup_64 - __START_KERNEL_map)`, so its ELF
   `e_entry` is **physical** — `0x10000000` for
   `CONFIG_PHYSICAL_START=0x10000000`, exactly what the loader printed.
   `BootVmlinux()` then subtracted the kernel-map base from it, so the jump
   went to `0x90000000`: outside the guest's 1 GiB of RAM and covered by no
   PT_LOAD segment.  No kernel instruction was ever fetched.

   Reproduced locally with the same OVMF `linux` variant, the same driver and
   the same Bochs model, using an ELF64 whose *metadata* is the CI kernel's
   (physical `e_entry`, `phnum=5`, PT_LOAD segments at their physical
   addresses) and a stub in place of the 72 MB kernel.  The record the CI
   capture can only show the tail of:
   ```
   [Sse42Hv] *** GUEST TRIPLE FAULT *** rip=0x90000000 rsp=0x30FF0 cr0=0x80010033 cr3=0x3FC01000 cr4=0x2668
   [Sse42Hv]   VMCS rip=0x90000000 cs=38 ar=A09B base=0x0 sh0=0x80010033 sp=0 scr3=0x0 cs.l/d=1/0
   [Sse42Hv]   trampoline insn bytes @rip: 00 00 00 00 00 00 00 00 00 00 00 00
   [Sse42Hv]   faulting insn @0x90000000: FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF
   [Sse42Hv]   phys @0x90000000: FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF
   ...
   [Sse42Hv]   guest RIP     = 0x90000000
   ...
   [Sse42Hv]   IDTR base     = 0x3BF3BE58
   [Sse42Hv]   IDTR limit    = 0xFFF
   [Sse42Hv] FATAL-HALT: code=0xEE reason=2 field=0 (POST 0x80)
   ```
   The `FATAL-HALT` line, the IDTR base/limit, the exit reason and the
   `RSP`/`CR0`/`CR3`/`CR4` triplet are identical to the CI capture; only the
   `GDTR` differs, because the page tables are at a different address.

   This is a **harness** defect, not a hypervisor and not a kernel one: the
   guest executed exactly what the loader told it to execute.  It is fixed by
   translating `e_entry` in one place (`ElfEntryToPhysical()`: an address
   below 4 GiB is already physical and passes through unchanged, a kernel-map
   virtual entry loses the base exactly once, anything else is refused),
   refusing to jump unless the result lies inside a PT_LOAD segment that was
   just loaded, and using the validated address for both the jump and
   `boot_params.code32_start`.  Two anti-regression checks were added: the
   loader self-tests the translation on every boot (`[SELFTEST] ELF entry
   translation: 6/6 vectors OK`, including `0x10000000 -> 0x10000000`), and
   `verify.yml` now runs `tools/loader_entry_check.py`, which fails the
   required gate if the jump, the `code32_start` write or the coverage check
   stop using the validated entry, or if `e_entry` is offset again.

**Measured after the S3 fix (local, 2 vCPUs, S3-armed `linux` variant).**
The same firmware that refused above, with the park-address publish fixed,
reports:

```
[SELFTEST] payload is an ELF64 vmlinux
[SELFTEST] vmlinux: entry=0xffffffff81000000 phnum=1
[SELFTEST] ExitBootServices done
[Sse42Hv] launching BSP guest (VMLAUNCH, deferred)...
[Sse42Hv] S3 ARMED: dispatch hook at 0x3EBD0BE6, park page 0x9F000, 1 AP slot(s), 2 CPU(s)
[Sse42Hv] ExitBootServices: host state is in reserved memory - VM-exits remain fully operational
```

and the guest (a synthetic ELF64 stub standing in for the real kernel,
because no Linux vmlinux can be built on the Windows development host)
prints its marker in VMX non-root.  The fail-closed property is demonstrated
by the pre-fix run of the same firmware: the missing publish produced the
drift, the refusal and POST `0xE3`.

**Measured after the loader fix (local, 2 vCPUs, `linux` variant, rebuilt
firmware).**  The same physical-entry ELF64 that died at `0x90000000` above now
reports its translation and runs at the kernel's own entry point:

```
[SELFTEST] ELF entry translation: 0x0000000000000006/0x0000000000000006 vectors OK
[SELFTEST] vmlinux: entry=0x0000000010000000 phnum=0x0000000000000005
[SELFTEST] vmlinux: jump -> 0x0000000010000000 (e_entry=0x0000000010000000)
[SELFTEST] ExitBootServices done
[SELFTEST] vmlinux: boot_params ready, jumping to the kernel entry (paging on)
PHYSKERNEL
```

and a second image whose entry performs the `startup_64` sequence - `wrmsr`
`MSR_GS_BASE`, load its own CR3, jump to the kernel-map virtual alias, write
CR4, read-modify-write EFER (SCE|NX), write CR0 as Linux does, CPUID - prints
one marker per step:

```
[SELFTEST] vmlinux: jump -> 0x0000000010000000 (e_entry=0x0000000010000000)
[SELFTEST] ExitBootServices done
[SELFTEST] vmlinux: boot_params ready, jumping to the kernel entry (paging on)
ABCDEFGH
```

`A` is the entry fetch at `0x10000000`, `B` the `MSR_GS_BASE` write, `C` the
CR3 switch to the image's own page tables, `D` execution at
`0xffffffff90000000` under those tables, `E`/`F`/`G` the CR4, EFER and CR0
writes, `H` a CPUID at the kernel virtual address.  COM2 in both runs contains
no `GUEST TRIPLE FAULT`, no `FATAL-HALT` and no `VM-entry failed`: the
CR0/CR4/EFER/CR3 handling the kernel needs on entry is exercised in VMX
non-root and is not what stopped the boot.

**Still not verified.**  No CI run has booted the real 6.10.14 kernel yet: the
loader fix above is local evidence (a rebuilt firmware plus an ELF64 with the
CI kernel's metadata) and a commit.  The Windows development host cannot build
a Linux vmlinux, so "the kernel prints to COM1 / reaches init" is still
unproven - what is proven is that the loader now enters the kernel at the
kernel's own physical entry and that the guest survives the exact privileged
sequence `startup_64` performs there.  The three arms remain
`continue-on-error` and EXPERIMENTAL, and the required gate stays green on the
launcher arm while they are still red.

> **Superseded 2026-12-08**: a CI run has now booted the kernel to `/init`.
> See "The Linux guest booted: `linux-2cpu` is green and gating", below.

**Branch gate, measured (2026-12-07).**  The required gate is green in run
**47797032809** on `ci/linux-guest`: total **20.5 min** (warm caches), of
which the launcher boot is **0.8 min** and reports `KAT 173/0` (static floor
169, 203 `[Sse42Hv]` lines, self-test 15/0, guest CPUID vendor `Sse42HvDxe`);
`kernel` 0.8 min, `ovmf` 4.7 min (all three variants), `bochs` 0.2 min.
The experimental arms ran in the same run for 10.3 min (2-CPU), 10.3 min
(x2APIC) and 15.3 min (S3); all three are `continue-on-error` and their
failure does not change the run's success, which is why the green result must
be read together with this section.

**Merged gate, measured (2026-12-07).**  The same gate is green on `master`
in run **47809771183** (commit `7c885ec`): the launcher arm reports
`KAT 173/0` (`[SELFTEST]` evidence and the guest CPUID vendor leaf are in the
run annotations), and the three Linux arms are the red, continue-on-error
arms.  Their captures are what identified blocker 4 above: COM1 ends at
`[SELFTEST] vmlinux: entry=0x0000000010000000 phnum=0x0000000000000005` ...
`jumping to the kernel entry (paging on)` and COM2 ends with the panic
screen's `GDTR/IDTR` tail and `FATAL-HALT: code=0xEE reason=2 field=0`.

### The Linux guest: `linux-2cpu` is green and gating

Run **48081617616** (commit `fd871d9`) is the first hosted run in which the
real 6.10.14 guest booted under VMX: the kernel accepted the loader's
`boot_params`, unpacked the initramfs, ran `/init`, the guest printed
`GUEST: DONE`, and the arm's assertion step exited 0 with an **empty**
`assertion-errors.txt`.  The captures are
[`docs/logs/rig-linux-2cpu-run-48081617616-com1.txt`](logs/rig-linux-2cpu-run-48081617616-com1.txt)
and
[`docs/logs/rig-linux-2cpu-run-48081617616-com2.txt`](logs/rig-linux-2cpu-run-48081617616-com2.txt).
After that run the arm's `continue-on-error` was removed: it is now part of the
required gate.  The first gating run is **48088907693** (commit `3ef18c8`),
green with every step `success` and no `continue-on-error` to hide a failure;
that run also carries the assertion fix described under "guest markers" below.

**What the boot looks like, line by line** (COM1, in order):

```
[SELFTEST] boot_params=0x0000000000010000 hdr.version=0x000000000000020f hdr.type_of_loader=0x00000000000000ff ...
[SELFTEST] screen_info: VESA LFB 1280x800x32 lfb=0x0000000080000000 pitch=5120 (GOP) - framebuffer console possible
[    1.036201] RAMDISK: [mem 0x214f5e90-0x214f6fff]
[    1.045281] Allocated new RAMDISK: [mem 0x3ff6f000-0x3ff6f95e]
[    1.056828] Move RAMDISK from [mem 0x214f5e90-0x214f67ee] to [mem 0x3ff6f000-0x3ff6f95e]
[    2.028240] Kernel command line: console=tty0 console=ttyS0,115200n8 earlyprintk=serial,ttyS0,115200 earlycon=uart8250,io,0x3f8 ...
[    3.185169] smp: Brought up 1 node, 2 CPUs
[    3.436960] Unpacking initramfs...
[    3.447320] Freeing initrd memory: 4K
[    3.836951] Console: switching to colour frame buffer device 160x50
[    3.871450] fb0: VESA VGA frame buffer device
[    5.330413] Run /init as init process
GUEST: entry build=2cpu
GUEST: kver=Linux version 6.10.14 (runner@runnervm5g69j) ...
GUEST: cmdline=console=tty0 console=ttyS0,115200n8 earlyprintk=serial,ttyS0,115200 ... nokaslr acpi_rsdp=0000000003fb7e000
GUEST: cpuinfo processors=2
GUEST: online=[0-1]
GUEST: madt type9=0 type0=0
GUEST: X2APIC-ABSENT
GUEST: SMP-OK
GUEST: DONE
```

The marker wait ended at 54 s with `marker_seen=1`; COM2 carries the driver's
`[KAT] === Summary: 174 passed, 0 failed ===` - the floor at that commit was
170, and the committed log
([`docs/logs/rig-linux-2cpu-run-48081617616-com2.txt`](logs/rig-linux-2cpu-run-48081617616-com2.txt))
is the evidence for 174.  The current battery is larger (265 `KAT_PASS` sites
-> 269 runtime labels) and that number is **not** attributed to this run, which
predates it.  The following markers are from the same run:
`detected 2 logical CPU(s)`, `initialising VMX`, `launching BSP guest
(VMLAUNCH, deferred)`, `ExitBootServices: host state is in reserved memory`
and the post-EBS `MODE CR3w ... efer=0xD01` stream - no triple fault, no
`FATAL-HALT`, no VM-entry failure, no launch-gate refusal.  The boot is under
the hypervisor, not a bare-metal fallback.

**What `rip=0x1000004D` was.**  The 2026-12-07 traces ended on
`MODE CR3w cpu0 rip=0x1000004D` and it was read as "the place the boot stopped".
It is not.  Disassembling the run's own `vmlinux` (`nm` puts `startup_64` at
`0xffffffff90000000`, so physical `0x10000000`):

```
ffffffff90000043: 48 8d 0d b6 bf db 00   lea    0xdbbfb6(%rip),%rcx   # early_top_pgt
ffffffff9000004a: 48 01 c8               add    %rcx,%rax
ffffffff9000004d: 0f 22 d8               mov    %rax,%cr3     <-- 0x1000004D
ffffffff90000050: ff 25 9a ea e1 00      jmp    *0xe1ea9a(%rip)       # common_startup_64
```

`0x1000004D` is `startup_64+0x4d`, the `mov %rax,%cr3` that installs the
kernel's own early page tables - the 9th VM exit after `ExitBootServices`
(`POSTEBS n=9`, a CR3 write, which is why the trace printed it at all).  The
guest kept executing past it; the bounded trace simply stopped reporting.  On
the pre-`CONFIG_MCORE2` kernel it then died at the first `printk` formatting
step (`vsnprintf`/`SARX`, `cgroup_init_subsys`/`SHLX`), which is why nothing
reached the console.  With the ISA pinned, the same instruction executes and
the boot continues.

**Why the initrd was ignored, and the fix.**  The loader had published
`ramdisk_image=0x214f5e90` / `ramdisk_size=0x95f` all along (its own log shows
them), but `arch/x86/kernel/setup.c` (6.10.14) throws an initrd away unless
`boot_params.hdr.type_of_loader` is non-zero:

```c
static void __init early_reserve_initrd(void)
{
	...
	if (!boot_params.hdr.type_of_loader || !ramdisk_image || !ramdisk_size)
		return;		/* No initrd provided by bootloader */
}
```

`reserve_initrd()` opens with the same test.  A raw `vmlinux` carries no setup
header for a boot loader to stamp, so the field was zero: no `RAMDISK:` line at
all, no initramfs, and three seconds later
`VFS: Cannot open root device "" ... Kernel panic - not syncing: VFS: Unable to
mount root fs on unknown-block(0,0)`.  `harness/SelfTest.c` now writes `0xFF`
(the boot protocol's "undefined boot loader") in both boot paths,
`PublishTypeOfLoader()`, and logs it, so the handoff is self-describing.  The
kernel then relocates the ramdisk into mapped RAM itself
(`Allocated new RAMDISK` / `Move RAMDISK`) because `0x214f5e90` is outside the
range its early tables map - that relocation is the kernel's, not the loader's,
and it is visible in the log above.

**The screen: a GOP needs a PCI VGA.**  Until this run the guest's `console=tty0`
had nothing to paint on: Bochs exposes its VGA adapter as a *legacy ISA* device
unless a PCI VGA is configured, OVMF's `QemuVideoDxe` therefore never binds, the
firmware has no Graphics Output protocol, and the loader's `screen_info` could
only describe VGA text mode - the kernel then says `Console: colour dummy device
80x25`, registers no `fb0`, and a capture is blank by construction.  `run-rig.sh
--pci-vga` adds `pci: enabled=1, chipset=i440fx, slot1=pcivga` (the same device
the `bootmenu-pcivga` arm uses); the loader then logs
`screen_info: VESA LFB 1280x800x32 lfb=0x80000000 pitch=5120 (GOP)` and the
kernel brings up `fb0: VESA VGA frame buffer device` + fbcon at 160x50.

### The capture hook was fixed first - and the frame was still the firmware's splash

The `0xFF` frame had a measured cause, and it was not a raw RAM read.  Bochs patch
`0003`'s `BX_VGA_RGB` read the frame with `DEV_MEM_READ_PHYSICAL()`, which *does*
walk the memory-handler chain (`BX_MEM_C::readPhysicalPage()`); it answers `0xFF`
through that chain's "bogus memory" branch when **nothing decodes the address**.
On this arm the guest moves the address: at tick 85,422,258,804 Linux re-assigns
the VGA's PCI BAR and the run's `bochs.log` records it in two adjacent lines -
`Memory access handlers unregistered: 0x80000000 - 0x80ffffff` then
`Register memory access handlers: 0xc0000000 - 0xc0ffffff` /
`BAR #0: mem base address = 0xc0000000`.  The geometry `BX_VGA_GEOM` carries the
base the *loader* published (`0x80000000`, from `boot_params.screen_info`), so
from that tick on the frame read an address the adapter no longer serves and the
whole 4,096,000 bytes were `0xFF`.  The adapter had moved its window; the hook
was reading a stale address, which is why the same `0xFF` came back at the old
BAR and at Bochs' legacy base `0xE0000000` (never decoded in this PCI
configuration).

Patch **0008** fixes the hook: it asks the adapter where its window is
(`get_lfb_base()`/`get_lfb_size()`), reads through
`bx_devices.pluginVgaDevice->mem_read()` - the entry the emulated CPU uses for
that range - follows the window when the geometry's base is stale (logged
`BX_VGA_RGB: 0x80000000 is not served by the VGA adapter ... read the adapter's
live window 0xc0000000-0xc0ffffff instead`), and **fails by name** on a flat
frame (`capture FAILED (FLAT-FRAME)`, no file written) instead of publishing
garbage.  Measured locally on the run's own firmware and guest container: the
frame after the move is no longer `0xFF` - 4,096,000 bytes with **106 distinct
byte values** - so the hook works.

What that frame *contained* was a different, guest-side fact, and it was **not**
the Linux console: the captured pixels were the firmware's TianoCore splash, and
the frame content did not change after the first capture.  The kernel's `fbcon`
output was therefore **not reaching the emulated adapter** in this configuration,
and the new open item was named: the guest's framebuffer writes do not land in
the device after the BAR is re-assigned.  That open item is closed by patch
`0015`, below.

### The emulated ACPI window, not the hook or the timing

The note above named the BAR move but not *why* Linux
made it.  The answer is in the guest's own log, at 3.30 s, before `vesafb`
binds:

```
pci_bus 0000:00: root bus resource [mem 0xc0000000-0xfebfffff window]
pci 0000:00:02.0: BAR 0 [mem 0x80000000-0x80ffffff pref]
pci 0000:00:02.0: BAR 0 [mem 0x80000000-0x80ffffff pref]: can't claim; no compatible bridge window
pci 0000:00:02.0: BAR 0 [mem 0xc0000000-0xc0ffffff pref]: assigned
vesafb: framebuffer at 0x80000000, mapped to ...
```

The root bus window is exactly the PCI0 `_CRS` in Bochs' pre-compiled DSDT
(`iodev/acpi_dsdt_aml.h`, generated from `bios/acpi-dsdt.dsl`): it hard-codes
`0xC0000000-0xFEBFFFFF`.  That is the aperture OVMF uses when the low RAM ends
at 3 GB, but this arm runs `megs: 1024`, and OVMF's 32-bit aperture for 1 GB
starts at `0x80000000` (`PlatformQemuUc32BaseInitialization`: the largest
power-of-two window ending at 4 GB that starts above RAM).  OVMF therefore
assigned the VGA BAR at `0x80000000`, and the ACPI table told Linux it was
outside the host bridge window.  Linux did what it should with that
information: it re-assigned the BAR to `0xC0000000`.  `vesafb` is not a PCI
driver and keeps using `screen_info.lfb_base`, so the kernel painted
`0x80000000`, which after the move decoded nothing, while the adapter's live
window still held the splash.  The capture hook was reading the adapter
correctly the whole time; the guest was painting somewhere else.  (This is a
*test-harness* defect - the emulator's ACPI table contradicting the aperture
its own firmware used - not a defect in the driver or the guest.)

Bochs patch **0015** makes the DSDT's PCI0 `_CRS` window follow the RAM size:
it rewrites the DWordMemory descriptor's `_MIN`/`_LEN` (`_MAX` stays
`0xFEBFFFFF`) to the same power-of-two aperture OVMF computes, and repairs the
DSDT checksum.  With 1 GB RAM the window becomes `0x80000000-0xFEBFFFFF`
(length `0x7EC00000`); with 3 GB (the WinPE rig) it stays `0xC0000000` and no
byte changes.  The rewrite is logged:
`ACPI: DSDT PCI0 _CRS 32-bit window 0x80000000-0xFEBFFFFF (1024 MB of RAM); the compiled 0xC0000000 is the 3 GB case`.

**Measured, both directions, with the same firmware and guest container.**  A
local Windows build of the pinned baseline + all fifteen patches reproduces the
hosted failure without 0015 (Linux `can't claim` + `assigned`, `bochs.log`
unregisters `0x80000000`, final capture = TianoCore splash, 106 distinct bytes,
99.2% one value) and the fix with it (neither line, the BAR stays at
`0x80000000`, `bochs.log` never unregisters the window, final capture = the
kernel's fbcon screen: 159 distinct bytes, 20,241 lit pixels in the top 320
rows and 13 text bands below the fbcon logo).  Patch 0008's substitution path
is still there for a guest that legitimately moves the BAR, but this arm now
asserts that it does not.

**The frame the arm publishes, and what it asserts.**  `run-rig.sh` snapshots
the first complete frame `BX_VGA_RGB` produces (the firmware screen) to
`rig/vga-before.rgb`; the final frame at `GUEST: DONE` stays `rig/vga.rgb`.
Both are converted to PNG (`rig/vga-before.png`, `rig/vga.png`) and uploaded
with the run.  Step 11 fails unless, in the top 320 rows:

* the final frame has at least 2,000 lit pixels and at least 4 text bands
  *below* the fbcon Tux logo (rows 80-319) - the kernel's console text;
* the pre-console frame has fewer than 200 lit pixels there (it is the
  firmware screen, not a late snapshot of the console);
* the two frames differ in at least 2,000 bytes;
* and neither frame is flat (fewer than 16 distinct byte values) or the wrong
  size.

The measured final frame has 20,241 lit pixels and 13 bands, and 75,601 bytes
changed from the pre-console frame.  This is a content assertion: "not flat"
alone would still accept the 99.2%-black splash.

**What the arm asserts** (`assert-rig.ps1`, mode `linux-2cpu`): the loader's
container line, `hdr.type_of_loader=0xff`, the initrd image/size, the vmlinux
entry, the jump, `Linux version 6.10.14`, the kernel's own `RAMDISK: [mem 0x...]`
line, `Run /init as init process`, `GUEST: entry build=`, `GUEST: kver=`,
`GUEST: cpuinfo processors=2`, `GUEST: online=[0-1]`, `GUEST: SMP-OK`,
`GUEST: DONE`, the driver's KAT/launch/EBS lines and the fbcon lines; it
forbids `Kernel panic`, `VFS: Cannot open root device`, `GUEST: SMP-FAIL`, the
crash/triple-fault/VM-entry-failure/launch-refusal markers, a flat capture
geometry, the kernel's `BAR 0 ... can't claim` and `BAR 0 [mem ...]: assigned`
lines for the VGA, and `Memory access handlers unregistered: 0x80000000` in
`bochs.log`; and it requires the `ACPI: DSDT PCI0 _CRS 32-bit window
0x80000000-...` line, i.e. the patch 0015 rewrite actually ran.  It
cross-checks the mode the loader published against the geometry `BX_VGA_GEOM`
read, so a firmware that publishes one base and sets another is a named failure
rather than a plausible-looking PNG of some other memory.  Patch `0008`'s
live-window substitution remains the last line of defence for an arm that
legitimately moves the BAR; on this arm a move is now itself a named failure,
because it invalidates `screen_info` and the capture assertion together.

**Guest markers vs. the kernel's printk (a flake the first gating run found).**
The guest init writes to `/dev/console`, which is the same `ttyS0` the kernel
prints to, so a kernel message can land in the middle of a guest line.  In run
**48085999716** - the first run with `continue-on-error` removed - COM1 holds:

```
GUEST: entry bui[    5.844722] input: PS/2 Generic Mouse as ...
ld=2cpu
```

and the arm went red on `MISSING: guest banner` although the guest had booted
and printed it (the previous run passed only because the mouse probe happened to
land elsewhere).  The guest markers are therefore matched against a copy of COM1
with the kernel's timestamped spans - and the newline that belongs to them -
removed, which rejoins the guest's own bytes exactly as it wrote them; kernel
and loader markers still match the raw capture, so a real `Kernel panic` or a
missing `RAMDISK:` line is still found.  Replayed against that run's own capture
the assertion passes, and run **48088907693** is green with the fix.

**Still not verified.**  The `linux-x2apic` arm remains
`continue-on-error`/EXPERIMENTAL: the 2-CPU arm runs the xAPIC firmware, where
the guest correctly reports `GUEST: X2APIC-ABSENT`; the x2APIC arm's own claim
(the kernel's `x2apic: enabled by BIOS` on the x2APIC profile plus a type-9-only
MADT) is unchanged and still unobserved at 2026-12-08.  The S3 arm is no longer
in this list: since 2026-12-12 it completes the cycle (`WAKE-OK`,
`S3-OK cpu1_online=1`) and is required.  Nothing here says anything about real
hardware, and no screenshot is claimed (see above).

### Release-gate evidence and artifact-staging records (moved from the body)

These are the dated measurements and defect records behind the release gate;
the current behaviour is in "The release gate" above.

The log names both sets for every workflow, and the step summary carries the
same table.  The lines below are from release run **48449089229**:

```
  rig: run 48444171851 attempt 2 status=in_progress aggregate_conclusion=None
    required jobs (13) - these decide the gate:
      [success  ] GPT/ESP install
      ...
    ignored jobs (3) - non-gating by design:
      [failure  ] boot Linux x2APIC guest - EXPERIMENTAL, not required (...)  <- `continue-on-error: true` in rig.yml
      [in_progress] boot Linux 2-vCPU S3 guest - EXPERIMENTAL, not required (...)  <- `continue-on-error: true` in rig.yml
```

**Measured.**  `rig` run **48441880934** (`bbc622f`) is `success` with all
three experimental arms red; the gate reads `13/13 required success`, `3
ignored (3 red)`.  `rig` run **48444171851** (`8bc346d`) had its required
`GPT/ESP install` arm red in attempt 1; attempt 2 re-ran it green while the
x2APIC arm stayed red and the 2-vCPU S3 arm was still running, and release run
**48449089229** published `usb-2026.12.10-8bc346d` from that state.

**The API returns every attempt unless asked.**  The first landing of the
job-level gate asked the jobs API for `filter=all`; on a re-run that payload
carries the attempt-1 `failure` next to the attempt-2 `in_progress`, and run
**48448171996** refused the release on the stale conclusion (it printed
"required jobs (26)").  The gate now asks for `filter=latest` and keeps only
the newest `run_attempt` per job name; the same run then read 13 required / 3
ignored from attempt 2, and the release gated on that.

The `probe` job stages exactly the nine release assets into one directory and
uploads that directory as the `bootusb-probed` artifact: the image, its
`.sha256`, the `.zip` and `.xz` copies with a `.sha256` each, the release
notes, and the two JSON evidence files.  The staging is the fix for the defect
that made this step fail on every commit: the artifact was uploaded
with `art/...` entries listed next to `probe/`, and `upload-artifact` sets the
artifact root to the least common ancestor of its entries - the workspace root
- so the image arrived under `art/` inside the artifact and `publish`'s first
`test -f Sse42Hv_BootUSB.img` exited 1.  Measured on run **47986416833**
(commit `6adead6`): the job died six seconds in, after the artifact had
downloaded successfully, having produced no error of its own beyond
`Process completed with exit code 1`.  The same step had a second, independent
failure waiting behind the first: the probe used to boot the downloaded image
in place, and Bochs opens a flat image read-write while DUET writes its NV
variables (`\EFIVAR.BIN`) back into the FAT volume during boot.  On the
artifact of run 47986416833 the image that had been confirmed as `91f4f35d...`
hashed `6a3af264...` after the three arms - 2,213 bytes rewritten inside the
partition (`0x184052..0x1858C8`) - so `sha256sum -c` could never pass, and the
bytes a naive upload attached would not have been the bytes the probe
validated.  Each arm now boots a byte-identical copy under `boot/`; `art/`
stays pristine and the staging step re-runs `sha256sum -c` after the arms, so
a future regression is a red run, not a bad release.

- The compressed-assets measurement was taken on the published image
  `usb-2026.12.08-c8e7a77` (sha256 `24ea4424...`).

### USB-probe, KAT-parity and Windows-guest intro records (moved from the body)

These are the dated records behind the release-gate probe, the KAT profile guard and
the Windows guest introduction; the current state is above.

**Run 47810115178: the USB arm never reached the image (2026-12-07).**
`gate` ✓, `image` ✓, `probe` ✗ (`PROBE (USB, gate)`, exit code 1), `publish`
skipped; the second run of the same commit (`47813117051`) failed the same
way.  The probe job ran 11:46:18-11:51:39: checkout, the `apt` install, the
cached Bochs restore and the 25 s OHCI smoke test account for roughly a
minute, so the arm consumed its whole `--seconds 240` hard timeout.  The only
annotation was `Process completed with exit code 1`; the job log is not
public, so the COM1 capture that would name the failing assertion cannot be
read from outside the run.

What can be excluded: the probe scripts and `mk_bootusb.py` are unchanged
across the merge; the image job's own structural verification passed; and the
same probe passes locally against an image this repository's builder
produced, with the project's pinned SeaBIOS 1.16.0, on both the USB and ATA
arms (`SSE42HV-BOOTMENU: begin` ... `driver ACTIVE - KAT passed` ...
`entries=0` ... `no bootable media - halting`).  That leaves the invocation:
the one unpinned input was `/usr/share/seabios/bios.bin` from `apt`, whose
size and boot behaviour are properties of the runner image rather than of
this repository.

Fixed in four places: the probe boots the SeaBIOS that the pinned Bochs
baseline ships (`bios/SeaBIOS/bios.bin-1.16.0`, now copied into `bochs-bin/`
and cached with the Bochs build, with the distribution copy as a *recorded*
fallback); the ROM mapping address is derived from the image size instead of
two hard-coded cases; a `--boot-deadline` stops an arm that produced no
`SSE42HV-BOOTMENU` marker at all after 90 s instead of burning the full
timeout; and a failing arm emits
`::error title=PROBE <tag> FAIL::...` plus the COM1 tail as annotations, so
the next red probe names its own state in public annotations.  None of this
changes what the gate requires: `publish` still needs a passing probe.  It is
unproven until a release run executes it.

Measured in run **47908179974** (job `KAT parity`): prod 173 passed / 0 failed
/ 197 labels, diag 173 passed / 0 failed / 198 labels, the only difference being
`RIP_PROGRESS`.  That run is also the record of the first version's failure: the
guard was strict about every label, so a diagnostic-only detector made the
whole `rig` workflow red while every required job in it was green.

It is on the push path because `release.yml` requires a green `winpe` run for
the release commit.  That requirement existed before the arm was green: the
assertion step had never executed at all, because its PowerShell argument
splatting was positional (`@('-Com1', $path, ...)`) and died on parameter
binding before reading a capture.  The guest had been reaching Windows for
weeks.  The trigger is landed with the fix that makes the step mean something;
`release.yml` is unchanged and still refuses a release without a green run for
the same commit.

> **Updated 2026-12-16.**  The job's OVMF work is no longer one 1-vCPU cell: it
> is two required cells - **WinPE S3 / VT-x** and **WinPE S3 / AMD-V** - each a
> 2-vCPU WinPE boot with the patch-0018 virtio-gpu device and the guest's own
> S3 ladder, gated in **five** stages (the four below plus stage 5, the
> ladder journal).  The old 1-vCPU console cell and the separate virtio-gpu arm
> are commented out in `winpe.yml`.  See "The WinPE S3 cells (2026-12-16)"
> below; the paragraphs here that speak of "the OVMF cell", one vCPU or "no S3"
> describe the 2026-12-13 configuration and are corrected in that subsection
> and in "What it does not prove".

### What it proves, in stages

The OVMF cells are graded in five stages: the four in the table below (the
2026-12-13 cell counted four), plus stage 5, the guest's own S3-ladder journal
(see "The WinPE S3 cells" below).

### The boot-menu chain's guest dies after the handoff - evidence chain and retraction

**The finding (run 49076427712, commit `07f7b3f`, 2026-12-13) - retracted.**
The boot-menu cell's WinPE guest was recorded as dying after the handoff:
`exit-summary why=ebs total=2` at 491.5 s, `MODE CR3w` alternating between two
kernel RIPs, a PM1a write at port `0xB004` with `armed=0 facs=0x0`, then
`access_read_linear(): canonical failure` lines and `console_settled_s=null`
at the 1500.6 s timeout.  The conclusion drawn then - "the DUET chain publishes
no ACPI tables, the S3 trust gate never arms and fail-closes, the guest is
dead, not slow" - was wrong.

**Why it was wrong** (each checked against the captures and the tree):

* The `MODE` trace stops after **96** printed events: `SSE42HV_MODE_EVT_PRINTS`
  is 96 (also in the `07f7b3f` tree), and the capture holds exactly 94 CR3w +
  2 EFER = 96.  The print budget ran out; the guest did not stop.  (Since
  `9de21e0` the print is behind `PcdSse42HvHotPathTrace`, FALSE in prod.)
* `access_read_linear(): canonical failure` and `XGETBV: OSXSAVE feature is not
  enabled in CR4!` are normal Windows activity: the healthy OVMF WinPE cells
  produce the same (125 canonical failures; 47-53 XGETBV warnings).
* `armed=0` was not the S3 trust gate failing: the same capture carries
  `S3 wake: no free page below 1 MiB (Out of Resources) - wake chain NOT armed`
  and `S3: wake chain could not be prepared (Out of Resources)`.  The sub-1-MiB
  window had exactly three free pages and the 3-page Gfx thunk took all of
  them.  Commit `19ed47d` (2026-12-16) shrank the thunk to 2 pages; the current
  boot-menu capture says `S3 wake: page 0x90000 ALLOCATED ... the Gfx thunk
  shrink to 2 pages left room for it` and `S3 ARMED (wake chain)`.  The PM1a
  write is `SLP_TYP=0 SLP_EN=0` -> `class=0` (forwarded); the classifier never
  refuses a write with SLP_EN clear, so nothing fail-closed happened there.
* `console_settled_s=null` cannot mean a dead guest: the console frame score
  (`--console-settled`, `--vga-geom 1280x800x32,0xC0000000`) needs a
  1280x800 framebuffer, and this legacy DUET chain has none (VGA text only;
  `[Gfx] VBE 4F03 refused`).

**Re-measurement (run 51171561174, diagnostic branch `diag/bootmenu-postebs`,
2026-12-22).**  The boot-menu cell was run with `why=ebs` removed from its
stop markers and a 45-minute budget (the four S3 cells skipped so the run
finished in one job): EBS at 676.9 s, then the same PM1a exchange, and the
guest wrote its marker to the WinPE disk
(`boot-menu disk evidence: boot-menu guest marker(s):
WINPE-CONSOLE-REACHED-51171561174-21512-23912`).  The cell's assertion stayed
green and the workflow run succeeded.  The first full `winpe` run with the
marker required (51183879770, 2026-12-22) was green: four S3 cells green, the
boot-menu cell ran 1,504.9 s and the attributable marker was
`WINPE-CONSOLE-REACHED-51183879770-13706-2587` (the flat cells' markers were
excluded).  The guest reaches WinPE user mode; the
post-EBS trace is the same as the healthy OVMF cells (S3 `armed=1 chain=1`,
PM1a `class=0`).  A local Windows-host run of the same release image and a
WinPE 25H2 media (`1800 s`, no `why=ebs` stop) showed the same post-EBS trace
and the guest still executing at the end (Bochs log activity, 149 canonical
failures, no halt/triple fault).

**What changed in the cell.**  The stop marker is the console marker only
(`WINPE-CONSOLE-REACHED|WINPE-WPEINIT-START`, which cannot fire on this chain),
so the cell runs its budget and then the disk scan is **required**: no
attributable marker fails the step.  Attribution now reads all five earlier
assertion files (`assertion.txt`, `assertion_vtx2.txt`, `assertion_amd2.txt`,
`assertion_flat.txt`, `assertion_flatamd.txt`) - before, the flat cells'
markers were not excluded.  The framebuffer console frame remains evidence
only (no framebuffer on this chain).  The earlier consolidation-regression
history (the three OVMF-only flags that silenced the chain, and the return to
the plain configuration) is unchanged and is in the previous revisions.

### How far the Windows guest actually gets - dated records

Moved from the body; the current state is in "How far the Windows guest actually gets" above.

### How far the Windows guest actually gets

The arm records the firmware console as well as the driver log: OVMF's console
is on COM2 (`PcdSerialRegisterBase=0x2F8`) and prints BDS's own boot-option
lines, so the capture shows the guest's progress even before Windows says
anything.  The deepest measured run reads:

```
[Sse42Hv] detected 1 logical CPU(s)
...
BdsDxe: loading Boot0002 "UEFI Generic 1234 BXHD00011 " from PciRoot(0x0)/Pci(0x1,0x1)/Ata(Primary,Master,0x0)
BdsDxe: starting Boot0002 "UEFI Generic 1234 BXHD00011 " from PciRoot(0x0)/Pci(0x1,0x1)/Ata(Primary,Master,0x0)
```

The `Ata(Primary,Master,0x0)` device path is the emulated PIIX3 IDE disk this
arm assembles, so BDS reading that disk and starting the Windows Boot Manager
is measured, not assumed.

**The assertion step had never run before 2026-12-12.**  A run that failed at
"Assert: driver KAT, Windows loader handoff, WinPE console if reached, no
crash" reads like a guest failure, but the job log says:

```
Cannot process argument transformation on parameter 'ExpectedCpus'.
Cannot convert value "-BochsLog" to type "System.Int32".
```

That is positional splatting of `@('-Com1', $path, ...)`: the string `-Com1`
was bound as the *value* of `-Com1`.  The step died before it opened a capture.
The committed assertion script passes on the same run's own artefacts (stages
1-3; the console was not observed), which is the control that separates "the
guest did not get there" from "the assertion never looked".  The boot step had
a second, independent blind spot: it polled COM2 with
`[System.IO.File]::ReadAllText`, which throws "used by another process" while
Bochs holds the log, so no marker was ever parsed and every run burned its
whole budget.  Both are fixed; the capture now uses `FileShare.ReadWrite`.

**The console is reached, and it is observed.**  On current master with the
corrected capture (`BX_VGA_GEOM="1280x800x32,0xC0000000"`) the framebuffer
shows WinPE 10.0.26100.1's desktop with its console window
(`X:\Windows\System32>wpeinit`) and the guest writes its marker to the boot
disk.  The local rig that proves the guest side is
`tmp/winpe-bisect/EVIDENCE.md` (three repeats, 0 Bochs crashes, EBS 598-653 s,
CPU1 SIPI 655-714 s); the hosted run's own numbers are in "Cost, measured".

Three measured findings are worth recording, because each cost this arm a red
run and none of them is visible in a design review:

* **No `fw_cfg` means no ACPI.**  Without the device, OVMF installs no ACPI
  tables, the guest has no `FADT`/`DSDT`/`PM1a` port, and the driver's S3 trust
  gate **fail-closes** (`FAIL-CLOSED: the ACPI sleep state is NOT TRUSTED`) and
  halts before Windows is reached.  This Bochs build generates the tables into
  fw_cfg (`iodev/fw_cfg.cc` -> `etc/acpi/tables`, `etc/acpi/rsdp`), which is
  why `rig.yml` enables it and passes the same gate.  The assertion forbids
  `FAIL-CLOSED`, so this cannot be mistaken for a boot.
* **The 2026-12-13 cell ran one vCPU because a 2-vCPU run stalled in AP
  bring-up under the then-current firmware.**  That stall does not reproduce on
  the current firmware (below), and the two 2026-12-16 WinPE S3 cells run **2
  vCPUs** with `NPROC=2` as required evidence.  The one-vCPU configuration is
  kept only in the commented-out 1-CPU arms in `winpe.yml`.
* **A guest ACPI power-off is not a crash.**  Bochs reports it as
  `>>PANIC<< ACPI control: soft power off` and the `nogui` display library
  exits with code 1 through its `exit()` stub.  The assertion allows that one
  panic and no other, and the boot step stops early when it sees it instead of
  burning the budget.

**S3 with this guest: the guest refuses (measured 2026-12-13, `docs/WINPE_S3.md`).**
`startnet.cmd` was baked into the WIM to write a stage marker, run `wpeinit`,
call `rundll32.exe powrprof.dll,SetSuspendState 0,1,0`, report the return code
and print a `DONE` marker.  With the console in view, all five markers are on
the boot disk and on screen, and the guest's own `powercfg /a` is the answer:
**S3 is not available - "Windows Preinstallation Environment does not support
this standby state"** (the graphics component disables it too).  The call
returns **rc 0 without sleeping**, so no `SLP_TYP=S3|SLP_EN` write ever reaches
PM1a_CNT and the driver's trap has nothing to catch; the only PM1a writes the
driver sees are `SLP_TYP=0` with `SLP_EN` clear (`class=0`, forwarded).  The
driver side is armed and measured in the same run (`ACPI S3 policy: ARMED -
\_S3 KEPT`, trap moved to the real port `0x604 -> 0xB004`, `S3 ARMED: dispatch
hook at 0xBEB25F47`, AP park page `0x9E000`), and the FACS waking vector used
by a *Windows* S3 therefore remains unmeasured - WinPE never writes one.  The
required synthetic `boot-ovmf-s3` arms still prove the whole cycle; what this
run adds is that the real guest will not ask for it.

**The later ladder run confirms it with the tools and the dGPU present (run 49842423562, VT-x).**
The 2026-12-16 cells inject `powercfg`, `pnputil` and `rundll32` into the media
and add the patch-0018 virtio-gpu device, so the guest runs its own ladder:
`VGPU-LADDER-START` -> `VGPU-BEFORE-SLEEP` -> `VGPU-AFTER-SLEEP rc=0` ->
`VGPU-LADDER-DONE`, with `powercfg /a` still reporting S3 unavailable for
"Windows Preinstallation Environment" and "Graphics", and the hypervisor's only
PM1a writes being `SLP_TYP=0`/`SLP_EN` clear.  The ladder, the verbatim output
and the viogpudo `SUBSYS` finding are in `docs/WINPE_VGPU_S3.md`; the cells and
the gated journal markers are under "The WinPE S3 cells (2026-12-16)".

**The 2-vCPU stall above does not reproduce on the `3a757f0` firmware.**  The
local arm with **2 vCPUs** reached the console (window at 1511 s, `startnet.cmd`
running at 1532 s, the guest's `DONE` by ~1755 s) with Windows' own SIPI
bringing CPU1 up at 1098 s (`CPU1: SIPI vec=0x01 -> launch`).  Since 2026-12-16
the required WinPE S3 cells use **2 vCPUs** and require `NPROC=2`; the 1-vCPU
cell survives only as the commented-out history arm in `winpe.yml`.

### WinPE cost and source-tree records (moved from the body)

**The arm was also red on the source-tree move, and that is the reason it could
not be measured from `master` for a day.**  Run **49058613010** (commit
`3a757f0`) failed the `firmware` job's "Build the WinPE-arm firmware" in **2 s**
with `Sse42HvDxe.inf(32): error 000E: File/directory not found in workspace ...
DxeMain.c`: the source-tree step 4/4 updated `build-profiles.ps1` and
`prepare-ovmf.ps1` to stage the eight `hw/` module trees, but not
`prepare-winpe-firmware.ps1`, which still copied only the (now empty) repository
root plus `hw/svm/`.  It now stages `hw/{vmx,emu,cpuid,s3,guest,platform,gfx,svm}`
like its siblings and refuses to build if any source named by the staged INF is
missing, listing every missing name.

### PCI-VGA thunk, build pins and CI coverage records (moved from the body)

These are the dated mechanism, build-pin and CI records behind the PCI-VGA and
DUET/CSM coverage; the current state is in "What CI deliberately does not cover" above.

  **Confirmed mechanism (2026-12-07).**  The 16-bit handler is entered with a
  far call and returns with `IRET`, which pops EIP, CS and **EFLAGS**.  The
  thunk reserves only the 4-byte far return address at the top of the real-mode
  buffer, so the EFLAGS word is `RealModeBuffer + RealModeBufferSize - 2` -
  uninitialised memory.  When it contained `TF=1` (measured: `0x7361`), the
  single-step trap was delivered after `mov cr0` had entered long mode while
  the thunk's dummy real-mode IDT (`base 0, limit 0x3FF`) was still loaded:
  `#GP -> #DF ->` triple fault.  The frame is `EFLAGS=0x00017102`,
  `CS:8b00 RIP=0x93`, `jmpf 0x0038:0x0008b09b`; Bochs logs
  `interrupt(long mode): gate descriptor is not valid sys seg` x3 and
  `3rd (13) exception`.  The confirmation is a COM1 print of the word plus a
  seeding A/B: writing `0x0102` there made the fault frame report
  `EFLAGS=0x00010102`, and writing `0x0202` removes the fault.  Full evidence:
  [`../hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](../hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md).

  **Fix and shipped bytes.**  DUET patch
  `hw/duet/patches/0007-duetpkg-biosvideo-thunk-eflags.patch` writes `0x0202`
  (bit 1 + `IF`; `TF=0`, `NT=0`) to that word before every `AsmThunk16`.  The
  thirteen-patch series still applies to the pinned `edk2-stable201808`
  (`cb5f4f45`); the FV was rebuilt with Python 2.7 + GenFds + VS2019 (the
  documented local path) and for the patch-0007 build `Efildr20` was
  `D26888A4D7D3676D95761917D151056579AC2546C76A06EC2EC25140CF923EEE`
  (`DUETEFIMAINFV.Fv`
  `E64FBF2E64000D11ADE393FA69398A2B6BC68509C1B1DC7B4CB917DA146F02E3`).
  The rebuilt release image is
  `854814DEB366F4759B893B9CF9693731F890D44C9B4EF7FEE8E8FF2AE568B1A5`
  (269,980,672 B, deterministic on a second build) and `verify_bootusb.py`
  passes.  Measured: `slot1=pcivga` now reaches `SSE42HV-BOOTMENU: begin`,
  reports `driver ACTIVE - KAT passed`, `entries=0`,
  `no bootable media - halting` in **130.5 s** with **0 resets** (before: a
  triple-fault loop, 2 resets in 90 s); with a payload on the volume the menu
  lists `entries=2`, boots entry 1, and the payload prints
  `SSE42HV-PROBE-PAYLOAD: started`, `ExitBootServices returned` and
  `HYPERVISOR GUEST CONFIRMED`.  The ISA-VGA release-gate configuration is
  unchanged (same markers, 126.1 s, no fault markers).

  **Patch 0008 (single storage path, now read-write) rebuilt the FV again.**
  The native USB, ATA/SCSI and ISA-floppy block drivers are gone from the FV,
  so GenFds emits a smaller volume: `DUETEFIMAINFV.Fv`
  `585DFC370FFCFA50051EA65B1EF82060AFF158411E81F9981D8DF51C02FB0892`
  (851,968 B) with `Efildr20`
  `B34861E1FA325C6601E70DFD3AA8517EE9A3F77B232A9F1E4ABB560B854F31C9`
  (483,328 B) and `Efildr20Pure`
  `7D7DD2010800074F3C24ACFCE5360E0FAD9190E8B42908061D8D1C872FF51D18`
  (398,794 B).  The documented `build_fv_ci.ps1` run reproduced that FV
  byte-for-byte after a clean rebuild.  The first INT13 attempt had a
  **read-only** `BlockIo` and was reverted; this one implements `AH=43h` with
  a CHS `AH=03h` fallback, latches `Media.ReadOnly` only when the BIOS reports
  write protection, and resets the drive after every write.  The Bochs/SeaBIOS
  probes with only the INT13 block driver boot the image as an ATA disk and as
  an OHCI USB disk, list `volume 0 label=SSE42HV hd0p1`, list two volumes
  (`hd0p1` and `hd1p1`) when a second disk is attached, and the `NVF` arm
  persists `\EFIVAR.BIN` across two cold resets.  The release gate rebuilds its
  driver and menu from source, so its image hash is recorded per release.

  **CI coverage.**  `rig.yml` has `bootmenu-pcivga`: it boots the
  release-candidate image from this commit with
  `pci: enabled=1, chipset=i440fx, slot1=pcivga`, checks that the image's
  `EFILDR20` is the loader pinned in `hw/blobs/SHA256SUMS`, and requires the
  menu/driver/KAT markers while forbidding `GUEST TRIPLE FAULT`.  It is a
  **required** job since 2026-12-08.  The first hosted run, **47931574605**
  (commit `c3d198d`, 2026-12-07), failed before the boot at "Prove the image
  carries the EFILDR20 that patch 0007 rebuilds": the pin was compared case- and
  CR-sensitively (fixed in `72e8493`).  Run **47932123714** (commit `72e8493`)
  was the first green run and every push run since has been green, including
  **47971975014** (`a35e401`, job **147160880523**).  The triple fault itself
  was reproduced and fixed locally before this job existed - that history is in
  "Confirmed mechanism" above, not in a run.  The ISA release gate
  (`usb-release`/`usb-payload`/`ata-release`/`two-drives`) remains the release coverage.
  The DUET *firmware build* is now in CI (`build.yml` `duet-fv`, gating since
  run **47943729662**), so a DUET source change that stops reproducing the
  committed FV fails `build.yml`; the committed `Efildr20` remains the artefact
  the job tests, and a future DUET source change still records its local
  rebuild in `hw/duet/README.md`.

### GPT/ESP install arm records (moved from the body)

**The NVF gate and the INT13 re-land (2026-12-09).**  The first INT13
`BlockIo` was reverted because it was **read-only**: every consumer downstream
became read-only, so the menu could not save its configuration, the installer
could not write MBR/VBR/ESP, and FSVariable never discovered the store
(`NVF: flush ... raw=0`, `NVTEST: boot number = 1` forever).  The re-land is
read-write from the start (`AH=43h`, CHS `AH=03h` fallback, `AH=0Dh`/`AH=00h`
after every write), and the acceptance tests that failed the first attempt are
now arms: Arm 13 (configuration save and reload), the install/installed-boot
arms (MBR/VBR/ESP), and **Arm 14**, the permanent `NVF` gate this section
describes.  A regression to a read-only device turns Arm 14 red at
`raw=[1-9]`, which is exactly the measurement the revert brief asked for and
master did not have.

**First failure, first green, and the gate.**  The first hosted run,
**47955336341** (commit `bec5098`, 2026-12-08), failed at Arm 1+2: `phase0-ata`
passed, but `phase0-usb` lasted 2.0 s, wrote no COM1 bytes and was reported as
missing `SSE42HV-BOOTMENU: begin` and `driver ACTIVE - KAT passed` - the hosted
Bochs had been built without the OHCI model (`usb_ohci: enabled=1` was
rejected).  `f526941` made that case a recorded **SKIPPED** instead of a pass,
and run **47956503961** was the first green job (USB arm skipped); `87cb281`
built UHCI/OHCI/EHCI into the rig's Bochs (its own run, **47965856322**, failed
in that Bochs build and skipped this job); and **47966385377** (commit
`64a4613`) was the first run in which every arm that existed then - phase0 ATA
and USB, install, installed-boot, uninstall, FAT16 and its negative control -
**executed and passed**.  Runs **47962786784**, **47967975578**, **47968098453**
and **47971975014** have been green since.  On the tip **`a35e401`** (run
**47971975014**, job **147160880422**) every arm passed again: phase0 ATA
25.4 s, phase0 USB 33.0 s, install 30.4 s, installed-boot 26.1 s, uninstall
29.3 s, FAT16 18.9 s, FAT16 negative control 31.3 s.  `continue-on-error` was
therefore removed and the job renamed from "GPT/ESP install - EXPERIMENTAL, not
required" to "GPT/ESP install"; a failure now fails the required `rig` gate.

**The bypass verdict and the persistent configuration (2026-12-08).**  Two
further arms were added with the change that made the replaced-loader case its
own verdict and gave the menu a settings file.  Arm 12 boots the **shipped**
menu against the same patched target and requires the menu's own red
`HYPERVISOR BYPASSED` banner plus `timeout - every entry is bypassed`, with
`timeout - booting entry` forbidden - a regression to silent auto-boot fails
it.  Arm 13 boots one config-autotest image twice: the first boot proves the
fail-open parse (a planted broken file is logged and ignored), writes
`Timeout=4`/`DefaultEntry=2` and reads it back; the second boot must restore
both from `\SSE42HV\BOOTMENU.CFG`.  Both are green in the local Windows Bochs
rig before being committed; they gate with the same job as the arms above.

**Measured, 2026-12-08.**  Before the deep rescan (Windows host; hosted `rig`
run `47980022017` on `cef8a60`): forward `volumes_before=[(0,"SSE42HV hd0p1",
268932096)]`, `volumes_after=[(0,"INSTALL hd0p1",268932096)]`,
`entries_before=[]`, `entries_after=[]`, verdict `label-only`; reverse kept the
one `\shellx64.efi` entry under the new `SSE42HV` label, verdict `label-only`.

### Boot-menu feature arm records (moved from the body)

These are the dated records of the boot-menu feature arm; the current state is in "The boot-menu feature arm" above.

**Backup semantics: the target's bytes, and the defect this arm found
(2026-12-12).**  `BackupBeforeWrite()` used to copy each file it was about to
replace from the **volume the menu booted from** (the stick), on the comment's
assumption that it was "the only copy that exists before the install".  On a
disk that already boots Windows it is not: `\EFI\BOOT\BOOTX64.EFI` there is the
Windows Boot Manager, so the backup held *this project's* menu and `[U]` put our
loader back instead of the file the install displaced - an uninstall that undoes
nothing.  The installer now copies the **target's** own file (still write-once;
a target without the file still gets no backup).

The first hosted run of this arm **measured the defect and recorded it as the
contract**: `probe_menu_features.py` asserted `backup == the stick's bytes`, so
the arm was green precisely because the bug was there, and `docs/CI.md` said so
in this paragraph.  The arm now asserts `backup == the target's pre-install
bytes`, which the fixture makes distinguishable (its target files are this build
plus a trailing `STALE`).  Against the fixed installer the old assertion fails,
and that red is the counterfactual: run **49014522130**, job **150763041393**
(`OFFLINE \SSE42HV\backup\files\BOOTX64.EFI holds the backed-up source bytes`).
A regression back to copying from the boot volume fails the same two
assertions.

### Original body passages rewritten in place (verbatim archive)

The strict-current-state cleanup rewrote the following passages in place; their
original wording is kept here so no measured detail or counterfactual is lost.

#### The USB boot arm in CI (first version)

`rig.yml`'s `bochs` job now configures Bochs with `--enable-usb` (UHCI),
`--enable-usb-ohci` and `--enable-usb-ehci` (plus the rest of the committed
`hw/bochs/config.h` feature set), and a new startup step runs the binary with
all three controller directives and requires its own
`USB support: UHCI OHCI EHCI` line.  The cache key was bumped to `v5`, so the
first run rebuilt the emulator instead of restoring the USB-less binary.

Run **47966385377** (commit `64a4613`): the USB arm of `bootmenu-gpt` ran
**without `--allow-skip`** and **PASS**ed - `SSE42HV-BOOTMENU: begin` and
`driver ACTIVE - KAT passed` on COM1 (41,104 bytes) from the image attached as
an OHCI USB mass-storage device, with both ATA channels disabled
(`RESULT_phase0-usb.json`, stick sha256
`3b7f5ebc04a9ad7b4f78cd32e36e78cddcb656bf08dec526cc473f5257580aad`).  The ATA
arm passed in the same job (25.6 s, 42,158 bytes) and the USB arm took 32.3 s;
the whole `bootmenu-gpt` job was 3 min 45 s.  The cold Bochs build
(configure+make) took **39 s** on the runner (41 s in the preceding run, same
source); the five USB controller objects compile in **4.4 s** of the build
(first `usb_uhci.cc` at 01:50:28.9, `ar libusb.a` at 01:50:33.4 in run
47965856322).

If the model were missing the arm would no longer skip: `probe_gptboot.py`
looks for the emulator's measured rejection of the `usb_ohci` directive and
fails with that line, the exit code and the USB/log excerpts it saw; a silent
early exit is also a failure, not a skip.

The same commit's other gates are green: `verify` run **47966385257** and
`build` run **47966385452**; the overall `rig` run **47966385377** is green,
with only the known EXPERIMENTAL Linux guest arms failing (they are
`continue-on-error`).

#### The OVMF (UEFI) boot-matrix row, before the current-state rewrite

| **OVMF (UEFI)** | **status: green for `boot-linux-2cpu` and `boot-linux-s3`; EXPERIMENTAL for `-x2apic`.**  `rig.yml` `boot-linux-2cpu` / `-x2apic` / `-s3`.  The arms boot the real 6.10.14 kernel from the pinned tarball through `harness/SelfTest.c`.  The early red history - the loader double-offset the kernel's physical `e_entry` (run 47809771183, fixed in `e83edd7`) and the BMI2 `#UD` cascade (run 47889048264) - is superseded: `linux-2cpu` reached `GUEST: DONE` on 2026-12-08 (run 48081617616) and `linux-s3` on 2026-12-12; both are required.  `boot-linux-x2apic` stays `continue-on-error` until its own claim is observed (see "The Linux guest arms" below).  The local rig *has* booted 6.10 to `/init` (`README.md` §8) - that is not this cell's evidence | **status: green to stage 4** (`workflow_dispatch`, nightly and push).  `winpe.yml` `winpe`.  Asserted on every gate run: driver KAT 0 failed, OVMF BDS starts the Windows Boot Manager from the emulated ATA disk, the **Windows OS loader** calls `ExitBootServices` under the hypervisor, and WinPE user mode is on the **corrected framebuffer** (the WinPE desktop + console window at the real VBE BAR `0xC0000000`) with the guest's own **disk marker** in the boot image.  The earlier "red" was the assertion step dying on positional splatting before it opened a capture, not the guest.  See "The Windows guest" |

#### The boot-menu boot-matrix row, before the current-state rewrite

| **boot-menu image (patched DUET legacy BIOS, release candidate) as the boot medium** | **status: green** (EXPERIMENTAL, continue-on-error; run **50944103694**, commit `2d47092`, 2026-12-21; history below).  `rig.yml` `bootmenu-linux`.  The image built (the `bootusb-image` artifact), SeaBIOS booted it, the menu loaded `Sse42HvDxe.efi` (`driver ACTIVE - KAT passed`), **enumerated the second volume** (`volume 2 label=LINPAY`), `entries=1`, the 10 s timeout selected entry 1, `LoadImage`+`StartImage` started `harness/SelfTest.efi` from that disk, the loader called `ExitBootServices`, and the driver's `exit-summary why=ebs total=52` proves the deferred VMLAUNCH fired inside it; from 2026-12-13 the prod profile also prints the backend gate, KAT summary, `initialising VMX` and `launching BSP guest` milestone lines, and this arm asserts them.  The **real 6.10.14 kernel was entered** at its physical entry `0x10000000`; the last guest RIP the hypervisor recorded was `0xffffffff90027c9e` (an EFER write in early CPU setup) and it printed **nothing** on COM1 for 600 s - no `Linux version`, no `Run /init`, no `GUEST: DONE`.  So the release-candidate chain and the handoff ordering are proven in CI; **the kernel boot itself is the open item**, not the menu.  **Updated in run 47883925461** (commit `4ded1f0`): the loader's new handoff log proves the command line (`earlyprintk=serial,ttyS0,115200` + `earlycon=uart8250,io,0x3f8` + `console=tty0 console=ttyS0`), the initrd (`ramdisk_image`/`ramdisk_size`, 0x95e bytes, no `initrd=` needed), 35 sane e820 entries (base/len/type; `boot_params` reserved at `0x3F8F6000`), and that the kernel is entered with `EFER=0xD01` (the loader programs it natively first, and the kernel's own `Setup EFER` write is then skipped).  The kernel still printed nothing for 600 s and produced no crash marker, so the silence survives the NX fix - see "Current status" and `docs/logs/` for the extract.  **Updated 2026-12-13** (run **49072031691**, commit `8b65229`): the silence is gone - the kernel prints `Linux version 6.10.14`, parses e820 on COM1, and then panics `Real mode trampoline was not allocated` (0.184 s: `No sub-1M memory is available for the trampoline`; 1.69 s: the panic; `com1_linux.out` of that run).  The handoff e820 itself shows the shape: the loader logs `low pages unavailable` and hands the kernel a single usable sub-1-MiB window (`e820[1] base=0x89000 len=0x3000 type=1`, between a reserved entry and ACPI NVS).  The same kernel passes every required OVMF arm, so the open item was this cell's memory map, not the kernel config.  **Updated 2026-12-21** (run **50944103694**, commit `2d47092`): **green** - `Run /init as init process` at 2.34 s and `GUEST: DONE` (75.4 s wall, `RESULT_linux.json` pass=true, zero assertion errors).  The fix was the CSM shrink in patch 0008, not `SelfTest.c`: the INT13 bounce 17 -> 4 pages freed 13 NVS pages below 1 MiB, the handoff e820 now carries a 10-page usable window at `0x86000` (was 3 pages at `0x89000`) plus `0x93000`, enough for `reserve_real_mode()`, and the trampoline panic is gone; the INT 13h path still works (DEDUP suppressed=2 exposed=0).  The arm stays EXPERIMENTAL (continue-on-error, not required). | **status: red** (EXPERIMENTAL; run **47867737029**, commit `2f5001c`, 2026-12-07).  `winpe.yml` `bootmenu-winpe`.  The release image's menu enumerated the WinPE disk (`volume 2 label=CLOVER hd2p1 512M`), listed **two** entries (`\EFI\BOOT\BOOTX64.EFI` generic and `\EFI\Microsoft\Boot\bootmgfw.efi` Windows), the 10 s timeout selected entry 1 and started the **Windows Boot Manager** from it (`Loading driver ... bootmgfw.efi`); Windows printed its own `Loading files...` progress.  COM2 recorded the driver's `exit-summary why=ebs total=2` - the **Windows OS loader's own `ExitBootServices`** inside the hypervisor, and the only component in that chain that can call it.  The WinPE console was **not** reached: the guest wrote the ACPI PM1a control (port `0xB004`, SLP_TYP=0) and the boot ended there.  The `BX_VGA_RGB` frame is blank (`bootmenu-console.png`, 4,783 B), so **no WinPE console screenshot is claimed**.  The job's assert step had failed on positional splatting before reading a capture; with named splatting it passes on the run's own captures (`BOOTMENU ASSERTION: PASS`, 2026-12-11 run 48884666581), so the cell is green for the **handoff**.  **What the cell asserts today (2026-12-13, corrected).**  The boot-menu chain is required: the menu markers, the boot of `\EFI\BOOT\BOOTX64.EFI`, and the driver's `ExitBootServices` handoff (`exit-summary why=ebs`, which is also the stop marker, so the cell reports the handoff instead of burning its budget on a dead guest).  The console observations - the framebuffer signature and the guest's disk marker - are captured as **evidence only**, never required: the guest dies after the handoff on this legacy DUET chain (run **49076427712**, commit `07f7b3f` - see "The boot-menu chain's guest dies after the handoff"), so a required console would be a red control that can never go green.  The probe still watches the framebuffer live (`--console-settled`), so a console that ever appears stops the run early; when the post-EBS death is fixed, making the console required on this cell is a one-line flag.  The OVMF cell above keeps the required console (stage 4 under `REQUIRE_CONSOLE`); the dead `REQUIRE_BOOTMENU_CONSOLE` dispatch input stays gone.

#### The S3 unconditional-arm paragraph, before the current-state rewrite

* **The unconditional arm is justified by a measured VT-x cycle, not by an
  intention** (`docs/S3_VTX_AP_RESUME.md`).  Both resume mechanisms the driver
  implements were measured end to end in Bochs: the FACS wake chain (the
  legacy-BIOS board's real condition) and the PI boot-script dispatch.  That is
  why `boot-ovmf-s3` is required: S3 is a feature the machine had before the
  hypervisor, and a machine that boots but cannot suspend is a regression, not a
  success.  `boot-linux-s3` adds the OS half of the same cycle on top: a real
  Linux guest through OVMF's 16-bit transfer, which only a kernel that publishes
  `FIRMWARE_WAKING_VECTOR` alone (Linux does) takes.  **Required since the AP
  half was closed** (`docs/S3_PI_16BIT_TRANSFER.md` sections 7.5 and 7.8): the
  firmware's own relocated AP loop runs under VMX, its halt becomes the
  `WAIT_FOR_SIPI` park before the OS resumes, and the OS's own INIT-SIPI-SIPI
  brings CPU1 back (`S3-OK cpu1_online=1`).  The previous round's fix - drop
  the firmware's own S3-resume SIPI while the transfer window is armed and
  leave the AP parked - was measured to stall the resume (`NotifyOnEndOfS3Resume`
  waits for every AP with no timeout) and is not in the tree.

#### The duet-fv gating and line-ending paragraphs, before the rewrite

It is a **gating** job.  Hosted run **47943729662** (commit `cf838a2`,
2026-12-07) passed every step and reproduced the volume on `windows-2022`
(`DUETEFIMAINFV.Fv` sha256 `E64FBF2E...`), so `continue-on-error` was removed
after that run.  Patch 0008 changed the volume (`585DFC37...` at the time) and
the unified thirteen-patch series re-pinned it to `C9AC7280...`; that is the
**0013-era** volume, superseded by the pin above (`7E12BCDE...`, the value
`build_fv_ci.ps1` carries and the job compares against on every run).  The same
script reproduced the unified volume byte-for-byte on the development host
(VS2019 14.29, two clean trees; the second build is the reproducibility proof in
`hw/duet/README.md`).
A failure here means the patch series, the toolchain paths or the pinned blob
has drifted - the job prints the rebuilt hash and the log tail in its
annotations.

**The first hosted attempt failed before the build, on line endings.**  Run
**47939482899** (commit `ebd858e`) failed step 5, "Fetch edk2-stable201808 and
apply the nine DUET patches": patch `0001` was rejected on all six of its files
with `patch does not apply`, so the build step never ran.  The patches were not
at fault.  `edk2-stable201808` stores the `DuetPkg` / `IntelFrameworkModulePkg`
files with CRLF *in the objects* (`DuetPkg/FSVariable/FSVariable.c`: 67,033
bytes, 1,992 CRLF, 0 LF), so the checkout is CRLF whatever `core.autocrlf`
says, and the committed patches carry CRLF context lines to match.  The old step
read each patch, rewrote it to LF (`-replace "\r\n", "\n"`) and applied it with
`-c core.autocrlf=false`, which disables git's CRLF-to-LF normalisation of the
base file: every context line then mismatched.  `git -c core.autocrlf=false
apply -p1` works only with the committed bytes -- the combination `verify.yml`
uses, and the one that reproduces the locally patched tree (536 files compared,
0 differences).

The step now extracts each patch from the git object database (byte-exact, so a
runner whose git converts line endings on checkout cannot alter it), checks the
extracted bytes against the committed blob hash, applies it with
`-c core.autocrlf=false apply -p1`, echoes every command's output and throws
with the command and exit code, so the next failure names its own cause.

#### The VT-x S3 legacy wake-chain paragraph, before the rewrite

**A base-branch regression the same run exposed.**  `s3legacy` did not set
`PcdSse42HvS3WakeChain` (the global default is FALSE and only `linuxlegacy` set
it), so the required VT-x S3 legacy leg printed `S3: wake chain DISABLED ...
S3 stays REFUSED` and every S3 assertion was missing.  `prepare-ovmf.ps1` now
sets it for `s3legacy` too; `s3launcher` keeps it FALSE because the PI
boot-script path does not use the wake chain.  This is independent of the AMD
back-end, and the run at `8c84d63` confirms it: both VT-x S3 legs pass
(`armed=1`, 1/1 AP parked and re-parked, the real OUT, the guest entered at its
vector).

#### The OS-level linux-s3 paragraph, before the rewrite

**The OS-level `linux-s3` arm is green and gating (2026-12-12).**  Its first
failure was the hypervisor's: the real kernel always takes OVMF's **16-bit**
`AsmTransferControl` transfer (Linux publishes only `FirmwareWakingVector`), and
that transfer used to run as a CPL-3 VM86 guest, where its ring-0
`rdmsr`/`wrmsr`/`mov cr4` `#GP`'d and the skip fallback looped (721,800 faults,
zero kernel instructions - `docs/S3_PI_16BIT_TRANSFER.md` section 1).  That is
fixed and the kernel now resumes (`WAKE-OK`).  The AP half that kept the arm
red after that is closed too: the firmware's S3-resume SIPI is now classified
and parked instead of launched as the OS's trampoline, and the OS's own
`INIT-SIPI-SIPI` brings CPU1 back (`GUEST: S3-OK cpu1_online=1`).
`docs/S3_PI_16BIT_TRANSFER.md` section 7.8 has the measurement; `boot-linux-s3`
is required in `rig.yml` since that fix, and the only Linux arm still
`continue-on-error` is `boot-linux-x2apic`.

#### The WinPE cost introduction, before the rewrite

Numbers from the runs named in the table, taken from their own step timings and
the job summary the workflow writes.  **These are the 2026-12-13 two-boot
numbers**; since 2026-12-16 the job runs **three** Windows boots - the two WinPE
S3 cells (each with the device-gated S3 ladder) and the boot-menu cell - so the
wall time is longer.  The first green three-boot run's numbers and run id:
`(to be filled in after the first gated WinPE S3 run)`.

#### The 44-minute analysis, before the rewrite

So the arm cannot be made cheap by these levers.  The substantial one was the
boot-menu cell's **1503 s**, and it turned out to be a dead guest, not slack:
the cell ends with `stop_reason=timeout` because the probe ran its whole budget
on a guest that had already died after the handoff (every marker it could ever
print arrived inside the first ~500 s - `exit-summary why=ebs` at 491.5 s in
run 49076427712).  The cell's stop-marker set now includes `why=ebs`, so it
stops at the handoff instead of burning the budget; the measured wall time of
the fixed cell is recorded with the first green run of the new configuration
(see "The boot-menu chain's guest dies after the handoff" below).  "Run
Windows once per push instead of twice" is no longer the lever and was never
the right frame: both cells boot Windows by design - the OVMF cell is the
required-console gate (stage 4), the boot-menu cell proves the
release-candidate chain and hands off - and the second cell's budget is now
bounded by its own evidence rather than by a timeout.

#### The usbswap hosted-run paragraph, before the rewrite

The hosted `rig` run for this change, **47987774896** (job `GPT/ESP install`
**147213263942**, commit `914ea23`), is green with both arms: `swap-forward`
**80.6 s** (`stop=booted-entry`) and `swap-reverse` **79.7 s**, and its public
annotations read

#### The "booted OS" caveat, before the rewrite

* **A booted OS in the required gate.**  `verify` and `build` have no guest OS;
  `rig` does: it builds a real Linux guest from the pinned kernel.org tarball
  (GPL-2.0, never committed or redistributed), and `boot-linux-2cpu` (green and
  gating since 2026-12-08) plus `boot-linux-s3` (green and gating since
  2026-12-12) boot it to `/init` and through an S3 cycle.  `boot-linux-x2apic`
  is still experimental, and the boot-menu cell's Linux arm still dies in the
  real-mode trampoline allocation (experimental; the boot-matrix table records
  the measurement).  A real Microsoft OS is only
  reached by the `winpe` arm (on the push path since 2026-12-12; see "The
  four-gate release"), which builds its WinPE image from
  the ADK at run time and deletes it with the job - no Microsoft payload is in
  the repository, in the Actions cache or in any artifact (see "The licence
  boundary" above).  A full Windows installation is still not covered anywhere.

#### The "2-vCPU launch" caveat, before the rewrite

* **A 2-vCPU launch in the required gate.** It is now in the required gate:
  `boot-linux-2cpu` boots the real Linux 6.10.14 guest on 2 vCPUs and is
  gating, and `boot-amd` runs the Turion model with 3 vCPUs.  The earlier
  single-vCPU launcher is no longer the only required launch; `boot-linux-s3`
  is required too since the PI resume's AP half was closed
  (`docs/S3_PI_16BIT_TRANSFER.md` section 7.8).  `boot-linux-x2apic` remains
  experimental (`continue-on-error: true`).

#### The 44-minute introduction, before the rewrite

The arm is **two Windows boots plus one firmware build**.  Step timings from the
green run's own job record (`winpe` job 02:23:57 -> 03:07:44 = **43.8 min**):
### Provenance removed from the body (strict-current-state cleanup)

Every project date, commit hash and CI run/job id removed from the body is
recorded here or in the moved-record subsections above.  The bullets below
cover the tokens that were removed in place (not carried by a moved paragraph).

* **Bochs USB boot arm (2026-12-07):** the USB arm of `bootmenu-gpt` ran
  without `--allow-skip` in run **47966385377** (commit `64a4613`); `verify`
  run **47966385257**, `build` run **47966385452** and the overall `rig` run
  **47966385377** were green.  The cache key `v5` was bumped for the
  USB-model rebuild (`usb_uhci.cc` first compiled at 01:50:28.9, `ar libusb.a`
  at 01:50:33.4 in run **47965856322**).
* **Boot matrix, OVMF Linux row:** the early failures were the loader's
  double-offset of the kernel's physical `e_entry` (run **47809771183**, fixed
  in `e83edd7`) and the BMI2 `#UD` cascade (run **47889048264**);
  `linux-2cpu` reached `GUEST: DONE` on 2026-12-08 (run **48081617616**) and
  `linux-s3` on 2026-12-12.
* **Boot matrix, boot-menu rows:** `bootmenu-linux` was green in run
  **50944103694** (commit `2d47092`, 2026-12-21); earlier updates were run
  **47883925461** (commit `4ded1f0`) and run **49072031691** (commit
  `8b65229`); the WinPE boot-menu cell was first measured in run
  **47867737029** (commit `2f5001c`, 2026-12-07), its assertion passed on
  2026-12-11 (run **48884666581**), and the post-handoff guest death was run
  **49076427712** (commit `07f7b3f`).  `deep-rescan` was measured at commit
  `914ea23`, hosted `rig` run **47987774896** (patch 0007).
* **Four-cell S3 matrix:** the 2026-12-18 update was run **50384596883**
  (commit `71a60e0`); the 2026-12-21 three-cycle work was rig run
  **50714417895** and `winpe` run **50714417951** (commit `fd88f7d`); the
  2026-12-16 work and the 2026-12-21 updates are the dated records in the
  moved WinPE log.  `8c84d63` confirmed both VT-x S3 legs pass.  The
  `swap-forward` OHCI collision was observed in `rig` run **48162532358**.
  The v4 `[D]` builder (2026-12-10) added the two VOLDIAG producer/PCI lines
  and logged `pages=3 lines=62`.
* **Linux guest arms:** `linux-2cpu` became green and gating on 2026-12-08 in
  run **48081617616** (commit `fd871d9`).
* **Windows guest / WinPE S3 development log:** the `Update` markers removed
  from the moved log recorded these runs and findings (the paragraph under
  each marker is in "WinPE S3 and the virtio-gpu work" above):
  * 2026-12-18, run **50384596883** / `71a60e0`: the same four cells stay
    green; the virtio-gpu matches its INF, the WinPE PnP regression and the
    S3 reasons are measured.
  * 2026-12-18b, run **50394889870** / `958365b`: the PnP workaround binds
    viogpudo; the S3 refusal is unchanged.
  * 2026-12-18c, run **50403529153** / `656e5b6`: clearing the BCD `winpe`
    flag breaks the WinPE boot - red, reverted.
  * 2026-12-18d, run **50409122606** / `52cb41c`: green, with the
    display-stack probes.
  * 2026-12-19, run **50420990579** / `00538b9`: disabling MSBDD at run time
    does not work; the display stack is being changed to a virtio-vga.
  * 2026-12-19, run **50431021911** / `dc9449b`: the virtio-vga handoff
    clears "Graphics"; the black console frame exposed a broken virtio-gpu
    emulation.
  * 2026-12-19, run **50435039825** / `31fb78d`: the console frame passes; the
    PCI status Capabilities List bit was missing.
  * 2026-12-19, run **50437537090** / `2960fe9`: the modern virtio path is
    reached; the config-vector probe and a zeroed `num_scanouts` stop it.
  * 2026-12-19, run **50439536429** / `e320212`: the virtio-gpu works; the
    guest stalls after the display handoff.
  * 2026-12-19, run **50443489227** / `a7baabf`: the WinPE VT-x cell is green;
    the AMD-V step failed on a PowerShell self-copy.
  * 2026-12-19, run **50446117702** / `bed0483`: the stall root cause is the
    vring_desc flags/next offsets.
  * 2026-12-19, run **50452014013** / `2f8476f`: the flood persists; the ring
    offsets were not the loop.
  * 2026-12-19, run **50456890810** / `0a32b37`: the root cause - the
    queue-address byte masks.
  * 2026-12-19, run **50460062730** / `8dd24a9`: the command path works; the
    handoff does not run yet.
  * 2026-12-19, flat WinPE experiment added: the `winpe off` S3 route.
  * 2026-12-19, run **50508833570** / `807aa67`: the flat disk builds and
    boots; the flat kernel BSODs `CRITICAL_PROCESS_DIED`; the AMD-V "driver
    never touches the virtio-gpu" is the journal read-back, not the driver.
  * 2026-12-19, run **50538223229** / `c544186`, flat follow-up: the flat
    `winpe off` S3 gate is gone - S3 entry works (`OUT 0xB004 <- 0x2401`,
    `SLP_TYP=1`, `SLP_EN=1`) and the resume fails in the hypervisor's AP1
    park.
  * 2026-12-19, runs **50529649035** / `cd53c86` and **50538223229** /
    `c544186`: the four-cell matrix is green; the AMD-V virtio-vga passes;
    the flat boot reaches the ladder.
  * 2026-12-19, run **50548118050** / `23d23d4`: the flat WinPE S3 cycle
    passes (VT-x); the flat AMD-V cell is added.
  * 2026-12-19, run **50522226672** / `9bdd775`: the flat boot reaches the
    desktop with the `Control\MiniNT` marker; the flat powercfg evidence was
    lost, so the "S3 still refused" lines are the VT-X ramdisk cell's.
  * 2026-12-19: the flat BSOD is `services.exe` (SCM) terminating itself; the
    fix restores the offline `Control\MiniNT` marker.
  * 2026-12-20, runs **50579646840** / `36bd96b`, **50632822206** / `43c46a1`,
    and the run of `10b8e22`: the flat WinPE AMD-V S3 cycle passes after two
    post-wake fixes; the four-cell matrix plus the two flat S3-in-WinPE cells
    are green and the flat asserts are required.
  * 2026-12-21: every S3 arm runs three suspend/resume cycles (rig run
    **50714417895**, `winpe` run **50714417951**, commit `fd88f7d`).
* **Cost / where the time goes:** the 43.8-minute two-boot breakdown is from
  run **49055849560** (2026-12-13); the boot-menu cell's 1503 s timeout was
  run **49076427712**; the USB arm was measured in run **47966385377**.
* **Boot-menu feature arm:** `screens`, `config`, `install`, `install-write`,
  `uninstall`, `verify-only` and `install-badword` passed on the current tree
  in run **49020024193** (job **15078671176**); the backup counterfactual was
  run **49014522130** (job **150763041393**).
* **Boot-menu cell record:** the deepest recorded run stopped after BDS
  started the Windows Boot Manager (`docs/logs/bootmenu-winpe-run-47867737029-*.txt`);
  a green run adds the menu chain plus the handoff on the release-candidate
  image.
* **Miscellaneous dates:** the 2026-12-15/16 work merged the console, 2-CPU,
  virtio-gpu and S3-ladder experiments into the two required WinPE S3 cells;
  the 2026-12-09 board run was on the ASUS P5G41T-M LX; the source-tree-move
  firmware failure was run **49058613010** (commit `3a757f0`); the
  KAT-parity measurement was run **47908179974** (`KAT parity`).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | rig/x2apic-linux-s3 | x2APIC Linux arm fixed (guest MADT entry offset 44) and promoted to required; new required x2APIC+S3 Linux arm; docs updated. |
| 2026-12-22 | svm/unflag-always-on | Always-on switches removed: SSE42HV_SHADOW_PAGING, SSE42HV_SIPI_VM86, SSE42HV_SIPI_SENDER_LAUNCH and SSE42HV_VM86_REALMODE_THUNKS are gone (the paths are unconditional); PcdSse42HvS3WakeChain, PcdSse42HvPanicScreen and PcdSse42HvPanicGfx are gone (their features are always compiled in and enabled). |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: consolidated the five stacked status sections into one current-state section; moved the dated narratives to the History section above this table. |
| 2026-12-21 | `dc538fc` | docs: the bootmenu-linux cell is green - the CSM shrink fixed the trampoline panic |
| 2026-12-21 | `2d47092` | blobs: re-pin the DUET pair rebuilt with the 8259 redirect restored |
| 2026-12-21 | `41019f8` | blobs: re-pin the DUET pair rebuilt from the CSM-shrink patch series |
| 2026-12-21 | `c88ea48` | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | `91440b3` | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | `43c46a1` | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-19 | `72b478d` | winpe: CI.md/WINPE_S3.md section 3.20 updates (flat S3 cycle PASS; flat AMD-V cell) |
| 2026-12-19 | `39eb04e` | winpe: flat journal read-back via the mounted FAT32 ESP (S:), X: in the volume loops, NPROC marker scan |
| 2026-12-19 | `900b65f` | winpe: four-cell matrix green; AMD-V virtio-vga passes; flat boot reaches the ladder; flat journal read-back still open |
| 2026-12-19 | `c544186` | winpe: flat journal on the system volume (X:); record SystemStartOptions/SystemSetupInProgress |
| 2026-12-19 | `cd53c86` | winpe: flat MiniNT run results; fix the flat assert marker [int64] and the S3Journal wiring |
| 2026-12-19 | `9bdd775` | winpe: flat winpe off BSOD is SCM dying on the WUDF probe; restore the runtime Control\MiniNT marker offline |
| 2026-12-19 | `d784673` | winpe: the AMD-V cell was killed by a stale VT-X journal; pristine winpe-amd.img, this-cell-only markers, flat journal isolation |
| 2026-12-19 | `f03b5f1` | winpe: flat run results (the flat kernel BSODs CRITICAL_PROCESS_DIED); assert [int64] |
| 2026-12-19 | `1a0aa17` | winpe: flat (non-ramdisk) WinPE with winpe off - the S3 route as a CI experiment |
| 2026-12-19 | `3bef126` | winpe: the command path works (GET_DISPLAY_INFO answered, ISR read); fix its response layout; add legacy-window/VBE logs |
| 2026-12-19 | `8dd24a9` | winpe: fix the queue-address byte masks - the root cause of the used-push loop, the 1 GB log and the missing commands |
| 2026-12-19 | `0a32b37` | winpe: dump the avail/desc/used ring state and the first pops; bound the ctrl drain |
| 2026-12-19 | `2f8476f` | winpe: fix the vring_desc flags/next offsets - the root cause of the stall, the flood and the missing scanout |
| 2026-12-19 | `bed0483` | winpe: the VT-x cell is green; skip the alt-frame self-copy that failed the AMD-V step |
| 2026-12-19 | `a7baabf` | winpe: the virtio-gpu works (queues, DRIVER_OK, handoff, scanout); log the command/ISR path to find the stall after the display handoff |
| 2026-12-19 | `e320212` | winpe: store the virtio config vector and rebuild the device config on reset so viogpudo's init proceeds |
| 2026-12-19 | `2960fe9` | winpe: set the PCI Capabilities List status bit so viogpudo's modern virtio layer finds the device |
| 2026-12-19 | `31fb78d` | winpe: fix the virtio-gpu emulation (queue size, backing, transfer, capture) and make the virtio-vga display evidence journal-driven |
| 2026-12-18 | `dc9449b` | winpe: make the patch-0018 device a virtio-vga so viogpudo (VGA class) can take the boot display over from MSBDD |
| 2026-12-18 | `eeb8dca` | docs: record run 50409122606 (stage 5b green, MSBDD/MiniNT/Winlogon probes) and the rundll32 rc caveat |
| 2026-12-18 | `52cb41c` | winpe: revert the BCD winpe-off step (STOP 0xF8 on the ramdisk boot); journal the display stack and WinPE markers |
| 2026-12-18 | `656e5b6` | winpe: bind viogpudo with the PnP workaround; clear the BCD winpe flag for the S3 policy experiment |
| 2026-12-18 | `9577636` | winpe: apply the WinPE PnP reboot-required workaround so viogpudo can bind; require the binding in stage 5b |
| 2026-12-18 | `8c1df88` | svm: keep the NMI doorbell intercept armed for the guest's lifetime; the required WinPE S3 / AMD-V cell passes all five stages (run 50361762297) |
| 2026-12-18 | `0bd941f` | svm: keep the paging-state provider published for the guest's lifetime; the AMD-V guest boots the Windows kernel to a bugcheck screen |
| 2026-12-18 | `bf7baf8` | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-16 | `06430c3` | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | `dc623d3` | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-14 | `0b7393b` | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-13 | `16b9c2b` | winpe: boot-menu cell asserts the menu chain + handoff; console becomes evidence |
| 2026-12-13 | `6e53218` | docs(ci): align the stale linux-s3/EXPERIMENTAL claims with rig.yml |
| 2026-12-13 | `d534e2b` | ci(winpe): consolidate the console assertion into the boot-menu cell |
| 2026-12-13 | `ed734da` | docs: record the two-CPU AMD-V OS evidence - D13/D14/D16, the S3 arm, SVM_AP_START |
| 2026-12-13 | `a9d2568` | hw/svm: start the OS's AP as a VMRUN guest - two CPUs on the AMD-V arm |
| 2026-12-13 | `8b8f9b8` | docs(winpe): a real Windows guest refuses S3, and where the 44 minutes go |
| 2026-12-13 | `4645055` | hardware-run: release identity on the text menu and [S]; ship the milestone log |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `81c8884` | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | `2b1746e` | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | `dd646ee` | docs: repair the section-sign mojibake the bochs-nvme merge reintroduced |
| 2026-12-12 | `ec0e992` | hw/svm: forward a non-sleep PM1 write instead of stopping the run - the AMD S3 cycle completes |
| 2026-12-12 | `f8b4d29` | hw/svm: the first syscall was the double fault, not the TSS - write the SYSCALL MSRs through |
| 2026-12-12 | `5dc942c` | docs: record the AMD KAT evidence gap and the s3legacy PCD fix |
| 2026-12-12 | `00db2c4` | docs: record the AMD-V user-mode entry and the model's task-state gap |
| 2026-12-12 | `fd7d2d3` | ci(winpe): assert the console the guest actually reaches, and make it the gate |
| 2026-12-12 | `797ca4d` | hw/svm: fix the EFER read that dropped LME, and the two defects behind it |
| 2026-12-12 | `c162994` | S3: park the firmware's relocated AP at its halt so the PI resume's AP survives |
| 2026-12-12 | `1c5c0cf` | rig: hold the boot-menu feature arm back instead of making a red job required |
| 2026-12-12 | `861a599` | rig: assert the backup holds the TARGET's bytes; fix the local build scripts' absolute -OutDir |
| 2026-12-12 | `1697ae3` | docs: record the AMD-V real-OS arms, the two fixes and the open PDPTR blocker |
| 2026-12-12 | `97dac2c` | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | `d301372` | docs(s3): record why the PI AP-SIPI window cannot work, and two audit limitations |
| 2026-12-12 | `c9b6aca` | hw/bochs: add a simple NVMe controller (patch 0017) and prove the DUET driver |
| 2026-12-12 | `5c13dad` | ci(rig): drive the installer's write path and the menu's USB keyboard |
| 2026-12-12 | `ec1b9bc` | S3: run OVMF's 16-bit FACS transfer in a ring-0 real-mode view |
| 2026-12-12 | `c1899dc` | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | `7dfb2b1` | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | `cfe37b0` | ci: gate the boot menu's own actions, and release on the Windows guest |
| 2026-12-12 | `28e529d` | ci(rig): assert the AMD arm's real launch marker, not the unreachable one |
| 2026-12-12 | `7b01247` | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-12 | `3f70745` | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-12 | `9d0e840` | ﻿kat: one vector per emulated form, and the #UD/#GP class XSAVE got wrong |
| 2026-12-11 | `8f9a9d9` | s3(vtx): prove both VT-x resume branches in Bochs and gate S3 on it |
| 2026-12-11 | `ae8779f` | docs(ci): S3 is now unconditional - the two legacy PCDs gate nothing |
| 2026-12-11 | `2c28355` | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-11 | `2a56b09` | ﻿duet: publish a sane BlockSize for a no-media USB LUN |
| 2026-12-11 | `4667135` | bootmenu: decode a CPUID word with the table's bit NUMBERS, not as masks |
| 2026-12-11 | `d0509aa` | bootmenu: label host CPUID, guest CPUID and the policy as three things |
| 2026-12-11 | `6fbeb18` | ﻿docs: make the repin's own numbers add up, and describe the merged [D] page |
| 2026-12-10 | `3ba9799` | duet: publish no-media LUNs as empty, refuse short FAT BPB |
| 2026-12-10 | `c475b2c` | docs(ci): the black screen was BDS switching video modes |
| 2026-12-10 | `55f5618` | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | `91fbb8e` | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | `0072853` | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | `4d1fb23` | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | `f8ca161` | tools: git-push.ps1 sets its working directory inside the job; docs: pin the current DUET loader hash |
| 2026-12-09 | `5ccc111` | docs(release): the gate reads required jobs; name the built commit correctly |
| 2026-12-09 | `caa1d41` | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | `856c26e` | fix(rig): the NVF arm proves the native path, not the suppressed INT 13h copy |
| 2026-12-09 | `5abb4dc` | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | `894e2da` | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
| 2026-12-09 | `1462cc4` | fix(ci): hand off to ExitBootServices from ReadyToBoot, not a timer |
| 2026-12-09 | `70d24a7` | diag(bootmenu): name the four volume failures, probe INT13 live, stop promising a rescan can hotplug |
| 2026-12-09 | `d8db01b` | docs(svm): phase 5c - 83/83, the armed launch, and the shipped-profile correction |
| 2026-12-09 | `adf513e` | fix(kat): make XSAVE_LEGACY_FDP deterministic and architectural |
| 2026-12-09 | `c126c0b` | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | `99f0f05` | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-09 | `ffa4d29` | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | `a555ded` | fix(ci): the ACPI PCI window, so the Linux console reaches the capture |
| 2026-12-09 | `243ddec` | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | `071d015` | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | `72422a1` | feat(vtx): reach the menu with the ICH7 SPI controller and drive the enable flow |
| 2026-12-09 | `6e667c3` | bochs: patch 0010 - SVM harness fidelity (HSAVE page, VMRUN intercept) |
| 2026-12-08 | `7ec74b4` | feat(bootmenu): require an active hypervisor, with a deliberate override |
| 2026-12-08 | `f5eec94` | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | `fe199e5` | docs(ci): say diagauto is the per-push arm, not a release-gate arm |
| 2026-12-08 | `588b6d8` | fix(bootmenu): empty media is a state, and NOT ACTIVE now says why |
| 2026-12-08 | `a8cee0f` | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-08 | `600b3b1` | feat(bochs): run the unmodified VtxReadRom ladder against the ICH7 SPI model |
| 2026-12-08 | `7cbf146` | fix(bochs): make the ICH7 SPI controller opt-in (BX_ICH7_SPI=1) |
| 2026-12-08 | `2719d22` | feat(bochs): ICH7 SPI flash controller, and the rung-1 readback arm that proves it |
| 2026-12-08 | `b7eead9` | docs(screenshots): current menu and install-flow screens, captured through the fixed hook |
| 2026-12-08 | `95a8778` | fix(bochs): the framebuffer capture reads the adapter, and a flat frame fails by name |
| 2026-12-08 | `23318bd` | feat(bootmenu): name the bypassed hypervisor, and keep settings on the media |
| 2026-12-08 | `7e53955` | fix(linux-guest): publish type_of_loader, and gate the 2-CPU arm on an observed boot |
| 2026-12-08 | `fa06e77` | feat(release): ship the boot image compressed, byte-identically verified |
| 2026-12-08 | `c8e7a77` | fix(release): update the release by id, not by a non-existent tags endpoint |
| 2026-12-08 | `b9b4101` | fix(release): probe copies, so booting cannot rewrite the released image |
| 2026-12-08 | `2f215e9` | fix(release): give publish a flat, verified payload |
| 2026-12-08 | `d44d2a0` | docs: the rescan follows a swapped medium in the two stale places |
| 2026-12-08 | `5653b87` | docs(ci): record the hosted deep-rescan arm evidence (run 47987774896) |
| 2026-12-08 | `914ea23` | docs: record the deep-rescan measurement, both mechanisms and the honest scope |
| 2026-12-08 | `a68d72e` | test(bochs): add a Merom model and boot the driver on it |
| 2026-12-08 | `cef8a60` | feat(bochs): usbswap debugger command; measure the boot menu's rescan |
| 2026-12-08 | `316a9c2` | fix(install): verify compares ESP file contents, not just presence |
| 2026-12-08 | `8d492b1` | docs(wiki): republish the wiki and gate published mode on master |
| 2026-12-07 | `cc4e53f` | docs(ci): count KAT rows from the code, and gate the GPT/ESP and PCI-VGA jobs |
| 2026-12-07 | `29b06ba` | docs(ci): record the green USB arm and the Bochs measurements |
| 2026-12-07 | `25a77f5` | docs(install): the user-facing flow from no OS to booting without a stick |
| 2026-12-07 | `87cb281` | ci(bochs): build USB models into the Linux rig and un-skip the USB arm |
| 2026-12-07 | `ec84569` | test(kat): pin every POPCNT encoding at boot |
| 2026-12-07 | `f526941` | ci(install): record the USB arm as SKIPPED where the emulator has no USB model |
| 2026-12-07 | `bec5098` | feat(install): GPT/ESP boot chain - stage 1, and install/verify/repair on the menu |
| 2026-12-07 | `df74c3b` | ci(duet): gate the DUET FV job now that the hosted run is green |
| 2026-12-07 | `cf838a2` | ci(duet): apply the committed DUET patches byte-exactly |
| 2026-12-07 | `ebd858e` | build(duet): rebuild the FV in CI from source |
| 2026-12-07 | `c3d198d` | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-07 | `312edf7` | docs(pci-vga): the rig already has PCI on; correct the matrix wording |
| 2026-12-07 | `13fe4f7` | docs(pci-vga): the BDS triple fault is DUET's thunk return, not the VGA ROM |
| 2026-12-07 | `46aa435` | fix(ci): RIP_PROGRESS is a diagnostic-only label, not a parity failure |
| 2026-12-07 | `936db4f` | build(isa): pin the Wolfdale baseline, audit the shipped PEs, add a CI guard |
| 2026-12-07 | `ba10678` | docs(ci): document the gfxpack round-trip job and the Bochs PCI test gap |
| 2026-12-07 | `1001a7f` | docs(ci): state the post-fix evidence and what is still unobserved |
| 2026-12-07 | `4d0ac2b` | fix(kat): isolate XSAVE_LEGACY_FDP from firmware FPU context saves |
| 2026-12-07 | `3465ad1` | docs(ci): record the BMI2 root cause, the handoff log and the trace evidence |
| 2026-12-07 | `4961c7c` | fix(ci): build the guest for the emulated Penryn - BMI2 was killing the kernel |
| 2026-12-07 | `e3ad39e` | docs(matrix): record the WinPE cell - bootmgr ran, the console did not |
| 2026-12-07 | `2b190ff` | feat(banner): identity banner, graphical splash with the project logo, support page |
| 2026-12-07 | `2f5001c` | docs(matrix): record run 47861236365 - the RC chain passes, the kernel stops silent |
| 2026-12-07 | `8bb05a5` | ci(matrix): boot the release-candidate image with Linux and WinPE payload disks |
| 2026-12-07 | `07b31e2` | docs(ci,readme): record run 47809771183 and the 0x90000000 blocker |
| 2026-12-07 | `7c885ec` | fix(ci,loader,s3): boot the raw vmlinux and publish the AP park state |
| 2026-12-07 | `2042000` | docs(ci): record the branch gate run; restore the master-only trigger |
| 2026-12-07 | `effeb10` | docs(ci): record the Linux guest arms, their build evidence and their blockers |
| 2026-12-07 | `18d2509` | docs(ci): the Windows guest arm - what it proves, the licence boundary, the measured cost |
| 2026-12-07 | `69a866e` | ci(release): queue on master, and prove the deferred VMLAUNCH for the menu chain |
| 2026-12-07 | `ec5ad00` | feat(release): boot manager, generic legacy-BIOS USB image and release pipeline |
| 2026-12-07 | `a876aa3` | docs(ci): record the rebased tip's three green runs, the measured KAT 173 and the failtest proof |
| 2026-12-07 | `3e442c5` | docs(ci): note that the documentation tip re-ran green |
| 2026-12-07 | `3916ccb` | docs(ci): record the green Linux rig run and its numbers |
| 2026-12-06 | `8f7e92d` | docs(ci): record the first real Linux rig run |
| 2026-12-06 | `6eaeb45` | docs(ci): record the ReadyToBoot LIFO fix and the GCC 13 flag |
| 2026-12-06 | `5df6974` | docs: do not claim a CI run that has not happened |
| 2026-12-06 | `ba3e9ba` | ci(verify): exempt patch-file diff context from the whitespace gate |
| 2026-12-06 | `d6d1edb` | docs(ci): record the Linux rig, the portable channel and the ABI rule |
| 2026-12-06 | `2024bb8` | docs(ci): record the real run status: verify+build green, rig blocked on GenFfs |
| 2026-12-06 | `d6ad1ba` | ci: init MipiSysT/MdeModule Brotli submodules and drop VfrCompile /WX |
| 2026-12-06 | `f26d66e` | ci: add verify/build/rig workflows, CI-only OVMF launcher, docs/CI.md |
