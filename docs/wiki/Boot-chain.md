# Boot chain

There are two ways into the same firmware and the same boot manager: a legacy
BIOS reading LBA 0, and native UEFI firmware reading the ESP.  Both end at
`\EFI\BOOT\BOOTX64.EFI`, this project's boot manager, which starts the
hypervisor and then the loader the operator selects.

```
legacy BIOS (the target board)
  BIOS POST
    -> LBA 0, bytes 0..445        stage 1: protective MBR, 446 bytes
    -> the ESP's boot sector      DUET's patched FAT32 VBR (bs32) + this ESP's BPB
    -> \EFILDR20                  the patched DUET firmware volume
    -> DUET BDS                   \EFI\BOOT\BOOTX64.EFI
    -> the boot manager           loads \Sse42HvDxe.efi FIRST, checks its status
    -> the loader you select      VMLAUNCH at driver entry (entry-time default on VT-x)
    -> the OS loader and kernel   running in VMX non-root

native UEFI (OVMF, Clover in UEFI mode, a modern board)
  firmware -> \EFI\BOOT\BOOTX64.EFI -> the boot manager -> \Sse42HvDxe.efi
           -> the loader you select -> VMLAUNCH at driver entry (entry-time default on VT-x;
                                        the AMD-V backend keeps the ExitBootServices launch)
```

The two paths are not two installers.  The install feature writes the four files
and the two boot sectors onto an ESP that UEFI firmware already boots, so the
same ESP serves both:

```
legacy BIOS:  LBA 0 -> stage 1 -> ESP VBR -> \EFILDR20 -> DUET -> \EFI\BOOT\BOOTX64.EFI -> menu
native UEFI:  firmware -> \EFI\BOOT\BOOTX64.EFI -> menu
```

The native-UEFI path is a **design consequence, not a measured arm**: the rig is
a legacy-BIOS rig, and no UEFI firmware has been pointed at an installed disk
([`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
"What is measured, and what is not").

## 1. What each stage is, and where it lives

| Stage | What it is | Implemented in |
|---|---|---|
| BIOS POST | the board's firmware, loading LBA 0 | the board |
| stage 1 | 446 bytes of 16-bit real mode in the protective MBR's code area; reads only | [`hw/install/gptstage1.asm`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/gptstage1.asm), assembled by `mk_gptstage1.py` |
| ESP VBR | DUET's pinned FAT32 boot sector (`bs32-vbr-fix.com`) with **this ESP's own BPB**, `BPB_HiddSec` forced to the ESP's start LBA | [`hw/install/mk_gptvbr.py`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/mk_gptvbr.py), written by `WriteEspVbr()` |
| `\EFILDR20` | the DUET firmware volume, `edk2-stable201808` plus thirteen patches | [`hw/duet/patches/`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/patches), [`hw/duet/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/README.md) |
| boot manager | `\EFI\BOOT\BOOTX64.EFI`; not a driver, does not touch VMX, MSRs, ACPI or the memory map | [`hw/release/bootmenu/Sse42HvBootMenu.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/bootmenu/Sse42HvBootMenu.c) |
| driver | `\Sse42HvDxe.efi`; CPU gate, KAT, VMX bring-up, S3 policy, the `gBS->ExitBootServices` wrapper | [`Sse42HvDxe.inf`](https://github.com/ejtagle/Sse42Hv/blob/master/Sse42HvDxe.inf), [`hw/platform/DxeMain.c`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/platform/DxeMain.c) |
| the loader | whatever the operator selects (Windows Boot Manager, a Linux shim/grub, a UEFI shell) | the OS |

On the **release stick** the first link is different: LBA 0 is DuetPkg's
`Mbr.com` plus one active partition entry of type `0x0C`, not stage 1.  Stage 1
is what the installer writes onto a **GPT disk**, where the protective MBR code
area is otherwise zeroes
([`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md),
[`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md)).

## 2. Stage 1: the 446 bytes a BIOS runs first

Stage 1 is the only code in the repository that a BIOS reaches before any of
this project's firmware exists, and the only code that lives next to a partition
table, so it is deliberately dumb
([`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md)):

1. require `INT 13h` extensions (`AH=41h`, `BX=0x55AA`);
2. relocate its own 512-byte sector to `0x0600` and continue from the copy (the
   VBR has to end up at `0x7C00`, where this code was loaded);
