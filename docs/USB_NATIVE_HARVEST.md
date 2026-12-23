# Native USB on 2008-era boards: what Clover and OpenDuetPkg solved, and what we ported

**Outcome:** the native USB stack and the boot menu's `[D]`/`[U]` instruments
are in the shipped DUET volume: five drivers depex-gated on the `[U]` policy
protocol, so nothing native binds at boot.  In Bochs the `[U]` claim
enumerates a stick and mounts a 100 MiB FAT32 volume through the native
stack.  On the board `[U]` mounts the stick too: the volume is listed after
the claim, and a WinPE 25H2 stick swapped in is enumerated and lists its two
bootable entries - the board re-test of the no-media `BlockSize=0` fix
(section 9.4).  One image carries both back-ends and the CPU gate selects
one at runtime from the CPUID vendor string (the AMD-V back-end is compiled in
unconditionally; no build can drop it).  Current status:
[`docs/CAPABILITIES.md`](CAPABILITIES.md).

The question this page answers: the DUET firmware volume can see a medium
through the BIOS's INT 13h, but its **own** UHCI/EHCI stack either was not in
the volume or did not produce a volume.  Clover's `CloverEFI` (`boot6`/`boot7`)
and OpenCore's **OpenDuetPkg** both drive USB natively on this board class.
This is the harvest: what they ship, what they do about USB legacy ownership,
what board-specific code they carry, what we had, and what was ported.

> **Proved vs inferred.**  Everything attributed to an upstream project below
> was read from the byte-verified sources listed in section 1.  "Proved" means
> measured on this host (Bochs or a build hash); "inferred" means read from
> code and not executed here.  Section 9 is the measurement log.

> **Status.**  The DUET side is built and static-verified (the full
> thirteen-patch series: gated drivers, Clover-grade EHCI handoff, policy
> protocol, OHCI, ATA/SCSI/NVMe, the block dedup rule and the PCI function-0
> fix).  The default boot path is unchanged: the BIOS keeps the controllers
> and serves INT 13h; nothing native binds at startup.  The boot menu's `[D]`
> probe and `[U]` action are in the shipped menu; `[U]` runs the claim, the
> connect-until-stable loop and the rescan in the shipped image.
>
> Bochs proves the volume path through the `[U]` claim: a claim-only fixture
> over a READ CAPACITY(16) no-media LUN reports `512B` with `DiskIo` bound,
> and a 100 MiB FAT32 stick mounts as `FAT32 "USBTARGET" 100MiB`
> (section 9.4).  On the board `[U]` mounts the stick: the volume is listed
> after the claim, and a WinPE 25H2 stick swapped in is enumerated and lists
> its two bootable entries - the `BlockSize=0` fix, whose first board result
> had been two block devices and no file system.  The selected entry shows the
> Windows logo and then hangs (the known logo freeze), so a board-native boot
> to an OS is not complete.  The Bochs EHCI model still reports no port
> connection (the volume proof is on the UHCI model), the USB BOT model stalls
> the deep rescan, and UAS sticks are not supported.

## 1. Sources, pinned

| project | commit / tag | how it was used | verification |
|---|---|---|---|
| OpenCorePkg (contains `OpenDuetPkg.dsc`/`.fdf` and `Legacy/BootPlatform/`) | pinned at harvest (History notes) | manifest, `PciRootBridgeDxe`, `LegacyRegion2Dxe`, `EfiLdr` | `OpenDuetPkg.dsc`, `OpenDuetPkg.fdf`, `OpenDuetPkgDefines.fdf.inc`, `PciRootBridgeDxe/PcatPciRootBridgeIo.c`, `LegacyRegion2Dxe/LegacyRegion2.c` are byte-identical between the workspace copy and that commit (`sha256`, section 9) |
| CloverBootloader (`CloverEFI`, `rEFIt_UEFI`) | pinned at harvest (History notes) | manifest, `rEFIt_UEFI/Platform/usbfix.cpp` (`FixOwnership`) | `usbfix.cpp` is byte-identical between the workspace copy and that commit; `Clover.fdf`/`Clover.dsc` in the workspace copy are an older snapshot, so the driver list below was re-read from that pinned commit |
| our tree | `edk2-stable201808` + `hw/duet/patches/0001..0008` | baseline | the nine-patch series applies to a clean `edk2-stable201808` worktree (`git -c core.autocrlf=false apply`), section 9 |

The 2008-era hardware class this is about: ICH7-class southbridge, i.e. UHCI
companion controllers plus one EHCI controller, no OHCI, no XHCI.  The target
board is the ASUS P5G41T-M LX (G41/ICH7) named in `INT13_BOARD_PROBE.md`.

## 2. The manifest: what each project puts in its firmware volume

### 2.1 The eight drivers in the question

Legend for "ours": **pre-0008** is the tree before
`0008-duetpkg-int13-blockio-single-path.patch` removed the native stacks;
**0008** is the tree that removed the native stacks; **0009+** is the native
on-request port and the later additions (0010-0013).  The table is the harvest
comparison for 0009; the current volume is the unified thirteen-patch series
(`docs/CI.md`, "Current status: the unified DUET volume").

| driver | OpenDuetPkg FV | Clover `CloverEFI` FV | ours pre-0008 | ours 0008 | ours 0009+ |
|---|---|---|---|---|---|
| `MdeModulePkg/Bus/Pci/UhciDxe` | **yes** (1st USB driver) | **yes** (MdeModulePkg, 1st USB driver) | **yes** | **no** (removed) | **yes**, depex-gated |
| `MdeModulePkg/Bus/Pci/OhciDxe` | **no** | **yes** (`Drivers/OhciDxe`, Clover fork) | **no** (never was) | no | no (ICH7 has no OHCI) |
| `MdeModulePkg/Bus/Pci/EhciDxe` | **yes** (2nd) | **yes** (MdeModulePkg, 3rd after OHCI) | **yes** | **no** (removed) | **yes**, depex-gated |
| `MdeModulePkg/Bus/Usb/UsbBusDxe` | **yes** (stock, 3rd) | **yes** (`Drivers/UsbBusDxe`, Clover fork, 4th) | **yes** (stock) | **no** | **yes**, depex-gated |
| `MdeModulePkg/Bus/Usb/UsbMassStorageDxe` | **yes** (stock, 4th) | **yes** (stock, last USB driver) | **yes** (stock) | **no** | **yes**, depex-gated |
| `MdeModulePkg/Bus/Scsi/ScsiDiskDxe` | **yes** (IDE/AHCI stack) | **yes** (`Drivers/DVDDisk`, Clover fork) | **yes** | **no** (removed with ATA stack) | **no** (not needed for USB; the ATA stack stays out) |
| `MdeModulePkg/Universal/Disk/PartitionDxe` | **no**, uses `OpenCorePkg/Platform/OpenPartitionDxe` | **no**, uses `Drivers/PartitionDxe` (Clover fork) | **yes** (MdeModulePkg) | **yes** (MdeModulePkg) | **yes** (unchanged) |
| `MdeModulePkg/Bus/Usb/UsbKbDxe` | **no in the FV** (built by the DSC, not in the FDF) | **yes** (`Drivers/UsbKbDxe`, Clover fork) | **yes** (stock) | **no** | **yes**, depex-gated |

