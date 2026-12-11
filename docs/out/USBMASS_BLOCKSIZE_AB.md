# The zero `BlockSize` that stopped DiskIo from binding — Bochs A/B

Task: after `[U]`, the board's native USB claim publishes two `BlockIo`
handles (`blk` 11 -> 13) while `part` stays 4 and no `SimpleFileSystem`
appears.  Root cause: a no-media LUN published with `BlockSize = 0`, so
`DiskIoDxe`'s `AllocateAlignedPages(0)` returns NULL and DiskIo never binds,
which in turn keeps Partition and FAT from binding.  This file records the
source trace and the Bochs 3.1 A/B that proves it.

## 1. The trace, from the edk2-stable201808 sources in `hw/duet/patches`

The producer pre-zeroes the media state before the 16-byte capacity read and
returns `EFI_NO_MEDIA` with that state when the device answers "medium not
present":

`MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassBoot.c` (unmodified by the
series; lines 428-457 of the 201808 file):

```c
  Media   = &UsbMass->BlockIoMedia;

  Media->MediaPresent = FALSE;
  Media->LastBlock    = 0;
  Media->BlockSize    = 0;          /* <- the zero that reaches the publish */

  ...
  Status = UsbBootExecCmdWithRetry (...);   /* READ CAPACITY(16) */
  if (EFI_ERROR (Status)) {
    return Status;                  /* EFI_NO_MEDIA from REQUEST SENSE */
  }
```

`UsbBootReadCapacity()` enters that path when READ CAPACITY(10) returns
`LastBlock == 0xFFFFFFFF` (`UsbMassBoot.c:548-553`), and it has already set
`MediaPresent = TRUE` (`UsbMassBoot.c:535`), so the device is removable after
the INQUIRY (`UsbMassBoot.c:392-393`).  `UsbBootDetectMedia()` treats
`EFI_NO_MEDIA` as publishable (`UsbMassBoot.c:732-737`) and reinstalls the
BlockIo with `MediaId = 0` (`UsbMassBoot.c:773-787`);
`UsbMassInitMedia()`'s `EFI_NO_MEDIA` branch (`UsbMassImpl.c:373-386`) then
sets `MediaPresent = FALSE`, `LastBlock = 0`, `MediaId = 0` - and, before this
fix, left `BlockSize = 0`.  (The other way in is `UsbBootInquiry()` returning
`EFI_NO_MEDIA` at `UsbMassBoot.c:638-642`, before line 397 sets the 512-byte
default.)

The consequence is all stock code:

* `MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIo.c:185-192`:
  `Instance->SharedWorkingBuffer = AllocateAlignedPages (EFI_SIZE_TO_PAGES
  (PcdGet32 (PcdDiskIoDataBufferBlockNum) * Instance->BlockIo->Media->BlockSize), ...)`;
  `MdePkg/Library/UefiMemoryAllocationLib/MemoryAllocationLib.c:47` returns
  `NULL` when `Pages == 0`, so `Start()` fails with `EFI_OUT_OF_RESOURCES`
  and the DiskIo protocol is not installed.
* `MdeModulePkg/Universal/Disk/PartitionDxe/Partition.c:105-117`: `Supported()`
  opens `EFI_DISK_IO_PROTOCOL` and fails without it, so Partition cannot bind.
* `FatPkg/EnhancedFatDxe/Fat.c:287-334`: same requirement, so FAT cannot
  bind either.

The fix (`0010-duetpkg-usb-native-on-request.patch`): both places use the
class default while no capacity has been read - `UsbMassBoot.c`'s pre-zero
becomes `Media->BlockSize = UsbMass->OpticalStorage ? 0x0800 : 0x0200;`, and
`UsbMassInitMedia()`'s no-media branch sets the same value.  A failed READ
CAPACITY(16) therefore publishes `MediaPresent = FALSE`, `LastBlock = 0`,
`MediaId = 0`, **`BlockSize = 512`** (2048 for the optical classes).  The
same pre-zero was also the media-present window: a medium that answers READ
CAPACITY(10) with the all-ones placeholder and then fails READ CAPACITY(16)
was published as no-media with `BlockSize = 0` (a stick that is present but
unmountable), and a later failure through that path could hand DiskIo a zero
block size.

## 2. The Bochs A/B

Rig: Bochs 3.1 + the sixteen `hw/bochs/patches` (`work/duet/bochs_usb`),
SeaBIOS 1.16.0, `core2_penryn_t9600`, 1 GiB, `usb_uhci` port 1 = one 16 MiB
USB disk, an empty ATAPI bay as the no-media control, COM1 captured.  The
firmware volume is built from this series with `INT
DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf` commented out (test-only; the
shipped FV is unchanged), and the boot menu is built with
`SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` + `SSE42HV_BOOTMENU_USB_CLAIM_ONLY_AUTOTEST`
+ `SSE42HV_BOOTMENU_DIAG_AUTOTEST`: it runs the shipped `[U]` claim and the
bounded connect loop (no post-claim deep rescan, which the emulated BOT model
stalls in), dumps the media page and halts so the COM1 capture is complete.

