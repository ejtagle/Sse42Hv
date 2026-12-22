# TinyCore `Core-current.iso` is BIOS-only - it cannot boot under OVMF

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Evidence

| check | result |
|---|---|
| size | 20,658,176 bytes |
| MBR signature (bytes 510-511) | `00 00` - **no** partition table, not isohybrid |
| `El Torito` boot record | present (volume descriptor at sector 17, catalog LBA 36, validation `0x0100`) |
| boot catalog platform id | **0x00 = x86 BIOS** (0xEF would be EFI) |
| EFI boot image | none (`EFI/BOOT` absent anywhere in the first 8 MB; `BOOTX64` absent) |
| loader strings | `ISOLINUX` present, `SYSLINUX` absent |

So the only boot path this ISO offers is **legacy BIOS / El Torito (ISOLINUX)**.

## Why that matters here

* OVMF is UEFI-only.  It will not boot a BIOS-only ISO at all - with or without
  the hypervisor in the path.  This is not a limitation of Sse42Hv.
* The only chain that can boot it is **Clover's legacy BIOS path** (boot6), i.e.
  exactly the chain that stalls in Bochs before `CLOVERX64.EFI`.

## Second, independent blocker for *any* ISO in this rig

The Bochs build has **no AHCI, no USB (all controllers compiled out), and modern
EDK2 has no IDE driver**, so OVMF has no readable block device whatsoever:

```
BX_SUPPORT_AHCI            (absent - Bochs has no AHCI model)
BX_SUPPORT_USB_*           0
AtaAtapiPassThru           AHCI-only; no IdeControllerDxe in EDK2 any more
```

Media can only reach OVMF if one of these is added: Bochs AHCI (does not exist),
Bochs USB EHCI + usb_msd (models exist, compiled out), or a virtio block device
(Bochs has none).

## Options, in order of cost

1. **A UEFI-bootable Linux ISO** (Alpine `*-virt`/`*-standard`, Ubuntu or Debian
   amd64 ISO - all isohybrid with an EFI El Torito entry).  Still needs media
   access (option 2 below), but at least the firmware can boot it.
2. **Enable USB in Bochs** (`BX_SUPPORT_USB_EHCI 1`) and attach the image as
   `usb_msd`.  This is the only media path Bochs can offer OVMF.  Moderate work:
   rebuild Bochs, configure the device, verify OVMF's USB stack binds.
3. **Fix the Clover boot6 stall** - the real deployment chain and the only way to
   boot *this* BIOS-only ISO.  Highest value, highest cost: it is closed
   stage-2 code that spins in Bochs.
4. **Test on real hardware** - Clover on the P5G41T-M LX boots this ISO natively;
   the hypervisor then handles it.  This is the shortest path to a real answer.

## Recommendation

If the goal is "does the hypervisor survive a real OS", option 1 + 2 is the
fastest route that stays inside the emulator.  If the goal is "validate the
shipping chain", option 3 (or 4) is unavoidable, because Clover is the chain.
