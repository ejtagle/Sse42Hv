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
| commit | the `edk2-stable201808` tag commit (full hash in History notes) |
| commit subject | `MdePkg Cper.h: Add generic error macros for ARM platform` |
| local clone used | `work\duet\edk2-201808` (776 MB, detached at the tag) |
| local state captured | 37 modified files (three are boot-stub binaries) + 39 new files, as the thirteen patches below |

Apply the patches to a clean checkout, in `series` order:

```bat
git clone https://github.com/tianocore/edk2.git edk2-201808
# full hash of the tag commit is recorded under History notes
git -C edk2-201808 checkout <edk2-stable201808-commit>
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
  for every file. That is exactly how a hosted `duet-fv` run fails its
  fetch/patch step, before any build runs;
* `core.autocrlf=true` hides that mismatch by normalising the CRLF base file to
  LF before comparing, but it rewrites the whole applied tree, so every apply
  must pass `-c core.autocrlf=false` (the same invocation `verify.yml` uses).

The patch series was checked against a clean worktree at the tag commit: all thirteen
apply to its CRLF files with `git -c core.autocrlf=false apply -p1` (76 paths:
37 modified, 39 added; three of the modifications are the one-immediate
boot-stub binary patches in 0011), and the resulting paths were compared with
the patched build tree.  The only differences are pre-existing line endings in four added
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


## Two producers, one BlockIo per physical medium

The rule this directory enforces is: **DUET may contain two block
producers, but every physical medium has exactly one
`EFI_BLOCK_IO_PROTOCOL`.**  `DuetPkg/Int13BlockIoDxe` (patch 0008) is the
BIOS's INT 13h path - the fallback, and the only path to a medium the native
stack cannot see (a USB stick behind the BIOS's legacy USB emulation).  Patch
0011 re-adds the native IDE/SATA/ATA/SCSI stack and NVMe; `Int13Dedup.c` in
the INT 13h driver applies the one-medium rule: it reads sector 0 through
INT 13h and from each of the four legacy ATA channels, and when the 512 bytes
and the capacity match, the native producer will own the medium, so the
INT 13h drive is not published - **native wins**.  A drive with no native
match stays exposed through INT 13h.  The USB host stack (patches 0010 and
0012 - UHCI/EHCI and the OHCI controller Intel's Quark tree still carries) is
present but depex-gated on `gSse42HvUsbNativePolicyProtocolGuid`: all six
drivers (three host controllers, the bus, the keyboard and the mass-storage
class) stay undispatched until the boot manager's `[U]` action claims the
controllers.

The board evidence that forced the original single-path decision: the DUET
boot itself arrived through the BIOS's INT 13h handler (its screen carried
`CSM: INT13 disk 0x00 EDD3.0 512B x3930112 reads=0 sectors=0 lastLBA=0`), yet
the boot menu then found **no `SimpleFileSystem` volume at all** although the
same stick had just booted the machine.  A driver that had published a block
device but recorded zero reads was not the path the firmware volume was being
read through; the native USB stack was.  Two independent storage stacks on a
board whose legacy USB emulation owns the controller before DXE can disagree
about the same disk, so patch 0008 pruned the native stacks.  Patches
0010/0011 re-add them with the identity rule above: the shipped volume keeps
the INT 13h path that booted the board and still gives an internal disk a
native producer, without ever publishing the same medium twice.  Patch 0009
restores the `PcdTurnOffUsbLegacySupport` handoff so the USB re-add can take
the controllers, and `hw/duet/diag` is the instrument that names which world
a board is in.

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
`NVF` gating arm in `rig.yml` measures.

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

**Pruned by patch 0008** (`DuetPkg.fdf`; the same modules were gone from the
`[Components]` list in `DuetPkgX64.dsc`).  This is the 0008-only state, not the
current volume: patch 0010 re-adds the five USB drivers depex-gated and patch
0011 re-adds the six ATA/SCSI/NVMe producers.  Only the ISA floppy and the old
single-drive `BiosBlockIoDxe` stay out.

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
| `DuetPkg/BiosBlockIoDxe` (patch 0003) | replaced by the multi-drive module; kept out of the FV so drive `0x80` cannot be published twice.  Its sources stay in the patch for provenance |

Patch 0011 re-adds `SataControllerDxe`, `AtaAtapiPassThru`,
`AtaBusDxe`, `ScsiBusDxe`, `ScsiDiskDxe` and `NvmExpressDxe`, and
`Int13Dedup.c` suppresses the INT 13h copy of a medium those drivers own
(sector 0 and capacity match).  Patch 0010 re-adds `UhciDxe`, `EhciDxe`,
`UsbBusDxe`, `UsbKbDxe` and `UsbMassStorageDxe`, each `[Depex]`-gated on
`gSse42HvUsbNativePolicyProtocolGuid`.  The ISA floppy and the old
`BiosBlockIoDxe` remain out.

**Kept**: `DiskIoDxe`, `EnglishDxe`, `PartitionDxe`, `EnhancedFatDxe` (the
consumers this change is about), `BiosVideoThunkDxe`, the ISA input/console
drivers (`IsaAcpiDxe`, `IsaBusDxe`, `IsaSerialDxe`, `Ps2KeyboardDxe`),
`TerminalDxe` and the rest of the platform.  PS/2 keyboard and serial remain
the menu's input/console; no USB keyboard is claimed.

### `0009-duetpkg-restore-usb-legacy-handoff-pcd.patch`

Restores the `[PcdsFeatureFlag]` section patch 0008 deleted:

```
[PcdsFeatureFlag]
  gEfiMdeModulePkgTokenSpaceGuid.PcdTurnOffUsbLegacySupport|TRUE
