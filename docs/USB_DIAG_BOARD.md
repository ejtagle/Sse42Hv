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

**v2 (this tree): three pages, six seconds each, cycling after the 25 s
sample.**  Page 1 is the USB world below plus the new PCI block; page 2 is
every `PciIo` handle with its BAR attributes (the NVMe BAR0 diagnostic); page
3 is the raw config space of bus 0 with a `+PciIo` marker per function.  All
three are also dumped to COM1 in full.  The published `usb-2026.12.09` image
is v1 (one page); rebuild to get the PCI evidence.  The v2 block that settles
the `00:1d` question:

```
PCI pciio=9/9 rb=1 raw0=9 pciio-first=13.5s
1d fn0-7=PPPP---P  with-pciio=5  first-raw=0.0s
RB0 bus=00-00 IO=present MEM32=present
     IO   0000-FFFF
     MEM32 C0000000-C00000FF
00:1d.0 8086:27c8 cc=0c0300 ht=80 b0=00000000 b4=0000c801 PciIo=Y
...
00:1f.2 8086:27c0 cc=010601 ht=00 b0=00000000 b4=000001f0 PciIo=Y (control)
```

`1d fn0-7=` is the presence mask: `P` = the firmware's own config cycle
returned a vendor id, `-` = 0xFFFF.  `with-pciio=` counts how many of those
functions the bus driver published.  That single line separates *absent from
the bus*, *present but unbound*, and *present and bound*; see
[`PCI_USB_ENUMERATION.md`](PCI_USB_ENUMERATION.md) for the decision table.

**v4 (this tree): the report survives BDS leaving VGA text mode.**  The board's
17-block image showed its early frame and then went black at 2-3 s: BDS's
`BdsSetConsoleMode(TRUE)` sets the ConSplitter virtual GOP to the 800x600 setup
mode, after which `0xB8000` is not scanned out.  The instrument was still
sampling (COM1 reached `FINAL`); only its surface was gone.  `UsbDiagDxe` now
paints the same 80x25 rows on the active GOP as well, so the frozen page is
visible on both a text-mode and a VBE machine.  Measured A/B in
`hw/duet/diag/FINDINGS.md` §v4 (`slot1=pcivga`: old frame flat, new frame is
the report at 800x600x32).  Photograph the `FINAL` page; it is now the page on
the screen, not only the page in the text buffer.

**The menu image answers the PCI question too.**  The shipped boot manager's
`[D]` page 1 now prints, next to the media counts:

```
  VOLDIAG: BlockIo=N DiskIo=N SimpleFs=N Partition=N opened=N rejected=N
  VOLDIAG: blockio int13=N usb=N ata=N other=N  PciIo=N
  VOLDIAG: 1d fn0-7=PPPP---P  (raw bus 0 dev 1d; P=present)
```

so the board's `blk=11` can be split by producer and the `PciIo`/`1d` question
can be answered from the stable menu image, without flashing the diagnostic.

The v1 final screen is frozen at `t=25.0s samples=50  FINAL`.  A photograph of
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
| `-LegacyPcdOff` (the pre-0009 tree) | `0x00000000` | the handoff code is compiled out; the OS-owned bit is never set |
| normal (patch 0009) | `0x01000000:OS` | `EhcClearLegacySupport` ran and set the OS-owned semaphore |