### 2.2 Init order (FV order = discovery order; real binding order follows driver binding)

**OpenDuetPkg's normal FV** (`OpenDuetPkg.fdf`, top to bottom):
`SataControllerDxe` → `AtaAtapiPassThru` → `AtaBusDxe` → `ScsiBusDxe` →
`ScsiDiskDxe` → **`UhciDxe` → `EhciDxe` → `UsbBusDxe` →
`UsbMassStorageDxe`** → (core/console/PCI/ACPI drivers around them).  It has
no OHCI, and no USB keyboard in the FV.

**Clover's FV** (`Clover.fdf` as pinned, storage half):
`SataControllerDxe` → `AtaAtapiPassThru` → `AtaBusDxe` → `ScsiBusDxe` →
`ScsiDiskDxe`/DVD → `NvmExpressDxe` → **`UhciDxe` → `EhciDxe` → `OhciDxe` →
`XhciDxe` → `UsbBusDxe` → `UsbKbDxe` → `UsbMouseDxe` → `UsbMassStorageDxe`**
→ ISA → `DiskIoDxe` → `PartitionDxe` → FAT.

**Ours (0008, what shipped):** no host controller, no USB bus/mass storage, no
USB keyboard; `Int13BlockIoDxe` is the only block producer, followed by
`DiskIoDxe` → `PartitionDxe` → `Fat`.

**Ours (0009):** the five native drivers are back at the position they had
before 0008 (after `VgaClassDxe`, before ISA/DiskIo): `UhciDxe` → `EhciDxe` →
`UsbBusDxe` → `UsbKbDxe` → `UsbMassStorageDxe`.  Their `[Depex]` now names
`gSse42HvUsbNativePolicyProtocolGuid`, so the DXE Core leaves them
**undispatched** at boot.

### 2.3 The two concrete answers

* **`UhciDxe` was in our FV before patch 0008, and patch 0008 removed it.**
  From `0008` until this branch, the FV had no UHCI driver at all.  The
  `0008` patch's own text says so: "the native USB host controllers
  (UHCI/EHCI), USB bus/mass-storage and USB keyboard drivers ... are
  deliberately absent".
* **`OhciDxe` was never in our FV.**  Stock `DuetPkg.fdf` in
  `edk2-stable201808` does not list it, and neither does ours.  That is not a
  defect for ICH7 (UHCI+EHCI only).  It only matters for Bochs test images
  attached as OHCI.
* A missing UHCI next to a present EHCI is indeed a complete explanation for
  "no USB volume on ICH7": `EhcInitHC()` sets `CONFIGFLAG.RouteAllPorts` to 1
  unconditionally (`EhciReg.c`, "4. Set all ports routing to EHC" →
  `EhcSetOpRegBit (... CONFIGFLAG_ROUTE_EHC)`), which routes **every** root
  port to EHCI.  EHCI cannot speak low/full speed.  A keyboard or a USB 1.1
  stick on a UHCI port then disappears from the firmware's view.

## 3. The ownership handoff

### 3.1 What the register bits are

* **EHCI `USBLEGSUP`** is the 32-bit PCI-config register at
  `HCCPARAMS[15:8]` (the EHCI extended-capabilities pointer, typically
  `0x60` on ICH7).  `BIT16` = **BIOS_Owned** semaphore, `BIT24` = **OS_Owned**
  semaphore.  `USBLEGCTLSTS` at `USBLEGSUP+4` is the SMI enable/status
  register; its low 16 bits are the write-clean SMI enables.
* **UHCI `USB_LEGKEY`** is the 16-bit PCI-config register at **`0xC0`**.
  `BIT15` is the legacy-support enable ("BIOS owns the emulation"); writing 0
  disables the emulation and releases the controller's legacy state.

### 3.2 Clover: `FixOwnership()` (`rEFIt_UEFI/Platform/usbfix.cpp`, verified at the pinned revision)

Clover runs it from `rEFIt_UEFI/Platform/Events.cpp` when
`Devices/USB/FixOwnership` is true (the config sample defaults it to true).
It enumerates every `EFI_PCI_IO_PROTOCOL` handle and switches on the USB
programming interface:

**EHCI branch** — exact order:
1. read `HCCPARAMS` via BAR0 offset 8; `ExtendCap = (HCCPARAMS >> 8) & 0xFF`;
2. read `USBLEGCTLSTS` (`ExtendCap+4`) and write `value & 0xFFFF0000` — disable
   all legacy SMI sources;
3. if `USBLEGSUP.OS_Owned` is already set (stale claim), write **byte**
   `ExtendCap+3 = 0` and poll up to 40×500 µs for `OS_Owned` to drop;
4. read `USBLEGSUP`, OR in `BIT24`, write it back; poll up to 40×500 µs for
   `(USBLEGSUP & 0x01010000) == 0x01000000` (OS owned, BIOS released);
5. if `BIOS_Owned` is still set: write **byte** `ExtendCap+2 = 0` (the EHCI
   "hard reset" force-clear), poll again, then disable the SMI sources again;
6. if it still will not clear, return `EFI_NOT_FOUND` (Clover's comment: "why?
   :)") and continue.

**UHCI branch** — exact order:
1. read BAR4 (`config 0x20`), compute the I/O base;
2. write `0x8F00` to `config 0xC0` (`USB_LEGKEY`: legacy-support enable plus
   the SMI-on-IRQ/halt bits);
