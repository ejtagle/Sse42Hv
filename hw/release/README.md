# The legacy-BIOS USB boot image: builder, layout, licence, probe

This directory holds everything the release pipeline uses to turn the driver
and the boot manager into one redistributable USB image:

| file | purpose |
|---|---|
| `bootmenu/Sse42HvBootMenu.c` | the boot manager, shipped as `\EFI\BOOT\BOOTX64.EFI` |
| `bootmenu/Sse42HvBootMenu.inf` | its module description |
| `bootmenu/Sse42HvBootMenu.dsc` | module-set DSC that builds the two applications |
| `bootmenu/Sse42HvProbePayload.c` | test-only payload the probe puts at `\shellx64.efi`; never shipped |
| `mk_bootusb.py` | the committed image builder (MBR + one active FAT32 partition) |
| `verify_bootusb.py` | independent structural verifier (re-parses the image, compares with the builder's manifest) |
| `probe_bootusb.py` | boots the image in Bochs/SeaBIOS and asserts what the operator would see |
| `mk_payload_disk.py` | builds the **second disk** of the boot matrix (FAT32 + MBR, `\EFI\BOOT\BOOTX64.EFI` = the payload, padded so the partition ends at the disk end) |
| `probe_bootmenu.py` | boots the release image as the BIOS boot disk with that payload disk attached and asserts the menu -> second disk -> `ExitBootServices` chain |
| `../../.github/scripts/build-bootmenu.ps1` | CI/local build of the two applications |
| `../../.github/scripts/assert-bootmenu.ps1` | strict marker assertions for the `linux` and `winpe` boot-menu cells |
| `../../.github/workflows/release.yml` | the gate: build, probe (USB **and** ATA), publish |
| `../../.github/workflows/rig.yml` | `bootmenu-image` + `bootmenu-linux`: the release candidate as the boot medium, per push |

## What the image is

```
LBA 0                 Mbr.com (DuetPkg) + one ACTIVE partition entry, type 0x0C
LBA 2048              FAT32 VBR = bs32-vbr-fix.com with this volume's BPB grafted in
                      (BPB_HiddSec = 2048, the partition's real start LBA)
  \EFILDR20           the patched DUET firmware volume (Efildr20)     483,328 B
  \EFIVAR.BIN         DUET's NV variable store, preallocated contiguous 16,384 B
  \Sse42HvDxe.efi     the hypervisor (prod profile)
  \EFI\BOOT\BOOTX64.EFI   the boot manager
```

Nothing else is on the volume: no Windows Boot Manager, no `BOOT.WIM`, no BCD,
no Microsoft file of any kind.  The boot chain is

```
BIOS -> MBR -> FAT32 VBR (bs32) -> EFILDR20 (DUET) -> DUET BDS ->
\EFI\BOOT\BOOTX64.EFI (boot manager) -> \Sse42HvDxe.efi (hypervisor) ->
the loader the operator selects -> its ExitBootServices -> deferred VMLAUNCH
```

The boot manager is **not** a driver: it does not touch VMX, MSRs, ACPI tables
or the memory map.  It loads and starts `Sse42HvDxe.efi` first and checks the
returned status; if that fails it prints `DRIVER FAILED - not starting
anything` and halts - the fail-closed property the old `Sse42HvLauncher.efi`
had.  Only then does it enumerate media.  It never calls `ExitBootServices`
itself, so the hypervisor's deferred launch still happens exactly where it did
before: inside the selected loader's `ExitBootServices`.

## Write mode (Rufus)

**Raw / DD image.**  Rufus: *Device* = the stick, *Boot selection* = the
`.img` (Rufus switches to DD mode automatically for a raw image; if it offers
ISO mode, choose **DD**).  Linux/macOS:
`dd if=Sse42Hv_BootUSB.img of=/dev/sdX bs=4M conv=fsync`.  The image contains
its own MBR and partition table, so it must **not** be copied as a file onto a
formatted stick.

## Size, and why it is 257 MiB and not 30 MiB

FAT32 is defined by the cluster count: a volume with fewer than **65525**
clusters is a FAT16 volume, and Microsoft's own FAT driver classifies it that
way, so a sub-65525-cluster "FAT32" volume is not a conformant FAT32 volume.
The cluster size cannot shrink either: the driver's runtime NV flush walks the
`\EFIVAR.BIN` cluster chain into a fixed 8-entry array (`NV_MAX_CHAIN` in
`hw/duet/patches/0001-duetpkg-fsvariable-runtime-nv-flush.patch`), and a 16 KiB
store is 8 clusters of 2 KiB or 4 clusters of 4 KiB.  At the 4 KiB clusters the
board-proven image uses, the floor is therefore

```
65525 clusters x 4096 B = 268,390,400 B of data area  ->  257.5 MiB image
```

which is exactly what `mk_bootusb.py` emits (it computes the smallest
conformant volume).  `--cluster-sectors` and `--volume-sectors` exist for a
different trade-off, but a smaller image would be a non-conformant FAT32
volume with a broken NV-store chain limit, so the release uses the default.

## Structural verification

`verify_bootusb.py` re-parses the image and fails on any of:

* MBR signature, exactly one partition entry, bootable flag `0x80`, type `0x0C`,
  1 MiB alignment, partition end == image end;
* VBR signature and BPB geometry (`512 B` sectors, power-of-two cluster size,
  2 FATs, `BPB_FATSz16 == 0`, root cluster >= 2, `BS_FilSysType == "FAT32   "`);
* `BPB_HiddSec == the partition's real start LBA`, `BPB_TotSec32 == partition size`;
* cluster count >= 65525 (a real FAT32 volume), both FATs identical, the FAT[0]
  and FAT[1] signatures;
* the file set is **exactly** the four files above (plus explicit probe extras)
  with SHA256 equal to the builder's inputs - so a stray or proprietary payload
  fails the check, not a review;
* `\EFIVAR.BIN` is 16 KiB, contiguous and within the 8-cluster chain limit;
* the PE images (`Sse42HvDxe.efi`, `BOOTX64.EFI`) are real PE files and the
  DUET firmware is the pinned `Efildr20`.

## The emulator probe (the release gate)

`probe_bootusb.py` boots the image in **Bochs 3.1 + SeaBIOS** - a legacy BIOS,
which is the only firmware this image is meant for - in three arms:

| arm | transport | what it proves |
|---|---|---|
| `usb-release` | OHCI USB mass storage | the released bytes boot to the menu, the driver loads, the menu reports no bootable media (the released image has no OS payload) |
| `usb-payload` | OHCI USB mass storage | the menu enumerates the volume, lists the candidate, honours the timeout, **really starts** a loader (`LoadImage` + `StartImage`), and that loader then calls `ExitBootServices` - proving the deferred VMLAUNCH still fires for a menu-driven chain (`CPUID.40000000H` afterwards reports `Sse42HvDxe`) |
| `ata-release` | plain ATA disk | the same bytes through the other transport, as a control |

The USB arm is the one that matters: the target board's AMI BIOS owns the USB
controller before any UEFI firmware runs, and its USB-HDD INT 13h path is how
the stick is booted there (see `hw/docs/out/Sse42Hv_DUET_csm_final_probe.txt`).
The ATA arm is kept because a difference between the two is exactly what the
board would exercise.

The probe needs a Bochs built with **both** `--enable-vmx=2` (the hypervisor
must really run) and `--enable-usb-ohci` (the image must boot as a USB disk).
The `bochsrc` USB lines for this Bochs version are

```
usb_ohci: enabled=1
usb_ohci: port1=disk, options1="path:<image>, proto:bbb"
```

(`usb-msd` is not a Bochs 3.1 device name; `port1=disk` plus a `proto:bbb`
option string is the syntax this tree's own `hw/duet/scripts/run_csm_probe.ps1`
uses.)  With `--mode usb` the probe also disables both ATA channels, so a
passing run cannot be the ATA path in disguise.

The CI `rig.yml` `bochs` job now builds the same models - UHCI, OHCI and EHCI -
and a startup step requires its `USB support: UHCI OHCI EHCI` line, so the
GPT/ESP arm's `usb_ohci` attachment is measured against a binary that is proven
to have the controller (see `docs/CI.md`, "The GPT/ESP install arm").

The evidence is the COM1 capture (`SSE42HV-BOOTMENU:` marker stream plus the
firmware console echo of the same rows), the `RESULT_*.json` verdicts, and the
`BX_VGA_DUMP` text snapshot when the host's display backend produces one (in a
headless run the snapshot hook can stay blank, so the release gate asserts on
COM1, which receives the same rows).

