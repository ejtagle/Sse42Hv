# Native USB on DUET: what the artefacts say, and the instrument that settles it

> **Diagnostic findings.**  The sections below record what the diagnostic
> instrument measured; for the current state see [`README.md`](README.md) and
> [`../README.md`](../README.md).

Scope: **diagnosis**, not a re-land.  The working assumption to test was that
the native USB stack had been removed because binding EHCI clears the BIOS's
legacy bit; the record says otherwise, and the user's field observation ("with
the USB stack present on the EDK, no volumes were enumerated at all") is the
fact to explain.

Everything below is either **measured** (byte counts, hashes, Bochs screens,
run ids) or **read** (source/DEC/FDF/PCD values).  Nothing is inferred about
the board: these measurements did not use a board.

## 1. Was the stack in the firmware volume at all?  Yes — measured

The pre-removal volume is in git (`hw/blobs/duet/fv/DUETEFIMAINFV.Fv`,
1,048,576 B, sha256 `999D54D8…F0699`).  Enumerating its FFS files
(`/opt` none; the tree's `.inf` FILE_GUIDs were used to name each file):

```
0x0B88C8  UhciDxe.inf               16,412
0x0BC8E8  EhciDxe.inf               19,292
0x0C1448  UsbBusDxe.inf             19,996
0x0C6268  UsbKbDxe.inf              15,196
0x0C9DC8  UsbMassStorageDxe.inf     13,948
0x0B1B28  ScsiDisk.inf              28,060   (+ ScsiBus, AtaBus, AtaAtapiPassThru)
0x0E3628  BiosBlockIoDxe.inf        12,308   (the CSM INT13 thunk)
0x0E6640  Fat.inf                   28,604
0x0D8D48  DiskIoDxe.inf              8,188
0x0DB9C8  PartitionDxe.inf          15,388
```

So the "no volumes" observation was **not** made on an image without USB
drivers.  The same stack, in Bochs, enumerated a USB-HDD, installed four
`BlockIo` handles (two disks: whole disk + partition), mounted two FAT32
volumes and booted DUET from the stick
(`hw/docs/out/Sse42_HV_DUET_USBDIAG.md` §2-§3, image sha `FA936598…`).

Consequences for the four mechanisms on the checklist:

| # | mechanism | verdict |
|---|---|---|
| 1 | companion driver missing from the FV | **not this image**: UHCI and EHCI are both present.  Note: `edk2-stable201808` has **no `OhciDxe` at all** (only `UhciDxe`, `EhciDxe`, `XhciDxe`), so an OHCI board would genuinely have no native driver — irrelevant to an ICH7 board. |
| 2 | BDS asked too early | **not a race**: `UsbBusDxe` (201808) enumerates *synchronously* inside `UsbBusStart()`, with `gBS->Stall()` delays and no timer event, so by the time `ConnectController` returns the device is there or it is not. |
| 2b | BDS never connects the controller (`BootOrder` gate) | **measured and rejected**: patch 0006 made `BdsLibConnectAll()` unconditional in `BdsEntry.c:202`, and a rebuilt volume with that hunk reverted (`-PreFixedBds`) produced the *same* screen — a `UsbIo` appeared at 17.0 s in both.  DUET's console device path list also contains `gUsbClassKeyboardDevicePath` (`DuetPkg/Library/DuetBdsLib/PlatformData.c:48`), so `BdsLibConnectAllDefaultConsoles()` connects the host controllers on its own. |
| 3 | SMM / legacy-support handoff | **the handoff is disabled without the PCD**; patch 0009 restores it, see §3. |
| 4 | controller not visible / device elsewhere | the instrument answers this per port, see §2. |

## 2. The instrument: `DuetPkg/UsbDiagDxe` (diagnostic build only)

`hw/duet/diag/UsbDiagDxe` + `hw/duet/build_usb_diag.ps1`.  It paints an 80×25
report at `0xB8000` (photograph it), mirrors it to COM1 (polled, bounded), and
freezes the CPU at t=25 s so nothing repaints over the evidence.  Per PCI USB
controller it prints location, id, prog-if, BAR0 (with `?:` = unprogrammed
BAR), **whether `EFI_USB2_HC_PROTOCOL` is installed** (= a host-controller
driver bound), and the firmware's own root-hub view
(`GetCapability`/`GetRootHubPortStatus`: connected/enabled/speed/owner/change);
then the `UsbIo` list with each interface's **class/subclass/protocol**, the
`BlockIo`/`SimpleFileSystem`/`DiskIo`/`SimpleTextInputEx` counts, the sample at
which each count first became non-zero, and a single verdict line naming the
world:

| verdict | evidence on screen |
|---|---|
| `WORLD 1` | `CTRL=0` |
| `WORLD 2` | controllers, `NO-DRIVER` |
| `WORLD 3` | `bound`, `conn=0` on every port |
| `WORLD 4` | `conn≥1`, `USBIO=0` |
| `WORLD 5` | `USBIO≥1`, `SFS=0` |
| `OK` | a volume exists |

### Measured in Bochs 3.1 (USB-enabled build, SeaBIOS), volume image F

`Efildr20` built from the diagnostic volume (917,504 B FV, free 18,096 B):

```
SSE42HV USB DIAG v1  DUET FV  t=25.0s samples=50  FINAL
CTRL=1 bound=1 connected-ports=1 | USBIO=2 BLOCKIO=0(part=0) SFS=0 DISKIO=0
C0 00:01.2 UHCI 8086:7020 bound ports=2 conn=1
    P1 C1 E1 s:full ONR chg:00
FIRST-SEEN usbio=17.0s blkio=never sfs=never
u0 cls=3/1/1 vid=04B4 pid=0101 2.1/Pci(1,2)/USB(0,0)/
u1 cls=8/6/80 vid=0000 pid=0000 2.1/Pci(1,2)/USB(1,0)/
INPUT ConIn-devices=4 pointer=1 (ConSplitter is 1 of them)
WORLD 5: UsbIo present, NO SimpleFileSystem volume
```

and the EHCI machine (5 controllers: four UHCI + one EHCI):

```
CTRL=5 bound=5 connected-ports=0 | USBIO=1 BLOCKIO=0 ...
C4 00:02.7 EHCI 8086:24CD bound ports=6 conn=0
FIRST-SEEN usbio=18.5s blkio=never sfs=never
INPUT ConIn-devices=3 pointer=1
WORLD 3: driver bound, NO root-hub port reports a connection
```

Both screens are the instrument working: it names the controller, the bound
driver, the port state and the missing producer.

**`cls=8/6/80` is decimal 80 = 0x50, not UAS.**  The row prints the protocol
with `%d`, and the Bochs disk model reports the Bulk-Only interface, protocol
**0x50**; decimal 80 is that same value, and a UAS stick does not explain the
board's `No media found`.  The instrument prints class, subclass and protocol
in **hex** (`cls=08/06/50`) and prints the two mass-storage verdicts in words
(non-BOT protocol vs BOT-present-but-no-volume), so the protocol cannot be
misread.  The `WORLD 5` in the run above is a BOT interface on a **UHCI
full-speed** model that produced no BlockIo: the protocol is the one the driver
wants, so the failure is in `Start()`, the BOT reset/media state, the partition
table or FAT - not a protocol mismatch.  On the EHCI model the same device
enumerated and then the model dropped the port (`WORLD 3`); a probe with
`speed:high, proto:bbb` binds it (four `BlockIo`, two volumes), so neither
screen is evidence about the board.

A probe with the same Bochs build and `speed:high, proto:bbb` binds (four
`BlockIo`, two volumes, booted from the stick), so the UHCI full-speed result is
a harness limitation of *this* configuration, not a firmware finding - it is
recorded as such, not as evidence about the board.

## 3. The legacy-support handoff is PCD-gated, and the current tree disables it

`MdeModulePkg/Bus/Pci/EhciDxe/Ehci.c:1917`:

```c
if (FeaturePcdGet (PcdTurnOffUsbLegacySupport)) {
  EhcClearLegacySupport (Ehc);      // clear BIOS Owned Semaphore in USBLEGSUP
}
```

and the same gate on UHCI (`MdeModulePkg/Bus/Pci/UhciDxe/Uhci.c:1692` →
`UhciTurnOffUsbEmulation()` → clear `USB_LEGKEY` at PCI 0xC0).

`MdeModulePkg.dec` defaults `PcdTurnOffUsbLegacySupport` to **FALSE**.
Patch `0009-duetpkg-restore-usb-legacy-handoff-pcd.patch` sets it TRUE in
`DuetPkgX64.dsc`; without that PCD the BIOS's SMM owner stays in place and the
handoff never happens.

**Patch `0009-duetpkg-restore-usb-legacy-handoff-pcd.patch`** restores the
section with a "DO NOT DELETE" comment; `build_usb_diag.ps1` does not add the
PCD itself and instead *fails* if the platform DSC does not set it, and it can
remove it only with `-LegacyPcdOff` (a labelled A/B fixture).
Measured in Bochs with the diagnostic volume built twice from the same source
and the `-ClearLegacy` A/B fixture (it erases an unbound controller's legacy
register, because Bochs's SeaBIOS claims EHCI itself and would otherwise mask
the driver's handoff): with the PCD the EHCI controller reads back
`leg=01000000:OS` (the OS-owned semaphore, bit 24, written by
`EhcClearLegacySupport`); with `-LegacyPcdOff` it reads `leg=00000000`.  The
UHCI controller writes its emulation register to zero in both builds (the
register starts zero on this emulated chipset), so the EHCI line is the
observable half in Bochs.

**The handoff is one global FeaturePcd, consumed by both drivers.**  The hybrid
the checklist asks for — clear EHCI's semaphore but leave UHCI's `USB_LEGKEY`
alone so the SMM keyboard emulation survives — is **not expressible** with this
PCD; it needs a per-controller decision (a new PCD/attribute or a platform hook
that gates `UhciTurnOffUsbEmulation` separately).  That is a design change, not
a build flag.

## 4. Keyboard: measured, and it survives the handoff *if `UsbKbDxe` is present*

Run f1 had a USB HID keyboard and the USB disk on the same UHCI controller:

* `u0 cls=3/1/1 vid=04B4 pid=0101` — the `UsbIo` interface class of a HID boot
  keyboard, which is exactly what `UsbKbDxe` binds (3/1/1).
* `INPUT ConIn-devices=4` versus `3` on the identical machine without the USB
  keyboard (run f2) — the extra console input device is the USB keyboard that
  `UsbKbDxe` produced and `ConSplitter` aggregated.

So: with `UsbKbDxe` in the volume, a USB keyboard becomes a `ConIn` device, and
clearing the legacy bit does not cost the menu its input.  Without `UsbKbDxe`
(and without a real PS/2 keyboard) the handoff would leave `ConIn` with only
the BIOS-emulated i8042 path and the serial terminal.

Both volumes in these runs also contain `IsaSerialDxe` and `TerminalDxe`, and
`SimpleTextInputEx` reports 3 input devices on the machine *without* a USB
keyboard — i.e. the serial terminal is a console input device in this build.
A serial *input* test (bytes into COM1) was not run; the count is the evidence
available here.

## 5. FV budget: measured, and it is not the blocker

The FV is not a fixed 852 KiB region: GenFds sizes it by content, rounded up to
its `BlockSize` (0x10000).  Measured:

| volume | files | FV size | free | Efildr20 | Efildr20Pure |
|---|---|---|---|---|---|
| shipped (INT13 only) | 42 | 851,968 (0xD0000) | 40,426 | 483,328 | 398,794 |
| + UHCI, EHCI, UsbBus, UsbKb, UsbMassStorage, UsbDiag, no INT13 | 48 | 917,504 (0xE0000) | 18,096 | 483,328 | 427,607 |
| + the same, INT13 kept | 48 | 917,504 | 2,650 | 483,328 | 431,398 |

The USB stack's files measure 84,844 B (UHCI 16,412 + EHCI 19,292 + UsbBus
19,996 + UsbKb 15,196 + UsbMassStorage 13,948); `UsbDiagDxe` is 18,468 B.
Cost: **one 64 KiB FV block**, and +28,813 B in `Efildr20Pure` (the compressed
payload that Efildr20 carries; Efildr20 itself stays at 483,328 B because
GenPage pads it).  Nothing has to be traded: OHCI does not exist in this tree
to trade away, xHCI was not added, and the INT13 fallback stays.

The pre-removal 1 MiB volume was 1,048,576 B with 984,490 B of files and
Efildr20Pure 454,299 B, so the shipped 483,328-byte loader envelope has already
carried a 1 MiB FV; the diagnostic build uses less of it (427,607 B).

## 6. What the board diagnostic is expected to show, per world

Flash `duet-F.img` (or rebuild it), boot it, photograph the frozen screen:

* `WORLD 1` → the chipset's USB is not visible to the PCI bus driver at all.
* `WORLD 2` → a controller with `NO-DRIVER`: the driver is absent, refused by
  `Supported()`, or `DriverBindingStart()` failed (reset/MMIO/legacy handshake).
* `WORLD 3` with `conn≥1` on one controller and `conn=0` on another is the
  EHCI-claims-the-port / companion-routing case: the port's `OWNER` bit and the
  speed decide who should drive it.
* `WORLD 4` → the port saw the device, `UsbBus` did not finish enumeration.
* `WORLD 5` → print `u%d cls=X/Y/Z`: if the interface is not `8/6/50` the
  mass-storage driver will never bind it; if it is, `Start()` failed (BOT
  reset/CBW) and the trace says so.

## 7. BIOS settings to ask for (experiments, not fixes)

On the target board's AMI setup, one boot each, with the same stick:

1. **EHCI Hand-off** (sometimes "EHCI Hand-Off" / "USB 2.0 Hand-Off") →
   **Enabled** — takes the port routing out of the SMM legacy path.
2. **Legacy USB Support** → **Disabled** — removes the SMM owner entirely, the
   cleanest test of mechanism 3 (the trade is the BIOS keyboard until
   `UsbKbDxe` binds).
3. **Port 60/64 Emulation** → **Disabled** — removes the i8042 trap; with
   `UsbKbDxe` present input should survive, without it the menu loses input.
4. **Intel VT-d / IOMMU** → **Disabled** if present — isolates the
   above-4-GiB DMA half of mechanism 2 (EDK2's `UhciDxe` does enforce a 4 GiB
   pool: `UsbHcMem.c` carries `Check4G`/`Which4G` and unmaps + retries when the
   mapped PCI address leaves the required 4 GiB window).

Record which change moves the screen from `WORLD 3/5` to `OK`; that names the
mechanism without a debugger.

## 8. Scope: what the diagnostic does not change

* No shipped FV, blob, workflow or boot-menu change: the diagnostic is a
  separate platform variant (`DuetPkgUsbDiag.fdf` / `DuetPkgX64UsbDiag.dsc`)
  generated into a scratch tree; the shipped volume and its hash are untouched.
  The three regressions (config save/reload, install MBR/VBR/ESP + installed
  boot, NVF persistence) therefore run against unchanged shipped bytes; no CI
  run is triggered from this host.
* `NVF` over a native USB medium: patch 0001 discovers the store by matching
  the first sector against the four legacy-IDE channels.  A native USB volume's
  device path has no `Ata()` node, so the discovery would not match and the
  runtime flush would report `raw=0`.  The diagnostic volume re-adds USB *in
  addition to* INT13, so NVF keeps working through INT13; extending the probe to
  a USB-backed `BlockIo` is a patch-0001 change and is not part of this diagnostic.

## v2: the PCI map, and what it measures in Bochs

The diagnostic's third question is *is the controller on the bus at all?* -
the board reported WORLD 1 while Linux/Windows list all five ICH7
controllers.  v2 adds a PCI block to page 1, two more pages (the full PciIo
handle list with BAR attributes, and the raw config space of bus 0) and the
1d fn0-7= presence mask; all pages are dumped to COM1.

Measured in Bochs 3.1 + SeaBIOS with the USB-enabled build and
usb_ehci: enabled=1 (the model registers an EHCI with three UHCI companions,
i.e. a **sparse multi-function USB device**: functions 0,1,2 and 7 answer,
functions 3-6 return 0xFFFF - the same shape as the ICH7's 00:1d.0-3/7):

`
SSE42HV USB DIAG v2  DUET FV  t=25.0s samples=50  FINAL
CTRL=5 bound=5 connected-ports=0 | USBIO=0 BLOCKIO=1(part=0) SFS=0 DISKIO=0
C0 00:01.2 UHCI 8086:7020 bound ports=2 conn=0 leg=0000
C1 00:02.0 UHCI 8086:24C2 bound ports=2 conn=0 leg=0000
C2 00:02.1 UHCI 8086:24C4 bound ports=2 conn=0 leg=0000
C3 00:02.2 UHCI 8086:24C7 bound ports=2 conn=0 leg=0000
C4 00:02.7 EHCI 8086:24CD bound ports=6 conn=0 leg=01000001:OS
PCI pciio=9/9 rb=1 raw0=9 pciio-first=13.5s
1d fn0-7=--------  with-pciio=0  first-raw=never
RB0 bus=00-00 IO=present MEM32=present
     IO   0000-FFFF
     MEM32 C0000000-C00000FF
FIRST-SEEN usbio=never blkio=0.5s sfs=never
`

and the uncapped COM1 tables:

`
--- SSE42HV-PCI-PCIIO ---
pciio-total=9 listed=9 root-bridges=1 raw-bus0=9 1d-mask=00
io 00:02.7 8086:24CD cc=0C/03/20 b0=M:C0000000/100
--- SSE42HV-PCI-RAW ---
raw 00:02.0 8086:24C2 cc=0C0300 ht=80 b=0,0,0,0,C041,0 +PciIo
raw 00:02.1 8086:24C4 cc=0C0300 ht=00 b=0,0,0,0,C061,0 +PciIo
raw 00:02.2 8086:24C7 cc=0C0300 ht=00 b=0,0,0,0,C081,0 +PciIo
raw 00:02.7 8086:24CD cc=0C0320 ht=00 b=C0000000,0,0,0,0,0 +PciIo
`

What that proves, and what it does not:

* the 32x8 scan handles a sparse multi-function device and creates one PciIo
  per answering function (functions 0,1,2,7 all present, 3-6 absent);
* the root bridge's published apertures come from the answering functions'
  BARs: MEM32 C0000000-C00000FF is exactly the EHCI BAR0 window, and the
  IO range grew to 0-FFFF because the UHCI IO BARs decoded;
* the instrument reports the mask, the handle presence, the raw BARs and the
  apertures on one screen, which is the distinction the board needs;
* it does **not** reproduce the board's failure: in this model function 0
  answers.  The failure requires function 0 to return 0xFFFF, which is the
  condition patch 0013 fixes; the board's v2 photograph is what confirms that
  condition on the board.

## v3: the 17-block diagnostic image, and the panic that was not the envelope

The v2 pages add enough code to push the unified thirteen-patch volume from 16
to **17 blocks**, so the shipped loader's `0x73000` page table does not have
room for the compressed payload.  Measured from the clean patched tree
(`edk2-stable201808` + patches 0001-0013, VS2019 14.29,
Python 2.7.18, NASM 2.16.03, BaseTools `bt32`):

| | measured |
|---|---:|
| `DUETEFIMAINFV.Fv` | **1,114,112 B (17 x 64 KiB)**, 50,856 B free, SHA256 `CF8B726B...2E607174` |
| `Efildr20Pure` | **476,821 B (0x74695)** |
| page-table file offset | **0x78000** (the shipped volume: 0x73000) |
| page-table runtime base / end | **0x98000 / 0x9E000** |
| `Efildr20` | **516,096 B (0x7E000)**, SHA256 `7A2E3AA3...738A20E2` |

`hw/duet/build_usb_diag.ps1` writes the offset into the scratch tree only:
`EFI_PAGE_BASE_OFFSET_IN_LDR` in `GenPage.c`, the two immediates in each of
`St16_64.com`/`St32_64.com`/`Start64.com` (`0x98000` at offset 0x306, `0x78000`
at 0x344), and the three `GenPage.exe` calls in `PostBuild.bat` (`-f 0x78000
-b 0x98000`).  The diagnostic build does not touch the shipped FV or its
loader.

Reproducibility on this host: a build from a deleted `Build/` tree and a
GenFds/PostBuild rerun on the completed tree both produce the same
`DUETEFIMAINFV.Fv` (`CF8B726B...2E607174`) and the same `Efildr20`
(`7A2E3AA3...738A20E2`); the image assembled from that loader with
`mk_bootusb.py --diag` is 269,980,672 B, SHA256
`71A24A790D5AF309BC607334E3E2F83DC5D83DDFC2CF25C76CFEAE341AB58213`.
`Efildr20` is not promised byte-reproducible in general (PostBuild
LZMA-compresses PE files), but the two builds agree; the FV is the
reproducibility contract, as for the shipped volume.

### The panic was a truncated loader, not the 17 blocks

A 17-block artifact (`tmp/0013-build/out-diag`) had the 17-block FV but its
`Efildr20Pure` was **36,970 B**, not
476,821 B.  Its PostBuild log is the proof:

```
Compressing DxeMain.efi ...
Error: Can not open input file
...
EfiLdrImage: ERROR 0001: Could not open input file
  ...\FV\DxeMain.z
```

`DxeCore.efi` was never produced (the build wrapper exited 0 regardless, so the
script proceeded), and `EfiLdrImage` built a stub loader.  Booting it panicked
in Bochs's APIC model at t=32 s:

```
03236565739p[APIC0 ] >>PANIC<< APIC write at unaligned address 0xfee00004
```

That is the truncated loader executing, **not** the 17-block FV failing to fit.
The script refuses to report an image unless `DxeCore.efi` exists,
`Efildr20Pure <= offset`, and `Efildr20 == offset + 0x6000`.

### Bochs proof of the 17-block image

Booted through SeaBIOS with `usb_ehci: enabled=1` (five controllers in the
model), 1024 MiB, 200 MIPS.  COM1 (socket capture, `diag17d`) shows the final
screen and all three page dumps, with no `PANIC` line and no APIC write:

```
SSE42HV USB DIAG v2  DUET FV  t=25.0s samples=50  FINAL
CTRL=5 bound=5 connected-ports=0 | USBIO=0 BLOCKIO=0(part=0) SFS=0 DISKIO=0
PCI pciio=9/9 rb=1 raw0=9 pciio-first=19.0s
1d fn0-7=--------  with-pciio=0  first-raw=never
WORLD 3: driver bound, NO root-hub port reports a connection
SSE42HV PCI MAP 2/3  PciIo handles=9 listed=9  FINAL
SSE42HV PCI MAP 3/3  raw config bus 0  devices=9  FINAL
--- END SSE42HV-PCI ---
```

Three `===== END SSE42HV-USB-DIAG =====` screen dumps follow, so the timer
froze at 25 s and the page loop reached page 1 (the `USB DIAG v2` block above),
page 2 (`PCI MAP 2/3`) and page 3 (`PCI MAP 3/3`) before the harness stopped
it; `panic_lines` is empty.  The run is 63.6 s wall and 44,330 B of COM1.
The screen is text-mode (the diagnostic driver paints `0xB8000`), so this run
does not exercise the VBE painter; that is the `[D]` menu's path, covered by
`docs/screenshots/diag-page-gfx-800x600.png`.

Page 2's header is `SSE42HV PCI MAP 2/3` (a copy-paste of `1/3` would
mislabel the board photograph).

## v4: why the board screen went black, and the GOP painter

The board's 17-block image painted its early frame (the `1d fn0-7=PPPP---P`
page) and then the display went black after two or three seconds; it never
came back.  The instrument itself was still running - the board photo proves
the early page, and the Bochs reproduction below proves the timer reaches
`FINAL` while the display is already gone.

