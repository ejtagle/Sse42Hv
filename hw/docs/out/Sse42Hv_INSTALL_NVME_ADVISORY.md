# The NVMe install advisory: Bochs evidence (synthetic NVMe device path)

Test-only arm, run 2026-12-09 on the development host, Bochs 3.1.devel
(local MSVC build, `BX_SUPPORT_VMX 2`), pinned SeaBIOS 1.16.0, `pci: disabled=0
chipset=i440fx slot1=pcivga`.  This is the run `rig.yml` job `bootmenu-gpt`
arm 15 performs on the hosted runner.

## What was booted

A 128 MiB GPT/ESP disk built by `hw/install/mkgptdisk.py` from

* `\Sse42HvDxe.efi` - the production driver of the branch;
* `\EFI\BOOT\BOOTX64.EFI` - the **test-only** boot manager built with
  `-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST=5` (255,648 bytes,
  sha256 `4628FD7B372942F9F119EA120C193A7B2AB67B462348E2661A2627D674A19689`);
* `\EFILDR20`, `\EFIVAR.BIN`.

The disk boots itself (stage 1 -> DUET -> menu) in Bochs.  The mode-5 autotest
then runs the ordinary installer scan twice: once with the real ATA block
device, once with the same medium published a second time under an
**NVMe-namespace device path** (`MSG_NVME_NAMESPACE_DP`, `0x03/0x17`).  The
second handle forwards every read/write to the real ATA block device, so
PartitionDxe, EnhancedFatDxe and the installer execute their normal code; only
the transport label is synthetic.  **Bochs 3.1 has no NVMe controller model**,
so this is the only way to exercise the discriminator in the emulator; a real
`NvmExpressDxe` node is not measured here.

## Command

```
python3 hw/install/probe_gptboot.py \
  --bochs <bochs.exe> --bios <bios.bin-1.16.0> --vgarom <VGABIOS-lgpl-latest.bin> \
  --target <gpt disk with the mode-5 menu> \
  --out-dir out/m5c-run --tag m5c --seconds 200 \
  --stop-on 'SSE42HV-INSTALL: autotest done' \
  --require 'autotest begin mode=5' \
  --require 'autotest bootable disk=0 fw=boot advisory=0' \
  --require 'autotest nvme disk=1 fw=NO advisory=1' \
  --require 'nonboot-ack=1' \
  --require 'two-stage reload token=NVME@nvme resolved=1 fw=NO' \
  --forbid 'autotest FAILED'
```

Result: `PROBE m5c: PASS`, 73,594 bytes of COM1, stop on the autotest marker.

## The lines the probe asserts on

```
SSE42HV-INSTALL: autotest bootable disk=0 fw=boot advisory=0
SSE42HV-INSTALL: autotest nvme disk=1 fw=NO advisory=1 esp=1
SSE42HV-INSTALL: advisory disk=1 fw=NO producer=unknown evidence=NVMe namespace in the device path: ...
SSE42HV-INSTALL: autotest advisory painted text=This disk is an NVMe drive. This machine's firmware cannot start from NVMe: ...
SSE42HV-INSTALL: autotest nvme install verified=1 nonboot-ack=1 detail=... read-back verified; NVMe target: ...
SSE42HV-INSTALL: autotest two-stage token=NVME@nvme
SSE42HV-INSTALL: autotest two-stage save saved=1 status=Success
SSE42HV-BOOTMENU: config: DefaultEntry='NVME@nvme' (two-stage NVMe payload) -> entry 1 (\EFI\Microsoft\Boot\bootmgfw.efi)
SSE42HV-INSTALL: autotest two-stage reload token=NVME@nvme resolved=1 fw=NO
SSE42HV-INSTALL: autotest done
```

## The rendered screens (COM1 row mirror, ANSI stripped)

Install table - the fabric boot column, and the advisory detail rows:

```
  #  disk                 fw    table  ESP  stage1  files  verdict
    0  0 GiB rw             boot GPT   yes present yes    healthy
  > 1  0 GiB rw             NO   GPT   yes present match  healthy
  ...
  Firmware : CANNOT start this disk (NVMe): LBA 0 here would never run
  NVMe     : usable as the SYSTEM location, never as stage 1.
  Press I: the full advisory is shown before the confirmation.
```

The advisory screen (`Enter` continues to the typed confirmation):

```
NVMe DISK - this machine's firmware cannot start from it
Nothing has been written.  Read this, then choose.
This disk is an NVMe drive. This machine's firmware cannot start from NVMe:
it has no driver for it, so a boot loader written here would never run. You
can still use this disk for the system itself. Recommended: install the
boot loader on a disk the firmware can start (marked below), and this menu
will then start your system from the NVMe.
  Disks this firmware CAN start a loader from (marked 'boot' in the table):
    disk 0  0 GiB rw          stage 1 present
  Stage 1 is 446 bytes at LBA 0 that the BIOS executes through INT 13h/INT 19h.
  This firmware never enumerates an NVMe disk and has no option ROM for it, so
  an MBR written here is dead code: that is a FIRMWARE limitation, not ours.
  The NVMe disk remains a supported SYSTEM/payload location for this menu.
  [Enter] continue anyway - the ordinary INSTALL confirmation comes next.
  The choice is recorded in \SSE42HV\NONBOOTABLE.TXT.   [Esc] cancels, nothing written.
```

(`0 GiB` is the pre-existing table's `%ld GiB` formatting of a 128 MiB test
disk, not a new field.)

## What this does not prove

* a real NVMe controller, or a real `NvmExpressDxe` device-path node - the node
  shape is the UEFI-defined one (`0x03/0x17`), the transport label is
  synthetic;
* that a BIOS without an NVMe option ROM behaves as expected on silicon (the
  reasoning is in `docs/INSTALL_FLOW.md` section 10: INT 19h cannot reach a
  disk the BIOS never enumerates);
* NVMe write timing or the block-driver/`NvmExpressDxe` work itself.

A board attempt should watch the `fw` column on the real disks, the advisory
screen, `\SSE42HV\NONBOOTABLE.TXT` on the target, and the menu's
`entry ... fw=` line for the NVMe volume.
