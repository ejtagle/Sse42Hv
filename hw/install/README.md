# Install the boot chain on a GPT disk: stage 1, the ESP path, and the installer

This directory holds the **install / verify / repair** feature: the code and the
tools that let a user put this project's legacy-BIOS boot chain on a **GPT disk**
so it boots **without a USB stick**, and recover it after a Windows update or a
disk tool breaks the chain.

```
BIOS POST
  -> LBA 0, bytes 0..445        stage 1 (gptstage1.asm, 446 bytes, protective MBR)
     -> reads LBA 1 (GPT header), walks the entry array, finds the ESP by GUID
     -> reads the ESP's StartingLBA and far-jumps to its VBR
  -> the ESP's boot sector      DUET's patched bs32 + THIS volume's BPB (stage 2)
     -> reads \EFILDR20 and \EFIVAR.BIN from the ESP root, loads \EFILDR20
  -> DUET (patched Efildr20)    -> BDS -> \EFI\BOOT\BOOTX64.EFI
  -> Sse42Hv Boot Manager       loads and starts \Sse42HvDxe.efi FIRST
  -> the loader the operator selects -> its ExitBootServices -> deferred VMLAUNCH
```

| file | purpose |
|---|---|
| `gptstage1.asm` | stage 1, the 446-byte code area of a protective MBR (NASM, 16-bit real mode) |
| `mk_gptstage1.py` | assembles it, enforces the 446-byte bound, emits `Sse42HvGptStage1.h` (the bytes the firmware writes) |
| `mk_gptvbr.py` | pins the ESP boot-sector template (`bs32-vbr-fix.com`) into `Sse42HvGptVbr.h` |
| `Sse42HvInstall.c/.h` | the installer: scan, verdicts, write path, read-back, uninstall |
| `mkgptdisk.py` | builds a GPT disk with an ESP, offline: the Phase-0 proof image and the installer's *reference* bytes |
| `probe_gptboot.py` | boots a GPT disk (or the stick that installs to it) in Bochs/SeaBIOS and asserts the COM1 markers |
| `Sse42HvGptStage1.h`, `Sse42HvGptVbr.h` | **generated, committed** - one source of truth for the firmware and the tools |

`Sse42HvInstall.c` is compiled into the boot manager (`hw/release/bootmenu`), so
the install screen is part of `\EFI\BOOT\BOOTX64.EFI`: press **`A`** on the menu.
`build-bootmenu.ps1` stages this directory into that module.

---

## Phase 0 - the gate: a GPT disk with an ESP boots without a stick

### Stage 1: what it does, and what it cannot do

`gptstage1.asm` is the only code in this repository that a BIOS reaches before
any of this project's firmware exists, and it is the only code that lives next
to a partition table.  It is therefore deliberately dumb:

1. require `INT 13h` extensions (`AH=41h`, `BX=0x55AA`);
2. relocate its own 512-byte sector to `0x0600` (the VBR has to end up at
   `0x7C00`, where this code was loaded) and continue from the copy - the same
   trick `DuetPkg/BootSector/Gpt.asm` uses;
3. read LBA 1 and require `"EFI PART"`, `SizeOfPartitionEntry == 128`,
   `1 <= NumberOfPartitionEntries <= 128`, and a zero high dword in
   `PartitionEntryLBA`;
4. read the entry array one 512-byte sector (four 128-byte entries) at a time
   and take the **first** entry whose TypeGUID is the EFI System Partition
   (`C12A7328-F81F-11D2-BA4B-00A0C93EC93B`);
5. read that partition's `StartingLBA` (64-bit) to `0x7C00`, require `0x55AA` at
   `+510`, and far-jump to it with `DL` = the BIOS boot drive.

It issues **no write** to any device, ever.  Its worst possible defect is "the
machine does not boot", and every failure prints a ten-character code on VGA
text row 1 and halts - no reset, no retry:

| code | meaning |
|---|---|
| `S1: NO EDD` | the BIOS has no `INT 13h` extended-read support |
| `S1: BAD GPT` | no GPT header, bad field ranges, or a read failed |
| `S1: NO ESP!` | no entry with the ESP type GUID in the scanned array |
| `S1: BAD VBR` | the ESP's `StartingLBA` sector has no `0x55AA` |

The assembler output is **exactly 446 bytes** (a `times 446 - ($ - $$)` guard
stops the build if the code grows), and `mk_gptstage1.py` refuses any other size
and refuses a blob that ends with `0x55AA`.  Bytes **446..509 (the partition
table) and 510..511 (`0x55AA`) are never part of the image**.

**Which partition types are searched: the ESP only.**  A dedicated `SSE42HV`
partition type GUID is *not* implemented: the installer writes to an ESP that
Windows and `MBR2GPT` already create, and a second type would need a partitioner
(Phase 2).  A reserved GUID is recorded in `mkgptdisk.py` so a future release
cannot silently choose a different one.

### The install writes stage 1 unconditionally

`InstallApply()` always writes the 446-byte stage 1 (when the MBR code area is
all zeroes or already ours - the normal GPT case; another boot manager is
still refused).  That is deliberate, because the two firmware paths read the
disk differently:

