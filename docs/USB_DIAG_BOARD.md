# The USB diagnostic image: flash one file, photograph one screen

This is the operator document for `Sse42Hv_UsbDiag.img`, the diagnostic
firmware built from `hw/duet/diag/UsbDiagDxe`.  It exists for one question:

> With the native USB stack in the firmware volume, no volumes were enumerated
> at all.  Which USB world is the board in?

The answer is on one frozen screen.  This image is **not** the shipped boot
image and it is **not** a fix: it is an instrument.  It contains the native
USB host drivers (UHCI + EHCI), `UsbBusDxe`, `UsbMassStorageDxe`, `UsbKbDxe`
and `UsbDiagDxe` in a DUET firmware volume, plus the INT13 block path the
board already proved.  It boots, samples for 25 s, paints an 80x25 report,
then stops the CPU.  Nothing repaints it.

## What to flash

| asset | what it is |
|---|---|
| `Sse42Hv_UsbDiag.img.xz` | **recommended download**: the 257.5 MiB raw image, LZMA2-compressed |
| `Sse42Hv_UsbDiag.img` | the same image, uncompressed |
| `Sse42Hv_UsbDiag.img.sha256` | SHA256 of the **uncompressed** image |

The image published with the `usb-2026.12.09` release is 269,980,672 B, SHA256
`7aaf4a4e920f11c580d155f67543c2bf43e2ed9aaff8af2f06af8f256923764d`; it was
built from `Efildr20` SHA256
`185b3e00c897313b74b8a8b8b69f1ef86b8f86c6cd9f70a0e8ba9b3f7731a9a1`
(the diagnostic FV SHA256
`6213c3d9e30b6a4187f8c296db57fbd44b6f3ad41d8d208276915ede46070dbf`,
917,504 B, 1,304 B free).

Write the raw image to the stick in **DD / raw mode** (Rufus switches to DD
automatically for a raw image; Linux/macOS:
`dd if=Sse42Hv_UsbDiag.img of=/dev/sdX bs=4M conv=fsync`).  It contains its own
MBR and one active FAT32 partition, so do **not** copy it as a file onto a
formatted stick.  It replaces the normal `Sse42Hv_BootUSB.img`; it does not
contain the hypervisor or the boot menu on purpose.

## What the screen shows

The final screen is frozen at `t=25.0s samples=50  FINAL`.  A photograph of
the whole screen is the deliverable.  Read it in this order:

```
SSE42HV USB DIAG v1  DUET FV  t=25.0s samples=50  FINAL
CTRL=1 bound=1 connected-ports=1 | USBIO=1 BLOCKIO=1(part=0) SFS=0 DISKIO=0
C0 00:01.2 UHCI 8086:7020 bound ports=2 conn=1 leg=0000
    P1 C1 E1 s:full ONR chg:00
FIRST-SEEN usbio=17.0s blkio=0.5s sfs=never
b0 part=0 ro=0 mnt=0 last=527305 sz=512 Int13(80)/
u0 cls=08/06/50 vid=0000 pid=0000 2.1/Pci(1,2)/USB(1,0)/
INPUT ConIn-devices=3 pointer=1 (ConSplitter is 1 of them)
WORLD 5: UsbIo present, NO SimpleFileSystem volume
BOT 8/6/50 PRESENT but NO volume: driver Start/media/FAT failed
=> not a protocol mismatch; read the BlockIo/UsbMass trace
FROZEN - photograph this screen  C=conn E=enab s=speed chg=change | b=BlockIo ...
```

* **`CTRL=`, `bound=`, `connected-ports=`** - PCI USB controllers found, how
  many a host-controller driver bound, how many root-hub ports report a
  device.
* **`C0 …`** - one line per controller: PCI `bus:device.function`, vendor and
  device id, UHCI/EHCI/OHCI/xHCI, `bound` or `NO-DRIVER`, ports and connected
  ports, and **`leg=`**: the legacy-USB handoff state.  For EHCI, PCI config
  `0x68` (USBLEGSUP): `:OS` means the OS-owned semaphore is set,
  `:BIOS` means the BIOS-owned semaphore is (the handoff did not happen),
  no suffix with `leg=00000001` means neither (nobody took the controller).
  For UHCI, `0xC0` (USB emulation register) is printed raw.
* **`P1 C1 E1 s:high OWNER chg:03`** - the firmware's own root-hub view:
  connected, enabled, speed, port owner, change bits.
* **`FIRST-SEEN`** - the sample at which `usbio`/`blkio`/`sfs` first became
  non-zero (`never` if not within 25 s).  This is the answer to "was it just
  too early?".