3. `IoWrite16(base+0, 0x0002)` — USBCMD host-controller reset; stall 500 µs;
4. `IoWrite16(base+4, 0)` — clear USBSTS; stall 500 µs; `IoWrite16(base, 0)`
   — stop the controller.

**OHCI** is commented out in Clover's code (it reads `HcControl` but the case
is disabled), and **XHCI** only for Intel vendors.

Clover is a **UEFI application** (`CloverX64.efi` loaded after the firmware
volume booted): it calls this *after* DUET is already up, which is the same
point in the boot the menu's `[U]` action occupies.

### 3.3 OpenDuetPkg

OpenDuetPkg does **not** carry a `FixOwnership` equivalent.  It uses stock
`MdeModulePkg` `EhciDxe`/`UhciDxe` and sets
`gEfiMdeModulePkgTokenSpaceGuid.PcdTurnOffUsbLegacySupport|TRUE` in
`OpenDuetPkg.dsc`.  That PCD makes the stock drivers perform their
UEFI-over-Legacy (UoL) handoff when they bind:

* `EhcClearLegacySupport()` (`MdeModulePkg/Bus/Pci/EhciDxe/EhciReg.c`):
  reads `USBLEGSUP`, sets `BIT24`, polls up to 20 ms for
  `(value & 0x01010000) == 0x01000000`.  **No SMI disable, no force-clear, no
  failure return.**  It then resets/initialises the controller regardless, and
  `EhcInitHC()` sets `CONFIGFLAG` to route all ports to EHCI.
* `UhciTurnOffUsbEmulation()` (`UhciReg.c`): one 16-bit write of `0` to
  config `0xC0`.

So OpenDuetPkg's handoff is the *weaker* of the two: it relies on the BIOS's
SMM releasing the semaphore when it sees `OS_Owned`.  It has no fallback if
the SMM ignores the write, and it still sets `CONFIGFLAG` even when the
semaphore never cleared.

### 3.4 Ours: what the current build does

* `origin/master` (`0008`): **nothing.**  There is no UHCI/EHCI driver in the
  FV, so no ownership handoff runs at startup; the BIOS keeps the controllers
  and serves INT 13h.  That is why the board's INT 13h path worked.
* pre-`0008`: the PCD was **not** removed by patch 0005 (patch 0005 kept
  `PcdTurnOffUsbLegacySupport|TRUE`; the removal came with patch 0008, see
  `0008-...patch` line 61), so the stock, weak Ehci handoff ran, then
  `CONFIGFLAG` was set.  UHCI's `UhciTurnOffUsbEmulation` also ran.  In other
  words the old image did take ownership, weakly.  The `hw/duet/README.md`
  note that "the PCD that did it ... is gone with its only consumers" is
  correct for the current tree but the ordering is: consumers removed first
  (0008), PCD line removed in the same patch.
* this branch (`0009`): the PCD is re-added as TRUE, and the EHCI handoff is
  replaced by the Clover-grade sequence above with one extra rule —
  **fail closed**: if `BIOS_Owned` survives the force-clear, the driver does
  not reset the controller, does not set `CONFIGFLAG`, uninstalls its
  `USB2_HC` protocol and fails the binding.  A native attempt that cannot
  take the controller leaves it to the BIOS instead of breaking INT 13h
  without gaining a working controller.
* The drivers only dispatch when the menu installs
  `gSse42HvUsbNativePolicyProtocolGuid` and calls `gDS->Dispatch()`
  (section 6), so **the handoff does not run at startup**.

## 4. The board-specific fixes: what OpenDuetPkg adds over stock DuetPkg

The task named `PciHostBridge` (DMA/32-bit aperture) and `LegacyRegion`.
Here is what the sources actually contain.

### 4.1 PciRootBridge / 32-bit DMA — already handled in stock DuetPkg

OpenDuetPkg does **not** use `MdeModulePkg/Bus/Pci/PciHostBridgeDxe`; it uses
a fork of DuetPkg's `PciRootBridgeNoEnumerationDxe`, renamed
`Legacy/BootPlatform/PciRootBridgeDxe`, plus
`PciBusNoEnumerationDxe`.  A whitespace-insensitive diff against
`edk2-stable201808` shows only these semantic changes:

* PCI-to-CardBus bridge support (BAR/range parsing for `PCI_TYPE02`);
* the VGA-enable P2P bridge no longer sets `EFI_PCI_ATTRIBUTE_VGA_PALETTE_IO`
  (marked `** CHANGE **`);
* option-ROM scanning (`ScanPciRootBridgeForRoms`) is removed;
* a `PciRootBridgeIoPciRead` return-value bug fix.

**None of them is a DMA/aperture fix.**  The below-4 GiB rule is in stock
DuetPkg and OpenCore kept it verbatim:

* `PciRootBridgeNoEnumerationDxe/DeviceIo.h`:
  `#define MAX_COMMON_BUFFER 0x00000000FFFFFFFF`;
* `DeviceIoAllocateBuffer()` turns `AllocateAnyPages` (and an
  `AllocateMaxAddress` above 4 GiB) into `AllocateMaxAddress` with
  `HostAddress = MAX_COMMON_BUFFER`.  Every `PciIo->AllocateBuffer()` — which
  is what UHCI `UhciAllocateDev()` uses for the frame list and transfer
  descriptors, and EhciDxe uses for QHs/qTDs — therefore lands below 4 GiB on
  a 4 GiB board.
* `PcatRootBridgeIoMap()` bounces any DMA buffer that would cross 4 GiB into a
  `AllocateMaxAddress` buffer below 4 GiB (and returns
  `EFI_UNSUPPORTED` for a common-buffer `Map`, which is why `AllocateBuffer`
  is the allocated path for controller memory).

So the 4 GiB UHCI TD constraint the task asked about is **already satisfied by
our tree**, by inheritance from Intel's DuetPkg; this branch changes nothing
there.  What *did* matter was that the old image had no UHCI driver at all.

### 4.2 LegacyRegion2Dxe — not on the USB path

OpenDuetPkg ships `Legacy/BootPlatform/LegacyRegion2Dxe` (a PAM/chipset
programmer for the `0xC0000-0xFFFFF` option-ROM window).  Our FV has never
contained a `LegacyRegion2` driver.  It is *not* required for USB: our
`DuetPkg/BiosVideoThunkDxe/BiosVideo.inf` depends on
`PciIo`/`VgaMiniPort`/`8259`/EDID, not on `EFI_LEGACY_REGION2_PROTOCOL`, and
patch 0007's VGA-BIOS thunk is what fixed the PCI-VGA board.  If a future
board cannot open the VGA ROM window, OpenDuetPkg's `LegacyRegion2Dxe` is the
maintained implementation to port; it is not part of this USB change.

