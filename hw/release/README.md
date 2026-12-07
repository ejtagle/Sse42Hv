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
| `../../.github/scripts/build-bootmenu.ps1` | CI/local build of the two applications |
| `../../.github/workflows/release.yml` | the gate: build, probe (USB **and** ATA), publish |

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
