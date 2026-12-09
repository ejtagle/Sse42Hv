# DUET: our edk2 changes, build recipe and image tooling

This directory preserves the work that turned the upstream **DUET** reference
firmware into the firmware that boots on the target board, plus the scripts
that build the bootable DUET USB image and the probe harnesses used on the
rigs.

Everything here is text or small files. The upstream EDK2 source tree, the
Visual Studio build environment, Microsoft WinPE payloads and the multi-hundred
megabyte images are **not** committed; see [`../../MANIFEST.md`](../../MANIFEST.md).

## Upstream base

| | |
|---|---|
| repository | <https://github.com/tianocore/edk2.git> |
| tag | `edk2-stable201808` |
| commit | `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea` |
| commit subject | `MdePkg Cper.h: Add generic error macros for ARM platform` |
| local clone used | `work\duet\edk2-201808` (776 MB, detached at the tag) |
| local state captured | 25 modified files + 21 new files, as the nine patches below |

Apply the patches to a clean checkout, in `series` order:

```bat
git clone https://github.com/tianocore/edk2.git edk2-201808
git -C edk2-201808 checkout cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea
for %p in (hw\duet\patches\000*.patch) do git -C edk2-201808 apply "%p"
```

The local clone had `core.autocrlf=true`; these are ordinary `git diff` patches
(not `git format-patch`), so `git apply` is the right tool.

**Line endings are load bearing, and the tree is CRLF everywhere.** The
`edk2-stable201808` objects for the `DuetPkg` / `IntelFrameworkModulePkg` files
these patches touch contain CRLF (`DuetPkg/FSVariable/FSVariable.c` is 67,033
bytes: 1,992 CRLF, 0 LF), so a checkout is CRLF on Windows *and* on Linux, with
`core.autocrlf` true or false; there is no LF tree to apply them to. The patches
match that: their `diff --git` / `index` / `---` / `+++` / `@@` headers are LF,
their context and removed lines are CRLF, and 450 of patch 0001's added lines
are CRLF as well. Two things follow:

* rewriting a patch to LF - a "tidy" `-replace "\r\n", "\n"` - turns every
  context line into a mismatch and `git apply` reports `patch does not apply`
  for every file. That is exactly how the first hosted `duet-fv` run
  (47939482899) failed its fetch/patch step, before any build ran;
* `core.autocrlf=true` hides that mismatch by normalising the CRLF base file to
  LF before comparing, but it rewrites the whole applied tree, so every apply
  must pass `-c core.autocrlf=false` (the same invocation `verify.yml` uses).

The patch series was checked against a clean `cb5f4f45` worktree: all nine
apply to its CRLF files with `git -c core.autocrlf=false apply -p1` (46 paths:
25 modified, 21 added), and the resulting paths were compared with the patched
build tree.  The only differences are pre-existing line endings in four added
files that never enter the firmware volume (0003's `Edd.h`/`LegacyThunk.c` are
in the removed `BiosBlockIoDxe`, and 0004's `Launcher.inf`/`SetEnv_X64.bat` are
build inputs).  The **committed patch bytes** are the contract:
`build_fv_ci.ps1`'s CI step extracts them from the git object database (so a
runner whose git converts line endings on checkout cannot alter them) and
applies them with `-c core.autocrlf=false`.  The same bytes are listed in
`patches/SHA256SUMS` together with `series` for offline verification.

### `0007-duetpkg-biosvideo-thunk-eflags.patch`

`DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c`, one hunk: before every
`AsmThunk16`, write `0x0202` to the last two bytes of the real-mode buffer -
the word the 16-bit interrupt handler's `IRET` pops as `EFLAGS`.

The handler is entered with a far call and returns with `IRET`, which pops EIP,
CS and EFLAGS.  The thunk reserves only the 4-byte far return address at the top
of the buffer (`stosd` in `InternalAsmThunk16`), so the popped EFLAGS word is
the never-initialised `RealModeBuffer + RealModeBufferSize - 2`.  A stray `TF`
there made the handler's `IRET` single-step the thunk epilogue: the trap was
delivered after `mov cr0` had entered long mode while the thunk's dummy
real-mode IDT was still loaded, and `#GP -> #DF ->` triple-faulted BDS.  This is
exactly what happened on a machine with a **PCI VGA**: `BiosVideoThunkDxe` binds
only to one, calls the VGA BIOS `INT 10h`, and every ISA-VGA rig was blind to
it.