### 4.3 Other OpenDuetPkg differences that are worth knowing (not ported)

| area | OpenDuetPkg | our DUET | why we did not port |
|---|---|---|---|
| variables | `PcdEmuVariableNvModeEnable=TRUE`, `MdeModulePkg` `VariableRuntimeDxe` + `OcVariableRuntimeLib` | file-backed `DuetPkg/FSVariable` + our real-writeback patch 0001 | ours already persists `\EFIVAR.BIN` (proved in Bochs; the board run is board-observed); swapping the variable driver is risk with no USB benefit |
| loader | `OpenCorePkg/Legacy/BootPlatform/EfiLdr` | `DuetPkg/EfiLdr` | ours boots the board; OpenCore's loader is tied to its own DXE core/HOB layout |
| PCI bus | `PciBusNoEnumerationDxe` fork, CardBus/option-ROM changes | stock `PciBusNoEnumerationDxe` | no cardbus on the target; option ROM scan is not USB |
| partition | `OpenPartitionDxe` | `MdeModulePkg/PartitionDxe` | ours mounts the boot volume; OpenCore's fork is Apple-partition focused |
| keyboard | **no PS/2, no USB keyboard in the FV** (both commented out; `OpenUsbKbDxe` only as an optional binary) | PS/2 + ISA serial + TerminalDxe, and (0009) a gated `UsbKbDxe` | OpenCore gets input from its own `OpenUsbKbDxe` inside the OpenCore picker; a bare DUET menu needs a keyboard in the FV |
| OHCI/XHCI | no OHCI, no XHCI | none | ICH7 has neither |

## 5. What was ported

### 5.1 `hw/duet/patches/0009-duetpkg-usb-native-on-request.patch`

Applies after `0008`; verified to apply to a clean `edk2-stable201808` + 0001-0008
(CRLF-faithful, section 9).

| change | provenance |
|---|---|
| `DuetPkg/DuetPkgX64.dsc` / `.fdf`: re-add `UhciDxe`, `EhciDxe`, `UsbBusDxe`, `UsbKbDxe`, `UsbMassStorageDxe`, in that FV order | the pre-0008 manifest (stock DuetPkg order) and OpenDuetPkg's order; gating is ours |
| `PcdTurnOffUsbLegacySupport|TRUE` restored | OpenDuetPkg.dsc line 257 (same PCD, same value) |
| five `[Depex] gSse42HvUsbNativePolicyProtocolGuid` sections + `DuetPkg/DuetPkg.dec` in `[Packages]` | ours; the protocol is the on-request gate |
| new `DuetPkg/Include/Protocol/Sse42HvUsbPolicy.h` and the DEC GUID | ours |
| `MdeModulePkg/Bus/Pci/EhciDxe/EhciReg.c`: `EhcClearLegacySupport()` rewritten to the Clover sequence (SMI disable, stale-OS clear, OS claim, wait, force-clear, SMI disable again) and now returns `EFI_STATUS` | **Clover `rEFIt_UEFI/Platform/usbfix.cpp` EHCI branch (f9e97c8)**, plus OpenDuetPkg's use of the stock function as the call site |
| `EhciReg.h` prototype; `Ehci.c` fails the binding when the handoff is refused (no reset, no `CONFIGFLAG`) | ours (the fail-closed rule) |
| UHCI handoff left as stock `UhciTurnOffUsbEmulation()` (write 0 to `0xC0`) | OpenDuetPkg UoL path; Clover's `0x8F00`+reset is a superset, but the stock write plus `UhciReset()` later in binding start already resets the controller, and it is the maintained EDK II path |

Deliberately **not** ported: OhciDxe (no OHCI on ICH7), Clover's
`UsbBusDxe`/`UsbKbDxe`/`PartitionDxe` forks (they add enumeration robustness
and Apple specifics, but the stock EDK II drivers are the maintained baseline
and the Bochs proof uses them), XHCI, and the ATA/SCSI stack (patch 0008's
decision — INT 13h remains the disk path).

### 5.2 The boot manager (`hw/release/bootmenu`)

| change | file |
|---|---|
| read-only USB controller probe for `[D]`: vendor/device, bus/dev/fn, BAR, EHCI `USBLEGSUP`+`USBLEGCTLSTS`, UHCI `USB_LEGKEY`, BIOS/OS owned decode | `Sse42HvUsbProbe.c/.h` (new), called from `Sse42HvBootMenu.c` `DiagAddUsbProbe()` |
| `[U]` one-way-door action with a confirmation screen and an explicit "reboot is the recovery" message | `Sse42HvBootMenu.c` `ConfirmUsbNative()`, `UsbNativeClaimAndRescan()`, key handler |
| claim path: install the policy protocol, `gDS->Dispatch()`, connect every USB host controller twice, then `RescanDevicesAndVolumes()` + `EnumerateEntries()` + `DiagGatherMedia()` | `Sse42HvUsbProbe.c` `Sse42HvUsbNativeClaim()`, `Sse42HvBootMenu.c` |
| test-only `SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` build hook (no keyboard; run the same path and halt) | `Sse42HvBootMenu.c` |

`[D]` now ends with a page like:

```
USB CONTROLLERS - PCI config reads only, nothing bound
  0 8086:27cc EHCI 00:1d.7 bar=0xe04c0000
      USBLEGSUP@0x60=0x00010000 BIOS-owned=1 OS-owned=0
      USBLEGCTLSTS=0x00000000 SMI-enables=0x0000
  1 8086:27cb UHCI 00:1d.0 bar=0x0000c800
      USBLEGKEY@0xC0=0x8f00 legacy-support=1
  [U] claims these for the native stack; that stops INT13 USB until reboot
```

(Format from the code; the values shown are an example of an SMM-owned
controller, not a board measurement.)

## 6. The startup question — answer

**Nothing in the current tree binds a USB host controller at startup.**

* `origin/master` (`0008`): no UHCI/EHCI/OHCI/XHCI driver in the FV
  (`DuetPkg.fdf`), no `UsbBus`, no `UsbMassStorage`, no `UsbKb`.  There is
  nothing that could bind.