Anyone can reproduce an arm locally:

```powershell
python hw\release\probe_bootusb.py `
  --bochs hw\bochs\bochs-3.1-usb-uhci-ehci-ohci.exe `
  --bios <bochs-tree>\bios\SeaBIOS\bios.bin-1.16.0 --bios-addr 0xfffc0000 `
  --vgarom <bochs-tree>\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin `
  --image out\Sse42Hv_BootUSB.img --mode usb --usb-hc ohci `
  --out-dir out\probe --tag usb-release `
  --require 'SSE42HV-BOOTMENU: begin' --require 'driver ACTIVE - KAT passed' `
  --require 'entries=0' --require 'no bootable media - halting'
```

## Publishing: what is attached, and how the workflow proves it

`release.yml`'s `probe` job stages exactly the five release assets
(`Sse42Hv_BootUSB.img`, its `.sha256`, `RELEASE_NOTES.md`,
`bootusb_verify.json`, `bootusb_layout.json`) plus the `probe/` evidence into
one directory and uploads that directory as the `bootusb-probed` artifact.
The staging is not cosmetic: `actions/upload-artifact` sets the artifact root
to the least common ancestor of its `path:` entries, so listing
`art/Sse42Hv_BootUSB.img` next to `probe/` put the image under `art/` inside
the artifact, and `publish` failed on its first `test -f
Sse42Hv_BootUSB.img` (measured, run 47986416833 on commit `6adead6`, after the
artifact download had succeeded).  The publish step still accepts either a
flat payload or one nested under `art/`, so an artifact from either layout is
published or refused explicitly - never silently skipped.

The same step had a second, independent failure waiting behind the first: the
probe used to boot `art/Sse42Hv_BootUSB.img` in place, and Bochs opens a flat
image read-write while DUET writes its NV variables (`\EFIVAR.BIN`) back into
the FAT volume during boot.  On the artifact of run 47986416833 the image that
had been confirmed as `91f4f35d...` hashed `6a3af264...` after the three arms:
2,213 bytes rewritten inside the partition (`0x184052..0x1858C8`).  A
`sha256sum -c` on that artifact can never pass, and the bytes a naive upload
would have attached would not have been the bytes the probe validated.  Every
arm now boots a byte-identical copy under `boot/`, so `art/` stays pristine;
the staging step re-runs `sha256sum -c` after the arms as the guard that this
cannot regress.

Before it touches the release, `publish`

* asserts all five files exist **and are non-empty** (a publish that uploads
  nothing is worse than one that fails);
* re-runs `sha256sum -c Sse42Hv_BootUSB.img.sha256`, the same check the probe
  job ran on the bytes it booted.

It then creates the release (`gh release create --target <sha>`) or updates
the existing one in place with `gh release upload --clobber` - an asset that
already exists is replaced, not treated as a duplicate-asset conflict.  When
the release already carries the identical image (the attached `.sha256` is
compared byte for byte), the 257 MiB image is not re-uploaded at all; only the
notes and the evidence are refreshed.  Finally it reads the release back
through the API and requires every asset name and size, and the asset's
`sha256:` digest when GitHub reports it, to match the staged file: a publish
that attached nothing is red, not green.

The three `workflow_run` triggers of one push all reach `publish` within ~15 s
of each other (measured on `6adead6`: 04:28:49, 04:29:00, 04:29:15), so the
job itself is serialised by a job-level `concurrency` group with
`cancel-in-progress: false`: two overlapping `gh release create`/`--clobber`
calls are not idempotent even when they publish byte-identical images, and a
queued redundant run must never kill the publisher that is already uploading.
The workflow as a whole has no concurrency group - see the header of
`release.yml` for the measured reason.

## The boot-menu matrix: the release image as the boot medium

The release gate proves the image boots and that its menu can start a loader
that is on the *same* volume (the `usb-payload` arm adds `\shellx64.efi` to a
copy of the image).  It never proved the thing the image exists for: that on a
machine with a second disk, the menu **finds the second disk**, boots the
loader on it, and the hypervisor's deferred `VMLAUNCH` fires inside *that*
loader's `ExitBootServices`.

`probe_bootmenu.py` boots exactly that configuration:

```
SeaBIOS -> release-candidate image (ata0-master, drive 0x80)
        -> DUET BDS -> \EFI\BOOT\BOOTX64.EFI (this project's boot manager)
        -> \Sse42HvDxe.efi (STARTED BY THE MENU, not by firmware BDS)
        -> menu enumerates every SimpleFileSystem volume, finds the second disk
        -> 10 s timeout selects entry 1 -> LoadImage + StartImage the payload
        -> the payload calls ExitBootServices
           -> the driver's deferred VMLAUNCH fires inside that call
           -> COM2 says "exit-summary why=ebs"
```

The payload disk is built by `mk_payload_disk.py` from a file the job already
built: `harness/SelfTest.efi` (Linux cell, reads the pinned kernel through the
emulator's `BX_LOADFILE` hook) or the WinPE boot manager that the `winpe`
workflow assembles on its own runner and deletes there (WinPE cell).

Two measured facts are encoded in `mk_payload_disk.py` because both fail
silently and cost a debugging round each:

* the MBR partition must end **at** the end of the image.  `mkfat32.py` sizes
  the FAT volume from `--size-mb` and then writes a partition starting at LBA
  2048, so a caller that passes the volume size gets a partition one MiB past
  the end of the file; DUET's `PartitionDxe` then rejects it, the menu reports
  no second volume, and the arm looks like "the menu cannot see disks";
* `\EFI\BOOT\BOOTX64.EFI` must be a **PE/COFF x86-64 EFI image**.  A raw
  `vmlinux` or a script makes DUET's `LoadImage` return `EFI_UNSUPPORTED` and
  the menu prints `Boot failed` instead of starting anything.

The second disk is on the secondary ATA channel on purpose: measured, DUET's
ATA stack exposes the primary master (the boot disk - which is why the menu
reports the boot volume twice) and the secondary master, but not the primary
slave.  The image's *USB* boot path stays the release gate's arms; a `usb_ohci`
payload disk would also have needed an OHCI driver DUET does not ship.

```
# Linux cell (per push, rig.yml bootmenu-linux):
python3 hw/release/mk_payload_disk.py --out out/payload-linux.img --label LINPAY \
    --file 'EFI/BOOT/BOOTX64.EFI=out/ci-rig/SelfTest.efi'
python3 hw/release/probe_bootmenu.py \
    --bochs bochs-bin/bochs --bios bochs-bin/bios.bin-1.16.0 \
    --vgarom bochs-bin/VGABIOS-lgpl-latest.bin \
    --rc-image out/Sse42Hv_BootUSB.img --payload-image out/payload-linux.img \
    --container guest-out/guest-normal.bin --mode linux \
    --out-dir out/probe --tag linux --seconds 600
```

The release image's driver is the **prod** profile: its
`PcdDebugPrintErrorLevel` is `DEBUG_ERROR`, so the INFO banner and the KAT
summary are compiled out.  The arm asserts on what prod does print at the
handoff (`exit-summary why=ebs`) and on the boot manager's own
`driver ACTIVE - KAT passed` line - it does not pretend to see a KAT total the
shipping image does not log.

## Identity banner, splash and support page

The image carries three pieces of project identity, all with the same ASCII-only
rule (the UEFI console code page and the 8x16 font have no emoji glyphs):

* **Driver-entry banner.**  Five lines on VGA text rows 2-6, written to
  `gST->ConOut` **and** to `0xB8000`, plus one `DEBUG_ERROR` mirror on COM2.  It
  is independent of `PcdSse42HvHwConsole` and of the serial switch, adds no
  stall, and leaves the hardware milestone block (rows 8-15) alone:
  `Sse42HvDxe - software-emulated SSE4.2/POPCNT/XSAVE for Intel Core 2`,
  `Version 0.59 build <commit>`, `Copyright (c) 2026 Eduardo Jose Tagle`,
  `Emulated features, not hardware capabilities - see NOTICE`,
  `Support the project: https://ko-fi.com/ejtagle`.
  The commit is baked by `build-profiles.ps1` from `git rev-parse --short HEAD`;
  a build outside that script says `unversioned` instead of inventing a version.
* **Graphical one-screen menu.**  The boot manager draws it only **after**
  `StartHypervisor()` has returned success and its status was checked, so a
  failed driver can never be followed by a screen that looks like success.  It
  is 1024x768 (or 800x600) at 32bpp: the circular logo (see
  `docs/logo/README.md`) at 256 px on 1024x768 and 200 px on 800x600, the
  project name at a fractional title scale, the description/version/build, the
  hypervisor status block, the volume table, the key help and the
  copyright/Ko-fi footer, all on one page.  Type is proportional
  (GfxPack faces, antialiased at fractional scales): the title is Adobe
  Helvetica Bold 24 (`Sse42HvFontHelvB24`) and the body Helvetica Bold 14
  (`Sse42HvFontHelvB14`), both imported from BDF with real per-glyph `DWIDTH`
  advances (5 px `i`, 17 px `W` at 1.0x), so `"iiii"` and `"WWWW"` do not
  share a pitch.  These two faces are the only font blobs linked into the
  boot menu and the only ones its runtime font KAT covers; the four legacy
  ISO/Marlin blobs stay committed and in the host round trip as the format's
  six-face regression set (see `docs/fonts/README.md` §3/§6).  It is
  bounded (2.5 s) and any key skips it; the menu's 10 s countdown starts
  afterwards, unchanged.
* **Support page.**  `S` on the menu opens the full "Support the Project" text
  (intro, e-waste sentence, Ko-fi URL on its own line, "Where do donations go?"
  and the two bullets) in the same proportional body face, paginated, any key
  next page, Esc back.

**Text-mode fallback.**  No GOP and no VBE (the shipped probe's SeaBIOS answers
INT 10h but not VBE in this configuration; a UEFI-only machine has GOP instead)
means the boot manager stays in 80x25: the menu runs, the graphics page is
skipped, and `S` shows the same support text as a paginated text page.  The
menu is never withheld because the display cannot do graphics.

**ASCII substitutions.**  The heart emoji is replaced by the "Support the
Project" heading over an `=` rule; the coffee-cup emoji by a `*` bullet; the
accented `é` in the copyright holder by plain `e`.  The requested **Windows 11
24H2+** wording is kept; `README.md` §8 identifies the verified Windows target
as **25H2 WinPE** (no full installation), and this discrepancy is recorded, not
silently resolved.

**Captures.**  `docs/screenshots/bootmenu-1024x768x32.png` and
`bootmenu-800x600x32.png` are real **`BX_VGA_RGB` framebuffer reads** of the VBE
linear framebuffer from the **shipped** boot menu, on a PCI-enabled rig
(`pci: enabled=1, chipset=i440fx`, ISA VGA): with PCI present the LFB at
`0xE0000000` is a mapped region the patched Bochs hook can read.  The
`slot1=pcivga` configuration, not PCI itself, is the one that used to hang DUET
before DUET patch 0007 (it now reaches the menu; see
`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`).  The
older `banner-*` captures are from the previous fixed-cell renderer and came
from a **test-only build** (`-DSSE42HV_BOOTMENU_SCREENSHOT=1`) that copied the
finished framebuffer to RAM at `0x20000000`; the shipped image does not contain
that copy.  The COM1 markers from the capture runs are the machine-readable
proof that the mode was entered (`gfx menu begin mode=1024x768x32
vbe=0x144`); the raw dumps are converted with `tools/raw2png.py`.

## Licence: what is in the image

* `Sse42HvDxe.efi` - this project's driver, `LicenseRef-Sse42Hv-Disclosure-1.0`
  (BSD-2-Clause-Patent plus the emulation-disclosure condition).  The image
  *is* a distribution of the driver, so `NOTICE` condition 3 applies: the
  emulated-feature disclosure is in `README.md` §9 and `NOTICE`, and the release
  notes repeat where it is.
* `Sse42HvBootMenu` - this project's code, `BSD-2-Clause-Patent`.
* `EFILDR20` + `EFIVAR.BIN` - DUET (`DuetPkg`, edk2-stable201808) built from
  `hw/duet/patches`, `BSD-2-Clause-Patent`.  The blob is pinned by
  `hw/blobs/SHA256SUMS` and `MANIFEST.sha256`.
* nothing else.  No WinPE, no `BOOT.WIM`, no Microsoft binary, no third-party
  boot loader.

The image is therefore freely redistributable; `verify_bootusb.py` enforces the
file set every time it runs.

## Reproducing the whole thing

```powershell
# 1) the driver (prod profile) and the two applications
powershell -File .github\scripts\build-profiles.ps1 -EdkRoot C:\edk2 -RepoRoot . -OutDir out\release-efi -Profiles prod
powershell -File .github\scripts\build-bootmenu.ps1  -EdkRoot C:\edk2 -RepoRoot . -OutDir out\bootusb

# 2) the image and its structural proof
python hw\release\mk_bootusb.py --driver out\release-efi\Sse42HvDxe_prod.efi `
    --bootmenu out\bootusb\Sse42HvBootMenu.efi --out out\Sse42Hv_BootUSB.img `
    --json out\bootusb_layout.json
python hw\release\verify_bootusb.py out\Sse42Hv_BootUSB.img --layout out\bootusb_layout.json

# 3) the emulator proof (see the probe section above)
```

The DUET firmware volume is the one committed blob that is not rebuilt by CI:
`GenFds` for edk2-stable201808 needs Python 2.7, VS2019 and NASM 3.02
(`hw/duet/README.md`, `hw/toolchain/README.md`).  `mk_bootusb.py` verifies
`Efildr20` against `hw/blobs/SHA256SUMS` before using it, so the image provably
contains the firmware built from this repository's patch series rather than an
arbitrary blob; `docs/CI.md` records the rebuild as an explicit gap.
