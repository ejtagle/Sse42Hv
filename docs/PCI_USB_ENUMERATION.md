# Why DUET's PCI bus did not enumerate the ICH7 USB controllers

Round 2026-12-10.  The board (ASUS P5G41T-M LX, G41 + ICH7) reports
`WORLD 1: NO PCI USB CONTROLLER` from the USB diagnostic while Linux and
Windows on the same machine list five controllers:

```
00:1d.0  USB UHCI #1  8086:27c8  [0c03]
00:1d.1  USB UHCI #2  8086:27c9
00:1d.2  USB UHCI #3  8086:27ca
00:1d.3  USB UHCI #4  8086:27cb
00:1d.7  USB2 EHCI    8086:27cc
00:1e.0  PCI bridge   8086:244e
00:1f.0  LPC          8086:27b8
00:1f.1  IDE          8086:27df
00:1f.2  SATA(IDE)    8086:27c0    <- enumerated by the same root bridge
00:1f.3  SMBus        8086:27da
00:02.0  VGA          8086:2e32
```

`00:1f.2` enumerating and `00:1d.x` not enumerating is the whole clue: the
root bridge, the bus driver, the device path and the BDS connect-all all work
on that bus.  Something about the **device 0x1d functions themselves** is
different.

## What the code can and cannot do

Read from `DuetPkg/PciRootBridgeNoEnumerationDxe` and
`DuetPkg/PciBusNoEnumerationDxe` (edk2-stable201808 base, our patches 0001-0012):

* the root bridge scans **all 32 device numbers and all 8 functions** of its
  primary bus (`PcatPciRootBridge.c`, `for Device = 0 .. PCI_MAX_DEVICE`,
  `for Function = 0 .. PCI_MAX_FUNC`);
* `PciPciDeviceInfoCollector()` in the bus driver scans the same 32x8 grid;
* there is **no class-code, prog-if, header-type or fixed-list filter** in
  either driver.  A function that answers its vendor-id read is collected and
  gets a `PciIo` handle; `RegisterPciDevice()` installs the handle before any
  driver can bind, and `PciBusNoEnumerationDxe` ignores `RegisterPciDevice()`'s
  return status in the `RemainingDevicePath == NULL` path;
* `gFullEnumeration = FALSE` means "trust the firmware's BARs", and that
  affects what a driver can *do* with a device (MMIO/IO aperture checks in
  `PciIoAttributes()`), **not whether the handle is published**.  An
  unassigned BAR produces a `PciIo` whose `GetBarAttributes()` base is 0; it
  does not hide the device;
* the only silent "skip the whole device" path is in both scanners:

  ```c
  if (EFI_ERROR (Status) && Func == 0) {
      break;                  // "no Function 0" => skip the device
  }
  ```

  A multi-function device whose **function 0 does not answer** loses
  functions 1-7 entirely, because the scan breaks at function 0 before it ever
  probes them.

That is the only mechanism in this code that turns "some functions of
`00:1d` answer" into "the firmware reports no USB controller at all".  The
five ICH7 controllers are exactly such a sparse multi-function device:
functions 0-3 and 7, with 4-6 absent.

## The Clover comparison

Clover's legacy PCI bus fork is the same EDK II code with one deliberate
change.  `clover_master/clover-master/OsxPciBusNoEnumerationDxe/`
(`PciEnumeratorSupport.c`, `PciPciDeviceInfoCollector`) **removed the
function-0 break**:

```diff
-      if (EFI_ERROR (Status) && Func == 0) {
-        //
-        // go to next device if there is no Function 0
-        //
-        break;
-      }
-
       if (!EFI_ERROR (Status)) {
         ...
         if (Func == 0 && !IS_PCI_MULTI_FUNC (&Pci)) {
           Func = PCI_MAX_FUNC;
         }
       }
```

and it also dropped the `SecBus != 0` guard on the bridge recursion.  The
`gFullEnumeration = FALSE` line in Clover's `PciEnumerator.c` is identical to
ours, so Clover also trusts the firmware's BARs; what it does differently is
**enumerate functions 1-7 even when function 0 does not answer**.  Our tree
carried the stock 201808 behaviour, which does not.

The root bridge's own scanner has the same break, and it matters twice: the
apertures it publishes come from the BARs of the functions it parses, so a
hidden function 0 also removes the later functions' windows from
`Configuration()`.  Even a bus driver that found them could not serve their
MMIO/IO through that root bridge.

## The fix: patch 0013

`hw/duet/patches/0013-duetpkg-pci-scan-hidden-function0.patch` changes both
scanners:

* `DuetPkg/PciBusNoEnumerationDxe/PciEnumeratorSupport.c` — the function-0
  `break` is removed.  Function 0's absence no longer ends the device;
  functions 1-7 are probed.  The `IS_PCI_MULTI_FUNC` shortcut still applies
  when function 0 **was** read successfully, which is the only case where its
  header type is meaningful.
* `DuetPkg/PciRootBridgeNoEnumerationDxe/PcatPciRootBridge.c` — the device
  scan no longer breaks on `VendorId == 0xffff && Function == 0`; a missing
  function is skipped, and every function that answers contributes its BARs to
  the root bridge's apertures.

It applies after 0012 (`git -c core.autocrlf=false apply --check` passes on a
baseline + 0001-0008 worktree and in reverse in the built tree) and is the
only change to the PCI drivers in the series.

