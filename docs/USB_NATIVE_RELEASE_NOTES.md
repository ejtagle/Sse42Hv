# Native USB on request - release-note section

This is the operator-facing text for the release that carries patch `0009`.
The engineering record is [`USB_NATIVE_HARVEST.md`](USB_NATIVE_HARVEST.md);
the diagnostic image is described in [`USB_DIAG_BOARD.md`](USB_DIAG_BOARD.md).

> **Measured on the board:** `[U]` mounts the stick - the volume is listed after
> the claim, and a WinPE 25H2 stick swapped in is enumerated and lists its two
> bootable entries (the `BlockSize=0` fix's board re-test).  The selected entry
> shows the Windows logo and then hangs (the known logo freeze); the menu
> reports the hypervisor active (`USB_NATIVE_HARVEST.md` section 9.4).

## What `[D]` prints

`[D]` is read-only.  It touches PCI config space and the EHCI capability
register, binds nothing, and can be used as many times as wanted.

It prints:

* every USB host controller it finds: the PCI vendor:device, bus/device/function
  and the BAR, decoded to a controller type (`EHCI`, `UHCI`, and `OHCI`/`XHCI`
  if a future board has them);
* for EHCI, `USBLEGSUP` at the capability offset and `USBLEGCTLSTS`, decoded to
  `BIOS-owned`, `OS-owned` and the SMI-enable bits; for UHCI, `USB_LEGKEY` at
  PCI `0xC0`, decoded to `legacy-support`;
* the root-hub ports with their `OWNER` (`BIOS` or `OS`) and connection,
  enable, speed and change bits;
* every `UsbIo` handle with its interface class/subclass/protocol in
  **hexadecimal** (`08/06/50` is mass storage / SCSI / Bulk-Only Transport),
  the VID/PID, the device path and the active configuration;
* the handle counts: controllers, controllers bound by a UEFI driver, connected
  ports, `UsbIo`, `BlockIo`, `SimpleFileSystem` and `DiskIo`, and the first
  time each appeared.

Before `[U]` the expected `[D]` page on the target board is: one EHCI
(`8086:27cc`, `BIOS-owned=1 OS-owned=0`) and one or more UHCI (`8086:27cb`,
`legacy-support=1`), no `UsbIo`, no `BlockIo` other than the INT 13h one, and
the menu's volumes exactly as before.  That is the property this release is
designed around: **the default boot is unchanged**.

## What `[U]` does, and how it is undone

`[U]` asks for confirmation, then, for the current boot only:

1. installs `gSse42HvUsbNativePolicyProtocolGuid`;
2. calls `gDS->Dispatch()`, which starts `UhciDxe`, `EhciDxe`, `UsbBusDxe`,
   `UsbKbDxe` and `UsbMassStorageDxe` (they are in the firmware volume but
   `[Depex]`-gated on that protocol, so they do not run at boot);
3. takes ownership of the controllers.  The EHCI handoff is the Clover
   `FixOwnership()` sequence: disable the legacy SMI sources, clear a stale
   OS-owned bit, claim the controller, wait for the BIOS to release
   `BIOS_Owned`, force-clear it if it refuses, disable the SMI sources again.
   If `BIOS_Owned` survives that, the driver **fails the binding and leaves the
   controller to the BIOS** rather than half-taking it;
4. reconnects the controllers twice, then re-walks the `UsbIo` handles and the
   whole handle database until a pass adds no handle (bounded; a bound hit is
   reported as `EFI_TIMEOUT` with the counts, never a loop), rescans devices,
   remounts volumes and rebuilds the boot entries.

The first `[U]` on a board whose BIOS owns the controller **stops the BIOS's
legacy USB emulation for the rest of that boot**.  That includes the BIOS's
INT 13h view of a USB stick and the PS/2 keyboard emulation that rides on it.
There is **no runtime undo**.

> **A reboot restores the BIOS USB emulation.**  Power off and on (a warm
> reset is enough) and POST re-establishes the SMM's legacy USB ownership; the
> next boot is the ordinary INT 13h boot again.  Do not look for a console
> escape hatch: **the target board may have no serial port**
> (`V57_HW_USB.md`), so on that board the reboot is the only recovery.  The
> confirmation screen and the failure line say so in plain words.  If a board
> does have a header or a PCI serial card, COM1 carries the same lines, but it
> is not a guarantee.

If the native stack finds no volume, the menu says
`Native USB found no volume. REBOOT to restore the BIOS USB emulation.` and
the COM1 line (when present) carries the before/after counters.  On success it
says `Native USB active: M volume(s); BIOS USB emulation OFF for this boot.`
The menu does not pretend the action can be undone without a reboot.

## Four BIOS settings to try, one at a time

Cold boot after each change and photograph the `[D]` page before and after:

1. **Legacy USB Support** (`Enabled` <-> `Disabled`).  Disabled should leave
   `USBLEGSUP.BIOS-owned=0` and `USB_LEGKEY` bit 15 clear.  If the native
   attempt then enumerates, the SMM ownership was the blocker.
2. **EHCI Hand-off** (`Enabled` <-> `Disabled`).  The BIOS's release of the
   EHCI semaphore is tied to this on many AMI/Award boards.  Disabled is the
   setting that most often leaves `BIOS_Owned` set forever.
3. **Port 60/64 Emulation** (`Enabled` <-> `Disabled`).  This is the SMM
   keyboard/mouse emulation itself; disabling it tests whether that trap is
   what interferes, at the cost of DOS/legacy input.
4. **IOMMU / VT-d** (`Disabled` for this test).  A translated DMA domain can
   reject the below-4 GiB buffers the USB stack hands the controller; disable
   it and re-test before blaming the driver.

If the board also has **USB 2.0 Controller Mode** (`HiSpeed` <-> `FullSpeed`),
set `FullSpeed` once: it moves the stick to UHCI and separates an EHCI-only
failure from a UHCI-only one.

## What the board should show

* **Before `[U]`**: the `[D]` page above, the same volumes as the previous
  release, and no `USB2_HC` handle.  The native drivers are in the volume but
  undispatched.
* **After `[U]` on a good boot**: the confirmation, then `USB native OK -
  native mass storage published N block(s), M volume(s)`, a new USB volume in
  the boot list, and `[D]` showing the controllers as `OS`-owned with a
  `UsbIo` for the stick and a `BlockIo`/`SimpleFileSystem` that were not there
  before.
* **After `[U]` with no volume**: the explicit failure line, no new volume,
  and the reboot instruction.  Reboot to get the BIOS path back; record the
  `[D]` before/after pages and the BIOS setting used.
* **After reboot**: the pre-`[U]` state exactly - BIOS-owned controllers, INT
  13h volumes, no native `USB2_HC` binding.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-native-usb-result | Board re-test: `[U]` mounts the stick and lists its entries; the selected entry reaches the Windows logo and hangs. |
| 2026-12-22 | docs/usb-native-current | Added the measured board `[U]` result and the pending board re-test. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