The no-media LUN is produced by a **test-only** fixture in the scratch
`UsbMassBoot.c`: READ CAPACITY(10) is answered with `0xFFFFFFFF` (by forcing
`Media->LastBlock` before the check) and READ CAPACITY(16) with
`EFI_NO_MEDIA`, i.e. only the device's two answers are replaced.  The
firmware's own state handling is the code under test.

| build | FV SHA256 | `blk04` (the USB LUN) | DiskIo |
|---|---|---|---|
| pre-fix (fixture, `BlockSize = 0`) | `96847E00CD7E4D95CA4B7D70FAA35B7B1B324ED70ED1F997229647D259B1E87C` | `0B last=0 id=0 ... mp=0 dio=0` | `DiskIo=3` of `BlockIo=4` |
| post-fix (fixture) | `AE348C374070F3F887D697D17EC9D945CCD1A73F65F57A65A9FA2EE910F64EAC` | `512B last=0 id=0 ... mp=0 dio=1` | `DiskIo=4` of `BlockIo=4` |

Pre-fix COM1 (`run-fixpre/com1_fixpre.out`, after the claim):

```
SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=Success controllers=1 stable=1 passes=1 usbio=1 blockio=4
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  VOLDIAG: BlockIo=4 DiskIo=3 SimpleFs=1 Partition=1 opened=1 rejected=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk04/04 0B last=0 id=0 mbr=NOMED pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=0 rm=0 mp=0 sfs=0 lp=0 dio=0 s0=00000000 PciRoot/Pci(1,2)/USB(0,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    note: no media
```

Post-fix COM1 (`run-fixpost/com1_fixpost.out`):

```
SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=Success controllers=1 stable=1 passes=1 usbio=1 blockio=4
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  VOLDIAG: BlockIo=4 DiskIo=4 SimpleFs=1 Partition=1 opened=1 rejected=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk04/04 512B last=0 id=0 mbr=NOMED pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=0 rm=0 mp=0 sfs=0 lp=0 dio=1 s0=00000000 PciRoot/Pci(1,2)/USB(0,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    read: No Media (0x800000000000000C)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    note: no media
```

The empty ATAPI bay in the same runs (`blk02/04 2048B last=0 id=0 ... ro=1
rm=1 mp=0 dio=1`, `read: No Media`) is the same published state for a
removable no-media LUN and shows the downstream behaviour: Partition sees a
removable device with no medium, probes, gets `EFI_NO_MEDIA` and declines;
`Partition` stays 1 (the boot volume) and no `SimpleFileSystem` appears.  The
USB disk model reports the INQUIRY removable bit as 0, so its row declines at
Partition's media gate instead of probing - the row above is still the
producer state the board publishes (`rm=1` there, from INQUIRY).

## 3. Media present mounts

Same rig, shipped (gated) volume minus the INT13 producer
(`6194F5307F1EED37535D7FD3E9CF94C44C536DFFE9D9DD533FBCA6DB090147C1`), a
100 MiB FAT32 MBR stick labelled `USBTARGET` on UHCI port 1
(`run-media2/com1_media2.out`):

```
SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=Success controllers=1 stable=1 passes=1 usbio=1 blockio=5
SSE42HV-BOOTMENU: diag volume block=3 part=1 fs=FAT32 label=USBTARGET bytes=104857600 esp=0 efidir=0 bootdir=0 loader=0 note=
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  VOLDIAG: BlockIo=5 DiskIo=5 SimpleFs=2 Partition=2 opened=1 rejected=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk04/05 512B last=206847 id=2 mbr=55AA pt=1 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=0 rm=0 mp=1 sfs=0 lp=0 dio=1 s0=00000000 PciRoot/Pci(1,2)/USB(0,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk05/05 512B last=204799 id=2 mbr=55AA pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  vol3.1 FAT32 "USBTARGET" 100MiB esp=0 efi=0 boot=0 load=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  vol4.1 FAT32 "USBTARGET" 100MiB esp=0 efi=0 boot=0 load=0
```

`blk04` is the stick's whole-disk BlockIo, `blk05` its `HD(1)` partition
child, and `vol3.1` is `FAT32 "USBTARGET"` at **104,857,600 B** - the `#7`
numbers.  The `#7` run used the full rescan variant; here the claim-only
variant stops before the post-claim rescan (documented harness limit in
`Sse42HvBootMenu.c`), and the volume binds inside the claim's
connect-until-stable loop instead.

## 4. Status

* **Proved in Bochs**: a no-media LUN with a sane `BlockSize` ends with
  DiskIo bound (`DiskIo=4` of `BlockIo=4`) and `MediaPresent = FALSE`; with
  `BlockSize = 0` the same LUN publishes with `dio=0` (`DiskIo=3` of
  `BlockIo=4`), which is the board's failure; a 100 MiB FAT32 stick mounts
  through the native claim at 104,857,600 B.
* **Proved by source**: the DiskIo/Partition/FAT chain above.
* **Inferred**: the board's empty card-reader slots take the READ CAPACITY(16)
  path (removable stays true, `MediaPresent` false, `BlockSize` zero); the
  fixture reproduces that state by replacing the device's two answers, not the
  firmware's handling.