* **`b…`** - every `BlockIo`, with `part/ro/mnt/last/sz` and its device path.
  `Int13(80)` is the BIOS path; `Pci(…)/USB(…)` is the native stack.
* **`u…`** - every `UsbIo`, with **class/subclass/protocol in hex**.  The hex
  matters: `0x50` is Bulk-Only Transport (the only mass-storage protocol this
  EDK2's `UsbMassStorageDxe` binds), `0x62` is UAS, `0x03/01/01` is a HID boot
  keyboard.  `[NOT-BOT]` marks a mass-storage interface the driver cannot
  bind.
* **`s…`** - every SimpleFileSystem volume.
* **`INPUT`** - console input devices (serial and PS/2 are included; a USB
  keyboard adds one when `UsbKbDxe` binds it).
* **the verdict line and, when mass storage is the subject, its second line.**

## The worlds, and the world each BIOS toggle implies

| verdict | meaning | what it points at |
|---|---|---|
| `WORLD 1` | no PCI USB controller at all | PCI root bridge, class code, controller hidden/disabled in setup |
| `WORLD 2` | controller present, `NO-DRIVER` | driver missing from the FV, `Supported()` refused, `Start()` failed (reset / MMIO / legacy handshake) |
| `WORLD 3` | driver bound, no connected port | controller init, port routing (EHCI owner / companion), device on another bus |
| `WORLD 4` | port connected, `USBIO=0` | UsbBus enumeration (reset, descriptors, SetAddress, SetConfig) |
| `WORLD 5` | `USBIO>0`, `SFS=0` | see the two mass-storage lines below |
| `OK` | a volume exists | the native stack works on this machine |

The two mass-storage verdict lines that can follow `WORLD 5`:

| line | meaning | world it implies |
|---|---|---|
| `MASS-STORAGE 8/6/62 (not 0x50/BBB): driver accepts only 0x50` | the stick exposes UAS (0x62) or another non-BOT protocol; `UsbMassStorageDxe` cannot bind it, so there is no volume to wait for | a native stack **can** drive this stick only with a UAS driver, which this EDK2 does not have |
| `BOT 8/6/50 PRESENT but NO volume: driver Start/media/FAT failed` | the protocol is the one the driver wants; the failure is in `Start()`, the BOT reset/media state, the partition table or FAT | the driver bound (or should have); try the toggles below and read the BlockIo/`u` lines |

`leg=…:BIOS` on EHCI is the **handoff** world: the BIOS/SMM still owns the
controller, so the UEFI driver is resetting a controller it does not own.  On
the board that is the state patch 0009 fixes; in this image the handoff is
compiled in (the PCD is TRUE), so `leg=…:OS` means the firmware took it.

## BIOS toggles to try (one boot each, same stick)

On the target board's setup, change one item per boot and photograph the
screen each time:

| toggle | try | what the screen then means |
|---|---|---|
| **EHCI Hand-off** (EHCI Hand-Off / USB 2.0 Hand-Off) | **Enabled** | if `WORLD 3`/`WORLD 5` becomes `OK`, the SMM legacy path owned the port routing |
| **Legacy USB Support** | **Disabled** | removes the SMM owner entirely; the cleanest test of the handoff.  The trade: the BIOS keyboard is gone until `UsbKbDxe` binds a USB keyboard (it is in this image) |
| **Port 60/64 Emulation** | **Disabled** | removes the i8042 trap; the menu keeps input through `UsbKbDxe` and the serial console |
| **Intel VT-d / IOMMU** | **Disabled** (if present) | isolates the above-4-GiB DMA half; EDK2's `UhciDxe` enforces a 4 GiB pool and retries |

Record which change moves the screen from `WORLD 3`/`WORLD 5` to `OK`.  That
names the mechanism without a debugger.

## The legacy-support PCD: what it does and why it must not be deleted

`EhciDxe`'s `EhcClearLegacySupport()` (`Ehci.c:1917`) and `UhciDxe`'s
`UhciTurnOffUsbEmulation()` (`Uhci.c:1692`) run **only** when the FeaturePcd
`PcdTurnOffUsbLegacySupport` is TRUE, and `MdeModulePkg.dec` defaults it to
FALSE.  Patch 0005 set it TRUE in `DuetPkgX64.dsc`; patch 0008 deleted the
`[PcdsFeatureFlag]` section while pruning the native stacks.  Any later re-add
of the USB drivers therefore never performed the handoff: the BIOS/SMM kept
the controller, the driver reset a controller it did not own, and because
every non-DxeMain module links `BaseDebugLibNull`, it failed **silently**.

Patch **0009** restores the section in the DUET platform DSC with a
`DO NOT DELETE` comment; `hw/duet/build_usb_diag.ps1` now *requires* the PCD
(it fails if the DSC has lost it) instead of adding it itself.  It is one
global FeaturePcd: "clear EHCI but leave UHCI's emulation alone" is **not**
expressible with it and would need a per-controller code change.  That hybrid
is a known limitation, not something this release implements.

Measured, in Bochs, on the diagnostic volume built twice from the same source
with the `-ClearLegacy` A/B fixture (it erases the legacy register of a
controller no UEFI driver has bound yet, because Bochs's SeaBIOS claims EHCI
itself and would otherwise mask the driver's handoff; **not** an operator
build).  Both runs: SeaBIOS, EHCI + a USB disk, same screen otherwise.

| build | EHCI `leg=` | what it proves |
|---|---|---|
| `-LegacyPcdOff` (the pre-0009 tree) | `00000000` | the handoff code is compiled out; the OS-owned bit is never set |
| normal (patch 0009) | `01000000:OS` | `EhcClearLegacySupport` ran and set the OS-owned semaphore |

(The bit that is compared is 24, `OS`; the low byte is the USBLEGSUP
capability id, which the A/B clear also erases, so `01000001` and `01000000`
both mean "OS-owned set".)

## Is UAS support feasible here?

Not in this pass, and it is not a build flag.

* `edk2-stable201808` has **no UAS driver**: `MdeModulePkg/Bus/Usb` contains
  `UsbMassStorageDxe`, whose transports are Bulk-Only (`0x50`) and CBI
  (`0x00`/`0x01`).  UAS is interface protocol `0x62` and is simply refused.
* The USB stack that would have to carry it (`UsbBusDxe`, `EhciDxe`, the
  `EFI_USB_IO_PROTOCOL` transfers) has no bulk-stream/scatter-gather support
  in this tree; UAS wants command/status/data pipes (`USB 3.0` streams), and
  the 201808 `EhciDxe` does not implement streams.  A UAS driver would have to
  add the transport **and** the SCSI command layer, then be tested against a
  real UAS stick.
* Cost: a new `UasDxe`/`UsbMassStorageUas` transport plus the enumeration
  plumbing (roughly a thousand lines and a new test matrix), not a PCD.  The
  shipped platform keeps the INT13 path for storage; the diagnostic's job is
  to tell us whether UAS is even the case before that work is considered.

## What is proved, and what is inferred

**Proved** (this tree, Bochs 3.1, 2026-12-09):

* the diagnostic volume builds and boots; `UsbDiagDxe` runs from the FV, paints
  the frozen screen and mirrors it to COM1;
* the `leg=` A/B above: with the PCD the EHCI OS-owned semaphore is set,
  without it it is not;
* the INT13 path still publishes a `BlockIo` (`Int13(80)`), so the fallback is
  present in the diagnostic image;
* `WORLD 3` on an EHCI machine whose port the model drops, and `WORLD 5` with
  the BOT-present verdict on a UHCI full-speed model (the model's BOT device
  produced no BlockIo there - a harness limitation recorded in
  `hw/duet/diag/FINDINGS.md`, not a board result);
* the image is a single 257.5 MiB raw file that boots without any other
  payload.

**Inferred / to be settled by the board photograph:** which world the user's
machine is in, whether its stick is BOT or UAS, and which BIOS toggle moves
it.  No board was available for this round.

## Build it yourself

The diagnostic volume is derived from a patched `edk2-stable201808` tree with
the full eleven-patch series (patches 0009/0010 are required for the native-USB path; 0011 adds the internal-disk stack and the dedup rule), then assembled into the
image with the same builder as the release image:

```powershell
powershell -ExecutionPolicy Bypass -File hw/duet/build_usb_diag.ps1 `
    -EdkRoot E:\scratch\edk2 -Py27 C:\py27\python.exe `
    -BtDir C:\edk2-201808\BaseTools\Bin\Win32 -NasmDir C:\nasm `
    -OutDir E:\scratch\out
python hw/release/mk_bootusb.py --diag `
    --efildr E:\scratch\out\Efildr20 --label USB-DIAG `
    --out E:\scratch\out\Sse42Hv_UsbDiag.img
```

`-LegacyPcdOff` rebuilds the pre-0009 behaviour and exists only for the A/B
measurement; `-SeedBootOrder` and `-PreFixedBds` are the older A/B fixtures.
None of them is for an image handed to an operator.