```

`EhciDxe`'s `EhcClearLegacySupport()` (`Ehci.c:1917`) and `UhciDxe`'s
`UhciTurnOffUsbEmulation()` (`Uhci.c:1692`) are both gated on this FeaturePcd,
and `MdeModulePkg.dec` defaults it to **FALSE**.  Without it a re-added native
stack never performs the legacy-USB handoff: the BIOS/SMM keeps the
controller, the UEFI driver resets a controller it does not own, and no USB
volume appears - and because every non-DxeMain module links
`BaseDebugLibNull`, it fails silently.

The DSC carries a **DO NOT DELETE** comment explaining exactly that, and
`build_usb_diag.ps1` *requires* the PCD (it fails if the platform DSC has
lost it) instead of adding it itself; `-LegacyPcdOff` exists only for the A/B
measurement.  The shipped FV still contains no USB drivers, so this patch does
not change the shipped bytes.  The handoff is one global flag: "clear EHCI,
leave UHCI's emulation alone" needs a per-controller code change, documented
as a known limitation.

### `0010-duetpkg-usb-native-on-request.patch`

Re-adds the native USB stack, but not at startup.  `UhciDxe`, `EhciDxe`,
`UsbBusDxe`, `UsbKbDxe` and `UsbMassStorageDxe` are in the volume in that FV
order, each with `[Depex] gSse42HvUsbNativePolicyProtocolGuid`; DXE Core
leaves them undispatched until the boot manager installs the policy protocol
and calls `gDS->Dispatch()` (`[U]` in the menu).  A new
`DuetPkg/Include/Protocol/Sse42HvUsbPolicy.h` and its DEC GUID are the gate.

`EhcClearLegacySupport()` is rewritten to the Clover `usbfix.cpp` sequence -
disable the legacy SMI sources, clear a stale OS-owned semaphore, set
OS-owned, poll, force-clear `BIOS_OWNED`, disable the SMIs again - and
returns `EFI_STATUS`; `EhciDxe` fails the binding closed (no reset, no
`CONFIGFLAG`) if the BIOS will not release the controller, so a refused native
claim leaves INT 13h working instead of breaking it without gaining a volume.
UHCI keeps the stock `UhciTurnOffUsbEmulation()` (write 0 to `0xC0`), the
OpenDuetPkg UoL path.  The patch changes 14 files and adds the header;
`PcdTurnOffUsbLegacySupport|TRUE` comes from patch 0009, so 0010 does not
duplicate it.  The default boot path is unchanged: the BIOS keeps the
controllers and serves INT 13h until someone asks for `[U]`.

**No-media LUN, block-size and FAT sector-size fixes.**  `UsbMassInitMedia()`
leaves `MediaPresent = FALSE`, `LastBlock = 0` and `MediaId = 0` on
`EFI_NO_MEDIA`, and `UsbMassInitMultiLun()` logs the empty LUN it still
publishes.  `MediaId = 0` is the UEFI no-media value, so the first successful
`UsbBootDetectMedia()` changes it to 1; with `MediaId = 1` the first insert is
invisible to a consumer that cached the handle, and the empty LUN would look
like a present zero-capacity disk.  Failing `Start` is rejected: a multi-slot
reader may legitimately have one empty slot, and skipping the LUN would remove
the only handle through which an insertion could ever be noticed.

**The zero `BlockSize` that stopped DiskIo from binding.**  A published
no-media LUN could still carry `BlockSize = 0`.  `UsbBootReadCapacity16()`
pre-zeroes the media state (`UsbMassBoot.c:430-432`: `MediaPresent = FALSE`,
`LastBlock = 0`, `BlockSize = 0`) before it issues READ CAPACITY(16); when the
command answers CHECK CONDITION / MEDIUM NOT PRESENT, the function returns
`EFI_NO_MEDIA` with exactly that state, and `UsbMassInitMedia()`'s
`EFI_NO_MEDIA` branch published it as-is.  (The other way in is
`UsbBootInquiry()` itself returning `EFI_NO_MEDIA`, before either class
default is applied.)  The consequence is all stock code: `DiskIoDxe` sizes its
shared buffer as `64 * BlockSize` (`DiskIo.c:185`) and
`AllocateAlignedPages(0)` returns NULL by design, so its `Start()` fails with
`EFI_OUT_OF_RESOURCES` and **DiskIo is never installed**;
`PartitionDriverBindingSupported()` requires `EFI_DISK_IO_PROTOCOL` on the
same handle (`Partition.c:105`), so Partition cannot bind either, and neither
can FAT.  That is the board's `[U]` result exactly: `blk` 11 -> 13 (the two
empty reader slots publish `BlockIo`) while `part` stays 4 and no
`SimpleFileSystem` appears.  Both places use the class default while no
capacity has been read - 512 for direct access, 2048 for the optical classes,
the same values `UsbBootGetParams()` applies - so a failed READ CAPACITY(16)
leaves `MediaPresent = FALSE`, `LastBlock = 0`, `MediaId = 0` **and a sane
`BlockSize`**.  The state is: DiskIo binds, Partition sees a removable
device with no medium, probes (`Partition.c:304-307`), gets `EFI_NO_MEDIA`
from the producer, and declines cleanly and visibly instead of the handle
vanishing from every layer.

The same pre-zero was also a media-present window: a medium that answers READ
CAPACITY(10) with the all-ones placeholder (or any value that reaches the
16-byte path) and then fails READ CAPACITY(16) was published as no-media with
`BlockSize = 0` - a stick that is present but unmountable - and, once DiskIo
was bound, a later failure through that path could hand DiskIo a zero block
size (its `DivU64x32Remainder(Offset, BlockSize)` would divide by zero).  The
no-media LUN keeps its `BlockIo`: the alternative, not publishing it, makes a
later insertion invisible through the only handle that could ever notice it.
`[D]` therefore shows one row for it - `bs=512 last=0 id=0 rm=1 mp=0 dio=1`
(the board's reader reports the INQUIRY removable bit, so `rm=1`),
`read=No Media`, `part=0`, no `SimpleFileSystem` - while `part` stays `0`.

`FatOpenDevice()` refuses a BPB whose `SectorSize` is below the parent
`BlockIo->Media->BlockSize` (Linux's "logical sector size too small for
device") and DEBUG-logs both values; a 512-byte BPB on a 2048-byte-block
device reads every cluster at the wrong offset.  The patch changes 14 files
(adds `UsbMassImpl.c`, `UsbMassBoot.c` and `EnhancedFatDxe/Init.c`).

**Reachability in this series.**  This is the patch side only: nothing here
installs `gSse42HvUsbNativePolicyProtocolGuid`, so the five drivers stay
undispatched and the native USB path is unreachable at boot.  The boot-menu
`[U]` action that claims the controllers (with its connect-until-stable fix)
is on `feat/usb-native-harvest` (PR #5), not in this branch; folding it in is a
follow-up.  The FV/loader proof and the USB-stick arm do not depend on it -
that stick is served by INT 13h.

### `0011-duetpkg-ata-scsi-nvme-block-drivers.patch`

Re-adds the native internal-disk stack and adds the dedup rule:

| FFS file | bytes | role |
|---|---:|---|
| `DuetPkg/SataControllerDxe` | 5,052 | puts an ICH SATA controller into the mode the pass-thru drives |
| `MdeModulePkg/Bus/Ata/AtaAtapiPassThru` | 27,740 | **one** driver for the PIIX IDE controller (class 0x0101) and AHCI SATA controllers (0x0106) |
| `MdeModulePkg/Bus/Ata/AtaBusDxe` | 14,044 | enumerates the ATA/ATAPI devices behind it |
| `MdeModulePkg/Bus/Scsi/ScsiBusDxe` | 7,900 | SCSI bus over ATA/ATAPI |
| `MdeModulePkg/Bus/Scsi/ScsiDiskDxe` | 28,060 | SCSI disk -> `EFI_BLOCK_IO_PROTOCOL` |
| `MdeModulePkg/Bus/Pci/NvmExpressDxe` | 28,188 | NVMe controller -> `EFI_BLOCK_IO_PROTOCOL` |

**The dedup rule.**  Both INT 13h and the native stack can see the same ATA
medium, and publishing both gives one physical disk two `BlockIo` instances
(two caches, two partition scans, an installer that cannot tell which target
is the real one).  `DuetPkg/Int13BlockIoDxe/Int13Dedup.c` (new file, called
from `Int13PublishDrive()` before the protocols are installed) reads sector 0
through INT 13h, then issues IDENTIFY DEVICE and READ SECTORS to each of the
four legacy ATA channels and compares the 512 bytes.  That is the
`NvAtaFindStore()` comparison from `FSVariable/NvRuntimeFlush.c` with the
capacity check added, so two media that merely share their first sector are
not merged.  One legacy ATA channel can back at most one INT 13h drive, so a
channel that already matched a drive is skipped: without that, two disks made
by the same image builder (identical protective MBR, identical capacity) both
matched the FIRST channel, and a third medium visible only through INT 13h
would have been suppressed for the wrong reason.  A full match means the native stack will publish the medium:
the INT 13h drive is **not** published - native wins.  A drive with no match
(the USB stick behind the BIOS's legacy USB emulation, or a controller not in
the native set) is published through INT 13h, because that is the only path
that can read it.  The probe is read-only and runs before the native stack
binds, so it depends on no native driver.  The trace is explicit:
`INT13: DEDUP disk 0x80 == ATA 1F0:master (...) - native BlockIo wins` and
`INT13: DEDUP summary suppressed=2 exposed=0 (one BlockIo per physical medium)`.

### `0012-duetpkg-ohci-usb-host-controller.patch`

Re-adds Intel's OHCI host-controller driver (`DuetPkg/OhciDxe`, ported from
`QuarkSocPkg` in edk2, BSD-2-Clause-Patent) - edk2-stable201808 has no OHCI
driver at all, and an AMD/nVidia board may expose only USB 1.1.  It is gated by
the same `[Depex]` as the other five USB drivers, so it is in the volume but
undispatched until `[U]`.

The port is not the stock file set: `OhciUsb2.c` wraps the controller as
`EFI_USB2_HC_PROTOCOL` (the protocol `UsbBusDxe` binds in this tree), the
binding start issues `OhciReset(GLOBAL)` (without it transfers time out on a
controller the firmware has touched), and the port-change state is latched
(`HcRhPortStatus.CSC` is set once and a BIOS OHCI driver may have cleared it;
`UsbBusDxe` only looks at ports with a change bit, so without the latch a
device the BIOS already saw stays invisible forever).  Its measured probe
(8/8 PASS, 64 MiB FAT volume over `PciRoot(0x0)/Pci(0x2,0x0)/USB(0x0,0x0)/
HD(1,MBR,...)`) is `hw/duet/ohci-probe/RESULT_ohci.json`.

Without `UsbBusDxe`/`UsbMassStorageDxe` in the same volume an OHCI driver
publishes no block device - which is why 0012 lands together with the two
class drivers 0010 adds, not on its own.

### `0013-duetpkg-pci-scan-hidden-function0.patch`

Fixes the enumeration of a multi-function PCI device whose **function 0 does
not answer** while its later functions do.  Both scanners carried the stock
201808 short-cut:

```c
if (EFI_ERROR (Status) && Func == 0) {
    break;                  // "no Function 0" => skip the device
}
```

so functions 1-7 were never probed.  The ICH7 USB controllers are exactly that
shape (00:1d.0-3 and 00:1d.7, i.e. a sparse multi-function device); on the
P5G41T-M LX board the firmware reported no USB controller at all while
`00:1f.2` on the same bus enumerated.  Clover's legacy fork
(`OsxPciBusNoEnumerationDxe/PciEnumeratorSupport.c`) had already removed this
break; 0013 does the same in:

* `DuetPkg/PciBusNoEnumerationDxe/PciEnumeratorSupport.c` - functions 1-7 are
  scanned even when function 0 does not answer; the `IS_PCI_MULTI_FUNC`
  shortcut is kept for the case where function 0 *was* read;
* `DuetPkg/PciRootBridgeNoEnumerationDxe/PcatPciRootBridge.c` - a missing
  function does not end the device scan; every answering function's BARs
  reach the root bridge's published apertures.

The full reasoning, the Clover diff and the Bochs control are in
[`../../docs/PCI_USB_ENUMERATION.md`](../../docs/PCI_USB_ENUMERATION.md).

**Volume and loader measurement** (VS2019 14.29 / Python 2.7.18 / NASM 3.02).
The six drivers plus the dedup object do not fit the old 15-block envelope,
and no driver was dropped:

| | nine-patch | + block drivers only | **unified 0001-0013** |
|---|---:|---:|---:|
| `DUETEFIMAINFV.Fv` | 851,968 (13 x 64 KiB) | 983,040 (15) | **1,048,576 (16)** |
| used / free | 811,542 / 40,192 | 922,526 / 60,256 | **1,033,888 / 14,688** |
| `Efildr20` | 483,328 | 483,328 | **495,616** |
| `Efildr20Pure` | 398,794 | 432,701 | **469,290** |
| `DUETEFIMAINFV.z` | 302,454 | 336,421 | **372,960** |
| FV SHA256 | `585DFC37...FB0892` | `E5FADBAE...C6DFE354` | **`7E12BCDE...D6329EF`** |

The 16th block is arithmetic, not waste: 1,033,888 FFS bytes exceed 983,040
by 50,848, and **six** USB drivers (109,128 B: UHCI 16,652, EHCI 19,852, OHCI
22,764, UsbBus 20,236, UsbKb 15,436, UsbMassStorage 14,188), six storage
producers (110,984 B) and the INT 13h driver with its dedup object (18,004 B)
are all in the volume.  GenFds emits the smallest whole number of blocks;
14,688 B of the 1,048,576 are free.  The loader's page table sits at
`0x73000` because OHCI pushed `Efildr20Pure` from 461,805 B to 469,136 B, past
the `0x71000` offset; patch 0011 carries
`EFI_PAGE_BASE_OFFSET_IN_LDR = 0x73000` (`GenPage.c` plus the
`0x93000`/`0x73000` immediate pair in each of `St16_64.com`, `St32_64.com` and
`Start64.com`), so the table sits at `0x93000` and ends at `0x99000` - still
`0x7000` below the `0xA0000` VGA/EBDA hole.  The pure loader is 469,290 B
(61 B smaller than the 0013 build's 469,227 B), leaving 1,750 B of headroom
under the offset.  `Efildr20` is not
byte-reproducible across build roots (its PE debug records carry the absolute
edk2 source path); the **FV is**, and two clean builds at different paths
produced the same FV and `DUETEFIMAINFV.z`.  The measurements and what the
build gates on are in the next section.

**The diagnostic variant has its own loader envelope.**  Adding `UsbDiagDxe`
to the unified platform pushes the FV from 16 to **17 blocks** (1,114,112 B,
50,856 B free) and `Efildr20Pure` from 469,227 B to **476,821 B** (0x74695),
which is past the shipped `0x73000` page-table offset.  `build_usb_diag.ps1`
therefore moves the diagnostic loader to `-PageTableOffset 0x78000`
(`GenPage.c` plus the `0x98000`/`0x78000` immediates in
`St16_64.com`/`St32_64.com`/`Start64.com`) **in the scratch tree only**, and
passes the matching `-f`/`-b` pair to GenPage.  The diagnostic table runs
`0x98000..0x9E000` (still 0x2000 below the VGA/EBDA hole) and the diagnostic
`Efildr20` is 516,096 B (0x7E000).  The shipped volume
(`7E12BCDE...D6329EF`) and its `3E01A64B...` loader blob are untouched: patch
0011 and `hw/blobs/duet/fv` keep the shipped `0x73000` envelope.  A clean build
from a deleted `Build/` tree and a GenFds/PostBuild rerun both produced the
same diagnostic FV (`CF8B726B...2E607174`) and the same loader
(`7A2E3AA3...738A20E2`); the assembled USB image is 269,980,672 B
(`71A24A79...AB58213`).

The panicking attempt at this image was **not** the 17-block volume.  Its
PostBuild log shows `LzmaCompress` failing to open
`DxeCore.efi` and `EfiLdrImage` failing on `DxeMain.z`, so the artifact carried
a 36,970-byte `Efildr20Pure` (instead of 476,821 B); the APIC write at 32 s was
the truncated loader executing, not an envelope overflow.  The script fails if
`DxeCore.efi` is missing and checks `Efildr20Pure <= offset` and
`Efildr20 == offset + 0x6000` before it reports a bootable image.

### Reproducibility: the FV is the contract, the loader is path-dependent

Three facts, measured on this host (VS2019 14.29.30133, Python 2.7.18, NASM
3.02):

* **`DUETEFIMAINFV.Fv` is path-independent and reproducible.**  Two clean
  `edk2-stable201808` trees at different absolute paths, with the same
  thirteen patches and toolchain, build the same
  `7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF`
  volume and the same `DUETEFIMAINFV.z`.
* **`Efildr20` is path-dependent.**  `PostBuild` LZMA-compresses the
  standalone `DxeCore.efi` / `DxeIpl.efi`, and their PE debug records embed
  the absolute edk2 source path (the compiler is handed paths below
  `%WORKSPACE%`, which `build.py` lowercases, so the records read
  `c:\users\...\tmp\0013-build\edk2-a\MdePkg\...`).  The same series built at
  `tmp\0013-build\edk2-a` and `tmp\0013-build\edk2-b` produced the same FV but
  `Efildr20`
  `C27A16BF01DE53D169450EB0D0226DD73902339E676FD98EEF523754C0AE7DEE`
  (`Efildr20Pure`
  `405595151351F4169CA74A50219611D7D8315E15B926539DCC32411164B865AD`,
  469,227 B) from `edk2-a`, and
  `167C0E51812A0B9CE6F34DAA338B27C6425449F32EA938D2512CC74399F6FDD7`
  (`Efildr20Pure`
  `6CC5AA0C217D775FA1F39F4501A7B8D6C3174C25DA46B6F805900D9C21941648`,
  469,232 B) from `edk2-b`.  The shipped `3E01A64B...` blob is
  the `edk2-a` build; that path is the only reason its loader hash is
  meaningful.
* **The assembler is part of the FV contract too.**  The same `IoFifo.iii`
  assembled by the pinned NASM 3.02 and by NASM 2.16.03 gives different
  421-byte objects (`C07CB7B6...` vs `82AB8C38...`), and a full build on this
  host with 2.16.03 produced FV `6167ECA5...`, which the 0013-era gate
  (`C9AC7280...`) rejected.  That is why the CI installs NASM 3.02; no loader
  check depends on the assembler version.

The **FV hash is therefore the reproducibility contract**, and the loader is
validated by **size and internal consistency**, never by hash.  `build_fv_ci.ps1`
refuses a build unless:

* `Build\...\X64\DxeCore.efi` exists (PostBuild's first input; without it the
  stock script emitted a 36,970-byte `Efildr20Pure` and still exited 0);
* `Efildr20Pure` fits under the page-table file offset compiled into
  `BaseTools\Source\C\GenPage\GenPage.c` (patch 0011: `0x73000`), so the
  table cannot overwrite the compressed loader;
* `Efildr20` is exactly that offset + `0x6000` (the six 4 KiB identity
  tables GenPage appends) - 495,616 B for the shipped envelope.

Those checks run before anything is copied to the output directory, so a
failed build cannot leave a previous run's accepted pair behind.  The
companion fix is in `hw/duet/patches/0005`: `DuetPkg/PostBuild.bat` exits
non-zero at the first failed step instead of returning the status of its last
command, and `build.py` propagates that non-zero exit instead of returning
the pre-PostBuild status.  The controlled experiment (DxeCore.efi deleted) is
in the build section below.

**NVMe is present, and the boot driver is proved in Bochs but not on a
board.**  Upstream Bochs 3.1 has no NVMe model; **patch 0017** adds a small
NVMe 1.3 controller (presence is `BX_NVME=1`, backing file `BX_NVME_IMG`) and
`hw/bochs/nvme/run-nvme.ps1` shows the DUET `NvmExpressDxe` bind, enumerate the
namespace and write/read it back, with a must-fail arm that runs the same
image without the model (`hw/bochs/nvme/README.md`).  That is a model-backed
proof of the driver, not a board result.  The BAR0 diagnostic extension - walk every `PciIo` handle,
print vendor:device/class and every BAR's type/base/length, and compare each
base with the root bridge's `Configuration()` descriptors - is a **follow-up**;
until it runs on the board, "NVMe works" is not claimed.
### The Bochs proof of the unified volume

The release image assembled from this FV (the committed `Efildr20`
`3E01A64B66ACFA80DA053E51569FDD211B1A9D3A68958DB0482AE3637A516DD6`,
495,616 B, with the menu and driver built from source) was booted in Bochs 3.1
+ SeaBIOS 1.16.0 (`core2_penryn_t9600`, 1 GiB, `ips=200000000`, the pinned
`tmp/roms/bios.bin-1.16.0` and `VGABIOS-lgpl-latest.bin`) through the committed
loader.  The menu is the shipped `Sse42HvBootMenu.efi` or the install-autotest
build of the same source (mode 1 install / mode 3 verify-only; the defines are
test-only and never in a release).

**Two ATA disks -> two volumes, not four.** COM1, 2-disk run:

```
INT13: DEDUP disk 0x80 == ATA 1F0:master (527306 sectors) - native BlockIo wins
INT13: DEDUP disk 0x81 == ATA 170:master (262144 sectors) - native BlockIo wins
INT13: DEDUP summary suppressed=2 exposed=0 (one BlockIo per physical medium)
SSE42HV-BOOTMENU: volume 0 label=SSE42HV hd0p1 bytes=268932096
SSE42HV-BOOTMENU: volume 1 label=TARGET hd1p1 bytes=104857600
SSE42HV-BOOTMENU: diag media sfs_handles=2 block_handles=4 volumes_opened=2 ...
SSE42HV-BOOTMENU: entries=1
```

`block_handles=4` is two disks x (whole disk + partition); the two INT 13h
whole-disk handles were suppressed before `PartitionDxe` could bind them
(without that, four volumes, `hd0p1`..`hd3p1`).

**The installer picks the native path.** Install autotest mode 1 scans exactly
two disks and selects disk 1:

```
SSE42HV-INSTALL: autotest scan disk 0: 257 MiB ... MBR ... not installable
SSE42HV-INSTALL: autotest scan disk 1: 128 MiB style=GPT esp=1 ... stage 1 missing
SSE42HV-INSTALL: |   Selected : disk 1 rw 128 MiB
SSE42HV-INSTALL: |   Path     : PciRoot(0x0)/Pci(0x1,0x1)/Ata(Secondary,Master,0x0)
SSE42HV-INSTALL: autotest install verified=1 stage1=1 vbr=0 files=1 detail=... read-back verified
SSE42HV-INSTALL: autotest after disk 1: ... verdict=healthy
SSE42HV-INSTALL: autotest done
```

The path is the native `PciRoot/Pci/Ata(Secondary,Master)` node, not
`VenHw(...81)`; the write, read-back and re-scan ran through
`AtaAtapiPassThru -> AtaBus -> ScsiBus -> ScsiDisk`.  Mode 3 (verify only)
passes too, with `verified=0` and no writes.

**The USB stick still appears.** The same loader booted as an OHCI USB
mass-storage device (`usb_ohci`, `proto:bbb`) with no ATA disk:

```
INT13: DEDUP disk 0x80 no legacy ATA match - INT13 exposes it (USB/legacy medium)
INT13: DEDUP summary suppressed=0 exposed=1 (one BlockIo per physical medium)
SSE42HV-BOOTMENU: volume 0 label=SSE42HV hd0p1 bytes=268932096
SSE42HV-BOOTMENU: entries=0
```

No legacy ATA channel holds that sector, so the INT 13h drive is published and
the menu mounts the stick - the "unmatched drive is still exposed" half of the
rule.  The USB host stack itself is depex-gated and stayed undispatched; the
path is the BIOS's INT 13h, exactly the board's legacy-USB world.

**The `[U]` path, end to end, with INT 13h absent.**  This is the arm the
previous rounds never ran: the volume used for this run was built from the
series with `INT DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf` commented out of
`DuetPkg.fdf` (test-only; the shipped FV is unchanged and still carries it, and
`tools/fv_block_producers.py` fails on this volume exactly because the INT 13h
file is gone).  The boot disk therefore came up through
`AtaAtapiPassThru -> AtaBus -> ScsiDisk` with **no INT 13h producer in the
firmware at all**, and an OHCI stick (`usb_ohci`, `proto:bbb`, 128 MiB,
label `USBTARGET`) was attached to the emulated controller.  The menu build
carries `SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` (test-only define; it calls the
same `UsbNativeClaimAndRescan()` the `[U]` key handler calls, because this
firmware's 8042 has scanning disabled and cannot be typed into headlessly).
COM1, in order:

```
SSE42HV-BOOTMENU: VOLDIAG handles: BlockIo=2 DiskIo=2 SimpleFs=1 Partition=1
SSE42HV-BOOTMENU: volume 0 label=SSE42HV hd0p1 bytes=104857600
SSE42HV-BOOTMENU: USB native begin - claiming the controllers; the BIOS USB emulation (and INT13 USB) stops now
SSE42HV-BOOTMENU: USB native claim status=Success controllers=2
SSE42HV-BOOTMENU: USB connect-until-stable ok passes=1 usbio=1 blockio=4
SSE42HV-BOOTMENU: rescan remount 1 label=USBTARGET hd1p1 disconnect=Success connect=Success
SSE42HV-BOOTMENU: volume 1 label=USBTARGET hd1p1 bytes=104857600
SSE42HV-BOOTMENU: entry 1 volume=USBTARGET hd1p1 path=\EFI\BOOT\BOOTX64.EFI what=generic
SSE42HV-BOOTMENU: diag volume block=2 part=1 fs=FAT32 label=USBTARGET bytes=104857600 esp=1 ...
SSE42HV-BOOTMENU: diag media sfs_handles=2 block_handles=4 volumes_opened=2 entries=1 fat32=4 ... verdict=media
SSE42HV-BOOTMENU: USB native result blocks 2->4 new_blocks=2 volumes 1->2 entries=1
SSE42HV-BOOTMENU: USB native OK - native mass storage published 4 block(s), 2 volume(s)
```

The `[D]` media page (and COM1, at every enumeration) now also carries the
producer split and the PCI answer, so `blk=11` on the board explains itself:

```
SSE42HV-BOOTMENU: VOLDIAG blockio drivers: int13=N usb=N ata=N other=N total=N
SSE42HV-BOOTMENU: VOLDIAG pci: PciIo=N 1d fn0-7=PPPP---P valid=1
```

`int13` counts the handles carrying `Int13BlockIoDxe`'s vendor node, `usb` a
`USB()` node, `ata` an ATA/SATA/SCSI node and `other` the rest; the four sum to
`BlockIo`.  `PciIo` is the number of published `EFI_PCI_IO_PROTOCOL` handles (0
means none at all), and the mask is the root bridge's own `00:1d.0-7` read, the
same characters the diagnostic image prints.  On the board the expected reading
is `PciIo=9`-ish (the five controllers plus the other PCI functions) and
`1d fn0-7=PPPP---P`; see `docs/PCI_USB_ENUMERATION.md`.

So, measured: the policy installs, `gDS->Dispatch()` runs the six gated
drivers, the connect-until-stable loop settles after **1** pass with **1**
`UsbIo` handle, the OHCI port enumerates, `UsbMassStorageDxe` publishes a
`BlockIo`, `PartitionDxe` and `FatDxe` bind it, and the menu finds **one more
volume** (`USBTARGET`, `hd1p1`, 104,857,600 B, FAT32, with `\EFI\BOOT\BOOTX64.EFI`
on it) where there was none.  `new_blocks=2` is the USB whole-disk handle plus
its partition; `usbio=1` is the single enumerated device.

`Sse42HvUsbNativeClaim()` looks the DXE Services table up through
`gST->ConfigurationTable`, because DxeCore publishes that table with
`CoreInstallConfigurationTable()` (a
`gBS->LocateProtocol(&gEfiDxeServicesTableGuid)` lookup always fails, the
error is only a `DEBUG()` compiled out in RELEASE, `Dispatch()` never runs,
and `ConnectController()` returns `EFI_NOT_FOUND` for both controllers -
`controllers=2 usbio=0 new_blocks=0`, no volume).  The numbers above are from
this build.

**The no-media and media-present arms.**  The same rig, with a
menu build carrying `SSE42HV_BOOTMENU_USB_NATIVE_AUTOTEST` +
`SSE42HV_BOOTMENU_USB_CLAIM_ONLY_AUTOTEST` (the claim and the bounded
connect loop, without the post-claim deep rescan Bochs' BOT model stalls in)
+ `SSE42HV_BOOTMENU_DIAG_AUTOTEST`, on a volume built from this series with
`INT DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf` commented out (test-only;
the shipped FV is unchanged and still carries it).  The no-media LUN is
produced by a **test-only** `UsbMassBoot.c` fixture that answers READ
CAPACITY(10) with the all-ones placeholder and READ CAPACITY(16) with MEDIUM
NOT PRESENT - only the device's answers are replaced; the firmware's own
state handling (the pre-zero in `UsbBootReadCapacity16()` and
`UsbMassInitMedia()`'s no-media branch) runs unmodified.  Fixture FV
`AE348C374070F3F887D697D17EC9D945CCD1A73F65F57A65A9FA2EE910F64EAC`
(`Efildr20` `CC231EAA1928A7B6D6EAE6F866BE747E5C2A3069AD754B0D807C8D4457F386FE`),
UHCI port 1 = one 16 MiB USB disk, COM1 in order:

```
SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=Success controllers=1 stable=1 passes=1 usbio=1 blockio=4
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  fallback: a FAT32 volume carries \EFI\BOOT\BOOTX64.EFI
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  media: EFI_BLOCK_IO=4 SimpleFileSystem=1 opened=1 entries=1
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  VOLDIAG: BlockIo=4 DiskIo=4 SimpleFs=1 Partition=1 opened=1 rejected=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk02/04 2048B last=0 id=0 mbr=NOMED pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=1 rm=1 mp=0 sfs=0 lp=0 dio=1 s0=00000000 PciRoot/Pci(1,1)/Ata(1,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    read: No Media (0x800000000000000C)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk04/04 512B last=0 id=0 mbr=NOMED pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=0 rm=0 mp=0 sfs=0 lp=0 dio=1 s0=00000000 PciRoot/Pci(1,2)/USB(0,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    read: No Media (0x800000000000000C)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=    note: no media
```

`blk04` is the published no-media USB LUN: **`BlockSize` 512**, `LastBlock`
0, `MediaId` 0, `MediaPresent` 0, and `DiskIo=1` on the handle  (`DiskIo=4`
for four `BlockIo` handles); `Partition` stays 1 (the boot volume) and no
`SimpleFileSystem` appears, so the layers above decline with
`EFI_NO_MEDIA`, visibly.  Bochs' USB disk reports the INQUIRY removable bit
as 0, so Partition declines at its media gate rather than probing; the empty
ATAPI bay (`blk02`, 2048 B, `rm=1 mp=0 dio=1`, `read: No Media`) is the same
downstream behaviour for a removable no-media LUN.  The media-present arm
repeats the run with the shipped (gated) volume minus the INT13 producer
(`6194F5307F1EED37535D7FD3E9CF94C44C536DFFE9D9DD533FBCA6DB090147C1`) and a
100 MiB FAT32 `USBTARGET` stick:

```
SSE42HV-BOOTMENU: USB native AUTOTEST claim-only status=Success controllers=1 stable=1 passes=1 usbio=1 blockio=5
SSE42HV-BOOTMENU: diag volume block=3 part=1 fs=FAT32 label=USBTARGET bytes=104857600 esp=0 efidir=0 bootdir=0 loader=0 note=
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  VOLDIAG: BlockIo=5 DiskIo=5 SimpleFs=2 Partition=2 opened=1 rejected=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk04/05 512B last=206847 id=2 mbr=55AA pt=1 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  ro=0 rm=0 mp=1 sfs=0 lp=0 dio=1 s0=00000000 PciRoot/Pci(1,2)/USB(0,0)
SSE42HV-BOOTMENU: diag-snapshot after-claim line=blk05/05 512B last=204799 id=2 mbr=55AA pt=0 same=none
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  vol3.1 FAT32 "USBTARGET" 100MiB esp=0 efi=0 boot=0 load=0
SSE42HV-BOOTMENU: diag-snapshot after-claim line=  vol4.1 FAT32 "USBTARGET" 100MiB esp=0 efi=0 boot=0 load=0
```

That is the `#7` target reproduced through the native stack: `blk04` is the
stick's whole-disk `BlockIo`, `blk05` the `HD(1)` partition child, and
`vol3.1` is `FAT32 "USBTARGET"` at **104,857,600 B** (the same number as the
`#7` run).  The volume the menu booted from is a 640 MiB ATA image, hence the
`609MiB` rows next to it.  The pre-fix A/B (the same fixture with
`BlockSize = 0` restored) is recorded in
[`../docs/out/USBMASS_BLOCKSIZE_AB.md`](../docs/out/USBMASS_BLOCKSIZE_AB.md).

**ATA-only control.** The two-disk runs above are ATA-only and the install
autotest completes with `verified=1 ... verdict=healthy`, so the block-driver
work's ATA control still passes with the dedup rule active.  The loader's 4 KiB
page-table move (`0x70000 -> 0x73000`) is exercised by every one of these
boots: the 1,048,576-byte FV is decompressed after `GenPage` placed the table at
`0x91000`, and BDS reaches the menu; the loader hash tested is the committed
`3E01A64B...` blob.

**What Bochs cannot exercise**: the board's AMI SMM-assisted legacy USB
handler; a drive that really has **no EDD** (SeaBIOS always offers EDD, so the
CHS path is compiled and inspected but not exercised); a 4 KiB-sector INT 13h
disk; a BIOS that refuses `AH=43h` and must fall back to CHS `AH=03h` (SeaBIOS
implements the extended write, so the fallback is compiled and inspected, not
measured); a genuinely write-protected medium; a board whose BIOS cache returns
a stale sector after a write (the driver's `AH=0Dh` reset is issued for exactly
that case, but SeaBIOS is cache-coherent in the test rig); and a real NVMe
device - the model of patch 0017 is a model, and no physical controller has
been driven.  Writes **are** measured: the install
autotest writes the stage-1 MBR and an ESP file through the native path and
reads them back (`verified=1`), and the configuration save/reload and `NVF`
arms still write through INT 13h.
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

`DuetPkgX64.dsc` / `DuetPkg.fdf` / `DuetPkg.dec` / `DuetPkg/PostBuild.bat` /
`BaseTools/Source/Python/build/build.py`:

* `BUILD_TARGETS = DEBUG|RELEASE` (the shipped images are RELEASE);
* `PcdMaxVariableSize = 0x1000` - the default 1 KiB cap is tight for the
  Windows installer's `Boot####` entries (full device path plus optional data)
  in a 16 KiB store;
* build and flash `Launcher.inf`, `BiosBlockIoDxe.inf` and `NvTest.inf`;
* drop `GraphicsConsoleDxe` from the FDF (the images use the text console and
  the hardware ConOut milestones);
* publish `gDuetNvFlushProtocolGuid` in the package DEC;
* `PostBuild.bat` fails fast: every `LzmaCompress`, `EfiLdrImage`, `copy` and
  `GenPage` call is followed by `if errorlevel 1`, which prints the failing
  step and exits 1.  The stock script checked nothing, so a missing
  `DxeCore.efi` produced a truncated loader with exit 0 (see "Reproducibility"
  above); a missing-argument invocation exits 2 instead of falling through;
* `build.py`: the PostBuild handler sets `ReturnCode = POSTBUILD_ERROR` before
  `Conclusion = "Failed"`.  The 201808 code logged `error F008: Postbuild
  process is not success!` and printed `- Failed -`, but returned the
  pre-PostBuild status (0), so a direct `build.py` caller still treated the
  truncated build as a success.  (The shipped path is `build_fv_ci.ps1`, whose
  loader guard also catches this state, so the two fixes overlap on purpose.)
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
   (kept for provenance; it is not in the firmware volume).

The unified thirteen-patch series builds with exactly this recipe
(VS2019 14.29.30133, Python 2.7.18, NASM 3.02): `build_duet_rel.cmd`
compiled the modules and exited 1 at its own GenFds step as documented, then
`build_fv.cmd`/`build_fv_ci.ps1` produced
`Build\DuetPkgX64\RELEASE_VS2015x86\FV\Efildr20`, SHA256
`3E01A64B66ACFA80DA053E51569FDD211B1A9D3A68958DB0482AE3637A516DD6`
(`DUETEFIMAINFV.Fv`
`7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF`,
**1,048,576 bytes, 16 x 64 KiB blocks**; `Efildr20Pure`
`0F994CF88BBB8035E4968BABDE2A998A3E3A3BB0C1AC1DA18B7D5E0B1C984E42`,
469,290 bytes).  The volume needs the 16th block: the FFS files total
1,033,888 B used, 50,848 B more than the 15-block 983,040 B envelope, and all thirteen
drivers are present.  The loader is 495,616 B (not 483,328): the boot page
table moved from `0x70000` to `0x73000` so the 469,290-byte pure loader fits
under it, with the table still ending at `0x99000`.  That loader is what is
committed in `hw/blobs/duet/fv`; the release image is assembled from it by the
release gate, and this host booted the assembled image through SeaBIOS as an
ATA disk, as two ATA disks and as an OHCI USB disk to the menu (see the Bochs
proof above).

## Building the FV in CI, and proving the blob

`build_fv_ci.ps1` is the scripted form of the recipe and needs no checked-in
binaries: it creates `Conf/` from `BaseTools/Conf/*.template` with the
discovered v142 toolset paths, builds the 201808 BaseTools C tools from source
(with `/WX` removed and Pccts `antlr`/`dlg` built first - the 2018 headers warn
under modern MSVC), provides the `Trim`/`GenFds` Python 2.7 entry points the
frozen BaseTools would have provided, and runs
`BaseTools/Source/Python/build/build.py`.

The `build.yml` job `duet-fv` (windows-2022, gating) installs Python 2.7.18 and
NASM 3.02, fetches `edk2-stable201808` at the tag commit, applies the thirteen patches, runs the script
and **fails unless `DUETEFIMAINFV.Fv` equals
`7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF`**.  The same
script reproduced that volume byte-for-byte on the development host (VS2019
14.29, NASM 3.02) from two clean trees at different paths.  `Efildr20` is
uploaded with the FV, but its hash is not the reproducibility contract:
PostBuild LZMA-compresses the standalone `DxeCore.efi`/`DxeIpl.efi`, whose PE
debug records embed the absolute edk2 source path, so the wrapper differs when
the tree is built from a different root even though the volume is identical
(measurements in "Reproducibility" above).  The shipped loader remains the
locally built `3E01A64B...` blob; the CI job proves the FV inside it.

Before the FV hash is even checked, the script validates the loader envelope
(see "Reproducibility" above): `X64\DxeCore.efi` must exist, `Efildr20Pure`
must fit under the page-table offset read from the patched `GenPage.c`, and
`Efildr20` must be exactly offset + `0x6000` bytes.  A build that fails any of
those publishes nothing - not even a stale pair from an earlier run, because
the output files are removed at start and the `SHA256SUMS` file is written
only after every check passes.  The `Efildr20` hash itself is deliberately not
pinned: it is path-dependent, and a legitimate build from another root must
still pass.

The guard closes a measured hole.  With `DxeCore.efi` deleted, the stock
`DuetPkg/PostBuild.bat` prints `Error: Can not open input file` and
`EfiLdrImage: ERROR 0001`, then **exits 0** because it has no `if errorlevel`
between its steps and returns the status of its last command (`GenPage`).  It
leaves `Efildr20Pure` = 36,970 B and an `Efildr20` padded to the shipped
495,616 B; without the guard `build_fv_ci.ps1` accepts that pair (the FV is
still the 0013-era `C9AC7280...`) and the only symptom on hardware is the
768-line `>>PANIC<< APIC write at unaligned address` stream from the truncated
loader.  Patch 0005 makes `PostBuild.bat` exit 1 at the first failed step and name
it (`LzmaCompress DxeMain.z (DxeCore.efi)` for this experiment); the guard
above rejects the same state even if a future script regresses.  The same
patch also fixes the second half of the hole: the 201808 `build.py` logs
`error F008: Postbuild process is not success!` and prints `- Failed -`, but
returns the status computed *before* PostBuild (0), so it must set
`ReturnCode = POSTBUILD_ERROR` in the handler for the failure to reach the
caller's exit code.  Both behaviours were reproduced end-to-end on this host
with the shipped FV: before the fix the script exited 0 with a 47CC0366...
loader; after it, the build exits non-zero and publishes nothing.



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
| `nmake_proxy.c`, `nmake_proxy.exe` | tiny `nmake` shim for the EDK2 build on this host |
| `bs32.dis.txt` | annotated disassembly of the patched VBR |
| `build.meta.txt`, `genfds*_cmd.txt`, `nmake_args.txt`, `bc_test.txt` | build provenance: exact commands and timing |

`nmake_env.txt` and `shell_env.txt` were deliberately **not** imported: they
are full environment dumps that embed the machine-specific DeepSeek Harness
install path, and `build_fv.cmd` / `build_duet_rel.cmd` set every variable
needed for the build themselves. They are not build inputs.

## Small binaries kept here

[`../blobs/duet`](../blobs/duet) contains the irreplaceable small outputs:

* `fv/DUETEFIMAINFV.Fv` (1,048,576 B), `fv/Efildr20` (495,616 B),
  `fv/Efildr20Pure` (469,290 B);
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
back through Bochs). Use the manifest hash, not the `.sha256.txt`.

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

## History notes

* Upstream `edk2-stable201808` is commit
  `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea`
  (`MdePkg Cper.h: Add generic error macros for ARM platform`).
* The first hosted `duet-fv` run (`47939482899`) failed its fetch/patch step
  because the patches had been rewritten to LF.  The `duet-fv` job has been
  gating since its first hosted green run, `47943729662`.
* Earlier builds used `0x71000` as the page-table offset; the 0013 round grew
  the pure loader to 469,227 B.
* The unified thirteen-patch volume and loader were measured on 2026-12-10;
  the panicking attempt at the diagnostic image of that date is recorded above,
  as is the same-day measurement of the missing-`DxeCore.efi` hole.
* The unified thirteen-patch series was rebuilt with the documented recipe on
  2026-12-10.
* Earlier rounds recorded `995343BC...` and `7A2E3AA3...` for other scratch
  roots.
* This arm found and fixed a real bug: the first version of
  `Sse42HvUsbNativeClaim()` looked the DXE Services table up with
  `gBS->LocateProtocol(&gEfiDxeServicesTableGuid)`, which always failed; the
  error was only a `DEBUG()` (compiled out in RELEASE), `Dispatch()` never
  ran, and `ConnectController()` returned `EFI_NOT_FOUND` for both
  controllers.  The fix walks `gST->ConfigurationTable`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | c5697b4 | docs: correct the DUET patch-series path counts (73/34 -> 76/37) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-11 | 2a56b09 | duet: publish a sane BlockSize for a no-media USB LUN |
| 2026-12-11 | 6fbeb18 | docs: make the repin's own numbers add up, and describe the merged [D] page |
| 2026-12-10 | 3ba9799 | duet: publish no-media LUNs as empty, refuse short FAT BPB - no-media LUN leaves MediaPresent = FALSE, LastBlock = 0 and MediaId = 0 (the earlier MediaId = 1 hid the first insert); FatOpenDevice refuses a 512-byte BPB on a 2048-byte-block device, which read every cluster at the wrong offset |
| 2026-12-10 | 55f5618 | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | 1771405 | duet: fail the build when PostBuild cannot assemble the loader |
| 2026-12-10 | 91fbb8e | tools(diag): derive the visibility geometry; build the 17-block diagnostic image |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-10 | 4d1fb23 | fix(duet,bootmenu): enumerate a hidden PCI function 0; paint [D] on the menu's surface |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 856c26e | fix(rig): the NVF arm proves the native path, not the suppressed INT 13h copy |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices - the undeduplicated handles gave four volumes (hd0p1..hd3p1) |
| 2026-12-09 | 894e2da | fix(duet): restore the legacy-USB handoff PCD; ship the USB diagnostic |
| 2026-12-09 | 99f0f05 | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-08 | f5eec94 | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | a8cee0f | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-07 | df74c3b | ci(duet): gate the DUET FV job now that the hosted run is green |
| 2026-12-07 | cf838a2 | ci(duet): apply the committed DUET patches byte-exactly |
| 2026-12-07 | ebd858e | build(duet): rebuild the FV in CI from source |
| 2026-12-07 | c3d198d | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-06 | ca222b2 | hw/duet: correct the invented copyright holder and drop env dumps |
| 2026-12-06 | 8e8021c | hw/duet: import DUET/CSM patches, scripts and the image build recipe |
