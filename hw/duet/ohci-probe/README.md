# OHCI port probe evidence

`RESULT_ohci.json` is the output of `hw/bochs/ohci_probe.py` with the
`DuetPkg/OhciDxe` driver from `0009-duetpkg-ohci-usb-host-controller.patch`.

The probe's FIRMWARE was a test-only variant, not the shipped FV:

* `DuetPkg.fdf` was taken from the nine-patch tree, with the shipped
  `INF DuetPkg/OhciDxe/OhciDxe.inf` line commented out (the shell loads the
  driver from the FAT image) and `UsbBusDxe` + `UsbMassStorageDxe` added;
* `Int13BlockIoDxe` was limited to drive `0x80` for the probe build only, so
  the shell's ATA volume could not issue INT 13h reads to the OHCI USB disk
  (that path triggers Bochs' SMM storm and starves the shell);
* the boot image was `mk_bootusb.py` + `ShellBinPkg/UefiShell/X64/Shell.efi`
  with `\OhciDxe.efi` and a `startup.nsh` that loads/reconnects and dumps the
  USB2_HC, USB_HC, USBIO and BlockIo handles.  The `startup.nsh` used for the
  run also calls `devtree`/`dh -v`: the stock shell `dh` prints the device
  path shortened to `..0)/Pci(0x2,0x0)/USB(...)`, which the probe's
  `PciRoot(0x0)/...` regex cannot match.  The probe's checks are unmodified.

All eight checks PASS, including `usb2hc_on_ohci`, `usb_volume_on_ohci` and
`blockio_usb` (the three that fail for the legacy-only Clover-era driver).
The `USBIO`/`SimpleFileSystem` handles in the result are the native USB2 path
on `Pci(0x2,0x0)`.


## History notes

* `RESULT_ohci.json` was produced on 2026-12-09 by `hw/bochs/ohci_probe.py` on
  branch `feat/ohci-emulation-coverage` at commit `b2631e9`, with the
  `DuetPkg/OhciDxe` driver from `0009-duetpkg-ohci-usb-host-controller.patch`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