**Integration state: the patch is applied in the diagnostic build, not yet in
the shipped volume.**  `hw/duet/patches/series` still lists twelve patches and
`.github/workflows/build.yml` asserts exactly twelve, so adding 0013 to the
series must be one change with:

1. rebuilding the shipped volume with `hw/duet/build_fv_ci.ps1` (the binary
   changes, so the committed `hw/blobs/duet/fv/DUETEFIMAINFV.Fv`,
   `Efildr20` and `hw/blobs/SHA256SUMS` change);
2. updating the pinned FV/Efildr hashes and the FFS byte counts in
   `hw/duet/build_fv_ci.ps1`, `hw/duet/README.md`, `hw/blobs/README.md`,
   `.github/workflows/build.yml` and the `docs/CI.md` status section;
3. `expected 12` -> `expected 13` in `build.yml` and in the verify workflow's
   series count.

The diagnostic volume built from the patched tree (the one this round booted
in Bochs) already contains the fix, so the board can confirm the enumeration
with `Sse42Hv_UsbDiag.img` before the shipped blob is regenerated.

## What the instrument now prints (and what settles the board)

`hw/duet/diag/UsbDiagDxe` v2 has three pages, cycling every 6 s after the
25 s sample:

1. **USB world** — the counters, one line per controller, and the new PCI
   block: `pciio=`, `rb=`, `raw0=`, `pciio-first=`, the `1d fn0-7=` presence
   mask (`P` = vendor != 0xFFFF, `-` = absent), `with-pciio=`, `first-raw=`,
   the root bridge's published bus/IO/MMIO apertures, one line per
   `00:1d.f` that answered (`vendor:device class header-type BAR0 BAR4
   PciIo=Y/N`), and `00:1f.2` as the positive control.
2. **Every PciIo handle** — `bb:dd.f vendor:device class` plus BAR0 and the
   first non-zero other BAR from `GetBarAttributes()` (`I`/`M`/`-`,
   base/length).  This is the NVMe BAR0 diagnostic: base 0 with length > 0
   means the firmware never assigned it.
3. **Raw config bus 0** — every function that answered, with its raw
   BAR0-BAR5 dwords and a `+PciIo` marker.

All three pages are also dumped to COM1 in full (uncapped), including a
separate raw table, so a serial capture is evidence too.

On the board the decisive line is:

```
1d fn0-7=PPPP---P  with-pciio=?
```

* `PPPP---P` (functions 0-3 and 7 answer for the firmware) with
  `with-pciio=5` and the five `C0..C4 ... bound` lines: the fix worked;
  continue with the USB layer (world 2/3/5).
* `-PPP---P` (function 0 does **not** answer, 1-3 and 7 do): the condition
  patch 0013 addresses; the fix should turn the five `1d` lines and the five
  controllers into view.  If they still do not appear, the bus driver's
  device-path install is the next thing to read (duplicate `PciRoot(n)/Pci(d,f)`
  paths, `CoreInstallMultipleProtocolInterfaces()` returns EFI_ALREADY_STARTED).
* `--------` with `raw0` still counting the other devices: the firmware's own
  config cycles cannot see device 0x1d at all.  That is a BIOS/SMM visibility
  question (CF8/CFC vs the chipset's MMCONFIG window), not a PciBus filter;
  the positive control line `00:1f.2 ... PciIo=Y` proves the scan itself works
  on the same bus.
* `--------` with `raw0=0`: the root bridge never saw the bus (no `rb=`), i.e.
  a PCI root bridge problem, not a device one.

## Proved vs inferred

**Proved (Bochs 3.1, this tree):**

* the enumeration logic finds a sparse multi-function USB device: with the
  EHCI model at `00:02.0-2/7` (function 0 answering, functions 3-6 absent),
  `UsbDiagDxe` reports `Ctrl=5`, the five controllers, `pciio=9/9`, and the
  raw table shows `00:02.0/.1/.2/.7 +PciIo` — the scan handles sparse
  function numbering;
* with the patch applied the same run is unchanged (no regression), and the
  raw table, the handle list and the verdict are identical.

**Inferred for the board (needs the v2 photograph):**

* that `00:1d.0` is the function that does not answer, and that the remaining
  functions do.  The lspci list proves the functions exist on the bus; the
  `WORLD 1` + `00:1f.2 enumerated` pair proves the bus driver can publish
  devices on this root bridge; the code audit above leaves the function-0
  break as the only in-tree mechanism that drops a present device.  Patch
  0013 is the change that removes it.  The presence mask is what confirms it.

## Reproducing the Bochs control

```powershell
# build the diagnostic FV with the current patches (0013 included)
powershell -ExecutionPolicy Bypass -File hw/duet/build_usb_diag.ps1 `
    -EdkRoot E:\scratch\edk2 -Py27 C:\py27\python.exe `
    -BtDir C:\edk2-201808\BaseTools\Bin\Win32 -NasmDir C:\nasm `
    -OutDir E:\scratch\out
python hw/release/mk_bootusb.py --diag --efildr E:\scratch\out\Efildr20 `
    --label USB-DIAG --out E:\scratch\out\Sse42Hv_UsbDiag.img

# boot it; the EHCI model registers as a sparse multi-function USB device
# once usb_ehci is enabled in the bochsrc
bochs -q -f bochsrc.txt   # usb_ehci: enabled=1
```

Read page 1 in the COM1 dump (`===== SSE42HV-USB-DIAG =====`) or on screen.
The measured Bochs output for the control is in
[`../hw/duet/diag/FINDINGS.md`](../hw/duet/diag/FINDINGS.md) §"v2".