**Mechanism, measured in Bochs 3.1 with a PCI VGA adapter**
(`pci: enabled=1, chipset=i440fx, slot1=pcivga` - the same PCI-VGA topology as
the board's G41 IGD, and the configuration that makes DUET's
`BiosVideoThunkDxe` bind):

```
01405045386i[BXVGA ] VBE set bpp (32)
01405045398i[BXVGA ] VBE set xres (800)
01405045410i[BXVGA ] VBE set yres (600)
01405045494i[BXVGA ] VBE enabling x 800, y 600, bpp 32, 1920000 bytes visible
```

The mode is set at **1.405 s** and its resolution is exactly the setup PCD
(`PcdSetupVideoHorizontalResolution/VerticalResolution` = 800x600).  The path
is `BdsEntry -> PlatformBdsPolicyBehavior -> PlatformBdsEnterFrontPage ->
BdsSetConsoleMode(TRUE)`: `gST->ConsoleOutHandle` carries the ConSplitter's
**virtual** GOP (ConSplitter installs one whenever the physical VGA has a GOP),
and `SetMode` on it forwards to the `BiosVideo` VBE GOP.  From that moment the
setup front page paints through `ConOut` into `0xB8000` and this driver does the
same - and **nothing scans out 0xB8000**.  The screen is not resetting,
halting, or receiving a fault: it is a video-mode transition the instrument
never followed.  The "it never reaches FINAL" reading is a misreading - COM1
says `t=25.0s ... FINAL` in the same run whose screen is blank.

