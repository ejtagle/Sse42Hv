# Tools

The hypervisor is the product; everything here exists so it can be built,
booted, observed and checked without a board.  Each tool names the file that owns
its behaviour; the per-tool READMEs are authoritative and are linked rather than
paraphrased.

| Tool | Path | What it is for | Licence |
|---|---|---|---|
| `gfxpack` | [`hw/fonts/gfxpack/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/fonts/gfxpack) | imports a `.FON`, a u8glib font or an Adobe **BDF**, compresses it and emits a `.h` blob | BSD-2-Clause-Patent |
| `gfxunpack-demo` | [`hw/fonts/gfxunpack-demo/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/fonts/gfxunpack-demo) | host reference decoder: decodes a blob with the firmware's decoder and writes a BMP | BSD-2-Clause-Patent |
| `gfxdecode` | [`hw/fonts/gfxdecode/gfxdecode.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/fonts/gfxdecode/gfxdecode.c) | the one decoder, linked by the boot menu **and** by `gfxunpack-demo` | BSD-2-Clause-Patent |
| Bochs patch series | [`hw/bochs/patches/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/bochs/patches) | the emulator the evidence comes from: remote debugger, screen/keyboard/memory injection, S3 wake vector, VMCS instrumentation, the Merom model, `usbswap`, the ICH7/AMD/nVidia SPI models, SVM fidelity, FEATURE_CONTROL and CMOS/NVRAM models | Bochs is LGPL-2.1-or-later; the patches are offered under the same terms |
| DUET patch series | [`hw/duet/patches/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/duet/patches) | turns `edk2-stable201808` into the firmware that boots the board | BSD-2-Clause-Patent |
| `bios_extract` | [`hw/bios_extract/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/bios_extract) | the pinned fork of coreboot's extractor that splits AMI/Award firmware containers; three patches, POSIX and MSVC builds, corrupt-part self-test in CI | BSD-2-Clause-Patent |
| analyser and corpus | [`hw/bios/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/bios), [`tools/bios/`](https://github.com/ejtagle/Sse42Hv/tree/master/tools/bios) | the VT-x/AMD-V ROM analyser, the read ladder, fixture generator and the corpus driver: 1287 Intel-legacy images and 33/34 AMD ROMs measured | BSD-2-Clause-Patent |
| image builder | [`hw/release/mk_bootusb.py`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/mk_bootusb.py) | builds the redistributable legacy-BIOS USB image | project code |
| structural verifier | [`hw/release/verify_bootusb.py`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/verify_bootusb.py) | re-parses the image independently and fails on anything unexpected | project code |
| emulator probe | [`hw/release/probe_bootusb.py`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/probe_bootusb.py) | boots the image in Bochs/SeaBIOS and asserts what the operator would see | project code |
| install-side tools | [`hw/install/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/install) | stage 1, the ESP boot sector, the GPT proof disk and the boot probe | project code |