(The bit that is compared is 24, `OS`; the low byte is the USBLEGSUP
capability id, which the A/B clear also erases, so `0x01000001` and `0x01000000`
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

**Proved** (this tree, Bochs 3.1):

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
  payload;
* the **v2 17-block** volume builds reproducibly (FV
  `CF8B726B...2E607174`, 1,114,112 B, 50,856 B free) with its own loader
  envelope (`0x78000`, table `0x98000..0x9E000`) and boots in Bochs to all
  three pages (`t=25.0s`, `PCI MAP 2/3` and `3/3`, three COM1 screen dumps,
  zero APIC panics); the log lines are in `hw/duet/diag/FINDINGS.md` §v3.

**Board result (the v2 early-frame photograph):** `1d fn0-7=PPPP---P
with-pciio=5`, `00:1d.7 8086:27cc b0=FE9F7C00`, `00:1d.0 8086:27c8 b4=0000C401`
- all five ICH7 USB functions answer the firmware's own config cycle and are
published as `PciIo` handles, BARs assigned.  The PCI-visibility question (the
`WORLD 1` reading) is answered: the hidden-function-0 hypothesis does **not**
apply to this board; patch 0013 is a real in-tree fix, not what the board
reported (`docs/PCI_USB_ENUMERATION.md`).  The shipped menu's `[U]` on the
board mounts the stick: the volume is listed after the claim, and a WinPE 25H2
stick swapped in is enumerated and lists its two bootable entries - the board
re-test of the no-media `BlockSize=0` fix (`docs/USB_NATIVE_HARVEST.md`
section 9.4).

**Still inferred / to be settled on the board:** which USB world the board is
in below the PCI layer, whether its stick is BOT or UAS, and which BIOS toggle
moves it.  No full world verdict from this diagnostic image has been recorded;
the `[U]` result above is from the menu, not this image.

## Build it yourself

The v2 diagnostic volume is derived from a patched `edk2-stable201808` tree
with the full thirteen-patch series (patches 0009/0010 are required for the
native-USB path; 0011 adds the internal-disk stack and the dedup rule; 0013
is the PCI function-0 fix the v2 pages exist to confirm), then assembled into
the image with the same builder as the release image:

```powershell
powershell -ExecutionPolicy Bypass -File hw/duet/build_usb_diag.ps1 `
    -EdkRoot G:\scratch\edk2 -Py27 C:\py27\python.exe `
    -BtDir C:\edk2-201808\BaseTools\Bin\Win32 -NasmDir C:\nasm `
    -PageTableOffset 0x78000 -OutDir G:\scratch\out
python hw/release/mk_bootusb.py --diag `
    --efildr G:\scratch\out\Efildr20 --label USB-DIAG `
    --out G:\scratch\out\Sse42Hv_UsbDiag.img
```

`-EdkRoot` must already carry a `Conf/` for the local toolchain (the same
`Conf/tools_def.txt` setup `hw/duet/build_fv_ci.ps1` creates from
`BaseTools/Conf/*.template`); `build_usb_diag.ps1` does not create it.

**The v2 image needs its own loader envelope.**  `UsbDiagDxe` pushes the
unified volume from 16 to **17 blocks** (1,114,112 B, 50,856 B free), and the
17-block `Efildr20Pure` measures **476,821 B** - more than the shipped
loader's `0x73000` page-table offset.  (The v4 build measures 478,103 B, still
under the 0x78000 envelope.)  `build_usb_diag.ps1` therefore rewrites
`EFI_PAGE_BASE_OFFSET_IN_LDR` and the three boot-stub immediates **in the
scratch tree only** (`-PageTableOffset`, default `0x78000`) and passes the
matching `-f`/`-b` pair to GenPage.  The diagnostic table sits at
`0x98000..0x9E000` and `Efildr20` is 516,096 B.  The shipped volume
(`7E12BCDE...`) and its `Efildr20` blob (`3E01A64B...`) are **not** rebuilt
or changed; do not apply
the diagnostic offset to the shipped platform.

A clean patched tree produces the **v2** build: FV
`CF8B726B...2E607174` (1,114,112 B, 50,856 B free), `Efildr20`
`7A2E3AA3...738A20E2` (516,096 B), assembled image
`71A24A79...AB58213` (269,980,672 B).  The **v4** build (GOP painter) has FV
`D82150D3...4159F938` (1,114,112 B, 48,008 B free), `Efildr20Pure` 478,103 B,
`Efildr20` `8CE1EE8A...CFEA9AE` (516,096 B); a clean build and a
GenFds/PostBuild rerun produce the same FV and loader.  The FV is the
reproducibility contract (as for the shipped volume); the 0x78000 envelope
still fits the v4 payload.

`-LegacyPcdOff` rebuilds the pre-0009 behaviour and exists only for the A/B
measurement; `-SeedBootOrder` and `-PreFixedBds` are the older A/B fixtures.
None of them is for an image handed to an operator.  `-NoBuild` re-runs only
GenFds + PostBuild when the compiled modules have not changed.

## History notes

### Provenance moved out of the body

* 2026-12-09: Bochs 3.1 proved the diagnostic volume's build and boot, the
  `leg=` A/B, the INT13 `BlockIo` fallback, the `WORLD 3` and `WORLD 5` cases,
  and the 257.5 MiB raw image.
* 2026-12-09: the earlier 17-block artifact's APIC panic was a truncated
  loader, not the volume size; `hw/duet/diag/FINDINGS.md` §v3 has the log
  lines.  No board was available for that round.
* 2026-12-10: a clean patched tree measured the v2 FV
  `CF8B726B...2E607174` (1,114,112 B, 50,856 B free), `Efildr20`
  `7A2E3AA3...738A20E2` (516,096 B) and the assembled image
  `71A24A79...AB58213` (269,980,672 B); the v4 GOP-painter build measured
  FV `D82150D3...4159F938` (48,008 B free), `Efildr20Pure` 478,103 B and
  `Efildr20` `8CE1EE8A...CFEA9AE`.
* The then-shipped volume was `C9AC7280...` (the 0013-era pin), later re-pinned
  to `7E12BCDE...`; its `Efildr20` blob was `C27A16BF...`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-native-usb-result | Board re-test: the menu `[U]` mounts the stick and lists its entries. |
| 2026-12-22 | docs/usb-native-current | Recorded the board's v2 result and the menu `[U]` result in "What is proved": all five ICH7 functions are PciIo-bound; the `[U]` run produced block devices, no file system. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-10 | 55f5618 | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | 91fbb8e | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | 4d1fb23 | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | 894e2da | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