* **legacy BIOS**: LBA 0's code *is* the chain - stage 1 -> ESP VBR -> DUET;
* **UEFI**: LBA 0's code is **never executed**.  The firmware reads the GPT and
  loads `\EFI\BOOT\BOOTX64.EFI`, so the 446 bytes are inert: the disk boots
  exactly as it did before, and the only effective change is the ESP files (the
  normal EFI-install footprint).

So the install is **additive, not modifying**.  A disk prepared on a UEFI
machine must still boot on a legacy board (the target G41 among them); skipping
the write when UEFI is detected would produce a disk that silently cannot
legacy-boot.  Writing the code area unconditionally is what keeps both paths
working from one ESP.

### The active-partition convention belongs to MBR programs, not firmware

The active-partition question is not a dependency of this chain.  A legacy BIOS
offers the disk as a boot device and, when it is selected, loads LBA 0, checks
for the `0x55AA` signature (a sector without it simply fails to boot) and jumps
to the code.  It does not interpret the partition table to decide what to run.
The "there must be an active partition" rule is a property of **MBR programs**:
an MBR boot program scans for an active entry, finds none, and *it* refuses.
That is exactly the component this project replaces - stage 1 does not look at
the active flag at all, it parses the GPT and far-jumps to the ESP's VBR.  On a
GPT disk with a canonical protective MBR the chain works *because* the only
program that would have refused has been replaced.

Partition scanning does exist, but in UEFI firmware building its own boot-option
list; that is a different mechanism and does not affect the legacy `INT 19h`
path.  The only residual dependency is the trivial one every boot shares: the
board's BIOS must choose the disk as a boot device at all.  That is a **board
observation**, not a code defect, and it is not a reason to write the active
flag.

### Stage 2: DUET's `bs32` VBR, with the ESP's own BPB

No patch to DUET's boot sector was needed.  `bs32-vbr-fix.com` (the pinned blob
that carries the 22-byte `RootEntCnt` fix already documented in
`hw/duet/README.md`) works from a partition-relative start once two fields are
right, and both come from the ESP itself:

* bytes **3..89** are the target volume's own BPB/EBPB, grafted in;
* **`BPB_HiddSec` (offset 28)** is forced to the partition's `StartingLBA`,
  because `bs32` adds it to every LBA it computes.  A partition created by a
  tool that left it zero would read the wrong sectors and fail *silently*;
* the dword at **`0x1FA`** is zeroed (a second, legacy LBA offset that `bs32`
  adds; the shipped image zeroes it too).

`hw/release/mk_bootusb.py` and `mkgptdisk.py` do this offline; the firmware does
it in `WriteEspVbr()`, from the same pinned bytes (`mk_gptvbr.py`).

Two facts about `bs32` drive the installer's preconditions, and both fail
silently if ignored:

* it reads **one cluster of the root directory** and scans it for the 8.3
  entries `EFILDR20` and `EFIVAR  BIN` - so both must be inside that window.
  The installer refuses a disk whose root directory cannot hold them;
* it only loads the loader **after it has seen the NV-store entry**, so a
  volume with `EFILDR20` and no `EFIVAR.BIN` halts.  The installer always
  creates the store.

### One ESP, two boot chains

The ESP this feature writes is the same one a UEFI firmware already boots:
`\EFI\BOOT\BOOTX64.EFI` on it is **this project's boot menu**, and the menu
loads `\Sse42HvDxe.efi` itself.  So an installed disk is **directly
UEFI-bootable** as well as legacy-bootable:

```
legacy BIOS:  LBA 0 -> stage 1 -> ESP VBR -> \EFILDR20 -> DUET -> \EFI\BOOT\BOOTX64.EFI -> menu
native UEFI:  firmware -> \EFI\BOOT\BOOTX64.EFI -> menu
```