The licence column follows [`LICENSE`](https://github.com/ejtagle/Sse42Hv/blob/master/LICENSE)
and [`docs/fonts/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/fonts/README.md)
§8.  The hypervisor and the boot manager are under the project's disclosure
licence; the toolchain is deliberately BSD-2-Clause-Patent so the format and the
decoder can be reused without the emulation-disclosure condition.

## 1. `gfxpack`, `gfxunpack-demo`, `gfxdecode`

The boot manager draws a proportional, antialiased menu from a compressed 1-bit
font format.  The format, the encoder, the decoder and their provenance are one
story, and the authority for all of it is
[`docs/FORMAT_gfxpack.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/FORMAT_gfxpack.md);
the asset provenance and licences are
[`docs/fonts/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/fonts/README.md).

### The format in one paragraph

A **monochrome font container** is a 5-byte header (flags, height, ascent, first
code, last code), a table of 16-bit group offsets, then one record per character:
one advance byte, a length byte (with an escape for long bitmaps) and a packed
bitmap.  The bitmap is a box/origin pair plus one command stream **per column**,
with four commands - literal, repeat, repeat-zero, repeat-0xFF - and no entropy
coder.  Flags bit 7 would select an antialiased container that the decoder
rejects by design; bit 6 is the proportional marker.  There is no magic number
and no version field: a decoder validates by structure, which is why
`gfxdecode.c` bounds-checks every read.  Colour and alpha containers exist in the
encoder (RLGR-coded planes) but the firmware never decodes them, and this tree
ships no C decoder for them - stated as "not exercised", not as tested.

### The round trip

`make -C hw/fonts roundtrip` (the `tools` job of `verify.yml`) re-packs each of
the **six** supplied faces and requires the output to be **byte-identical** to
the committed blob, then decodes the committed blob with `gfxdecode` - the same
source the boot menu links - and requires **every glyph's advance, box, origin
and pixels** to equal the source font, parsed independently in Python.  That is
six faces and 1,086 glyphs (4 x 224 ISO/Marlin + 2 x 95 Helvetica).  A separate
step compiles the decoder freestanding with `-Wall -Wextra -Werror`, because in
the firmware it has no libc.

Only the **two Helvetica faces** are linked into the boot manager, and only those
two are covered by its runtime font KAT (2 x 95 = 190 glyphs, 5,006 bytes of
font payload).  The split is deliberate:

> host round trip = format coverage (6 faces); runtime KAT = what ships (2 faces).

Removing the four legacy blobs from the executable took it from 104,384 B to
95,456 B; the arithmetic (8,850 B of blobs plus alignment and KAT-table padding)
is in
[`docs/FORMAT_gfxpack.md` §7](https://github.com/ejtagle/Sse42Hv/blob/master/docs/FORMAT_gfxpack.md#7-size-accounting)
and `docs/fonts/README.md` §6.

### Not exercised

The colour and alpha containers, the antialiased font container, and the optional
FreeType importers are compiled but not covered by the round trip; the graphic
decoder's origin and the exact list are in `docs/fonts/README.md` §6.  Two BDF
faces are third-party Adobe/DEC data and are under the **Adobe / Digital
Equipment Corporation X11 Bitmap Font License**, not under any licence of this
project; the JPEG decoder used for the logo is Rich Geldreich's **picojpeg**
(public domain), committed unmodified.  Both are recorded in
[`NOTICE` §5](https://github.com/ejtagle/Sse42Hv/blob/master/NOTICE).

## 2. The Bochs harness

Every piece of evidence in this repository came out of a **locally patched Bochs
3.1.devel**.  The source edits are carried as an **eighteen-patch series** against
a pinned upstream commit, so the emulator can be rebuilt from
the repository alone
([`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md)).
**36 existing files change and 3 are added (39 files, 4111 insertions, 15
deletions)**; the series is platform-neutral (the Win32/POSIX choice is made by
the preprocessor inside the patched source).

