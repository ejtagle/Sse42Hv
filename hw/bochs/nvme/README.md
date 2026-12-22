# The NVMe controller model and the boot-driver rig (patch 0017)

This directory is the rig for
[`hw/bochs/patches/0017-simple-nvme-controller.patch`](../patches/0017-simple-nvme-controller.patch).
Bochs 3.1 has no NVMe controller model upstream - the pinned tree's `iodev/`
has ATA, PCI IDE, USB, VGA and the two SPI bridges, and `iodev/devices.txt`
lists no NVMe device - so the DUET volume's `MdeModulePkg/Bus/Pci/NvmExpressDxe`
(added by `hw/duet/patches/0011`) has no upstream controller to bind against.
Patch 0017 adds a small controller and this rig runs the real driver against it.

**A model, not a controller.**  A green run proves the boot driver's bind,
enumerate and read/write/verify path against this model.  It does not prove
MSI/MSI-X, controller resets, multiple namespaces, real link behaviour, or any
board result.  The omitted behaviours are listed below.

## What the model implements

Specification: **NVMe 1.3**, section 3 and figures 39-45 (registers), section 4
(admin command set), section 5 (NVM command set, PRP/PRP-list and the SQ/CQ
entry formats).  No register or command layout is invented.

* One PCI function: bus 0, device 4, function 0; `1b36:0010` (the QEMU NVMe ID
  pair), class `010802`, header type 0.  BAR0 is a 64-bit **16 KiB** memory BAR;
  the firmware assigns it.  No MSI, no MSI-X, no PCIe capability - the driver
  polls.
* Registers: `CAP` 0x00, `VS` 0x08 (`0x00010300`), `INTMS` 0x0C, `INTMC` 0x10
  (stored, no effect), `CC` 0x14, reserved 0x18, `CSTS` 0x1C, `NSSR` 0x20
  (ignored), `AQA` 0x24, `ASQ` 0x28, `ACQ` 0x30, doorbells at
  `0x1000 + qid*8` / `0x1004 + qid*8`.  `CAP` advertises `MQES=1023`,
  `CQR=1`, `TO=15`, `DSTRD=0`, `CSS=1` (NVM), 4 KiB pages.
* Admin commands: Identify (CNS 0 namespace 1, CNS 1 controller), Create and
  Delete I/O Completion/Submission Queue (qid 1 and 2, `QSIZE+1` entries,
  `PC=1`), Set/Get Features (FID `01h`, `02h`, `06h`, `07h`).  Anything else
  is **Invalid Command Opcode**; an unimplemented FID is **Invalid Field**.
* NVM commands: Read (`02h`), Write (`01h`), Flush (`00h`).  `NSZE`, LBA range,
  PRP1/PRP2 and PRP-list transfers are checked; a Write reaches the backing
  file and `fflush()` before the completion is posted.
* One namespace, NSID 1: 512-byte logical blocks, `NSZE=NCAP=NUSE=image size /
  512`, `NLBAF=0`, `FLBAS=0`, LBAF0 `LBADS=9`, no metadata, `ONCS=0`,
  `VWC=0`.  The image is a raw file (`r+b`, or `rb` for a read-only arm).
* Two I/O queue pairs because edk2-stable201808's driver creates two
  (`NVME_MAX_QUEUES=3`): qid 1 blocking, qid 2 async.  The rig's I/O uses
  qid 1; both are created and accepted.

## What it deliberately does not implement

MSI/MSI-X or any interrupt; controller resets beyond `CC.EN` 0->1, the
timeout-recovery reset and `NSSR`; async event requests; Abort; Get Log Page /
SMART / error log; more than one namespace or a namespace that changes;
metadata, end-to-end protection, SGLs, fused commands, compare,
write-uncorrectable, write-zeroes, dataset management, reservations, firmware
download/commit, Format NVM, namespace management/attachment, Security
Send/Receive; volatile write cache; CMB/PMR; boot partitions; SR-IOV; a
doorbell stride other than 0; MMIO wider than 8 bytes; queue sizes above 1024
entries.  `CSTS.RDY` is immediate and a command completes inside the doorbell
write, so real-controller timing is not modelled.