The same ESP therefore serves **two paths**, and the install is useful on
modern machines (UEFI-only) as well as on the Core 2 target board.  This is a
consequence of the design, not a second installer: the files were already part
of the DUET chain, and nothing UEFI-specific is written.  It is a design
property, not a measured arm - the rig is a legacy-BIOS rig (see "What is
measured" below).

### FAT16: measured, refused

The user's question was "`bs32` is FAT32-only and some ESPs are FAT16 - handle it
or prove the ESP must be FAT32".  It is **not handled, and the reason is
concrete**, not a guess:

* the only FAT16 boot sector in the DUET tree (`DuetPkg/BootSector/bs16.asm`)
  looks for a file named **`EFILDR16`**, not `EFILDR20`
  (`LOADER_FILENAME_PART2 EQU 036315244h` = `"DR16"`);
* this project ships **no `EFILDR16`**: the pinned loader is `Efildr20`
  (`hw/blobs/duet/fv`, `06BF6CB5...`), the FAT32 variant built by
  `build_fv_ci.ps1`.  Building the FAT16 variant means rebuilding DUET's
  `start16`/`Efildr16` path, which no CI job produces;
* `bs16`'s `ReadBlocks` uses **CHS (`INT 13h AH=02h`) with a cylinder limit**
  (`bs16.asm`, `ReadCylinderLoop`), so it cannot address an ESP above cylinder
  1023 on a large disk even if the loader matched.

So the installer **detects FAT16 (`FATSz16 != 0`) and refuses it with that
reason**, and `mkgptdisk.py --fat16` exists so the claim can be *measured*
rather than asserted (see "FAT16 measurement" below).  A FAT32 ESP is what
Windows setup and `MBR2GPT` create, which is the user story this feature serves.

**This refusal is the final answer, not a gap.**  FAT16 on a Windows GPT ESP is
not a realistic case: Windows creates **FAT32** ESPs (`MBR2GPT` and Windows
setup both do), and that is the only ESP this feature is meant to repair.
Supporting FAT16 would mean building and shipping `EFILDR16` plus a CHS-only
boot sector for a configuration no Windows installation produces - new
firmware bytes and a new boot path, for no user.  The refusal names the value
(`FATSz16=100`) and the reason, so a future reader should not treat "FAT16
support" as an outstanding TODO.

### Bochs evidence

The rig is **Bochs 3.1 + SeaBIOS 1.16.0**, `cpu: model=core2_penryn_t9600`,
`pci: enabled=1, chipset=i440fx, slot1=pcivga` (the target board's PCI-VGA
topology), the disk on `ata0-master` as drive `0x80`:

```
python hw/install/mkgptdisk.py --out out/gpt/esp32.img \
    --driver out/release-efi/Sse42HvDxe_prod.efi \
    --bootmenu out/bootusb/Sse42HvBootMenu.efi --json out/gpt/esp32.json
python hw/install/probe_gptboot.py --bochs <bochs> --bios <SeaBIOS> \
    --vgarom <VGABIOS> --target out/gpt/esp32.img --out-dir out/probe --tag gpt-ata \
    --require 'SSE42HV-BOOTMENU: begin' --require 'driver ACTIVE - KAT passed'
```

Measured (`gpt-ata`: 29.3 s, COM1 42,156 bytes; image sha256
`b59c14ea82ec191342f09438012dd52aeca99ca6b0987d7cc8be81b95504a6e7`, 128 MiB,
ESP FAT32 at LBA 2048..206847):

```
SSE42HV-BOOTMENU: begin
SSE42HV-BOOTMENU: driver image loaded - starting the entry point (KAT, VMXON, S3 policy)
SSE42HV-BOOTMENU: driver entry point returned success
SSE42HV-BOOTMENU: driver ACTIVE - KAT passed, VMXON done, protocol installed
SSE42HV-BOOTMENU: volume 0 label=SSE42HV hd0p1 bytes=104857600
SSE42HV-BOOTMENU: entries=0
SSE42HV-BOOTMENU: no bootable media - halting, nothing was started
```

i.e. **stage 1 -> ESP VBR -> \EFILDR20 -> DUET -> \EFI\BOOT\BOOTX64.EFI ->
\Sse42HvDxe.efi (KAT passed) ran from a GPT disk with no USB stick**.  The menu's
`entries=0` is correct for this image: it has no OS payload, and the menu skips
its own copy (`skip self`).

### The USB arm

The same image attached as an **OHCI USB disk**, with both ATA channels
disabled, produces the same two markers (`gpt-usb`: 52.5 s, COM1 41,102 bytes
on the development host).  The `bochsrc` lines are this Bochs version's:
`usb_ohci: enabled=1` and
`usb_ohci: port1=disk, options1="path:<img>, proto:bbb"` (see
`hw/release/README.md`).

```
SSE42HV-BOOTMENU: begin
SSE42HV-BOOTMENU: driver ACTIVE - KAT passed, VMXON done, protocol installed
```

The transport is the only difference; stage 1 and stage 2 are the same bytes.
That is why both arms are kept: the ATA arm proves the image, the USB arm
proves the transport the target board actually boots from, and a divergence
between them is a real signal.

**The CI Bochs has the models.**  The `bochs` job builds UHCI, OHCI and
EHCI (`--enable-usb`, `--enable-usb-ohci`, `--enable-usb-ehci`) and a startup
step greps the emulator's own `USB support: UHCI OHCI EHCI` line, so the binary
is measured to contain the controllers before any arm runs.  `rig.yml`'s
`bootmenu-gpt` job runs this arm **without `--allow-skip`**: if the image cannot
boot as a USB disk the arm fails with the COM1 markers it did not see, the Bochs
exit code and the USB/log lines it did see - never a pass and never a silent
skip.  The CI measurement is recorded in `docs/CI.md`.

### FAT16: the measurement behind the refusal

A FAT16 ESP image (`mkgptdisk.py --fat16`, a 128 MiB disk with a 100 MiB FAT16
ESP, `spc = 8`, ESP VBR = the pinned `bs16.com` with the volume's BPB grafted
in) gives two measured facts:

* **stage 1 works with FAT16 too**: booting that image reaches the ESP's VBR and
  stops there.  The VGA text screen shows DUET's own FAT16 error string
  (`BError!`, painted by `bs16`'s `PrintString`) - bs16 scanned the FAT16 root
  directory and found no `EFILDR16`, which is exactly what its source says it
  looks for (`LOADER_FILENAME_PART2 EQU 036315244h` = `"DR16"`);
* **the installer refuses it** with the value that caused the refusal:

```
SSE42HV-INSTALL: autotest scan disk 2: 128 MiB style=GPT esp=1 verdict=not installable
  - the ESP is FAT16 (FATSz16=100): this release installs to FAT32 ESPs only -
    DUET's FAT16 boot sector loads EFILDR16 and uses CHS reads; see hw/install/README.md
SSE42HV-INSTALL: autotest no installable disk
```

So "handle FAT16 or prove the ESP must be FAT32" is answered with a
*measurement*: the chain cannot use a FAT16 ESP without an `EFILDR16` image this
project does not build, and the installer refuses instead of writing a disk that
would not boot.

### Measured matrix (all arms)

| tag | configuration | result | wall |
|---|---|---|---|
| `gpt-ata` | GPT + FAT32 ESP, ATA disk | PASS: menu + driver active | 29.3 s |
| `gpt-usb` | the same image as an OHCI USB disk | PASS: same markers | 52.5 s (Windows rig); 32.3 s (CI Linux rig) |
| `install` | install stick + GPT disk with a zeroed code area | PASS: `verified=1 stage1=1 vbr=0 files=1`, verdict healthy | 38.7 s |
| `verify-content` | presence-only verify: verify-only stick + installed disk whose `\EFI\BOOT\BOOTX64.EFI` was a different test build | the defect: `verdict=healthy` although the file differed (presence-only) | 23.7 s |
| `verify-content` | content verify, same configuration | PASS: `verdict=HYPERVISOR BYPASSED`, detail names `\EFI\BOOT\BOOTX64.EFI was replaced (size/digest mismatch)`, 1,216,768 B / 26.1 M TSC ticks = 130 ms | 33.5 s |
| `repair-content` | the installed disk's `\EFI\BOOT\BOOTX64.EFI` rewritten with the **same size**, one byte different; mode-4 stick | PASS: pre-verify `HYPERVISOR BYPASSED`, `I` rewrites 1 file (`verified=1 files=1`), post-verify `healthy` | 29.0 s (second run; 35.5 s including menu alignment) |
| `menu-bypassed` | shipped menu stick + the same patched target | PASS: the menu's own red banner, `bypass check: 1 bypassed chain(s) ... the timeout will not boot one`, `timeout - every entry is bypassed`; `timeout - booting entry` forbidden | 19.5 s |
| `config-write` / `config-read` | the same config-autotest stick image, booted twice | PASS: first boot plants a broken file (fallbacks logged, defaults kept), writes `timeout=4 default=2`, reads it back; second boot logs `config: loaded timeout=4 default=2` and `DefaultEntry=2 -> entry 2` | 36.2 s / 27.9 s |
| (structural) | `mkgptdisk.py --verify --require installed` | PASS: stage 1 == the committed 446 bytes, VBR `HiddSec=2048` | - |
| `installed-boot` | the installed disk alone | PASS: menu + driver + idempotent (`stage1=0 vbr=0 files=0`) | 36.0 s |
| `uninstall` | uninstall stick + installed disk | PASS: `restored_mbr=1 restored_vbr=1 files=3` | 36.5 s |
| (structural) | `mkgptdisk.py --verify --require absent` | PASS: stage 1 gone | - |
| `fat16` | FAT16 ESP | PASS: refused with `FATSz16=100` | 37.0 s |
| `fat16boot` | booting the FAT16 ESP | PASS (negative): `BError!`, never reaches the menu | 26.1 s |

The walls above are the development host's (Windows Bochs, 200 MIPS) unless a
run is named; the CI Linux rig is slower (the ATA arm measures 23 s there and
the USB arm 32.3 s).  The CI `bochs` job and
the committed MSVC build carry the same USB controller feature set (UHCI,
OHCI, EHCI), so the USB arm is measured on both hosts instead of being skipped
in CI.

The firmware builds used for the content comparison: boot manager
126,880 B (shipped), 127,648 B (install autotest), 128,160 B (verify/repair
autotest) - all warning-free, all inside the ISA baseline
(`tools/isa_guard.py`: 16,711 instructions, 0 disallowed).  The bypass-verdict
build is larger (`HYPERVISOR BYPASSED` plus the persistent-config
code); every build variant again reports `warnings=0` and the ISA guard is run
over the shipped menu image.


---

## Phase 1 - install / verify / repair

### The verdict matrix

`InstallScan()` reads every whole-disk `EFI_BLOCK_IO_PROTOCOL` device
(`Media->LogicalPartition == FALSE`) and reports, per disk:

| verdict | meaning |
|---|---|
| `healthy` | stage 1 present (446 bytes, byte-identical), all four ESP files present, the three executable files are this build's (size + digest against the running stick), and `\EFIVAR.BIN` is exactly 16 KiB |
| `HYPERVISOR BYPASSED` | stage 1 present and all four files present, and **only** `\EFI\BOOT\BOOTX64.EFI` is not this build's: `\EFILDR20`, `\EFIVAR.BIN` and `\Sse42HvDxe.efi` match by size+digest.  The disk boots whatever replaced the menu, so the hypervisor never runs.  The reason says `\EFI\BOOT\BOOTX64.EFI was replaced (size/digest mismatch): this disk will boot without the hypervisor`; the detail pane and the result screen print the full sentence with `[I] repairs it`, in white on red |
| `ESP files differ` | stage 1 present and all four files present, but `\EFILDR20` or `\Sse42HvDxe.efi` fails the size/digest comparison (the reason names the file), or `\EFIVAR.BIN` is not 16 KiB |
| `stage 1 missing` | the ESP is ready, the MBR code area holds no stage 1 (it is zeroes) |
| `ESP files missing` | stage 1 present, one or more of the four files absent (the reason names which) |
| `both missing` | neither: a fresh ESP from this feature's point of view |
| `not installable` | refused, with a reason (see the rules below) |

`healthy`, `HYPERVISOR BYPASSED` and `ESP files differ` are deliberately
distinct.  A replaced boot loader is not "missing": the disk still boots, and on
a UEFI machine it boots `bootmgfw` without the hypervisor, so the verdict has to
say both **what** differs and **what that means** - the user's request was that
sentence, not a generic "contents differ".  There is a second place the same
verdict appears, outside the `A` screen: the boot menu compares each enumerated
volume's `\EFI\BOOT\BOOTX64.EFI` against the file the running menu was loaded
from (`InstallVolumeChainBypassed()`), paints its own red banner when a volume
carries the other three files but a different loader, and refuses to auto-boot
that entry.  The detail pane also prints an **independent**
`UEFI: yes (ESP loader present)` / `no (no \EFI\BOOT\BOOTX64.EFI)` field: on a
UEFI machine the firmware reads the GPT and loads `\EFI\BOOT\BOOTX64.EFI`, never
`LBA 0`, so that is the field that decides whether the disk boots there.  It is
independent of the legacy verdict in both directions.

`[V]` compares the three executable files by size **and digest** against the
volume the menu booted from - the same source `[I]` copies from - and compares
`\EFIVAR.BIN` by size only: it is DUET's live variable store, its contents
change whenever DUET flushes variables through the FAT driver, and install
creates it once and never rewrites it.  The comparison is read-only.  Booted
from the installed disk's own menu the source is that same ESP, so the
comparison is degenerate and the reason line says so; boot the stick for an
independent check.  Measured cost in the Bochs rig: 1,216,768 B in 26,146,664
TSC ticks = 130 ms (200 M ticks/s), the same read cost as the install's digest
pass.

The scan also prints, per disk: size, read/write, GPT/MBR/hybrid, the ESP's
partition number and LBA range, the ESP's cluster size and free space, the root
window (`used/slots` in the cluster `bs32` scans), which of the four files are
present, whether the ESP's boot sector is this build's, and the UEFI field.  It
never writes.

### The safety rules, as implemented (not as intended)

| rule | where |
|---|---|
| never resize a partition, never convert MBR->GPT, never format | there is no code that does any of the three; an MBR disk is refused with "convert it with Windows' MBR2GPT first" |
| the partition table is never written | `WriteStage1()` is a read-modify-write of sector 0 that replaces bytes **0..445** only, and the read-back compares 446..511 against the copy taken *before* the write; a difference is `EFI_SECURITY_VIOLATION`, not a warning |
| no ESP -> refuse | `ReadEspStructures()`: exactly one ESP type-GUID entry |
| ESP free space below the floor -> refuse | FSInfo when plausible, otherwise an exact FAT walk (bounded at 4 MiB of FAT); floor 4 MiB |
| BitLocker -> refuse | `-FVE-FS-` in the OEM field of the first sector of a basic-data partition |
| dynamic/foreign partition table -> refuse | MBR type 0x42, or the GPT LDM metadata/data GUIDs |
| hybrid MBR -> refuse | a 0xEE entry **and** any real entry |
| another boot manager in the MBR -> refuse | the 446-byte code area must be **all zeroes** or **exactly our bytes** |
| 4Kn / read-only / unreadable -> refuse | block size must be 512; `Media->ReadOnly`; read failures name `%r` |
| FAT16 ESP -> refuse | `FATSz16 != 0`, with the EFILDR16/CHS reason above |
| ESP root window too small -> refuse | the entries `bs32` scans must fit in the first cluster |
| the ESP must already be mounted | no `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` on the ESP -> refuse |

Each refusal is one line on screen and on COM1, with the value that caused it.

### The write path

`InstallApply()` runs, in this order, and **nothing before the confirmation**:

1. **Back up** (once - a second repair never overwrites a backup):
   * `\SSE42HV\backup\sector0-33.bin` - the first **34 sectors** (17,408 B);
   * `\SSE42HV\backup\esp-vbr.bin` - the ESP's boot sector;
   * `\SSE42HV\backup\files\<name>` - each of the three files that already exists
     **on the target** and will be replaced, copied from the target itself;
2. **stage 1** into `LBA 0, bytes 0..445` (446 B) - read-modify-write, then
   read-back and compare both halves;
3. **the ESP's boot sector** (`LBA <ESP start>, sector 0`, 512 B) - DUET's pinned
   `bs32` plus this ESP's BPB, `BPB_HiddSec` forced to the ESP's `StartingLBA`,
   then read-back byte-for-byte;
4. **the four files** on the ESP - `\EFILDR20`, `\EFIVAR.BIN`, `\Sse42HvDxe.efi`,
   `\EFI\BOOT\BOOTX64.EFI`.  Files that are already identical are **not
   rewritten** (size + change-detector digest); a differing file is deleted and
   copied, then read back and compared.  `\EFIVAR.BIN` is the exception: it is
   **created once and never rewritten**, because its cluster chain is what the
   driver's runtime NV flush walks;
5. **re-read the ESP root directory from the raw block device** and require both
   `EFILDR20` and `EFIVAR  BIN` inside the cluster `bs32` scans;
6. **re-scan the disk** and require the `healthy` verdict.

So an install is a *verify-then-write-what-differs*: running it on an installed
disk writes nothing, and reports `stage 1 unchanged, ESP boot sector unchanged,
0 files written`.

### Uninstall

`InstallUninstall()` restores, in order: the **sector-0 code bytes** (0..445)
from the backup - the partition table is *not* restored, because it may have
changed legitimately and restoring it is the one way this feature could destroy
a partition table; the ESP's **original boot sector**, but only while the
current one is this build's; and the **files** from `\SSE42HV\backup\files`.
It refuses when there is no backup.

**The backup is the target's bytes, and that is what makes `[U]` an undo.**  The
backup is a copy of the target's own file (`BackupBeforeWrite()`,
`Sse42HvInstall.c`), taken before anything is written and write-once.  A target
that does not carry the file gets no backup for it, which is the contract:
restore only puts back what was there.

Proved by the operator rig in a two-disk configuration - the menu booted from the
stick, the target carrying a `\EFI\BOOT\BOOTX64.EFI` that differs from the
stick's copy: after `[I]` the backup equals the target's original bytes (not the
stick's), and after `[U]` those original bytes are back on the target
(`tools/install_operator_rig.py --two-disk`, `docs/logs/install-operator-rig.txt`).

### The UI

`A` on the boot menu opens the install screen.  It is visually distinct - a
**red header band** in graphics mode (`Sse42HvBootGfxFill` + white text), rows
`0x4F` (white on red) in text mode - and it is the only screen whose header is
red.  It works in both modes: the screen is a 25-row ASCII model painted either
into the `0xB8000` text buffer or as antialiased body text, and every row is
mirrored on COM1 (`SSE42HV-INSTALL: | ...`) so a capture shows exactly what the
operator saw.

Keys: `[Up/Down]` select a disk, `[V]` verify only, `[I]` install/repair,
`[U]` uninstall, `[R]` rescan, `[Esc]` back to the menu.

**The confirmation is not a `y/n`.**  It names the disk (firmware device path,
size, read/write), the partition table, the ESP (partition number, LBA range,
cluster size, free space), and then **every byte range that will be written**:

```
    LBA 0, bytes 0..445      446 B  stage 1 (sha256 6aed1017b6df22bd...)
    LBA 2048, sector 0       512 B  DUET bs32 boot sector + this ESP's BPB
    \EFILDR20              495616 B  the loader (replaced if different)
    \EFIVAR.BIN             16384 B  NV store (created only if absent)
    \Sse42HvDxe.efi        605888 B  the hypervisor (replaced if different)
    \EFI\BOOT\BOOTX64.EFI   95456 B  the boot manager (replaced if different)
    \SSE42HV\backup\        17920 B  first 34 sectors + the ESP boot sector
  NOT written: bytes 446..509 (partition table), 510..511 (0x55AA), any
  partition's size, type or contents, and any file system structure.
```

and it proceeds only when the word **`INSTALL`** has been typed (uninstall asks
for `UNINSTALL`).  There is no model string because no protocol DUET publishes
carries one (its ATA driver has no `ATA_PASS_THRU`); the device path, size and
GPT GUID identification are what the firmware can actually prove, and the
limitation is stated here rather than papered over.

---

## The NV-store caveat on a shared ESP

The shipped USB image preallocates `\EFIVAR.BIN` as **four contiguous 4 KiB
clusters** and the driver's runtime flush walks that chain into a fixed 8-entry
array (`NV_MAX_CHAIN`, `hw/duet/patches/0001-...`).  On a **shared ESP** that
guarantee is gone:

* the ESP has other files on it, so the 16 KiB store is not necessarily
  contiguous;
* a real Windows ESP uses 1 KiB clusters (a 100 MB ESP has ~102 100 clusters),
  so 16 KiB is **16 clusters**, already past the 8-entry chain limit, and

**the runtime flush safely disables.**  The contiguous-chain check refuses
before any write, so the consequence is **degraded persistence, not
corruption**: variables written by the OS after `ExitBootServices` stay in RAM
and are lost at reset, and `\EFIVAR.BIN` simply keeps whatever was flushed
through the FAT driver during boot services.  Nothing else changes: the boot
chain itself reads the store through the FAT driver, which does not care about
contiguity.

`mkgptdisk.py` prints the arithmetic when it builds a volume whose store needs
more than 8 clusters, and `hw/release/README.md`'s sizing rule (the 257.5 MiB
floor) still applies to the *stick*, where this feature preallocates the chain.

---

## Phase 2 is not implemented (by design)

**Blank-disk partitioning is out of scope.**  A disk with no
partitions is reported as `not installable` ("no ESP"), not partitioned.  The
reason is not effort, it is risk: Phase 2 creates a partition table, a
protective MBR that must be *correct* for a BIOS that has never seen this disk,
an ESP that must be formatted FAT32 (which means writing a whole file system),
and it must decide what to do with the rest of the disk.  Every one of those is
a write whose worst failure is **data loss on a disk that had data**, and it
needs its own safety review before a line of it is written.

A design note, so a future implementation starts from a decision rather than a blank
page:

1. the layout a GPT-aware MBR bootloader needs is: protective MBR (one `0xEE`
   entry, bytes 446..509 written *by the partitioner*, not by stage 1), GPT
   header at LBA 1 + 128 entries at LBA 2..33 + backup at the last 33 sectors,
   one ESP at LBA 2048 (`1 MiB` alignment, the Windows convention) of at least
   100 MiB formatted FAT32 with `spc = 2` (1 KiB clusters) - the same shape
   `mkgptdisk.py` builds offline today;
2. it must **refuse to touch a disk with any non-zero sector outside the first
   34 and the last 33** unless every one of those sectors is provably zero:
   "blank" has to be *measured*, not assumed from "no partitions";
3. it must run from an explicit, typed confirmation that names the disk and the
   size of the layout, in the same style as the install screen;
4. the formatting code can be the same `Fat32Image` writer
   (`hw/release/mk_bootusb.py`) - but it should be exercised as a library with
   host tests (build the image, re-parse it with `verify_bootusb.py`) before it
   ever runs on a user's disk;
5. and it needs the same read-back proof: re-parse the GPT and the FAT from the
   raw device and only then report success.

Until then the supported path is: create the ESP with Windows (`MBR2GPT
/convert /allowFullOS`, or a normal UEFI installation), then use this feature.

---

## What is measured, and what is not

**Measured** (Bochs 3.1 + SeaBIOS, emulated, no board):

* a GPT disk with a FAT32 ESP boots the whole chain with no stick (Phase 0,
  ATA and USB transport - the USB arm runs in CI too, on a Bochs whose
  `USB support: UHCI OHCI EHCI` line is checked at startup);
* the installer's scan, install, read-back, re-scan and uninstall through the
  no-keyboard test build (`-Defines SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1|2`), and
  the structural verifier confirms the bytes it wrote are the committed ones;
* the installed disk boots the chain on its own, and a second install writes
  nothing;
* a FAT16 ESP is refused with the `FATSz16` reason, and booting it stops in
  DUET's FAT16 boot sector (`BError!`).

**Not measured, and named as such:**

* anything on the **target board**: no board has ever run this feature, and
  `README.md` section 8 stays authoritative.  In particular the board's BIOS
  choosing the disk as a boot device is the only active-partition-adjacent
  dependency left, and it is a board observation, not a code path (see "The
  active-partition convention belongs to MBR programs, not firmware");
* a real Windows ESP produced by `MBR2GPT` / Windows setup (the rig's ESP is
  built by `mkgptdisk.py` from the same layout rules, not by Windows);
* the **native UEFI boot of the installed ESP**: it is a design consequence of
  the files the installer already writes (see "One ESP, two boot chains"), and
  the rig boots legacy BIOS only; no UEFI firmware has been pointed at an
  installed disk;
* a 4K-native disk (block size 4096) - refused by the scan, never written;
* a BitLocker header that is not at the start of a basic-data partition;
* the NV-flush behaviour on a real shared ESP (it is a *refusal* in code, and the
  code path is not exercised on a board);
* Phase 2 (partitioning / formatting) - not implemented.

## The operator path: `[A]` -> `I` -> `INSTALL`, `U` -> `UNINSTALL`, by key injection

The required `bootmenu-gpt` arms call `InstallScan()`/`InstallApply()`/
`InstallVerifyOnly()`/`InstallUninstall()` directly from
`-DSSE42HV_BOOTMENU_INSTALL_AUTOTEST` builds; they never press a key.  That left
`ShowInstall()`'s key loop and `InstallAskWord()` untested, so a defect there
could reach users with the write engine green.

`tools/install_operator_rig.py` closes that gap on the **shipped** menu:

```
python tools/install_operator_rig.py --build
```

It builds a `mkgptdisk.py --zero-stage1` target (the installer's input image),
boots it under OVMF - the input disk has no stage 1, so it is not BIOS-bootable;
UEFI loads `\EFI\BOOT\BOOTX64.EFI` from the ESP and the shipped menu runs - and
injects key scancodes through the project's Bochs patch `0003`
(`BX_KEYINJECT`):

* **boot A:** `[A]`, `I`, type `INSTALL` + Enter.  Offline, the raw image must
  have the committed 446-byte stage 1, a `\SSE42HV\backup\sector0-33.bin` equal
  to the 34 sectors captured before the run, an `esp-vbr.bin` equal to the
  original ESP boot sector, and the loader/driver/menu unchanged.
  `\EFIVAR.BIN` is DUET's live variable store (the firmware writes variables on
  every boot), so it is checked by size, not by bytes.
* **boot B:** the installed disk is booted on its own by SeaBIOS (no stick, no
  second disk - the chain stage 1 wrote is the path); `[A]`, `V` -> `healthy`;
  `[A]`, `U`, type `UNINSTALL` + Enter -> stage 1 zeroes again and the original
  ESP boot sector is back; `[A]`, `V` -> `stage 1 missing`; `[A]`, `I`, type a
  wrong word -> refused, with no `install begin` line and no write.

The committed run, input hashes and markers are
[`docs/logs/install-operator-rig.txt`](../../docs/logs/install-operator-rig.txt).
The rig asserts the raw disk image, not the screen or the COM1 "accepted" line,
so echoing the right words cannot pass it.

The confirmation word is typed one key per injection tick on purpose: a whole
word appended at once is two scancodes per character, and the emulated
8042/EFI keyboard queue drops the trailing Enter (measured: the screen echoed
`install` and the word was never accepted).

Not covered: a real Windows-created ESP (`MBR2GPT`/setup) and any board run
remain in "What is measured, and what is not" above.  The rig needs OVMF
(`--ovmf` if the workspace has no `out/ci-rig-2cpu/ovmf/OVMF.fd`) and a Bochs
built with patch `0003`; `--bochs` overrides the default.

## Reproducing it

```powershell
# Phase 0: build the GPT image and boot it (Bochs + SeaBIOS)
python hw/install/mkgptdisk.py --out out/gpt/esp32.img ^
    --driver out/release-efi/Sse42HvDxe_prod.efi ^
    --bootmenu out/bootusb/Sse42HvBootMenu.efi --json out/gpt/esp32.json
python hw/install/probe_gptboot.py --bochs <bochs.exe> --bios <SeaBIOS> ^
    --vgarom <VGABIOS> --target out/gpt/esp32.img --out-dir out/probe --tag gpt32 ^
    --require "SSE42HV-BOOTMENU: begin" --require "driver ACTIVE - KAT passed"

# the same bytes as a USB disk
python hw/install/probe_gptboot.py --bochs <bochs.exe> --bios <SeaBIOS> ^
    --vgarom <VGABIOS> --stick out/gpt/esp32.img --usb --out-dir out/probe --tag gpt-usb ^
    --require "SSE42HV-BOOTMENU: begin" --require "driver ACTIVE - KAT passed"

# the installer, without a keyboard (test build; never shipped)
powershell -File .github/scripts/build-bootmenu.ps1 -EdkRoot C:\edk2 -RepoRoot . ^
    -OutDir out/gpt/autotest1 -Defines SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1
```

`hw/install/README.md` (this file) is the design record;
`docs/CI.md` records the CI job and what a green check does and does not prove.

## History notes

* The CI measurements behind the matrix are CI run `47966385377` (the
  `bootmenu-gpt`/USB arm, 32.3 s) and CI run `47955336341` (the ATA arm, 23 s).
* The `verify-content` arm is the before/after measurement of the
  content-comparison fix: presence-only verify reported `healthy` for a
  replaced `\EFI\BOOT\BOOTX64.EFI`, and the content verify reports
  `HYPERVISOR BYPASSED` (the "before this fix" / "after the fix" labels in the
  old table).
* The content-comparison round, the bypass-verdict round and the round that
  scoped blank-disk partitioning out are recorded in the Document history rows
  below.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 57be7e1 | install: back up the TARGET's files, not the stick's; [D] is three pages - the stick's \EFI\BOOT\BOOTX64.EFI is this project's menu, not the Windows Boot Manager an install on an existing disk displaces |
| 2026-12-12 | c1899dc | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | 99f0f05 | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-08 | f5eec94 | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | a8cee0f | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-08 | 23318bd | feat(bootmenu): name the bypassed hypervisor, and keep settings on the media |
| 2026-12-08 | 316a9c2 | fix(install): verify compares ESP file contents, not just presence |
| 2026-12-07 | 29b06ba | docs(ci): record the green USB arm and the Bochs measurements |
| 2026-12-07 | 87cb281 | ci(bochs): build USB models into the Linux rig and un-skip the USB arm |
| 2026-12-07 | f526941 | ci(install): record the USB arm as SKIPPED where the emulator has no USB model |
| 2026-12-07 | bec5098 | feat(install): GPT/ESP boot chain - stage 1, and install/verify/repair on the menu |