| Patch | What it adds | Why the harness needs it |
|---|---|---|
| `0001` remote debugger channel | a byte-stream console over a Win32 named pipe or a POSIX Unix-domain socket, same framing | a headless rig has no console to type into; one booted session can be probed repeatedly by throw-away clients |
| `0002` ACPI S3 wake vector | guest-reportable wake vector, resumed on CPU reset in real mode | stock Bochs treats suspend-to-RAM as a hard reset, so S3 could not be exercised |
| `0003` remote control | `BX_VGA_DUMP`, `BX_VGA_RGB`/`BX_VGA_GEOM`, `BX_KEYINJECT`, `BX_MEMDUMP`, `BX_LOADFILE` (guest ports `0x4F0`-`0x4F9`), `BX_LOG_RING` (ports `0x4E0`-`0x4EC`) | screenshots, key injection, framebuffer and memory dumps, loading a payload into a running guest without touching its disk |
| `0004` OVMF S3 enablement | the fw_cfg item `etc/system-states` | without it OVMF is built without S3 and the guest never offers suspend |
| `0005` VMCS instrumentation | both reads of the VMCS revision field, reported separately | distinguishes a different VMCS mapping from a VMCS-access-path difference |
| `0006` Merom CPU model | `core2_duo_merom_t7700`: 65 nm Core 2, 64-bit, VT-x, no SSE4.1/SSE4.2/POPCNT/XSAVE | the stock Penryn model executes SSE4.1 natively, so the emulator's trap path is never reached on it |
| `0007` USB backing-image swap | the `usbswap <port> <path>` debugger command and the `BX_DBG_BREAK` file trigger | the deep-rescan experiment needs a USB disk's backing file replaced while the guest is stopped |
| `0008` VGA capture through the adapter | `BX_VGA_RGB` reads the frame through the adapter's own `mem_read()` and its live LFB window; a flat frame fails by name | Linux re-assigns the VGA BAR, so a generic physical read of the old address returned `0xFF` for the whole frame |
| `0009` ICH7 SPI flash controller | an ICH7-style LPC bridge at `0:1f.0` (RCBA at config `0xf0`) and a read-only legacy SPI controller at `RCBA + 0x3020`, backed by the `romimage` | rung 1 of the BIOS-ROM read path (`RCBA + 0x3020`) could not be executed under Bochs at all; the `boot-spi` arm proves the readback is byte-identical to the ROM |
| `0010` AMD SB and nVidia MCP SPI | an AMD SB600/SB700 LPC bridge at `0:14.3` + SMBus straps, and an nVidia MCP61 ISA bridge at `0:0a.0` + SMBus/GPIO at `0:0a.1`, both read-only and opt-in | rungs 2 and 3 of the reader had no controller to run against; each reads a synthetic 1 MiB flash byte-identically |
| `0011` SVM harness fidelity | the architectural `VM_HSAVE_PA` host-state page (written on entry, verified on exit) and removal of the non-architectural VMRUN-intercept requirement | without it a correct type-2 VMM could not run on the model, and a wrong HSAVE page was invisible |
| `0012` FEATURE_CONTROL POST model | `BX_FEATURE_CONTROL=locked` makes `IA32_FEATURE_CONTROL=0x1` at reset and coerces firmware writes; `=unlocked` leaves `0x0` | the "firmware locked virtualization off" state - the only state in which the `[V]` offer exists - could not be modelled |
| `0013` CMOS/NVRAM persistence | `BX_CMOS_SEED=<path>` overlays a 256-byte CMOS image and registers the extended bank (`0x72/0x73`); `BX_CMOS_SAVE=<path>` rewrites it after every guest write | the VT-enable flow's write must survive a cold reset and be readable by the next process; Bochs's own `cmosimage:` changes DUET's memory map and broke the boot |
| `0014` `usbswap` idle queue | when a bulk transfer is in flight, `usbswap` queues the request and leaves the medium unchanged instead of failing; the arm resumes, waits for the menu's scan to finish and retries, bounded | the deep-rescan arm failed with `a bulk transfer is in flight` when the debugger stopped the guest mid-USB-read; the deferred packet's DMA buffer lives in the SCSI device a swap would destroy, and the debugger owns the CPU so the seek timer cannot complete it |
| `0015` ACPI PCI window follows the aperture | the DSDT's PCI0 32-bit `_CRS` window is rewritten to the aperture OVMF uses for the machine's RAM size (1 GiB guest: `0x80000000`; 3 GiB guest: unchanged `0xC0000000`), with the checksum repaired | the DSDT hard-coded the 3 GiB window, so on the 1 GiB Linux arm OVMF put the VGA BAR at `0x80000000`, Linux re-assigned it, and `vesafb` kept painting the old base |

The VGA capture is what makes a screenshot from a headless run possible at all:
`BX_VGA_RGB` reads the linear framebuffer, `BX_VGA_DUMP` the 80x25 text screen,
and `tools/raw2png.py` converts the raw dump.  The picture published in
[Booting under the hypervisor](Booting-under-the-hypervisor) was produced that
way.  The remote channel is smoke-tested in CI over the POSIX socket
(`.github/scripts/dbg-channel-smoke.py`), and the CI `bochs` job requires the
binary to contain the UHCI/OHCI/EHCI USB models before any USB arm runs, and
the ICH7 SPI model before the `boot-spi` arm runs.

Line endings are load bearing: `git apply` must be given
`-c core.autocrlf=false`, because a system-wide `core.autocrlf=true` rewrites
every patched file to CRLF and the built source no longer matches the patch
series.  The committed binary is the one the USB rig runs; its SHA256 and the
non-USB variant's are in `hw/bochs/README.md` §7.

## 3. The DUET patch series

