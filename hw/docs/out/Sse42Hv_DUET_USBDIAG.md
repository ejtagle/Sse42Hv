# DUET USB diagnosis — evidence for the real-board "BDS sees no filesystem" failure

Date: 2026-12-05 (night).  Author: agent `duet-internal-disk` (re-targeted round).
Deliverable of this round: **diagnosis only** — no firmware/image change was shipped.
Internal-disk image: **not built** (plan dropped before any code was written).

Image under test (all probes boot byte-identical copies):
`out\Sse42Hv_DUET.img` sha256 `FA93659888AE7E25AB874085E48A996D0EDC4A334ECAE4029B2C387FCFA59E47`.

---

## 1. Why a USB probe was possible at all

The shared Bochs build in `edkenv\Bochs\bochs\obj-release\bochs.exe` has USB compiled **out**:
`edkenv\Bochs\bochs\config.h` had

```
#define BX_SUPPORT_USB_UHCI 0
#define BX_SUPPORT_USB_OHCI 0
#define BX_SUPPORT_USB_EHCI 0
```

so `usb_ehci:` in a bochsrc fails with `directive 'usb_ehci' not understood`.

A **separate copy** of the Bochs tree was made at `work\duet\bochs_usb` (110 MB) with
UHCI+OHCI+EHCI set to 1 and built with the same MSVC solution
(`vs2019\bochs.sln Release|x64`, MSBuild 2019 BuildTools, 2 min).
The built binary is preserved as

```
work\duet\bochs-3.1-usb-uhci-ehci-ohci.exe
2,621,440 B  sha256 2F03B8D8C2885265C36FAC9967972CB4986B09E8E75029DC42C79662C41E5321
```

(the `bxhub.exe` link failure is the known, pre-existing one; `bochs.exe` links fine).
The shared `edkenv\Bochs\bochs` tree and its `bochs.exe` were **not** modified.
Build log: `work\duet\bochs_usb_build.log`.

Probe harness: `work\duet\run_usbdiag.ps1 -Tag <t> -Disk <ata> -UsbDisk <usb>
-UsbHc ehci -BochsExe work\duet\bochs-3.1-usb-uhci-ehci-ohci.exe`.

The USB device is `usb_ehci: port1=disk, options1="speed:high, path:..., proto:bbb"`
(emulated High-Speed USB-HDD on the EHCI root hub, with the default UHCI companions);
the boot disk is an `ata0-master` copy.

---

## 2. Probe A — `usbehci1`: boot from ATA, DUET sees the USB stick anyway

Both disks are copies of the delivered image; DUET is booted from ATA.

DxeCore COM1 log (`work\duet\probe\usbehci1\com1_usbehci1.out`):

* `InstallProtocolInterface: 2B2F68D6-0CD2-44CF-8E8B-BBA20B1B5B75` = **gEfiUsbIoProtocolGuid**
  — exactly one install: a USB device was enumerated and a USB I/O instance created
  (UsbBusDxe only installs this after a successful `GetDescriptor`/`SetAddress`/`SetConfig`).
* `InstallProtocolInterface: 964E5B21-6459-11D2-8E39-00A0C969723B` = gEfiBlockIoProtocolGuid
  — **4** installs = 2 disks x (whole disk + partition). There are exactly two disks in the
  machine, so the USB stick produced a whole-disk BlockIo **and** a partition BlockIo
  (UsbMassStorageDxe installs BlockIo on its child handle, PartitionDxe adds the partition).
* `InstallProtocolInterface: 964E5B22-6459-11D2-8E39-00A0C969723B` = gEfiSimpleFileSystemProtocolGuid
  — **2** installs = FatPkg mounted **both** FAT32 volumes.
* `NVF: discoverNVF: blkio ok ... dp part=2048 havepart=1 ata=1 base=01F0 drv=0
  NVF: ready lba=6610 sec=32` — the FSVariable runtime-flush discovery ran on the **ATA**
  volume (as designed; it is the one with an `Ata()` device-path node).
* VGA text dump: the full driver banner (entry line, stage line, 7 milestones) — the
  boot chain still completes with USB present (regression check passes).

## 3. Probe B — `usbonly1`: DUET boots **from the USB stick**

To prove the boot came from USB, the ATA copy had its root-directory `EFI` entry deleted
(one byte `0xE5` at root-dir offset 0x120 of cluster 2, LBA 4514), so the ATA volume has
**no `\EFI` directory** and cannot supply `\EFI\BOOT\BOOTX64.EFI`. The USB copy is the
unmodified image.

Result — DUET booted the launcher and the driver **from the USB stick**:

