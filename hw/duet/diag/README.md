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

### v2: the PCI map (three pages)

v1 answered the USB question only.  v2 adds the PCI question that has to be
answered first - *is the controller absent from the bus, present but unbound,
or present and bound?* - and cycles three pages (6 s each) after the 25 s
sample; all three are also dumped to COM1 in full:

| page | content |
|---|---|
| 1/3 | the USB world above **plus** `pciio=`, `rb=`, `raw0=`, `pciio-first=`, the `1d fn0-7=` presence mask, `with-pciio=`/`first-raw=`, the root bridge's published bus/IO/MMIO apertures, one line per `00:1d.f` that answered (`vendor:device class header-type BAR0 BAR4 PciIo=Y/N`) and `00:1f.2` as the positive control |
| 2/3 | every `PciIo` handle: `bb:dd.f vendor:device class`, BAR0 and the first non-zero other BAR from `GetBarAttributes()` (`I`/`M`/`-` type, base/length).  This is the NVMe BAR0 diagnostic: base 0 with length > 0 = never assigned |
| 3/3 | raw config space of bus 0, one line per answering function, with the six raw BAR dwords and `+PciIo` when a handle exists |

The mask is the decisive field.  `P` means the firmware's own config cycle
(`PciRootBridgeIo->Pci.Read`) returned a vendor id; `-` means 0xFFFF.  A
device that answers raw but has no `PciIo` is present-and-unbound; one that
answers 0xFFFF is absent as the firmware sees it.  `docs/PCI_USB_ENUMERATION.md`
has the decision table and the enumeration fix (patch 0013) the mask was added
to verify.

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

It paints the report on **both** surfaces: `0xB8000` and, when a GOP is up, the
GOP framebuffer (an 8x16 font, 1x/2x integer scale, one Blt per text row).  The
board's BDS switches the display to its 800x600 VBE setup mode through the
ConSplitter virtual GOP at about 1.4 s; from then on `0xB8000` is no longer
scanned out, and an instrument that painted only that buffer went black after
two or three seconds while still sampling normally.  The GOP path keeps the
report visible; the text path keeps working on a machine whose BDS never
switches.  `hw/duet/diag/FINDINGS.md` §v4 has the measured Bochs A/B
(`slot1=pcivga`: old = flat frame, new = the report on the 800x600 frame).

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
    -EdkRoot G:\scratch\edk2 -Py27 C:\py27\python.exe `
    -BtDir C:\edk2-201808\BaseTools\Bin\Win32 -NasmDir C:\nasm `
    -PageTableOffset 0x78000 -OutDir G:\scratch\out
```

The 13-patch v4 volume is **17 blocks** (1,114,112 B) and its compressed loader
is 478,103 B, past the shipped loader's `0x73000` page table.  The earlier v2
build measured 476,821 B; the +1,282 B is the GOP painter (the 8x16 font and
the 80x25 renderer).
`-PageTableOffset 0x78000` is the diagnostic envelope: the script rewrites
`GenPage.c`, the three boot-stub immediates and PostBuild's GenPage calls in
the **scratch tree only**, so the shipped FV/loader are untouched.  The table
ends at `0x9E000` and `Efildr20` is 516,096 B; a clean build and a rerun
produced the same FV (`CF8B726B...2E607174` for v2; `D82150D3...4159F938`
for the v4 build) - see
[`FINDINGS.md`](FINDINGS.md) §v3.

`-EdkRoot` must already carry a `Conf/` for the local toolchain (the same
`Conf/tools_def.txt` setup `hw/duet/build_fv_ci.ps1` creates from
`BaseTools/Conf/*.template`); `build_usb_diag.ps1` does not create it.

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

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | 55f5618 | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | 91fbb8e | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | 4d1fb23 | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | 894e2da | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
| 2026-12-09 | 7d253a7 | diag(duet): UsbDiagDxe - name which USB world the board is in |