3. read LBA 1 and require `"EFI PART"`, `SizeOfPartitionEntry == 128`,
   `1 <= NumberOfPartitionEntries <= 128`, and a zero high dword in
   `PartitionEntryLBA`;
4. read the entry array one sector at a time and take the **first** entry whose
   type GUID is the EFI System Partition
   (`C12A7328-F81F-11D2-BA4B-00A0C93EC93B`);
5. read that partition's `StartingLBA` to `0x7C00`, require `0x55AA` at `+510`,
   and far-jump to it with `DL` = the BIOS boot drive.

It issues **no write** to any device, ever.  Its worst failure is "the machine
does not boot".  It is exactly 446 bytes: a `times 446 - ($ - $$)` guard stops
the build if the code grows, `mk_gptstage1.py` refuses any other size, and bytes
446..509 (the partition table) and 510..511 (`0x55AA`) are never part of the
image.  It only ever reads sectors; every failure paints a ten-character code on
VGA text row 1 and halts, with no reset and no retry:

| Code | Meaning |
|---|---|
| `S1: NO EDD` | the BIOS has no `INT 13h` extended-read support |
| `S1: BAD GPT` | no GPT header, bad field ranges, or a read failed |
| `S1: NO ESP!` | no entry with the ESP type GUID in the scanned array |
| `S1: BAD VBR` | the ESP's `StartingLBA` sector has no `0x55AA` |

The **active-partition flag is not a dependency**.  A BIOS loads LBA 0, checks
`0x55AA` and executes the code; the "there must be an active partition" rule
belongs to MBR *programs*, and stage 1 replaces that program - it parses the
GPT itself.  The only residual dependency is the board-level one every boot
shares: the BIOS must choose the disk as a boot device at all
([`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
"The active-partition convention belongs to MBR programs, not firmware").

## 3. The ESP boot sector: DUET's `bs32` with this volume's BPB

No patch to DUET's boot sector is needed; two fields have to be right, and both
come from the ESP itself:

* bytes **3..89** are the target volume's own BPB/EBPB, grafted in;
* **`BPB_HiddSec` (offset 28)** is forced to the partition's `StartingLBA`,
  because `bs32` adds it to every LBA it computes - a partition created by a
  tool that left it zero reads the wrong sectors and fails *silently*;
* the dword at `0x1FA` is zeroed (a second, legacy LBA offset that `bs32` adds).

`bs32` reads **one cluster of the root directory** and scans it for the 8.3
entries `EFILDR20` and `EFIVAR  BIN`, so both must be inside that window; and it
only loads the loader **after it has seen the NV-store entry**, so a volume with
`EFILDR20` and no `EFIVAR.BIN` halts.  The boot sector carries no error message
we can cite - its only printable strings are `INTEL`, `FAT32`, `EFILDR20` and
`EFIVAR  BIN` - so a failure here is a stop or a reboot, not a caption.  (The
FAT16 variant, `bs16`, does print `BError!`; that was measured when the FAT16
refusal was proved, see
[Installing](Installing).)

## 4. `\EFILDR20` and DUET

`\EFILDR20` is the patched DUET firmware volume: `edk2-stable201808` plus
thirteen patches
([`hw/duet/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/README.md)).
It is the UEFI environment that a legacy BIOS does not have: it brings up DXE,
publishes the console, enumerates block devices and runs BDS, which starts
`\EFI\BOOT\BOOTX64.EFI`.  Three of the thirteen patches are on the critical path to
reaching the menu:

* **0008**, `Int13BlockIoDxe`: every drive the firmware reports is exposed as a
  read-write `EFI_BLOCK_IO_PROTOCOL` through `INT 13h` (EDD `AH=41h`/`48h`/
  `42h`/`43h`, CHS `AH=08h`/`02h`/`03h` fallback), and the standard
  `DiskIo -> Partition -> FAT` stack mounts the volume the BIOS booted from -
  the path the board's BIOS has proved.  It also carries the CSM low-memory
  shrink (INT13 bounce 17 -> 4 pages, transfer cap `0xFE00` -> `0x3E00`).
  0003's single-drive `BiosBlockIoDxe` is retained in the series for provenance
  and is not in the FV;
