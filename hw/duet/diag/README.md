# UsbDiagDxe — the instrument that says *which* USB failure this is

The board report that started this round is one sentence:

> "But, with the USB stack present on the EDK, no volumes were enumerated at
> all. That was the reason we tried the BIOS approach."

That sentence is true of five different faults, and each one has a different
fix.  A photograph of this screen separates them.  It is a **diagnostic**, not
a fix and not a feature: it is never part of the shipped firmware volume.

## What it prints

For every PCI USB controller (class `0C:03`), and for each one:

| field | from |
|---|---|
| bus:device.function, vendor:device, prog-if (UHCI/OHCI/EHCI/xHCI) | `EFI_PCI_IO_PROTOCOL` config space |
| `bar0=` and whether it is MMIO or I/O | `GetBarAttributes()` — `?:` means the PCI bus driver never programmed it |
| `bound` / `NO DRIVER` | is `EFI_USB2_HC_PROTOCOL` installed on the handle |
| `ports=`, `max=` speed, `64bit=` | `Usb2Hc->GetCapability()` |
| `leg=…:OS` / `leg=…:BIOS` / `leg=0000` | PCI config `0x68` (EHCI USBLEGSUP) or `0xC0` (UHCI emulation register): whether the firmware performed the legacy-USB handoff |
| `P1 C1 E1 s:high chg:03 …` | `Usb2Hc->GetRootHubPortStatus()`, i.e. the firmware's own view: `C`onnected, `E`nabled, speed, change bits |

and globally: `USBIO`, `BLOCKIO` (with `part=`), `SFS`, `DISKIO` counts, the
`FIRST-SEEN` sample at which each count became non-zero, every BlockIo with
`part/ro/mnt/last/sz` and its **device path** (a USB one reads
`Pci(1d,7)/USB(5,0)/HD(1)`; the BIOS's INT 13h one reads `Int13(80)`), every
SimpleFileSystem volume, and a `WORLD n:` verdict line.  The `UsbIo` list prints
class/subclass/protocol in **hex** (`u0 cls=08/06/50`), because the earlier
decimal form printed the BOT protocol `0x50` as `80` and was misread as
"0x80 (UAS)".

## The five worlds it distinguishes

| verdict | meaning | what to look at next |
|---|---|---|
| `WORLD 1` | no PCI USB controller at all | PCI root bridge, class code, controller disabled/hidden |
| `WORLD 2` | controller present, `NO DRIVER` | is the driver in the FV, did its `Supported()` accept, did `Start()` fail (reset / legacy handshake / MMIO) |
| `WORLD 3` | driver bound, no connected port | controller init, port routing (EHCI port owner / companion handoff), device on another bus |
| `WORLD 4` | port connected, `USBIO=0` | `UsbBus` enumeration: port reset, descriptors, SetAddress, SetConfig |
| `WORLD 5` | `USBIO>0`, `SFS=0` | mass storage / BOT / media not ready / partition table / FAT.  The verdict line distinguishes the two cases that matter: **non-BOT** (`8/6/62` UAS or any protocol other than `0x50`: the driver can never bind it) and **BOT present but no volume** (protocol right; `Start()`, media, partition or FAT failed) |
| `OK` | native USB produced a volume | — |

`FIRST-SEEN` is the answer to "was it just too early?": if `usbio` first
appears at `1.0s` and the verdict is `OK`, nothing was wrong with timing; if
the counts stay 0 for all 25 s, the fault is not a race.

## How it runs

The driver's entry point samples every 500 ms, paints the 80×25 VGA text
buffer at `0xB8000` every second, mirrors the same report to COM1 (polled,
bounded, so a board with no UART just drops it), and at t=25 s paints the
final screen, cancels its timer and stops the CPU.  Stopping is deliberate:
nothing (BDS, the menu, an OS) may repaint over the evidence.  **Photograph
the frozen screen.**

It runs as a DXE driver from inside the firmware volume, because that is the
only code that executes when the firmware enumerated no volume: an
application on the stick cannot be loaded in the failing world.

## Build

`hw/duet/build_usb_diag.ps1` derives a diagnostic-only platform from the
patched tree (it does not touch the shipped `DuetPkg.fdf` /
`DuetPkgX64.dsc`):

* adds `UhciDxe`, `EhciDxe`, `UsbBusDxe`, `UsbMassStorageDxe`, `UsbKbDxe`
  and `UsbDiagDxe`;
* **requires** `PcdTurnOffUsbLegacySupport = TRUE` from the platform DSC
  (patch 0009) and fails if it is missing: the firmware now owns the
  controllers, and the UEFI-owned-controller handshake against a BIOS that
  still has legacy USB support is part of what this build measures.  The
  script never adds the PCD itself; `-LegacyPcdOff` deletes it from the
  generated variant for the A/B measurement only;
* keeps `Int13BlockIoDxe` exactly where it is — the fallback and the path the
  board already proved.

```powershell
powershell -ExecutionPolicy Bypass -File hw/duet/build_usb_diag.ps1 `
    -EdkRoot E:\scratch\edk2 -Py27 C:\py27\python.exe `
    -BtDir C:\edk2-201808\BaseTools\Bin\Win32 -OutDir E:\scratch\out
```

`-SeedBootOrder` writes a one-entry `BootOrder` variable before BDS runs,
`-PreFixedBds` reverts patch 0006's unconditional `BdsLibConnectAll()`, and
`-LegacyPcdOff` deletes the legacy-handoff PCD from the generated variant DSC;
the three switches exist for A/B reproduction, never for an image handed to an
operator.

## Reading the two device paths

`Int13(…)` is `DuetPkg/Int13BlockIoDxe` talking to the BIOS's `INT 13h`, so
it only exists when the BIOS itself can read the medium.  A `Pci(…)/USB(…)`
path is the native stack.  A machine can legitimately show both for the same
stick (the BIOS and the native stack both enumerated it); the menu
deduplicates them by media signature, which is why both producers may exist.