* this branch (`0009`): the five drivers are back in the FV but their
  `[Depex]` is `gSse42HvUsbNativePolicyProtocolGuid`.  DXE Core evaluates
  depex at dispatch; the protocol does not exist at boot, so they stay in the
  dependent list.  The boot manager installs it only on `[U]` and then calls
  `gDS->Dispatch()`; the DXE dispatcher re-evaluates the dependent list and
  starts them (the `CoreDispatcher` loop in
  `MdeModulePkg/Core/Dxe/Dispatcher/Dispatcher.c` scans `mDiscoveredList` and
  evaluates depex on every call, so a later `Dispatch()` does exactly what is
  needed).
* the read-only `[D]` probe does not bind anything; it reads PCI config and
  the EHCI capability register.

So the old "no volume" cannot be explained by a startup USB bind in the
current image; it was explained by the INT 13h per-drive probe in
`INT13_BOARD_PROBE.md` (the board did read its own volume; the empty table was
the self-only verdict).

## 7. The native-on-request behaviour, and failure

Sequence on `[U]` → `[Y]`:

1. `Sse42HvUsbNativeClaim()` counts USB controllers (class `0C03xx`) through
   `PciIo`.  None → `EFI_NOT_FOUND`, the menu says *"Native USB: no USB host
   controller on PCI - nothing to claim."* and nothing is touched.
2. installs the policy protocol; `gDS->Dispatch()` starts the five gated
   drivers; `ConnectController(..., recursive=TRUE)` is called on every USB
   host controller, twice (host controllers first, bus/mass-storage second).
   Because the host-controller bind creates its `UsbIo` children *during* that
   call, the claim then runs `Sse42HvUsbConnectUntilStable()`: it re-walks the
   `UsbIo` handles and the whole handle database until a pass adds no handle
   (bounded at 8 passes; `EFI_TIMEOUT` with the counts is the named failure).
   That is what offers the new `UsbIo` handles to `UsbMassStorageDxe`, and the
   `BlockIo`/partition/`SimpleFileSystem` children to their drivers.
3. `RescanDevicesAndVolumes()` connects all handles and remounts every volume;
   `EnumerateEntries()` rebuilds the boot list; `DiagGatherMedia()` refreshes
   the `[D]` counters.
4. **if the block handle count or the opened-volume count is still zero**, the
   menu logs and shows:

   > `Native USB found no volume. REBOOT to restore the BIOS USB emulation.`

   and the COM1 line says the same with the before/after counters:
   `USB native FAILED - the native stack published no volume; the BIOS USB
   emulation is gone for this boot - REBOOT to restore it`.
5. on success: `USB native OK - native mass storage published N block(s),
   M volume(s)` and the status line *"Native USB active: M volume(s); BIOS USB
   emulation OFF for this boot."*

There is **no runtime undo** and the menu does not pretend there is.  The
recovery is a reboot (POST re-runs and the SMM re-establishes the emulation).
This is the property the action is designed around: a reboot-reversible
one-way door, opened by a person.

## 8. The keyboard risk

Taking EHCI ownership stops the BIOS's PS/2 emulation that sits behind USB
legacy support.  On a board whose only keyboard is USB, the menu then has no
input:

* our `[U]` flow dispatches `UsbKbDxe` in the same `gDS->Dispatch()` as the
  host controllers, so a USB keyboard on a controller the native stack binds
  becomes input again (it creates `SimpleTextIn`/`SimpleTextInEx`, which
  `ConSplitter` picks up);
* if the keyboard is on UHCI and only EHCI is claimed (a future split policy),
  the UHCI `LEGKEY` can be left set so the BIOS keeps emulating the keyboard
  while EHCI is native.  This branch does **not** implement that split; it
  claims both, which is why `UsbKbDxe` is in the gated set;
* PS/2 remains in the FV (`Ps2KeyboardDxe`), and so does the ISA serial path
  (`IsaAcpiDxe` + `IsaBusDxe` + `IsaSerialDxe`) with `TerminalDxe`.  The
  target board is documented as having **no serial ports** in `V57_HW_USB.md`,
  so on that specific board the serial net is only usable if a header/PCI
  serial card exists; it is a net on boards that have one, not a guarantee on
  every board.

Not measured here: the Bochs runs below stop at the mass-storage bind, before a
USB keyboard is reached, and the menu itself was not rebuilt into a PE on this
host (section 9.3).  The mitigation is therefore structural, not proven: the
gated set includes `UsbKbDxe`, PS/2 and the ISA serial/Terminal path stay in
the FV, and the target board is documented as having **no serial ports**
(`V57_HW_USB.md`) - so on that specific board the serial net only exists if a
header or a PCI serial card is present.  A board whose only keyboard is USB
must be tested with `[U]` at hand.

## 9. Measurements

### 9.1 Build and static proof

| item | value |
|---|---|
| nine-patch series applies to clean `edk2-stable201808` | **yes**, `git -c core.autocrlf=false apply -p1` for 0001-0009, no rejects |
| DUET FV rebuild with `build_fv_ci.ps1` (VS2019 14.29, Python 2.7.18, NASM 3.02) | **succeeds**; FV SHA256 `90EC6656FB90CC0976859DFFF88FF3A2E548F5D2488FA345DBE0E45A218E19AA` (917,504 B), `Efildr20` `697DF75033DA2BA94D3ED6B4EB2808BA5715377F2501E39CBEB116C9AC6483EB` (483,328 B), `Efildr20Pure` `1A4981F48D901BEC6DFAEE66D22794A1C02332000C5A3EDBD94709545BF704C9` (427,525 B) |
| FV reproducibility (the contracted artifact) | **proved twice**: clean builds in two different trees produced `90EC6656...` and a byte-identical `DUETEFIMAINFV.z` (331,155 B). The loader is **not** byte-reproducible: `DxeMain.z` differed (59,400 vs 59,334 B, a PE build timestamp), so `Efildr20` differed even though the FV payload was the same |
| policy GUID occurrences in the FV | **5** (one DXE_DEPEX section per gated driver) |
| FFS order in the FV (USB part) | `UhciDxe` (0xA4B48) → `EhciDxe` (0xA8C58) → `UsbBusDxe` (0xAD9E8) → `UsbKbDxe` (0xB28F8) → `UsbMassStorageDxe` (0xB6548) |
| provenance check of the workspace OpenCorePkg/Clover sources | six OpenCore files and Clover `usbfix.cpp` byte-identical to the pinned commits; Clover `Clover.fdf/.dsc` differ (older snapshot), so the manifest was re-read from the pinned Clover revision |