* COM2 (`work\duet\probe\usbonly1\com2_usbonly1.out`):
  ```
  Boot Failed. EFI Hard Drive          <- BDS tried the ATA volume (no \EFI), moved on
  Sse42Hv launcher: DUET UEFI console up
  Sse42Hv launcher: loading \Sse42HvDxe.efi BEFORE bootmgfw
  Sse42Hv: CPU gate PASS
  ... (all seven milestones) ...
  Sse42Hv launcher: StartImage(\Sse42HvDxe.efi) returned: Success
  Sse42Hv launcher: driver entry returned OK (KAT done) - starting bootmgfw.efi
  ```
* VGA (`work\duet\probe\usbonly1\vga_usbonly1.txt`): the driver's `0xB8000` banner.
* COM1: one UsbIo install, 4 BlockIo, 2 SimpleFileSystem (same as Probe A).
* `bootmgfw.efi` then started and failed with `\EFI\Microsoft\Boot\BCD` / `0xc000000f`
  — an **artifact of the test**, not a finding: both disks are byte-identical copies
  (same MBR disk signature, same FAT volume serial), so Bootmgr resolved the "system
  volume" to the ATA copy, where `\EFI` had been deleted. Not seen when the tree is
  only on one volume (`out\Sse42Hv_DUET_probe.txt`).

**Conclusion.** DUET's `UhciDxe`/`EhciDxe`/`UsbBusDxe`/`UsbMassStorageDxe` +
`PartitionDxe` + `FatPkg` are dispatched, take an emulated EHCI controller cleanly,
enumerate a USB-HDD, mount its FAT32 volume and BDS boots from it. The board failure is
therefore **not** "the USB stack is missing / not dispatched / broken as built": it is the
controller-takeover step against a controller the board's BIOS still owns (legacy USB
emulation / SMM), which Bochs cannot reproduce (ROMBIOS has no USB legacy stack).

---

## 4. Static facts that bound the diagnosis

* Drivers are in the platform and the FV:
  `DuetPkgX64.dsc` lines 256-260, `DuetPkg.fdf` lines 91-95;
  `DUETEFIMAINFV.Fv.txt` lists
  `2FB92EFA-…` UhciDxe @0xB88C8, `BDFE430E-…` EhciDxe @0xBC8E8,
  `240612B7-…` UsbBusDxe @0xC1448, `2D2E62CF-…` UsbKbDxe @0xC6268,
  `9FB4B4A7-…` UsbMassStorageDxe @0xC9DC8, `29CF55F8-…` BiosVideo @0xDF5E8.
* `PcdTurnOffUsbLegacySupport` = **TRUE** is baked into the RELEASE build of both
  `UhciDxe` and `EhciDxe` (`...\RELEASE_VS2015x86\X64\MdeModulePkg\Bus\Pci\{Uhci,Ehci}Dxe\…\AutoGen.h`,
  `_PCD_VALUE_PcdTurnOffUsbLegacySupport ((BOOLEAN)1U)`), and the code that consumes it is
  `EhcClearLegacySupport()` (`EhciReg.c:257`) and `UhciTurnOffUsbEmulation()` (`UhciReg.c:266`).
* **No DEPEX section at all** for these modules: everything GenFfs was given is the PE32
  section (`FV\Ffs\BDFE430E-…\*.ffs.txt`: `GenFfs … -i …SEC2.1.pe32` only) and the
  RELEASE tree has no `EhciDxe.depex`/`UhciDxe.depex`/`UsbBusDxe.depex`/`UsbMassStorageDxe.depex`
  (only 25 modules have one, all with explicit `[Depex]`). `Dispatcher.c` then treats them
  as UEFI-2.0 drivers with `Depex = NULL` and schedules them immediately.
* Enumeration is reached through `BdsLibConnectAll()` only on a boot where the `BootOrder`
  variable is absent (`DuetPkg\Library\DuetBdsLib\BdsPlatform.c:1244-1251`);
  `gPlatformConnectSequence[] = { NULL }` (`PlatformData.c:158`), so nothing else connects
  controllers.
* `EhcDriverBindingSupported` accepts EHCI **and** UHCI/OHCI class codes (`Ehci.c:1403-1404`),
  so the EHCI driver is started even when the EHCI handle is only reached through a
  companion UHCI handle; `EhcDriverBindingStart` enables PCI attributes, installs
  `USB2_HC`, calls `EhcClearLegacySupport` (waits <= 20 ms for BIOS-owned to clear and
  proceeds anyway) and only then `EhcInitHC()` (reset + run).
* Every module except DxeMain links `BaseDebugLibNull` (`DuetPkgX64.dsc:124`), so USB
  failures are **completely silent** on the board.