`0x0202` is reserved bit 1 (always 1) plus `IF`; `TF=0`, `NT=0`, `IOPL=0`.  The
store is per call, so the next `IRET` gets the value regardless of what a
previous handler left at the top of the stack.  Confirmation (a COM1 print of
the word, then a seeded-word A/B), the before/after probe measurements and the
board's reset-loop-vs-frozen discriminator are in
[`../docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](../docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md).


## One storage path: the firmware's INT 13h

The rule this directory now enforces is simple: **DUET exposes exactly one
storage interface, the firmware's real-mode INT 13h, and nothing else in the
firmware volume produces block devices.**  `DuetPkg/Int13BlockIoDxe` (patch
0008) is that producer; `DiskIo -> Partition -> Fat` consume it.

The board evidence that forced the decision: the DUET boot itself arrived
through the BIOS's INT 13h handler (its screen carried
`CSM: INT13 disk 0x00 EDD3.0 512B x3930112 reads=0 sectors=0 lastLBA=0`), yet
the boot menu then found **no `SimpleFileSystem` volume at all** although the
same stick had just booted the machine.  A driver that had published a block
device but recorded zero reads was not the path the firmware volume was being
read through; the native USB stack was.  Two independent storage stacks on a
board whose legacy USB emulation owns the controller before DXE can disagree
about the same disk.  The native stacks are therefore pruned, not merely
disabled: whatever the firmware's INT 13h reports is the only thing DUET can
see.  Pruning is a shipped-path decision, not a verdict on the drivers:
patch 0009 restores the `PcdTurnOffUsbLegacySupport` handoff so a later
re-add can take the controllers, and `hw/duet/diag` is the instrument that
names which world a board is in.

### `0008-duetpkg-int13-blockio-single-path.patch`

New module `DuetPkg/Int13BlockIoDxe`; `DuetPkg/DuetPkgX64.dsc` and
`DuetPkg/DuetPkg.fdf` lose the native block stacks and gain this module.

**Enumeration.**  Drives `0x00`-`0x03` (the floppy range; a board can map a USB
stick there - the board above reports `0x00`) and `0x80`-`0x8F` (fixed disks)
are probed, twenty slots in all, because probing all 256 values turns boot into
a sequence of BIOS timeouts.  For each drive:

1. `INT 13h AH=15h` - drive type (0 absent, 1/2 floppy, 3 fixed, 4 removable);
2. `INT 13h AH=41h` (`BX=55AAh`) - EDD presence and version;
3. `INT 13h AH=48h` - EDD 1.1 parameters: sector count, bytes per sector, and
   the removable/media-change flags;
4. `INT 13h AH=08h` - CHS geometry, and the fallback when EDD is absent or
   `AH=48h` fails.  A drive is read by EDD when `AH=41h` says `AH=42h` is
   implemented, otherwise by CHS; `Int13TraceDevice()` prints which path each
   drive used and whether it is writable (`INT13: disk 0x80 EDD3.0 512B
   last=... RW` or `INT13: disk 0x81 CHS 512B last=... RO`) on the VGA text
   buffer and the Bochs port-0xE9 console.

One `EFI_BLOCK_IO_PROTOCOL` **and** one `EFI_BLOCK_IO2_PROTOCOL` are installed
per usable drive on a handle with a vendor device path carrying the BIOS drive
number.  `MediaId` is `0x100 + drive` and is incremented when `AH=42h`/`43h`
reports `06h` (media changed); `BlockSize` is the `AH=48h` bytes-per-sector
(512 for a CHS path); `LastBlock` is `PhysicalSectors - 1` or the CHS-derived
total; `ReadOnly` is **FALSE** whenever the drive has a write primitive and is
latched `TRUE` only when the BIOS answers a write with `BIOS_WRITE_PROTECTED`
(`AH=03h`) - it is never hard-coded; `RemovableMedia` follows `AH=15h` type 4
and the `AH=48h` removable flag; `IoAlign` is 0 because every transfer is
bounced through a buffer this driver owns, so the caller's alignment does not
matter.

**Read path.**  EDD drives use `INT 13h AH=42h` with an EDD address packet
below 1 MB.  CHS drives use `INT 13h AH=02h` with the `AH=08h` geometry.  Both
paths transfer through a 0xFE00-byte bounce buffer allocated below 1 MB and
16-byte aligned, described at offset 0 of its real-mode segment: a chunk is at
most 0xFE00 bytes (127 sectors of 512 B, fewer for larger sectors) and cannot
cross a 64 KiB boundary.  A CHS chunk also never crosses a track.  A failed
read is retried once after `INT 13h AH=00h` (reset); a second failure is mapped
to `EFI_NO_MEDIA` (removable medium gone, `MediaPresent = FALSE`),
`EFI_MEDIA_CHANGED` (`ah=06h`, `MediaId++`) or `EFI_DEVICE_ERROR`.
`Int13TraceUpdate()` keeps the board's `INT13: reads=... rsectors=...
writes=... wsectors=... refused=... unsup=...` counter line, so the path can
be seen to have served both the boot and the menu's/installer's writes.

**Write path.**  `WriteBlocks`/`WriteBlocksEx` issue `INT 13h AH=43h` with
`AL=0` (verify off) and an EDD address packet below 1 MB, exactly the AH=42h
packet with the bounce buffer filled from the caller.  A BIOS that does not
implement the extended write (it answers `AH=01h`) is retried through CHS
`AH=03h` with the `AH=08h` geometry, fetched on demand if the drive was
enumerated on the EDD path; a CHS chunk never crosses a track.  If neither
path works, the transfer stops with `EFI_UNSUPPORTED` and the trace names the
failure - `INT13: write 0x80 lba=... REFUSED - AH=43h status=0x01, CHS
unavailable; nothing written` - so a BIOS that cannot write cannot silently
half-write either.  `AH=03h` (`BIOS_WRITE_PROTECTED`) is the only thing that
sets `Media.ReadOnly`; it is the medium's answer, never this driver's policy.

**No cache.**  Every read and write goes back to the BIOS; nothing is cached
in the driver.  After a completed write the driver issues `AH=0Dh` (reset hard
disk) for a fixed disk, or `AH=00h` otherwise, and `FlushBlocks` repeats it.
That invalidates the BIOS's own sector cache, so a read after our write goes
to the medium.  This is what the configuration save/reload, the GPT/ESP
installer and the `\EFIVAR.BIN` flush all depend on.

Why read-write is mandatory: the first INT13 attempt shipped a read-only
`BlockIo` and every consumer downstream became read-only - the menu could not
save `\SSE42HV\BOOTMENU.CFG`, the installer could not write MBR/VBR/ESP, and
FSVariable stopped at `if (!MediaPresent || Media->ReadOnly) return`, so
`NVF: flush ... raw=0` never became a flush.  That is the regression the
`NVF` gating arm in `rig.yml` now measures.

**Thunk and ordering.**  The real-mode call is the same mechanism as
`DuetPkg/BiosVideoThunkDxe` and patch 0003's `BiosBlockIoDxe`:
`AsmGetThunk16Properties`/`AsmPrepareThunk16`/`AsmThunk16` on a buffer below
1 MB, with the 8259 switched to legacy mode when
`EFI_LEGACY_8259_PROTOCOL` is present.  Ordering matters on a board that also
runs `Sse42HvDxe`: `Int13BlockIoDxe` is a firmware-volume DXE driver, so its
initial enumeration and the BDS volume mount happen **before** the boot menu
loads `Sse42HvDxe.efi`.  The shipped hypervisor defers `VMLAUNCH` to
`ExitBootServices`, so those reads run natively, not under VMX.  A read issued
after a guest has been launched (e.g. a menu rescan in a configuration that
launches at driver entry) is a real-mode thunk from VMX root; the hypervisor
models exactly that shape as a VM86 guest with the nested 32-bit protected-mode
phase and the HLT no-op policy (`docs/wiki/Architecture.md` §6), which is the
same policy `BiosVideoThunkDxe` and Clover's BIOS thunks already exercise.
This driver issues no `HLT`; its AH=42h/43h/02h/03h calls are the same
`INT 13h` shape already proven in Bochs, so it adds no new thunk shape.

**Pruned from the firmware volume** (`DuetPkg.fdf`; the same modules are gone
from the `[Components]` list in `DuetPkgX64.dsc`):

| removed | why |
|---|---|
| `DuetPkg/SataControllerDxe` | AHCI/IDE controller binding; native block producer |
| `MdeModulePkg/Bus/Ata/AtaAtapiPassThru` | ATA/ATAPI pass-through; native block producer |
| `MdeModulePkg/Bus/Ata/AtaBusDxe` | ATA bus; binds the pass-through |
| `MdeModulePkg/Bus/Scsi/ScsiBusDxe` | SCSI bus over ATA/ATAPI |
| `MdeModulePkg/Bus/Scsi/ScsiDiskDxe` | SCSI disk -> `EFI_BLOCK_IO_PROTOCOL`; native block producer |
| `MdeModulePkg/Bus/Pci/UhciDxe` | USB UHCI host controller |
| `MdeModulePkg/Bus/Pci/EhciDxe` | USB EHCI host controller; also clears the EHCI legacy-support bit |
| `MdeModulePkg/Bus/Usb/UsbBusDxe` | USB bus; binds the host controllers |
| `MdeModulePkg/Bus/Usb/UsbKbDxe` | USB keyboard; no host controller remains for it |
| `MdeModulePkg/Bus/Usb/UsbMassStorageDxe` | USB mass storage -> `EFI_BLOCK_IO_PROTOCOL`; native block producer |
| `IntelFrameworkModulePkg/Bus/Isa/IsaFloppyDxe` | ISA floppy -> `EFI_BLOCK_IO_PROTOCOL`; native block producer |
| `DuetPkg/BiosBlockIoDxe` (patch 0003) | superseded by the multi-drive module; removed from the FV so drive `0x80` cannot be published twice.  Its sources stay in the patch for provenance |

**Kept**: `DiskIoDxe`, `EnglishDxe`, `PartitionDxe`, `EnhancedFatDxe` (the
consumers this change is about), `BiosVideoThunkDxe`, the ISA input/console
drivers (`IsaAcpiDxe`, `IsaBusDxe`, `IsaSerialDxe`, `Ps2KeyboardDxe`),
`TerminalDxe` and the rest of the platform.  PS/2 keyboard and serial remain
the menu's input/console; no USB keyboard is claimed.

### The Bochs proof of the single path

The release image assembled from this FV boots in Bochs 3.1 + SeaBIOS 1.16.0
with the native stacks gone, and the boot menu (the release candidate's own
`Sse42HvBootMenu.efi`, the hypervisor and `EFILDR20` all read through the new
driver) lists:

* `volume 0 label=SSE42HV hd0p1` when the image is an **ATA** disk;
* `volume 0 label=SSE42HV hd0p1` when the same image is an **OHCI USB**
  mass-storage device (`usb_ohci` + `proto:bbb`, the board's transport);
* `volume 0 label=SSE42HV hd0p1` **and** `volume 1 label=INT13B hd1p1` with
  two ATA disks, and the same two volumes with two OHCI USB disks - the
  two-drive case that proves enumeration is not hard-coded to drive `0x80`;
* `entries=1` and `timeout - booting entry 1` for a payload on the second
  volume, followed by `SSE42HV-PROBE-PAYLOAD: started` - the menu's
  `LoadImage`/`StartImage` path also reads through INT 13h.

`probe_bootusb.py --second-image ...` is that two-drive arm, and `release.yml`
now asserts both volume lines in its `usb-release`/`ata-release`/`two-drives`
probes.  The boot-menu matrix (`rig.yml` `bootmenu-linux`) already boots the
release image plus a second ATA payload disk; it now reaches both volumes
through the same INT13 driver and asserts the resulting entry and payload boot.

What Bochs cannot exercise: the board's AMI SMM-assisted legacy USB handler;
a drive that really has **no EDD** (SeaBIOS always offers EDD, so the CHS path
is compiled and inspected but not exercised by this probe); a 4 KiB-sector
INT 13h disk; a BIOS that refuses `AH=43h` and must fall back to CHS `AH=03h`
(SeaBIOS implements the extended write, so the fallback is compiled and
inspected, not measured); a genuinely write-protected medium; and a board whose
BIOS cache returns a stale sector after a write (the driver's `AH=0Dh` reset is
issued for exactly that case, but SeaBIOS is cache-coherent in the test rig).
Writes themselves **are** measured: the configuration save/reload, the
MBR/VBR/ESP install and the `NVF` arm all write through this driver.

### `0009-duetpkg-usb-native-on-request.patch` - native USB, on request only

Patch 0008 removed the native stacks because an unpreconditioned driver binding
took the controllers away from the BIOS and killed the INT 13h the image had
just booted through.  Patch 0009 puts the same five drivers back **depex-gated**
on `gSse42HvUsbNativePolicyProtocolGuid`:

* `UhciDxe`, `EhciDxe`, `UsbBusDxe`, `UsbKbDxe`, `UsbMassStorageDxe` are in the
  volume, but DXE Core leaves them undispatched at boot; the BIOS keeps the
  controllers and serves INT 13h exactly as with 0008.
* the boot manager installs the policy protocol and calls `gDS->Dispatch()`
  only after the operator selects `[U]` and confirms.  That is the point where
  the EHCI ownership handoff runs, so a reboot is the only undo and the menu
  says so.
* `PcdTurnOffUsbLegacySupport` is back to TRUE (the OpenDuetPkg setting), and
  `EhcClearLegacySupport()` is the Clover `FixOwnership()` sequence (SMI
  disable, stale-OS clear, OS claim/wait, force-clear, SMI disable again)
  instead of the stock set-bit-and-hope path.  If the BIOS refuses to release
  the semaphore the binding fails **before** `CONFIGFLAG` is set, so the
  controller is left to the BIOS rather than half-taken.
  The PCD section is load bearing: `EhciDxe`'s `EhcClearLegacySupport()`
  (`Ehci.c:1917`) and `UhciDxe`'s `UhciTurnOffUsbEmulation()` (`Uhci.c:1692`)
  are both compiled in only when this FeaturePcd is TRUE, and
  `MdeModulePkg.dec` defaults it to **FALSE**.  Without it a re-added native
  stack never performs the handoff, the UEFI driver resets a controller it
  does not own and no USB volume appears - silently, because every non-DxeMain
  module links `BaseDebugLibNull`.  That is why the DSC section carries a
  **DO NOT DELETE** comment and `build_usb_diag.ps1` fails if it is missing.
  `-LegacyPcdOff` exists only for the A/B measurement.  The handoff is one
  global flag: "clear EHCI, leave UHCI's emulation alone" needs a per-controller
  code change, documented as a known limitation.  The separate
  `0009-duetpkg-restore-usb-legacy-handoff-pcd.patch` that landed on master
  before this branch merged is therefore superseded by this patch and is not
  in `series`.
* the index/order of the drivers in the FV is the pre-0008 one: `UhciDxe`,
  `EhciDxe`, `UsbBusDxe`, `UsbKbDxe`, `UsbMassStorageDxe`.

**This patch changes the firmware volume**, so the release commit that carries
it also rebuilds and repins the blob: `DUETEFIMAINFV.Fv`
`90EC6656FB90CC0976859DFFF88FF3A2E548F5D2488FA345DBE0E45A218E19AA` (917,504 B),
`Efildr20`
`697DF75033DA2BA94D3ED6B4EB2808BA5715377F2501E39CBEB116C9AC6483EB` (483,328 B)
and `Efildr20Pure`
`1A4981F48D901BEC6DFAEE66D22794A1C02332000C5A3EDBD94709545BF704C9` (427,525 B).
The FV hash is the reproducibility contract (built twice from the same sources,
on two hosts, with `DUETEFIMAINFV.z` byte-identical); the loaders are not
byte-reproducible because PostBuild LZMA-compresses the build-time
`DxeCore.efi`/`DxeIpl.efi`.  The patch is deliberately unconditional: gating it
behind a build switch would leave the shipped menu's `[U]` action without
drivers.

The harvest, the Clover/OpenDuetPkg comparison, the 32-bit DMA facts and the
on-request failure path are in
[`../../docs/USB_NATIVE_HARVEST.md`](../../docs/USB_NATIVE_HARVEST.md).

## What each patch changes and why

### `0001-duetpkg-fsvariable-runtime-nv-flush.patch`

DUET has no flash and no SMM: its NV variable store is the file `\EFIVAR.BIN`
on the FAT32 boot volume, mirrored in RAM by `FSVariable`. Boot-services writes
are flushed through the FAT driver, but a variable written by the OS after
`ExitBootServices` only reached RAM. This patch adds:

* `DuetPkg/FSVariable/NvRuntimeFlush.c` - discovers the preallocated
  `EFIVAR.BIN` cluster chain at boot, then writes the 16 KiB store back with
  raw ATA PIO at `ResetSystem()` time (no boot-services pointer is dereferenced;
  the LBA range is fixed and verified, failures abort the flush but not the
  reset).
* `DuetPkg/Include/Protocol/DuetNvFlush.h` - the `gDuetNvFlushProtocolGuid`
  protocol that `AcpiResetDxe` calls.
* `FSVariable.c/.h/.inf`, `FileStorage.c`, `VariableStorage.h` - hooks for the
  runtime path and the boot-time chain discovery.
* `DuetPkg/Include/FlashLayout.h` - make `NV_STORAGE_FILE_PATH` the absolute
  `\EFIVAR.BIN` that the boot sector actually reads (upstream used the relative
  `.\Efivar.bin`).

The boot-time discovery also understands the INT13 single-storage-path firmware
(patch 0008): that volume's device path carries a vendor node with the BIOS
drive number and no ATAPI node, so the legacy-IDE channel cannot be read off
the path.  The channel is found by content instead: the store's first sector is
read through the INT13 block device and compared byte-for-byte with what each
of the four legacy-IDE channels holds at the same absolute LBA.  A full
512-byte match is the identity proof; no match (USB, AHCI, SCSI) leaves the
runtime flush unsupported, exactly as before.  At runtime, before the first
byte is written, `NvRawWriteStore()` reads the sector back and requires the
variable-store signature, size and format to match the RAM store
(verify-before-write) - a changed mapping refuses instead of writing to the
wrong device.  This is what makes `NVF: flush ... raw=1` survive the INT13
re-land, and the `NVF` gating arm in `rig.yml` measures it across cold resets.

### `0002-duetpkg-acpi-reset-nv-flush-hook.patch`

`AcpiResetDxe` calls the NV-flush protocol immediately before writing PM1_CNT /
the ACPI reset register / the 8042 reset line, and re-registers the protocol
pointer after `SetVirtualAddressMap`.

### `0003-duetpkg-bios-blockio-csm-thunk.patch`

`DuetPkg/BiosBlockIoDxe` - a CSM-style legacy block I/O driver. It exposes the
BIOS boot disk (INT 13h, EDD AH=41h/48h/42h) as `EFI_BLOCK_IO_PROTOCOL` so the
standard `DiskIo -> Partition -> FAT` stack can mount the volume the BIOS
itself booted from. This is needed on the target board because the AMI BIOS's
legacy USB support owns the controller before DXE starts, so DUET's own
UHCI/EHCI stack never sees the stick. The driver is a self-contained subset of
Intel's CSM `BlockIoDxe` (the same component Clover ships as
`LegacyBios/BlockIoDxe`): it calls the real-mode interrupt directly with the
MdePkg BaseLib thunk instead of instantiating `EFI_LEGACY_BIOS_PROTOCOL`.

### `0004-duetpkg-launcher-nvtest.patch`

* `DuetPkg/Launcher` - the tiny `\EFI\BOOT\BOOTX64.EFI` used on the stick. It
  loads `Sse42HvDxe.efi` and lets its entry point run (CPU gate, KAT, VMX
  bring-up, S3 arm) **before** starting the Windows boot manager; a load
  failure halts on the text console instead of booting Windows.
* `DuetPkg/NvTest` - test-only NV-variable persistence app. It is built by the
  DSC but deliberately absent from `DuetPkg.fdf`, so it never enters the
  shipped firmware volume.
* `DuetPkg/SetEnv_X64.bat` - convenience environment for a manual build.

### `0005-duetpkg-build-config.patch`

`DuetPkgX64.dsc` / `DuetPkg.fdf` / `DuetPkg.dec`:

* `BUILD_TARGETS = DEBUG|RELEASE` (the shipped images are RELEASE);
* `PcdMaxVariableSize = 0x1000` - the default 1 KiB cap is tight for the
  Windows installer's `Boot####` entries (full device path plus optional data)
  in a 16 KiB store;
* build and flash `Launcher.inf`, `BiosBlockIoDxe.inf` and `NvTest.inf`;
* drop `GraphicsConsoleDxe` from the FDF (the images use the text console and
  the hardware ConOut milestones);
* publish `gDuetNvFlushProtocolGuid` in the package DEC;
* whitespace cleanups in the FDF/DSC.

### `0006-intelframeworkmodulepkg-bds-endofdxe.patch`

`BdsDxe` / `GenericBdsLib`:

* **Signal `gEfiEndOfDxeEventGroupGuid`** once FV drivers are dispatched and
  `Driver####` images are loaded. Without this, `SecurityStubDxe`'s
  third-party-image deferral rejects every image outside the DUET FV with
  `EFI_ACCESS_DENIED` in `LoadImage()`.
* Always call `BdsLibConnectAll()` and `BdsLibEnumerateAllBootOption()` and
  append to the persisted `BootOrder` list. DUET persists `\EFIVAR.BIN`, so a
  boot USB stick moved to another port would otherwise leave the only boot
  entries pointing at a device that is not there.
* `SSE42HV-BDS:` debug prints around `LoadImage()` / bootable-handle lookup
  (the evidence logs in `../docs` quote these).

## The `bs32.com` VBR fix (not an edk2 source edit)

The upstream `DuetPkg/BootSector/bin/bs32.com` is **not** modified in the EDK2
tree. `mkduet.py` patches the 512-byte VBR while assembling the image:

* bytes `0x08C..0x0A1` become
  `8A 8E 0D 00 32 ED C1 E1 09 8B D9 C1 EB 09 90 90 90 90 90 90 90 90`
  (the upstream sequence is
  `8B 8E 11 00 C1 E1 05 8B D9 81 E3 FF 01 0F 85 3C 01 8B D9 C1 EB 09`);
* bytes `0x0B0..0x0B1` become `90 90`.

That is 22 changed bytes in total. The original and patched binaries, with
SHA256, are in
[`../blobs/duet/bootsector`](../blobs/duet/bootsector); the annotated
disassembly is [`scripts/bs32.dis.txt`](scripts/bs32.dis.txt).

## Build recipe

The exact toolchain matters. The image in `out\Sse42Hv_DUET_csm_final.img` was
produced with:

* Windows 10 x64, Visual Studio 2019 BuildTools with the v142 toolset
  (`vcvarsall.bat x86_amd64`);
* NASM 3.02 (`tools\nasm-3.02`);
* EDK2 BaseTools binaries from `work\duet\bt32` (`EDK_TOOLS_BIN`) - the frozen
  `GenFds.exe` cannot import its own package under modern Python;
* **Python 2.7** from `work\duet\py27` for `GenFds` / `PostBuild` only
  (`build_fv.cmd` sets this up).

Scripts, in order:

1. `build_duet_rel.cmd` - `build -p DuetPkg\DuetPkgX64.dsc -a X64
   -t VS2015x86 -b RELEASE -n 4`. **It exits 1 at its own GenFds step**; that is
   the known/expected failure, not a compile error.
2. `build_fv.cmd` - GenFds + PostBuild under Python 2.7; produces
   `Build\DuetPkgX64\RELEASE_VS2015x86\FV`.
3. `build_image.cmd` - runs `mkduet.py` to lay out the 639,959,040-byte FAT32
   image. It needs `work\duet\winpe` (Microsoft WinPE `BOOT.WIM`,
   `BOOTMGFW.EFI`, `BCD`, `BOOT.SDI`) and a hypervisor driver `.efi`.
4. `build_csm.cmd` - rebuilds only the patch-0003 `BiosBlockIoDxe` module
   (kept for provenance; it is no longer in the firmware volume).

Rebuilt for the native-USB change (patch 0009) on 2026-12-09 with exactly this
recipe (VS2019 14.29.30133, Python 2.7.18, NASM 3.02, `build_fv_ci.ps1` on a
clean `cb5f4f45` + `0001..0009`): the build produced
`Build\DuetPkgX64\RELEASE_VS2015x86\FV\Efildr20`, SHA256
`697DF75033DA2BA94D3ED6B4EB2808BA5715377F2501E39CBEB116C9AC6483EB`
(`DUETEFIMAINFV.Fv`
`90EC6656FB90CC0976859DFFF88FF3A2E548F5D2488FA345DBE0E45A218E19AA`,
917,504 bytes; `Efildr20Pure`
`1A4981F48D901BEC6DFAEE66D22794A1C02332000C5A3EDBD94709545BF704C9`,
427,525 bytes).  The five depex-gated USB drivers add one 64 KiB FV block;
GenFds emits the smallest whole number of 64 KiB blocks, the loader is still
483,328 bytes, and `mkduet.py`/`mk_bootusb.py` are unchanged.  That loader is
what is committed in `hw/blobs/duet/fv`; the release image is assembled from it
by the release gate.

**What is reproducible and what is not.**  The firmware volume is: two clean
builds of the same patch series on this host, in different trees (`C:\tmp\
usb-harvest` at 17:22 and `E:\dsh-usb-native-land` at 18:23), both produced
`90EC6656...` and both produced a byte-identical `DUETEFIMAINFV.z` (the
compressed FV payload, 331,155 bytes).  The loader is not: `Efildr20` differed
(`697DF750...` vs `D1434C54...`) because `DxeMain.z` differed (59,400 vs 59,334
bytes) - PostBuild LZMA-compresses the standalone `DxeCore.efi`, whose PE
header carries a build timestamp.  The committed `Efildr20` is the 17:22 build;
its embedded compressed FV stream is the same one this recipe regenerates, and
the CI job pins the FV, not the wrapper.

## Building the FV in CI, and proving the blob

`build_fv_ci.ps1` is the scripted form of the recipe and needs no checked-in
binaries: it creates `Conf/` from `BaseTools/Conf/*.template` with the
discovered v142 toolset paths, builds the 201808 BaseTools C tools from source
(with `/WX` removed and Pccts `antlr`/`dlg` built first - the 2018 headers warn
under modern MSVC), provides the `Trim`/`GenFds` Python 2.7 entry points the
frozen BaseTools would have provided, and runs
`BaseTools/Source/Python/build/build.py`.

The `build.yml` job `duet-fv` (windows-2022; gating since its first hosted green
run, **47943729662**) installs Python 2.7.18 and NASM 3.02, fetches
`edk2-stable201808` at `cb5f4f45`, applies the nine patches, runs the script
and **fails unless `DUETEFIMAINFV.Fv` equals
`90EC6656FB90CC0976859DFFF88FF3A2E548F5D2488FA345DBE0E45A218E19AA`**.  The same
script reproduced that volume byte-for-byte on the development host (VS2019
14.29) after a clean rebuild.  `Efildr20` is uploaded with the FV, but its hash
is not the reproducibility contract: PostBuild LZMA-compresses the standalone
`DxeCore.efi`/`DxeIpl.efi`, whose PE headers are build-time dependent, so the
wrapper differs even when the volume is identical.  The shipped loader remains
the locally built `697DF750...` blob; the CI job proves the FV inside it.



All scripts hardcode the original workspace root,
`C:\Users\ejtagle\Documents\deepseek-harness\default-workspace`. Either recreate
that layout or edit the `ROOT` / `WORKSPACE` variables; the paths are preserved
verbatim so the provenance is unambiguous.

`mkduet.py` also preallocates the 16 KiB `\EFIVAR.BIN` store as four contiguous
4 KiB clusters and requires the boot sector's literal root-directory lookup of
`EFIVAR  BIN`. Do not let the FAT driver move or fragment that file.

## Scripts and probe harnesses

| file | purpose |
|---|---|
| `build_duet.cmd`, `build_duet_n1.cmd`, `build_duet_rel.cmd` | compile the DUET modules (DEBUG / iteration / RELEASE) |
| `build_fv.cmd` | GenFds + PostBuild with Python 2.7 |
| `build_fv_ci.ps1` | self-contained FV build for CI: BaseTools from source, `Conf/` generation, Python 2.7 tools, FV-hash assertion |
| `build_csm.cmd` | rebuild only `BiosBlockIoDxe` |
| `build_image.cmd`, `mkduet.py` | assemble the bootable USB image |
| `mk_nvprobe_rt.py`, `mk_probe_txt.py`, `nvtool.py` | insert/inspect the `NvTest` probe and its result text |
| `run_boot.ps1`, `run_probe.ps1`, `run_csm_probe.ps1`, `run_ide_probe.ps1`, `run_usbdiag.ps1` | Bochs/rig probes for the DUET image, CSM block I/O, IDE and USB |
| `verify_final.py`, `verify_img.py`, `fvcheck.py`, `fatls.py` | structural and FAT/FV checks |
| `extract_winpe.py`, `extract_wim.py` | unpack the Microsoft WinPE inputs |
| `nmake_proxy.c`, `nmake_proxy.exe` | tiny `nmake` shim used to get the old EDK2 build running |
| `bs32.dis.txt` | annotated disassembly of the patched VBR |
| `build.meta.txt`, `genfds*_cmd.txt`, `nmake_args.txt`, `bc_test.txt` | build provenance: exact commands and timing |

`nmake_env.txt` and `shell_env.txt` were deliberately **not** imported: they
are full environment dumps that embed the machine-specific DeepSeek Harness
install path, and `build_fv.cmd` / `build_duet_rel.cmd` set every variable
needed for the build themselves. They are not build inputs.

## Small binaries kept here

[`../blobs/duet`](../blobs/duet) contains the irreplaceable small outputs:

* `fv/DUETEFIMAINFV.Fv` (917,504 B), `fv/Efildr20` (483,328 B),
  `fv/Efildr20Pure` (427,525 B);
* `launcher/Sse42HvLauncher.efi` (9,152 B) and `launcher/NvTest_pad.efi`
  (9,152 B);
* `bootsector/` - `Mbr.com`, upstream `bs32.com`, the patched
  `bs32-vbr-fix.com`, `bootsect.com`, `bs16.com`, `Start32.com`.

Their SHA256 values are in
[`../blobs/SHA256SUMS`](../blobs/SHA256SUMS).

## Rebuild expectations

`mkduet.py` is deterministic: the same FV, launcher, driver and WinPE payload
produce the same image bytes. The final image's SHA256 is recorded in
`MANIFEST.sha256`; note that `out\Sse42Hv_DUET_csm_final.sha256.txt` is stale
(the image was regenerated after a read-only probe let DUET write its NV store
back through Bochs). Use the manifest hash, not the old `.sha256.txt`.

The same determinism holds for the release image builder: two
`hw\release\mk_bootusb.py` runs from the same inputs (the updated `Efildr20`,
`Sse42HvDxe.efi` and `Sse42HvBootMenu.efi`) produce identical image bytes.
With the patch-0008 `Efildr20` and the driver/menu extracted from the previous
release candidate, the assembled image the Bochs proof above booted is
`643EC4DB9B3689792D336E55F70DD724870D46A8A0849B0AD6A0B8E2BBE1C82E`
(269,980,672 B); when the release gate rebuilds both EFI images from source the
inputs differ, so it records that image's hash in the release instead of
pinning it here.  `hw/blobs/SHA256SUMS` pins the loader the builder verifies,
so a stale `Efildr20` cannot silently be shipped after a DUET source change.