### 9.2 What Bochs measured, and what it did not

The native drivers were exercised in this workspace by a **parallel
diagnostic firmware** (`G:\dsh-usbnative`, a separate test FV built for this
same investigation; not part of this branch) whose screen samples the USB
protocol state:

* **UHCI, full-speed BOT disk** (`usb_uhci port2=disk ... speed:full
  proto:bbb`): `CTRL=1 bound=1 connected-ports=1`, `USBIO=1`, `BLOCKIO=1`,
  `SFS=0`, and the verdict `WORLD 5: UsbIo present, NO SimpleFileSystem
  volume` / `BOT 8/6/50 PRESENT but NO volume: driver Start/media/FAT
  failed`.  The controller binds and the mass-storage device is seen as
  `UsbIo`; `UsbMassStorageDxe` does not produce a usable, mountable volume.
* **EHCI, high-speed disk**: the controller binds (`CTRL=5 bound=5`) but
  `connected-ports=0`; this Bochs EHCI model does not report the port
  connection to the driver, so no device is enumerated at all.
* My own baseline boot of an existing image on the same Bochs UHCI disk
  produced Bochs's `[USBMSD] The first request after an initial reset must be
  the Device Descriptor request with a length equal to the max packet size`
  error - the emulated device rejected the USB stack's first control
  transfer.

The volume path is proved in Bochs through the `[U]` claim (section 9.4):
once the connect-until-stable loop runs, the mass-storage driver publishes the
volume on the UHCI model - a no-media LUN reports `512B` with `DiskIo` bound,
and a 100 MiB FAT32 stick mounts as `FAT32 "USBTARGET" 100MiB`.  The Bochs
EHCI model still reports no port connection and the USB BOT model stalls the
deep rescan, so the volume proof is on the UHCI model.  The diagnostic
`WORLD 5` above is the no-menu volume, which never runs the `[U]` action.

#### The `[USBMSD]` line is a warning, not the failure

The raw log line
`[USBMSD] The first request after an initial reset must be the Device Descriptor request...`
comes from `iodev/usb/usb_common.cc:381-403`, not from `usb_msd.cc`'s BOT
state machine.  It is a `BX_INFO` printed when the first SETUP after a port
reset is not `GET_DESCRIPTOR(Device)` with `wLength` equal to the endpoint-0
max packet size; the code then sets `d.first8 = 1` and **handles the request
normally**.  It does not stall, fail or reorder anything.  The same block calls
the sequence it recommends "non-USB compliant" - the canonical USB 2.0
enumeration uses `GET_DESCRIPTOR` first, while EDK2 201808 sends `SET_ADDRESS`
first (`UsbEnumer.c:789`, then `UsbDesc.c:539` requests only 8 bytes).  Upstream
EDK2 later reordered that for real Innostor sticks (edk2-devel patch
*MdeModulePkg/UsbBusDxe: some USB PenDisk fails enumeration*), so the order is
worth fixing for real hardware, but the Bochs message is not what removes the
volume.

An instrumented rebuild of the shipped platform (five USB drivers `[Depex]`
stripped, `IoWrite8(0xE9)` markers) measured what actually happens in Bochs
with a full-speed BOT disk on UHCI:

* `UsbMassStorageDxe`'s entry point runs (`ENTRY=00`);
* `USBMassDriverBindingSupported` is called repeatedly but every call ends at
  `OpenProtocol(gEfiUsbIoProtocolGuid)` with `EFI_UNSUPPORTED` (`SUP1=03`);
* the mass-storage driver is never offered the `UsbIo` interface, no
  `ConnectController` on that interface is reached (`CN` markers absent), and
  **no BOT command is ever sent** (no CBW/CSW, no `usb_msd` debug traffic);
* the platform reaches BDS (`WELCOME TO EFI WORLD!`) and INT 13h serves the ATA
  disk, so the boot itself is healthy.

The plumbing gap is ours: `BdsLibConnectAllEfi()` snapshots the handle database
once and `gBS->ConnectController(..., recursive=TRUE)` on the host controller
creates the `UsbIo` child handles *after* that snapshot; the repeat loop in
`BdsLibConnectAllDriversToAllControllers()` only repeats when `gDS->Dispatch()`
dispatches a new driver, so a platform whose drivers are already dispatched
never offers the new `UsbIo` handles to `UsbMassStorageDxe`.  `UsbBusDxe`'s own
`UsbConnectDriver()` would connect them, but only through
`UsbBusIsWantedUsbIO()`; in this boot it did not.  The boot menu's `[U]` path
does an explicit `ConnectController`/rescan *after* enumeration, which is why
the on-request path is still the right place to prove this - a plain boot with
no `[U]` has no reason to bind USB at all.  What the diag-WORLD-5 screen
measured was the no-menu diagnostic volume, not the `[U]` action.

Consequently: **no Bochs model patch is warranted for the reset-order line**.
The harness defect class here is the misleading `[USBMSD]` message (it states a
"must" that neither the spec nor the model enforces); the functional gap is the
post-enumeration connect path, which `[U]` exercises and the diagnostic volume
does not.

> **Correction, recorded so it is not re-derived.**  An earlier brief
> hypothesised that this emulated device *enforces* a reset order the USB spec
> does not require.  The code says the opposite, and that hypothesis is **wrong**:
> `usb_common.cc` prints the `[USBMSD]` line as a `BX_INFO` **warning**, sets
> `d.first8` and then handles the request normally; it never stalls, fails or
> reorders anything.  The model was exonerated by reading it, not by patching
> it.  **Do not add a Bochs patch for this line.**

#### The connect ordering fix: connect until the handle set is stable

The gap above is fixed in the only path that asks for native USB.  After
the five drivers are dispatched and the host controller has been connected,
`Sse42HvUsbConnectUntilStable()` (`Sse42HvUsbProbe.c`, called from
`Sse42HvUsbNativeClaim()`) walks the `UsbIo` handles, then the whole handle
database, and repeats until a whole pass adds no handle.  That is what offers
`UsbMassStorageDxe` the `UsbIo` children the host-controller bind created, and
what then lets `DiskIo`/`Partition`/`Fat` bind the `BlockIo` and partition
children the previous pass created.  The loop is bounded at
`SSE42HV_USB_CONNECT_MAX_PASSES` (8); a bound hit is a named failure
(`EFI_TIMEOUT`) logged with the pass and handle counts, never a spin:

```
SSE42HV-BOOTMENU: USB connect-until-stable ok passes=3 usbio=1 blockio=2
```

Nothing binds at boot with the shipped FV: the five drivers stay
`[Depex]`-gated on `gSse42HvUsbNativePolicyProtocolGuid`, so no `UsbIo` handle
exists until `[U]` installs it.  A built-to-measure firmware volume with those
five `[Depex]` sections stripped is used to exercise the same loop without a
keyboard (the `SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` test build).

#### Why the boot menu did not start: the menu, not the firmware volume

The boot menu's real-mode thunk had a NULL `RealModeState` pointer.  The failing
boot reached `WELCOME TO EFI WORLD!`, loaded the menu, printed `begin`, the
config lines, `font KAT passed`, `layout KAT passed`, and then reset; the Bochs
log ends with:

```
read_virtual_checks(): read beyond limit
CPU is in real mode
SS:f000 ... EIP=00000003 ... F053
exception(): 3rd (12) exception with no resolution, shutdown status is 00h, resetting
```

A real-mode triple fault in the live INT 13h probe, between the layout KAT and
the `int13 probe done` line.

**Root cause.**  The probe's `THUNK_CONTEXT.RealModeState` pointer was never
initialised: `AsmPrepareThunk16()` leaves it NULL, and `AsmThunk16()` then reads
the register set from address 0, so it enters real mode with `CS:EIP = 0000:0000`
and executes the interrupt vector table.  `volumes/int13-board-probe` carries
the fix (`mThunk.RealModeState = &mRealModeState;`) plus the follow-ups (never
read a floppy-type drive, no AH=08h when EDD already answered, the driver's
exact one-page thunk layout), and the boot-menu branch includes them.

**The firmware volume is exonerated; the bisect.**  The same release image was
booted with only `EFILDR20` replaced:

| firmware volume | size / blocks | menu | result |
|---|---|---|---|
| `0009`, `90EC6656...` | 917,504 B / 14 | branch menu (probe unfixed) | reset loop at the probe, no `int13 probe done` |
| nine-patch master, `585DFC37...` | 851,968 B / 13 | branch menu (probe unfixed) | **identical** reset loop |
| `0009`, `90EC6656...` | 917,504 B / 14 | menu with the probe fixes | completes: `int13 probe done=1`, `driver ACTIVE`, `entries=0`, `no bootable media - the timeout expired` |

So none of the candidates (the five depex-gated drivers, the depex sections,
`DuetPkg.dec`, the extra 64 KiB block, the tighter loader envelope) is involved:
the crash happens in the menu's real-mode thunk, before any USB code runs, and
the master FV with a different block count and driver set fails identically.
The new FV is unchanged (`90EC6656...`) and boots once the menu carries the
probe fix.  The bootstrap block is the menu, not the volume.

### 9.3 Build status of the two deliverables

* **DUET FV with `0009`: built.**  Hash and contents in 9.1 (5 policy-GUID
  depex sections, one per gated driver; FFS order `UhciDxe` -> `EhciDxe` ->
  `UsbBusDxe` -> `UsbKbDxe` -> `UsbMassStorageDxe`).
* **Boot-menu `[D]`/`[U]` changes: compile-clean and booted.**
  The menu builds with `tools/build_bootmenu_local.ps1` against the local
  `edkenv` EDK II tree and boots in Bochs: `begin`, both KATs, `int13 probe
  done=1`, `driver ACTIVE`, `entries=0` and `no bootable media - the timeout
  expired`.  The shipped menu runs the `[U]` action and its
  connect-until-stable loop; the `SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` test
  build exercises the same loop without a keyboard (see section 9.2).


### 9.4 The native USB path today: the board result, the BlockSize fix and open items

**The board result.** On the target board (P5G41T-M LX, G41 + ICH7) `[U]`
mounts the USB stick: the volume is listed after the claim, and a WinPE 25H2
stick swapped in is enumerated (hot-plug) and lists its two bootable entries.
The earlier board run had produced two new block devices and no file system:

```
blk 11 -> 13              (two new BlockIo handles)
part unchanged, no SimpleFileSystem
```

That exposed the no-media `BlockSize=0` defect; the re-test after the fix is
the result above.  The board evidence is an operator report (`†`, no capture);
`[D]` before/after photos remain to be taken.

**The fix.** The mass-storage driver published a no-media LUN with
`BlockSize = 0` (`UsbBootReadCapacity16` pre-zeroes it; `UsbMassInitMedia`'s
no-media branch passed that state through).  `DiskIoDxe` sizes its shared
buffer as `64 * BlockSize`, so `AllocateAlignedPages(0)` returns NULL and
`DiskIo` never binds; `PartitionDxe` requires `EFI_DISK_IO_PROTOCOL` on the
same handle, so Partition and FAT cannot bind either.  The driver now publishes
the class default while no capacity has been read (512 for direct access, 2048
for optical), publishes no-media LUNs as empty and refuses a short FAT BPB.

Bochs A/B (`docs/out/USBMASS_BLOCKSIZE_AB.md`): the pre-fix fixture publishes
`0B` / `dio=0`; the fixed build publishes `512B` / `dio=1` with `read: No
Media`, and a 100 MiB FAT32 stick mounts through the native claim
(`FAT32 "USBTARGET" 100MiB`, 104,857,600 B, `DiskIo=5 Partition=2`).

**Still open.**

* **Board boot to an OS.**  The entry selected from the native USB stick shows
  the Windows logo and then hangs - the frozen-logo symptom
  (`docs/HARDWARE_RUN.md` §4.1); the menu reports the hypervisor active.
  A UEFI memtest86 stick launched through the menu (hypervisor active) booted
  normally; whether it called `ExitBootServices` and so fired the deferred
  `VMLAUNCH` depends on the image (`docs/HARDWARE_RUN.md` §4.1).  No completed
  OS boot.
* **Recovery after `[U]`** (a reboot restoring the BIOS INT 13h view) has no
  test: no rig does `[U]` then reboot and asserts the volume is back, and no
  board result exists.  `[U]` stays a one-way door for the boot.
* **The slow enumeration on the board** (`docs/HARDWARE_RUN.md` §4.7): the
  menu blocks for tens of seconds and ignores keys while it scans.
* **UAS** (interface protocol `0x62`) is unsupported: the 201808
  `UsbMassStorageDxe` handles BOT (`0x50`) and CBI only, so a UAS stick binds
  no volume (`docs/USB_DIAG_BOARD.md`, "Is UAS support feasible here?").
* **Bochs EHCI** reports no port connection, so the volume proof is on the
  UHCI model only.

## 10. BIOS settings to test the SMM hypothesis cheaply

Toggle one at a time, cold boot each time, and watch the `[D]` USB page
before and after:

1. **Legacy USB Support** (`Enabled` ↔ `Disabled`).  Disabled means the SMM
   handler should not claim the controllers at all; `USBLEGSUP.BIOS-owned`
   should read 0 and `USB_LEGKEY` bit 15 should be 0.  If native USB then
   enumerates with no handoff, the failure was the SMM ownership.
2. **EHCI Hand-off** (`Enabled` ↔ `Disabled`).  The BIOS's EHCI ownership
   release is tied to this on many AMI/Award boards.  Disabled is the setting
   that most often leaves `BIOS_Owned` set forever.
3. **Port 60/64 Emulation** (`Enabled` ↔ `Disabled`).  This is the SMM
   keyboard/mouse emulation itself; disabling it tests whether the SMM trap is
   what interferes, at the cost of DOS/legacy input.
4. **IOMMU / VT-d** (`Disabled` for this test).  A translated DMA domain can
   reject the below-4 GiB buffers the USB stack hands the controller; disable
   it and re-test before blaming the driver.
5. If the board has **USB 2.0 Controller Mode** (`HiSpeed` ↔ `FullSpeed`),
   set `FullSpeed` once: it moves the stick to UHCI, which isolates an
   EHCI-only failure from a UHCI-only one.

## 11. The staged plan to remove INT 13h

1. **current (`0009`)**: default boot is unchanged — INT 13h is the
   only block producer at startup; native USB is present, gated, and reachable
   only through `[U]` with a confirmation and a reboot-is-recovery message.
2. **board-proven native**: after `[U]` has enumerated the stick on the user's
   board, make `[U]` the remembered default (a config key) so the menu boots
   native on the next start.  INT 13h is still in the FV and still works until
   the claim.
3. **native-first FV**: remove `Int13BlockIoDxe` from `DuetPkg.fdf`/`DSC`
   (one-line manifest change, the commit that flips the default) only after
   step 2 has been seen on the board.  At that point the boot manager itself
   must be reachable without INT 13h — the FV-embedded application path or a
   native ATA/SCSI stack has to be added first, which is why this step is a
   separate, later commit.
4. **delete the INT 13h fallback code** only after step 3 has booted the board
   several times.

The one-line nature of step 3 is the point: INT 13h stays the working path
until the native path is proven, and turning it off is a reviewable manifest
change, not a rewrite.

## 12. Cautions

* The `0009` FV adds 64 KiB to the volume (917,504 B vs 851,968 B); the
  loader stays 483,328 B because PostBuild compresses the FV.  The release
  landing commit rebuilds and repins the blob: FV `90EC6656...` (the CI
  contract), `Efildr20` `697DF750...` and `Efildr20Pure` `1A4981F4...`, with
  the matching `hw/blobs/SHA256SUMS`, `hw/blobs/duet/fv/*`,
  `build_fv_ci.ps1`'s default and the `duet-fv` job's nine-patch count.  The
  loader is not byte-reproducible (`DxeMain.efi`'s PE timestamp changes
  `DxeMain.z`); the FV inside it is.
* No build gate is touched: `0009` only changes DUET platform files and the
  boot menu.
* No ROM and no credential is committed.  The new files are source and one
  patch.

## History notes

### Provenance moved out of the body

* 2026-12-11: the board's `[U]` result (`blk 11 -> 13`, no `SimpleFileSystem`)
  exposed the no-media `BlockSize=0` defect; fixed in `2a56b09` and `3ba9799`
  (Bochs A/B in `docs/out/USBMASS_BLOCKSIZE_AB.md`).
* 2026-12-23: the board re-test after the fix: `[U]` mounts the stick - the
  volume is listed, a WinPE 25H2 stick swapped in enumerates and lists its two
  bootable entries; the selected entry shows the Windows logo and then hangs.
  A UEFI memtest86 stick booted through the menu with the hypervisor active
  (whether it calls `ExitBootServices` is not recorded).  Operator report
  (`†`).
* 2026-12-09: the harvest was made on branch `feat/usb-native-harvest`, based on
  `volumes/int13-board-probe` at `309e0a8`.
* Pinned source revisions at harvest: OpenCorePkg
  `1a97812d7572739c64f9b0fb0c09763ce3d50746` (master at harvest),
  CloverBootloader `f9e97c85b001efae4015dcfbd9f52605de95aa28` (master at
  harvest), and our tree `edk2-stable201808` `cb5f4f45` +
  `hw/duet/patches/0001..0008`.  `usbfix.cpp` and the Clover manifest were
  verified at `f9e97c8`.
* The boot-menu branch had merged the INT 13h probe at `309e0a8`, before the
  fix.  `volumes/int13-board-probe` carries it as `752023c`
  (`mThunk.RealModeState = &mRealModeState;`) plus the follow-ups
  `0a75c47`/`69dc27b`/`e8a6e7a`; merging that branch (`9353e51`) into
  `feat/usb-native-harvest` is the boot-menu fix.
* 2026-12-09: the `[USBMSD]` line was identified as a warning, not the failure;
  the connect-until-stable ordering fix was made; the boot-menu `[D]`/`[U]`
  changes were compile-clean and booted.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-memtest-note | Memtest86 booted through the menu with the hypervisor active; the `ExitBootServices` caveat recorded. |
| 2026-12-23 | docs/board-native-usb-result | Board re-test after the `BlockSize=0` fix: `[U]` mounts the stick, a WinPE 25H2 stick swapped in lists its two bootable entries, the selected entry reaches the Windows logo and hangs; the slow enumeration is recorded. |
| 2026-12-22 | docs/usb-native-current | Status brought current: current thirteen-patch volume and shipped `[U]` path, Bochs volume proof and the board `[U]` result + `BlockSize=0` fix (section 9.4), board re-test pending. |
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | c1899dc | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