## Presence

The model is compiled unconditionally and has **no configure switch** (a
switch would let a rig lose the device and turn a driver failure into "device
not present").  It is added to the static object list in `iodev/Makefile.in`
and to the `vs2019` iodev project; the series' `configure && make` line builds
it into `libiodev.a`.  Presence is a runtime opt-in, the same style as patch
0009's `BX_ICH7_SPI`:

```
BX_NVME=1  BX_NVME_IMG=<raw image path>
```

With `BX_NVME` unset the PCI function is not registered, so the same firmware
can be run with and without the device - that is the must-fail control.

## Running the rig

Inputs:

| input | what |
|---|---|
| `-BochsExe` | a Bochs 3.1 build of the pinned baseline + the **17**-patch series |
| `-Bios` | Bochs' **128 KiB rombios**, `bios/BIOS-bochs-latest` from the Bochs source tree |
| `-VgaBios` | `VGABIOS-lgpl-latest.bin` |
| `-MenuEfi` | the boot menu built with `-Defines SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1` |
| `-DriverEfi` | the hypervisor image the boot image carries (`Sse42HvDxe_prod.efi`) |
| `-WorkDir` | scratch for the two images and the captures; **keep the images on `C:\tmp\...`** |

Build the test menu first (the shipped menu has no autotest):

```powershell
powershell -File .github\scripts\build-bootmenu.ps1 `
    -EdkRoot <edk2 build root> -RepoRoot . -OutDir out\ci-nvme-menu `
    -Defines "SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1"
```

Then:

```powershell
powershell -ExecutionPolicy Bypass -File hw\bochs\nvme\run-nvme.ps1 `
    -BochsExe  G:\dsh-nvme\bochs17\bochs\obj-release\bochs.exe `
    -Bios      G:\dsh-nvme\bochs17\bochs\bios\BIOS-bochs-latest `
    -VgaBios   C:\...\tmp\roms\VGABIOS-lgpl-latest.bin `
    -MenuEfi   out\ci-nvme-menu\Sse42HvBootMenu.efi `
    -DriverEfi C:\...\Sse42HvDxe_prod.efi `
    -WorkDir   C:\...\tmp\bochs-nvme\rig
```

and the must-fail control:

```powershell
powershell -ExecutionPolicy Bypass -File hw\bochs\nvme\run-nvme.ps1 ... -Negative
```

The script builds a 257.5 MiB ATA boot image (`mk_bootusb.py`) and a 128 MiB
GPT/ESP target (`mkgptdisk.py --zero-stage1`), flips one byte in the target's
`EFI/BOOT/BOOTX64.EFI` so the installer must rewrite it, runs Bochs with
`BX_NVME=1`, waits for the menu's `autotest done`, and then asserts:

* COM1: `autotest begin mode=1`, `Path : PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,...)`,
  `autotest install verified=1 stage1=1`, `read-back verified`,
  `verdict=healthy`, `autotest done`;
* the model log: `Identify Controller`, `Identify Namespace 1`,
  `Create I/O CQ/SQ qid=1`, at least one `Read lba=` and one
  `Write lba=... reached the image`;
* the backing image: SHA256 changes, `mkgptdisk.py --verify --require installed`
  reports `"stage1": "ours"` and no problems, and the installed
  `EFI/BOOT/BOOTX64.EFI` hashes to the source menu.

`-Negative` requires `autotest no installable disk`, no NVMe device path in
COM1 and no NVMe bind/read/write in the model log.  Exit code 0 means the
requested mode passed.

## Measured evidence

Local MSVC build of the pinned baseline + all 17 patches, Bochs `rombios`,
`core2_penryn_t9600`, 1 GiB, `ips=400000000`, patch-0017 controller backed by
`target.img` (128 MiB = 262,144 sectors, 512-byte LBA), the DUET chain booted
from a 257.5 MiB ATA image, menu
`A2CF63E2D152E521A0016B534E2773A9EA89F9D6982989E760BD0C3591BD29A9`.

COM1 (positive):

```
SSE42HV-INSTALL: autotest begin mode=1
SSE42HV-INSTALL: autotest scan disk 0: 257 MiB style=MBR ... not installable
SSE42HV-INSTALL: autotest scan disk 1: 128 MiB style=GPT esp=1 uefi=yes verdict=stage 1 missing
SSE42HV-INSTALL: |   Path     : PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,01-56-48-32-34-45-53-53)
SSE42HV-INSTALL: autotest install verified=1 stage1=1 vbr=0 files=1 detail=... read-back verified
SSE42HV-INSTALL: autotest after disk 1: 128 MiB style=GPT esp=1 uefi=yes verdict=healthy
SSE42HV-INSTALL: autotest done
```

The model logged 91 writes (LBA 0 stage 1, the ESP, 64 KiB data chunks) and
`Identify Controller/Namespace` + `Create I/O CQ/SQ` for qid 1 and 2.  The
target SHA256 moved `02C9F78DE9F068C9E9277C36BD9E0F2530BA2F205A9CEE00DFD28295C93CFAAB`
-> `F117718BAFBF83FBFAF428DE333B0CAD00F73E7F297153184A480CC0BC5D1CFC`;
the installed menu is byte-identical to the source
(`A2CF63...`), the driver file hashes to `D1133BA2...`, and
`mkgptdisk.py --verify --require installed` reports `"stage1": "ours"` and
`"problems": []`.

COM1 (negative, `BX_NVME` unset):

```
SSE42HV-INSTALL: autotest begin mode=1
SSE42HV-INSTALL: autotest scan disk 0: 257 MiB style=MBR ... not installable
SSE42HV-INSTALL: autotest no installable disk
SSE42HV-INSTALL: autotest done
```

No `NVMe` device path, no driver bind, no reads or writes - the arm is red, as
required.

## Two measured caveats (reported, not hidden)

1. **SeaBIOS 1.16's NVMe INT13h path conflicts with the DUET NVMe driver.**
   `bios.bin-1.16.0` has its own NVMe driver and exposes the namespace as an
   INT 13h drive.  `Int13BlockIoDxe`'s dedup only compares ATA channels, so the
   medium is published by both the native driver and the INT13 driver; both
   drive the same controller queue pair.  After DUET re-created qid 1 with two
   entries the model logged `SQ1 tail 69 out of range (2 entries)`, i.e. the
   INT13h path was still driving the old 256-entry queue.  On the board a
   native NVMe stack needs the dedup rule to recognise NVMe, or the BIOS's
   NVMe INT13h path to be absent.  This rig therefore uses Bochs' `rombios`
   (`bios/BIOS-bochs-latest`), which has no NVMe INT13h handler; with
   `bios.bin-1.16.0` the same run also walks into Bochs' known SMM/VMX storm
   (about 1.1M SMM entries and no guest progress).  **This is a firmware/BIOS
   interaction defect; `hw/duet/patches/` is not changed by this rig.**
2. **The model is not a controller.**  See the omission list above; the
   positive result is limited to the boot driver's polling bind/read/write
   path.

## CI

The full run costs about 4-5 minutes (menu build ~83 s, two image builds,
~60-90 s of Bochs).  It is **not wired into `.github/workflows/rig.yml`**:
that file is another task's area.  A `boot-nvme` job would need
the same 18-patch Bochs build, the autotest menu build, `mk_bootusb.py`,
`mkgptdisk.py`/`patch_espfile.py`, the 128 KiB rombios from the Bochs tree, and
this script with `-Negative` as the second step.  The manual rig is the
documented evidence until that job exists.

## History notes

* The measured evidence above is the local capture of 2026-12-12: an MSVC build
  of the pinned baseline plus all 17 patches, Bochs `rombios`,
  `core2_penryn_t9600`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | c9b6aca | hw/bochs: add a simple NVMe controller (patch 0017) and prove the DUET driver |