`\EFILDR20` is `edk2-stable201808` plus **thirteen** patches, applied in
`series` order
([`hw/duet/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/README.md)).
Each one fixes a concrete failure:

| Patch | What it fixes |
|---|---|
| `0001` FSVariable runtime NV flush | DUET has no flash and no SMM; a variable written after `ExitBootServices` only reached RAM.  Adds a runtime flush of `\EFIVAR.BIN` with raw ATA PIO at `ResetSystem()` time, plus the protocol `AcpiResetDxe` calls |
| `0002` ACPI reset NV-flush hook | calls that flush immediately before the reset write, and re-registers the protocol pointer after `SetVirtualAddressMap` |
| `0003` CSM block I/O | exposes the BIOS boot disk through `INT 13h` as `EFI_BLOCK_IO_PROTOCOL`, so the FAT stack can mount the volume the BIOS booted from - needed because the board's BIOS owns the USB controller before DXE |
| `0004` launcher + NV test | the tiny `\EFI\BOOT\BOOTX64.EFI` that loads `Sse42HvDxe.efi` and lets its entry point run **before** starting the Windows boot manager; a load failure halts instead of booting Windows.  `NvTest` is built but deliberately absent from the FV |
| `0005` build configuration | RELEASE builds, `PcdMaxVariableSize = 0x1000` for the installer's `Boot####` entries, build the new modules, drop `GraphicsConsoleDxe` |
| `0006` BDS EndOfDxe | signals `gEfiEndOfDxeEventGroupGuid` once FV drivers are dispatched - without it `SecurityStubDxe` rejects every image outside the DUET FV with `EFI_ACCESS_DENIED` - and always re-enumerates boot options, because DUET persists `\EFIVAR.BIN` and a stick moved to another port would otherwise point at a device that is not there |
| `0007` BiosVideo thunk EFLAGS | writes `0x0202` to the word the 16-bit handler's `IRET` pops as `EFLAGS`, before every `AsmThunk16`.  Uninitialised, that word could carry `TF=1`, and the resulting single-step trap was delivered after `mov cr0` had entered long mode with a dummy real-mode IDT loaded: `#GP -> #DF ->` triple fault.  This is the fault that black-screened the target board's PCI-VGA topology |
| `0008` INT13 single path | exposes every BIOS drive through INT 13h as `EFI_BLOCK_IO_PROTOCOL` + `BLOCK_IO2` (EDD AH=41h/48h/42h/43h with the CHS fallback), read-write, no cache, and (in 0008 alone) removes the native USB/ATA/SCSI/floppy stacks from the volume; 0010/0011 re-add them under the dedup rule below.  It also carries the CSM low-memory shrink (INT13 bounce 17 -> 4 pages, transfer cap `0xFE00` -> `0x3E00`).  This is the path that mounts the volume the board's BIOS actually booted from |
| `0009` legacy-USB handoff PCD | restores `PcdTurnOffUsbLegacySupport|TRUE`: `EhciDxe` and `UhciDxe` perform the UEFI-over-legacy handoff only when that FeaturePcd is true, and `MdeModulePkg.dec` defaults it to false.  `[U]` makes the gated USB drivers dispatchable; with the PCD off they reset a controller the BIOS still owns and fail silently |
| `0010` native USB on request | re-adds `UhciDxe`, `EhciDxe`, `UsbBusDxe`, `UsbKbDxe`, `UsbMassStorageDxe`, each `[Depex]`-gated on `gSse42HvUsbNativePolicyProtocolGuid`, so DXE Core leaves them undispatched until the boot manager claims the controllers.  Rewrites `EhcClearLegacySupport()` to the Clover sequence (SMI disable, stale OS-owned clear, OS claim, wait, force-clear) and fails the binding closed if the BIOS will not release the controller |
| `0011` ATA/SCSI/NVMe + dedup | re-adds `SataControllerDxe`, `AtaAtapiPassThru`, `AtaBusDxe`, `ScsiBusDxe`, `ScsiDiskDxe` and `NvmExpressDxe`, so an internal disk has a native path and the installer has a target even when the BIOS refuses `INT 13h AH=43h`.  `Int13Dedup.c` keeps **one BlockIo per physical medium**: it reads sector 0 through INT 13h and from each of the four legacy ATA channels, and suppresses the INT 13h drive when the 512 bytes and the capacity match (native wins).  A drive with no native match - the USB stick behind the BIOS's legacy emulation - stays exposed through INT 13h.  NVMe is present, and patch 0017 adds a Bochs NVMe model that `hw/bochs/nvme/` uses to prove the driver's bind/read/write; no physical controller has been driven |
| `0012` OHCI host controller | re-adds Intel's `OhciDxe` (ported from `QuarkSocPkg`): `edk2-stable201808` has no OHCI driver, and an AMD/nVidia board may expose only USB 1.1.  Gated by the same `[Depex]` as the other USB drivers; `OhciUsb2.c` wraps the controller as `EFI_USB2_HC_PROTOCOL`, issues `OhciReset(GLOBAL)` at start and latches the port-change state |
| `0013` PCI function-0 scan | fixes the multi-function PCI scan: both DUET scanners used to break out of a device when function 0 did not answer and so never probed functions 1-7.  The ICH7 USB controllers have that shape (`00:1d.0-3`, `00:1d.7`); Clover's legacy fork had already removed the break.  On the target board all five functions answer (`1d fn0-7=PPPP---P`), so this is a real in-tree fix, not the board's `WORLD 1` cause (`docs/PCI_USB_ENUMERATION.md`) |

Two details are worth knowing before rebuilding:

* **the tree is CRLF everywhere** and the committed patches match it.  Rewriting
  a patch to LF turns every context line into a mismatch, and
  `core.autocrlf=true` hides that by rewriting the whole applied tree - so every
  apply passes `-c core.autocrlf=false`.  That combination is what `verify.yml`
  and `build.yml` use;
* **the `bs32` boot sector is not an edk2 source edit.**  `mkduet.py` patches 22
  bytes of the pinned VBR while assembling the image (the `RootEntCnt` fix);
  original, patched and annotated disassembly are under `hw/blobs/duet/`.

CI rebuilds the firmware volume from source (`build.yml` `duet-fv`, gating):
Python 2.7, NASM 3.02 and the runner's v142 toolset, and the job fails unless the
rebuilt `DUETEFIMAINFV.Fv` equals the committed blob (1,048,576 B, 16 x 64 KiB blocks for the unified series; `Efildr20` 495,616 B after the page table moved to `0x73000`).  The `Efildr20` wrapper
around it is not byte-stable, because PostBuild LZMA-compresses two PE images
whose headers carry build-time state; the loader that ships is the pinned blob.
See [Verification](Verification).

## 4. The image builder and its structural verifier

`mk_bootusb.py` lays out one MBR with one active partition of type `0x0C`, a
FAT32 VBR whose `BPB_HiddSec` is the partition's real start LBA, and exactly four
files: `\EFILDR20`, `\EFIVAR.BIN`, `\Sse42HvDxe.efi` and
`\EFI\BOOT\BOOTX64.EFI`.  Nothing else: no WinPE, no `BOOT.WIM`, no Microsoft
file, which is what makes the image freely redistributable
([`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md)).
It is written in raw/DD mode, not copied as a file, because the image carries its
own MBR and partition table.

**Why it is 257.5 MiB and not 30 MiB.**  FAT32 is defined by the cluster count: a
volume with fewer than 65,525 clusters is a FAT16 volume, and Microsoft's own FAT
driver classifies it that way.  The cluster size cannot shrink either, because
the driver's runtime NV flush walks the `\EFIVAR.BIN` chain into a fixed 8-entry
array, and a 16 KiB store is 8 clusters of 2 KiB or 4 clusters of 4 KiB.  At the
4 KiB clusters the board-proven image uses, `65,525 x 4096 B = 268,390,400 B` of
data area, i.e. a 257.5 MiB image.  The builder computes the smallest conformant
volume; the arithmetic is in `hw/release/README.md`.

`verify_bootusb.py` is an **independent** verifier: it re-parses the image and
fails on a wrong MBR signature or boot flag, a missing or wrong partition type,
misalignment, a VBR whose `BPB_HiddSec` is not the real start LBA, a cluster
count below the FAT32 floor, differing FATs, and - the property the release
depends on - **a file set that is not exactly the four files**, with SHA256 equal
to the builder's inputs.  A proprietary payload cannot be added without failing
the job.  It also checks that `\EFIVAR.BIN` is 16 KiB, contiguous and inside the
8-cluster limit, and that the two `.efi` files are real PE images.

`probe_bootusb.py` is the release gate's emulator proof: it boots the image in
Bochs 3.1 + SeaBIOS (the only firmware the image is meant for) over OHCI USB **as
a USB mass-storage device** and over ATA, and asserts the COM1 markers.  The USB
arm disables both ATA channels, so a passing USB run cannot be the ATA path in
disguise.  `mk_payload_disk.py` builds the second disk the boot-matrix arm uses,
and encodes two failures that cost a debugging round each: the partition must end
at the end of the image, and the boot file must be a PE/COFF x86-64 EFI image.

The install-side builders - `mk_gptstage1.py` (stage 1, with `--check` to fail on
drift), `mk_gptvbr.py`, `mkgptdisk.py` and `probe_gptboot.py` - have their own
record in [`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
and the flow they support is [Installing](Installing).

## 5. `bios_extract`

[`hw/bios_extract/`](https://github.com/ejtagle/Sse42Hv/tree/master/hw/bios_extract)
is a pinned fork of coreboot's `bios_extract` plus **three committed patches**, and
it is the tool that turns a vendor update package into the ROM images the
analyser consumes.  The patch bytes are pinned by `SHA256SUMS`, the series is
applied to the pinned upstream commit in `verify.yml`, the POSIX build is
exercised, and a deliberately corrupt AMI95 part must be rejected.  It is not a
new extractor: the value is that the *same* bytes are produced on every run, so a
corpus verdict can be reproduced.

The MSVC build is also checked, because the vendor packages are extracted on
Windows as often as on Linux.  What it does not do: decrypt a vendor container
the upstream project cannot parse, or invent parts from a truncated download -
those are named failures, not silent output.

## 6. The analyser corpus and its fixtures

The analyser is tested at two levels, and the split matters:

* **CI, committed fixtures.**  `tools/bios/mk_vtx_fixture.py` generates every
  AMI/Award/AMD/TrustedCore fixture from constants in the file, so **no vendor
  ROM is committed**.  `tools/bios/test_vtx_analyser.py` runs the fixture matrix
  (928 checks, 0 failures), the C-vs-Python LH5 differential (123 parts
  byte-identical), every refusal, the container scan, the F-segment parser and
  the read-ladder mock.  `verify.yml` jobs `bios-vtx-analyser`, `bios_extract`
  and `vtx-enable-flow` are the CI form.
* **Local acceptance, real ROMs.**  `tools/bios/corpus_vtx_analyse.py` drives one
  `analyse` per image, hashes before and after, and refuses to run if a file
  changes.  The canonical results are
  [`docs/VTX_ROM_CORPUS_ROUND8.csv`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ROM_CORPUS_ROUND8.csv)
  and the reports
  [`docs/VTX_ROM_CORPUS_VALIDATION.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_ROM_CORPUS_VALIDATION.md)
  (1287 Intel images) and
  [`docs/AMD_SVM_K8K10_BATCH_2026.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/AMD_SVM_K8K10_BATCH_2026.md)
  (34 AMD ROMs).  The ROMs themselves are not redistributable and are not
  committed; the CI fixtures are what a clean checkout can rebuild.

**The fourth family: Phoenix/TrustedCore.**  Version 5 adds
`VTX_CORE_PHOENIX_TRUSTEDCORE`, the family the AMI and Award routes did not
cover.  On the three HP `sp48125` images it decodes the `.WPH` (a 1 MiB
PhoenixBIOS 4.0 Release 6.1 image plus the WinPhlash flasher's own PE payload),
the BCP module chain (34 modules, 21 of them LZINT) and the `TEMPLAT`/`STRINGS`
setup item, and then **refuses with evidence rather than deriving a bit**: the
item's token `0x0120` is consumed by code that writes MSR **`0xC0011000`** bit
12, and `VM_CR` (`0xC0010114`) appears neither in the 34 decoded modules nor in
the raw 1 MiB, so the result is `REFUSED_TC_GATE_NOT_VM_CR`.  The full decoded
evidence is in
[`docs/VTX_COMMUNITY_RESEARCH.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_COMMUNITY_RESEARCH.md)
§6, [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/TRUSTEDCORE_VTX_ANALYSIS.md)
§6 and [`docs/AMD_SVM_ROM_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/AMD_SVM_ROM_ANALYSIS.md)
§8.  **Residual:** the TrustedCore token→CMOS map is not decoded, so a
TrustedCore image that *did* write `VM_CR` would stop at
`REFUSED_TC_TOKEN_UNRESOLVED`, not answer; that is the named open gap.

That is why the corpus number is always stated with its source: it is a
**local acceptance run**, reproducible from the same images and hashes, not a CI
job that runs on every push.

## 7. Other scripts worth knowing

These are small, but each one owns a fact a page here quotes:

| Script | What it does |
|---|---|
| [`tools/raw2png.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/raw2png.py) | converts a raw `BX_VGA_RGB`/`BX_MEMDUMP` framebuffer dump to PNG; every screenshot in the repository went through it |
| [`tools/mk_logo.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/mk_logo.py) | crops and reduces the project logo for the boot manager |
| [`tools/gen_panic_font.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/gen_panic_font.py) | generates the 8x16 panic-screen font from EDK II's console font |
| [`tools/isa_guard.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/isa_guard.py) | the ISA baseline check - see [Verification](Verification) |
| [`tools/kat_registration.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/kat_registration.py) | proves every `Kat*()` definition has a call site |
| [`tools/asm_abi_check.py`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/asm_abi_check.py) | the build-free ASM ABI tripwire; the rule is [`docs/ASM_ABI.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/ASM_ABI.md) |
| [`tools/build_efi.ps1`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/build_efi.ps1) | builds the DEBUG/RELEASE driver from a standard EDK II tree |
| [`tools/build_hw.ps1`](https://github.com/ejtagle/Sse42Hv/blob/master/tools/build_hw.ps1) | builds the five profiles the CI `build` job also builds |

The build scripts are preserved as used and hard-code the original workspace
layout; adjust `ROOT`/`WORKSPACE`/`-Repo` or recreate it.  `README.md` §10 is the
canonical build recipe, and `docs/CI.md` is the canonical CI description.

---

*Sources:* [`docs/FORMAT_gfxpack.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/FORMAT_gfxpack.md),
[`docs/fonts/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/fonts/README.md),
[`hw/bochs/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/bochs/README.md),
[`hw/duet/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/README.md),
[`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md),
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
[`LICENSE`](https://github.com/ejtagle/Sse42Hv/blob/master/LICENSE),
[`README.md` §10](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#10-building-and-testing).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* Patch `0008` was reading the adapter correctly; the model was wrong, not the reader.
* That is a correction of a published claim, not a quiet edit: the "HP locks AMD-V with `SVMDIS|LOCK`" statement was carried here from external research (no HP document ever named the item or the lock), and these bytes falsify it.  What was believed, what the bytes show and the full decoded evidence are in [`docs/VTX_COMMUNITY_RESEARCH.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/VTX_COMMUNITY_RESEARCH.md) §6, [`docs/TRUSTEDCORE_VTX_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/TRUSTEDCORE_VTX_ANALYSIS.md) §6 and [`docs/AMD_SVM_ROM_ANALYSIS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/AMD_SVM_ROM_ANALYSIS.md) §8.

### Provenance moved out of the body

* `bios_extract` is pinned to upstream commit `0a7bc1d` (full: `0a7bc1d71735ef97b00dfec0fd54a02fcc5d1bb0`) plus three committed patches.
* The Bochs eighteen-patch series applies to upstream commit `8012eb41ac32fbab381307a0f2debe75a59902d9`.
* The DUET thirteen-patch series applies to `edk2-stable201808` at upstream commit `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea`.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/wiki-native-usb | DUET patch table completed: 0012 (OHCI) and 0013 (PCI function-0 scan) added; 0008 notes the CSM low-memory shrink; 0009 no longer says the volume has no USB driver. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 243ddec | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | 6e667c3 | bochs: patch 0010 - SVM harness fidelity (HSAVE page, VMRUN intercept) |
| 2026-12-08 | 2719d22 | feat(bochs): ICH7 SPI flash controller, and the rung-1 readback arm that proves it |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