**Reproduction (image without the GOP painter, Bochs, `slot1=pcivga`)**

* COM1: `SSE42HV USB DIAG v2 ... t=25.0s samples=50 FINAL`, `WORLD 3`.
* `0xB8000` dump: 2,025 bytes of spaces - BDS's `ClearScreen` after the mode
  switch; the instrument's later paints go to a buffer nobody displays.
* `BX_VGA_RGB`: `capture FAILED (FLAT-FRAME) - all 1920000 bytes read 0xff`;
  the adapter's live window is `0xC0000000-0xC0FFFFFF`, and the frame there is
  flat too.  There is no report on the surface the operator sees.

**The report is painted on both surfaces.**  `UsbDiagDxe` writes the same
80x25 rows to the active GOP as well as to `0xB8000` (an 8x16 font taken from
the driver's own panic-screen font, integer 1x/2x scale, cell-centred).  The
GOP is looked up on `gST->ConsoleOutHandle` first (the surface BDS itself
drives) and in the protocol database as a fallback.  The text path is
unchanged, so a machine whose BDS never switches (or has no GOP) still shows
the report on the VGA text buffer.  The final paint happens inside the timer
callback before the freeze, so BDS cannot switch the mode again afterwards.

**A/B, same image and Bochs configuration (GOP painter off vs on)**

| build | display capture | COM1 |
|---|---|---|
| no GOP painter | `BX_VGA_RGB: capture FAILED (FLAT-FRAME)` (no frame written) | `FINAL` at t=25.0 s |
| GOP painter | `BX_VGA_RGB: frame 0xc0000000 800x600x32 = 1920000 bytes, 3 distinct byte values`; the PNG shows the report (17,765 non-black pixels) | `FINAL` at t=25.0 s |
| GOP painter, no `slot1=pcivga` | `BX_VGA_DUMP` final screen is the report (text-mode path unchanged) | `FINAL` at t=25.0 s |

The 3 distinct byte values are the painter's palette: `0x00` background,
`0xAA` body (`DIAG_TEXT_ATTR` 0x07) and `0xFF` header (`DIAG_HEAD_ATTR` 0x0F).
The diagnostic FV in the test image with the GOP painter is `D82150D3...` (1,114,112 B,
48,008 B free) and its `Efildr20` is `8CE1EE8A...` (516,096 B); the old
17-block image was FV `CF8B726B...` / loader `7A2E3AA3...`.  The shipped FV
and loader are untouched.

**Conclusion for the operator:** the black screen is the **video mode**, not
the instrument, not a BDS failure and not a hardware fault.  The image with
the GOP painter keeps the report visible after BDS leaves VGA text mode; the
COM1 output is complete either way.

## History notes

* The investigation rounds ran from 2026-12-09 to 2026-12-11; the opening
  2026-12-09 round was scoped as diagnosis, not a re-land.
* The pre-removal volume (`hw/blobs/duet/fv/DUETEFIMAINFV.Fv`) was at commit
  `ffa4d29`; the v3 build used `edk2-stable201808` at `cb5f4f45`.
* The 2026-12-09 release round corrected the `cls=8/6/80` reading: the row
  printed the protocol with `%d`, so decimal 80 was the Bulk-Only protocol
  0x50, not UAS.  The earlier reading ("the model gave 8/6/80, UAS, and the
  driver skipped it") and the inference that a UAS stick would explain the
  board's `No media found` were wrong.
* The 2026-12-05 probe with the same Bochs build and `speed:high, proto:bbb`
  bound the device (four `BlockIo`, two volumes, booted from the stick).
* Patch 0005 set `PcdTurnOffUsbLegacySupport` TRUE in `DuetPkgX64.dsc`;
  patch 0008 deleted the `[PcdsFeatureFlag]` section; patch 0009 restored it.
* The v2, v3 and v4 revisions are dated 2026-12-10.  The first 17-block
  artifact was `tmp/0013-build/out-diag`, 2026-12-10 07:19.
* At the v3 round the then-shipped FV was `C9AC7280...` (the 0013-era pin,
  since re-pinned to `7E12BCDE...`) with loader `C27A16BF...`; the cosmetic
  page-2 header defect (`1/3` printed where `2/3` was meant) was corrected then.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-10 | 55f5618 | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | 91fbb8e | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | 4d1fb23 | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | 894e2da | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
| 2026-12-09 | 7d253a7 | diag(duet): UsbDiagDxe - name which USB world the board is in |
