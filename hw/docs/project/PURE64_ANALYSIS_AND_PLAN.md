# CorePure64-17.1.iso: also BIOS-only, but its kernel is directly bootable

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## ISO evidence

| check | result |
|---|---|
| size | 26,294,272 bytes |
| MBR signature | `00 00` - no partition table, not isohybrid |
| El Torito catalog (LBA 36) | header valid `0100`; **one** entry: bootable, platform **0x00 (x86 BIOS)**, 4 sectors, load LBA 37 |
| additional catalog entries | none (all zero) |
| `BOOTX64` / `EFI/BOOT` anywhere in the image | **absent** (0 occurrences over the whole 26 MB) |
| loader strings | `ISOLINUX` x6, `SYMLINUX` 0 |
| payload | `boot/vmlinuz64`, `boot/corepure64.gz`, `boot/isolinux` |

So PureCore64 17.1 does ship a 64-bit kernel, but the **ISO is not UEFI
bootable**: it has no EFI El Torito entry and no EFI boot files.  ("PureCore64
has EFI support" is true of the *installed* distribution, not of this ISO.)

Neither TinyCore ISO can therefore boot under OVMF, with or without the
hypervisor - OVMF is UEFI-only.

## The opportunity: the kernel has an EFI stub

Extracted `boot/vmlinuz64` and inspected it:

```
MZ                     at offset 0
e_lfanew (PE offset)   0x40
PE signature           "PE\0\0"
boot protocol header   "HdrS" at 0x202
SizeOfImage            0x76A000  (~7.8 MB)
```

That is a Linux bzImage carrying the **EFI stub**, i.e. the standard UEFI
handover path that GRUB and systemd-boot use.  It can be loaded directly by a
UEFI application with `LoadImage` + `StartImage`, with the initrd supplied
through the `LINUX_EFI_INITRD_MEDIA_GUID` LoadFile2 protocol.

## Proposed plan (no Clover, no Bochs media needed)

1. **Host side**: parse the ISO9660 directory to extract exact `vmlinuz64` and
   `corepure64.gz` extents.
2. **Rig side**: extend the Bochs injection protocol to deliver *two* images
   (kernel at address A, initrd at address B) - the current single-file
   injection already proves the mechanism.
3. **Loader app**: `LoadImage(kernel)`; register a LoadFile2 instance for the
   initrd; `StartImage` with load options
   `console=ttyS0,115200 rdinit=/sbin/init` so the kernel talks on COM1.
4. **Arm VMX before the kernel starts**: use the existing
   `PcdSse42HvTestVmxonAtReadyToBoot` hook, since a `StartImage`-launched kernel
   never reaches ExitBootServices.

Then the kernel's own serial output is the verdict: TinyCore booting inside VMX
non-root, with our emulator handling every missing SSE4.2/POPCNT instruction.

## Why this is the cheapest real-OS test

* no Clover dependency (its boot6 stall remains open),
* no Bochs media support needed (no AHCI, no USB, no IDE in EDK2),
* the kernel is small (~8 MB) so bochs boots fast,
* it exercises exactly the path that matters: a real OS kernel executing
  emulated instructions under the hypervisor.

Risk: the EFI-stub handover has details (initrd protocol GUID, load options,
memory map) - a few iterations, but all inside the rig, no firmware rebuild
needed once the loader app is in place (and that is one rebuild).