* **0006**, the BDS EndOfDxe signal.  Without it `SecurityStubDxe`'s
  third-party-image deferral rejects every image outside the DUET firmware volume
  with `EFI_ACCESS_DENIED`, which includes `\Sse42HvDxe.efi` on the ESP - so the
  menu can exist but the driver cannot be loaded;
* **0007**, the `BiosVideoThunkDxe` `EFLAGS` fix.  On a machine whose graphics is
  a **PCI** VGA (the target board's G41 IGD), `BiosVideo` binds and calls
  `INT 10h` through its 16-bit thunk; without the fix, the thunk's return path
  pops an uninitialised `EFLAGS` with `TF=1`, which triple-faults BDS.  That
  is the current best candidate for the board's "printed `WELCOME TO EFI WORLD!`
  then went black" symptom, and the mechanism is confirmed
  ([`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md)).

The storage-side patches add the second producer only on request: **0009**
restores the legacy-USB handoff PCD (without it `EhciDxe`/`UhciDxe` reset a
controller the BIOS still owns and fail silently); **0010** re-adds the five
USB drivers, each `[Depex]`-gated on the `[U]` policy protocol, and the
Clover-grade ownership handoff; **0011** re-adds the ATA/SCSI/NVMe drivers and
the one-BlockIo-per-medium dedup rule; **0012** adds the OHCI host controller;
**0013** fixes the PCI scan of a multi-function device whose function 0 does
not answer.  The remaining four are about persistence and build shape: the
runtime NV flush and its reset hook (0001, 0002), the launcher and the build
configuration (0004, 0005).

`WELCOME TO EFI WORLD!` is the **high-water mark** on the board.  The board has
run two bootloader stacks and neither reached an OS
([`README.md` §8](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#8-project-status),
"Not verified").

### 4.1 The INT 13h path, and native USB on request

The default disk path is patch 0008's `Int13BlockIoDxe`: it enumerates every
drive the BIOS reports and exposes it as a read-write
`EFI_BLOCK_IO_PROTOCOL` through `INT 13h` (`AH=42h/43h` EDD, `AH=02h/03h` CHS,
geometry from `AH=08h`), and the standard `DiskIo -> Partition -> FAT` stack
mounts it.  The menu, the installer, the configuration file and the selected
loader read and write through that path on the default boot.  It is the path
the board's BIOS has proved: the AMI legacy-USB support owns the controller
before DXE starts.

Native USB is the second producer, and only on request.  The host controllers
(`UhciDxe`, `EhciDxe` and the OHCI driver from 0012), `UsbBusDxe`, `UsbKbDxe`
and `UsbMassStorageDxe` are in the volume but `[Depex]`-gated on
`gSse42HvUsbNativePolicyProtocolGuid`, which only the menu's `[U]` action
installs - DXE Core leaves them undispatched and nothing native binds at boot.
`[U]` runs the claim (the Clover-grade EHCI/UHCI ownership handoff), the
connect-until-stable loop and a rescan/remount, and the menu then lists the
volume the native stack publishes.  It is a one-way door for the boot: the
BIOS's legacy USB emulation (INT 13h USB and PS/2 keyboard emulation) stops
until a reboot.  ATA/SCSI/NVMe (0011) are added alongside, and the dedup rule
keeps one BlockIo per physical medium.

The native path's state is in
[`docs/CAPABILITIES.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/CAPABILITIES.md):
in Bochs the claim mounts a 100 MiB FAT32 stick and a no-media LUN publishes
`512B` with `DiskIo` bound; on the board `[U]` mounts the stick - the volume is
listed after the claim, and a WinPE 25H2 stick swapped in is enumerated and
lists its two bootable entries.  The selected entry shows the Windows logo and
then hangs (the known logo freeze).  UAS sticks are not supported
(`UsbMassStorageDxe` handles BOT and CBI only).  The full record is
[`docs/USB_NATIVE_HARVEST.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/USB_NATIVE_HARVEST.md).

That driver is read-write from the start, latches `Media.ReadOnly` only when
the BIOS itself reports write protection, and resets the drive after a write
so a later read cannot come from the BIOS's cache.  A read-only block device
would make the menu's configuration save, the GPT/ESP installer and
FSVariable's `\EFIVAR.BIN` discovery read-only too (`NVF: flush ... raw=0`).
The `NVF` arm in `rig.yml` is the permanent gate for that path.

The practical consequence for the harness is that a USB backing-file swap is
seen by **the same** block device and FAT mount, which is exactly what the deep
rescan (`R`/`Esc`) re-enumerates and remounts.

The one INT 13h path is also why the USB-boot arm must work with both ATA
channels disabled: a passing run cannot be the ATA path in disguise.

### 4.2 The SPI reader rungs, used only by `[V]`

The enable-virtualization flow is the only caller of the flash reader.  It tries
four rungs, in order, and **refuses rather than guesses**:

| Rung | Interface | What it does |
|---|---|---|
| 0 | the `4 GiB - flash size` memory alias | probes 1/2/4/8 MiB, requires the `AMIBIOSC` marker (AMI) or the Award reset vector at the top; **no register write** |
| 1 | Intel ICH7 legacy SPI at `RCBA + 0x3020` | `SPIS`/`SPIC`/`SPIA`/`SPID`, READ from the `OPMENU` slot holding `0x03`, 64-byte cycles |
| 2 | AMD SB600/SB700 at PCI `0:14.3`, BAR config `0xA0` | 8-byte FIFO, opcode `0x03`, three address bytes |
| 3 | nVidia MCP SMBus/GPIO at class `0x0c05`, BAR config `0x74` | five GPIO bits at `BAR+0x530`, mode-0 bit-bang, one CS# per block |

Rung 0 is preferred; if no alias candidate validates, the PCI IDs select
**exactly one** of rungs 1-3.  An unknown chipset is
`REFUSED_NO_KNOWN_SPI_CHIPSET` with both candidate IDs and **no MMIO write**.
The only writes in the SPI rungs are the cycle registers; the reader never
touches `BIOS_CNTL`, `BBAR`, `PBR*`, `OPMENU`, the AMD protection bits or a
program/erase opcode.

All three controllers are modelled in Bochs (patches 0009 and 0010) and the
**unmodified** `VtxReadRom()` reads a synthetic 1 MiB flash byte-identically
through each.  That is a model, not a board: real ROM Armor, GPIO routing, part
size and read timing are unproven, and the first real flash read is the board
experiment ([`docs/SPI_ROM_BACKENDS.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/SPI_ROM_BACKENDS.md) §5-§6).

## 5. The boot manager: driver first, fail closed

The boot manager is an application, not a driver.  It does not touch VMX, MSRs,
ACPI tables or the memory map.  Its order is fixed:

1. find `\Sse42HvDxe.efi` on the running volume (or any volume that carries it),
   `LoadImage` it, `StartImage` it, and check the returned status **and** that
   the hypervisor protocol is present;
2. if any of that fails, print `DRIVER FAILED - not starting anything` and halt -
   no menu, no guest.  A machine where the hypervisor is not live never reaches
   a screen that looks like success;
3. only then enumerate every `SimpleFileSystem` volume, list the known loader
   paths (`\EFI\BOOT\BOOTX64.EFI`, Windows, the Ubuntu/Fedora/Debian/openSUSE
   shims and grubs, rEFInd, systemd-boot, a UEFI shell) and boot the first entry
   after a 10 s timeout; the timeout boots **entry 1**;
4. if the list is empty it does not guess: it halts with
   `Halted: no bootable EFI media.  Reset the machine to try again.`

The status block above the menu is the driver's own report: KAT passed, VMXON
done, the logical CPU count from the MADT, and whether S3 is armed.  The
graphical page is drawn only after `StartHypervisor()` returned success, so a
failed driver cannot be followed by a menu.

The manager never calls `ExitBootServices`, so the hypervisor's deferred launch
happens inside the *selected loader's* `ExitBootServices`
([`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md)).

## 6. The driver, and the handoff

The driver entry point runs, in order: the CPU gate, the KAT battery, the
relocated image and per-CPU arena, AP bring-up and parking, MADT truncation, the
S3 policy, and the wrapper installed in `gBS->ExitBootServices`
([Architecture](Architecture) §5 and §10).  Nothing after that is boot-time: the
`VMLAUNCH` is deferred to the loader's `ExitBootServices`, and from then on the
loader and the OS run in VMX non-root, with `#UD`, CPUID, MSR, CR, I/O and
INIT/SIPI exits coming back into root.

## 7. Failure codes, by stage

The point of this table is that a failure names its stage before anyone reaches
for a debugger.

| Stage | What you can see | Where it is defined |
|---|---|---|
| stage 1 | `S1: NO EDD`, `S1: BAD GPT`, `S1: NO ESP!`, `S1: BAD VBR` on VGA text row 1, then a halt | `gptstage1.asm` |
| ESP VBR | a stop or a reboot, no message; a missing `EFIVAR.BIN` entry halts | `hw/install/README.md` |
| `\EFILDR20` / DUET | DUET's console (up to `WELCOME TO EFI WORLD!`), `SSE42HV-BDS:` debug prints, or a black screen / reset loop | `hw/duet/README.md`, patch 0006 |
| boot manager | `DRIVER FAILED - LoadImage returned %r`, `... entry point returned %r`, `... no hypervisor protocol after entry`, `DRIVER MISSING - \Sse42HvDxe.efi is not on any volume`, then the fail-closed halt `DRIVER FAILED - not starting anything`; `Boot failed: ...` for a selected entry; `Halted: no bootable EFI media...` | `Sse42HvBootMenu.c` |
| driver entry | `Sse42Hv: KAT PASS` / `Sse42Hv: KAT FAILED (<status>) - guest NOT launched` on the hardware console; a CPU-gate refusal returns from the entry point and the firmware continues natively | `hw/platform/DxeMain.c`, `hw/platform/CpuGate.h` |
| any fatal driver path | the panic screen with `FATAL: <path>`, a POST code (`0xE3` fail-closed, `0xE4` a thunk that turned paging on inside the thunk, `0xEE` a guest triple fault, `0xEF` the forced panic test) and the guest/root state | `hw/platform/Sse42HvPanic.c`, `hw/vmx/VmxExit.c` |
| the loader / OS | whatever that loader prints | the OS |

A frozen banner and a reappearing POST screen are **different failures** on the
board: a reset loop points at the PCI-VGA thunk fault, a freeze at the USB path.
[Limitations](Limitations) records that discriminator and why it is still an
open observation.

---

*Sources:* [`docs/INSTALL_FLOW.md`](https://github.com/ejtagle/Sse42Hv/blob/master/docs/INSTALL_FLOW.md),
[`hw/install/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/install/README.md),
[`hw/release/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/release/README.md),
[`hw/duet/README.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/duet/README.md),
[`hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md`](https://github.com/ejtagle/Sse42Hv/blob/master/hw/docs/out/Sse42Hv_PCI_VGA_THUNK_FAULT.md),
[`README.md` §4.5](https://github.com/ejtagle/Sse42Hv/blob/master/README.md#45-boot-chain).

*Sse42Hv wiki: [Home](Home) | [Booting under the hypervisor](Booting-under-the-hypervisor) | [Architecture](Architecture) | [Emulated instructions](Emulated-instructions) | [Boot chain](Boot-chain) | [Installing](Installing) | [Tools](Tools) | [Verification](Verification) | [Limitations](Limitations) | [FAQ](FAQ)*

## Document history

Notes moved from the body:

* 0003's single-drive `BiosBlockIoDxe` is retained in the series for provenance but is no longer in the FV.
* The `BiosVideoThunkDxe` return path used to pop an uninitialised `EFLAGS` with `TF=1` and triple-fault BDS.
* The first version of that driver was read-only and was reverted: a read-only block device made the menu's configuration save, the GPT/ESP installer and FSVariable's `\EFIVAR.BIN` discovery read-only too (`NVF: flush ... raw=0`).

### Provenance moved out of the body

* The `\EFILDR20` baseline is `edk2-stable201808` at upstream commit `cb5f4f45ce1fca390b99dae5c42b9c4c8b53deea`, plus the thirteen patches.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-native-usb-result | Board re-test: `[U]` mounts the stick and lists its entries; the selected entry reaches the Windows logo and hangs. |
| 2026-12-22 | docs/wiki-native-usb | Section 4/4.1 brought current: the INT 13h path is the default, native USB comes only from the `[U]` claim, and 0009-0013 plus the native-USB state are described. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 2b1746e | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | 99f0f05 | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-08 | f5eec94 | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | a8cee0f | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
