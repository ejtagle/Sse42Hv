# The INT13 volume probe, and what the board's 99f0f05 screen actually said

**Outcome: the board's INT13 enumeration did work.**  The `self-only` verdict on the 99f0f05 screen proves a drive was published, read and its FAT32 volume scanned; the empty table was a presentation defect (the generic timeout message overwriting the specific verdict, and the `INT13: disk ...` trace repainted away), now answered by the `[D]` page and the `VOLDIAG` handle counts.

This page answers the volume-enumeration report from the
ASUS P5G41T-M LX, records what is proved and what is still inferred, and
describes the `[D]` page that ends the guessing.

## 1. The driver is in the released firmware volume - proved

The release built from this tree publishes its DUET loader hash:
`3E01A64B66ACFA80DA053E51569FDD211B1A9D3A68958DB0482AE3637A516DD6`.
That is exactly the committed `hw/blobs/duet/fv/Efildr20` after the thirteen-patch landing (495,616 B; the 0008-era file was 483,328 B and hash `B34861E1...`).

`Efildr20` is not a firmware volume in the clear: `DuetPkg/PostBuild.bat`
builds it as `St32_64.com + Efi64.com2 + EfiLdrImage(EfiLoader + DxeIpl.z +
DxeMain.z + DUETEFIMAINFV.z)`.  Decompressing the one LZMA stream inside the
committed file (props `0x5D`, dictionary 16 MiB, uncompressed size `0x100000`)
produces a byte-exact `DUETEFIMAINFV.Fv`:

| object | SHA256 |
|---|---|
| FV embedded in the released `Efildr20` | `7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF` |
| committed `hw/blobs/duet/fv/DUETEFIMAINFV.Fv` | `7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF` |

That volume contains FFS file `8A4C3D92-6F1E-4B70-9C55-2D18E0A7B643` at
`0x000EDF68` (18,004 B) - the `FILE_GUID` of
`DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf` - and the file's PE contains the
driver's own trace strings (`INT13: disk 0x%02x EDD%d.%d`, `INT13: one storage
path - the firmware's INT13, read/write`).  Its `[Depex]` is
`gEfiLegacy8259ProtocolGuid`; `8259.inf` is in the same FV at `0x00095E88`, so
the dependency is satisfiable by the image itself.

**Item 1's answer: the released image contains the driver.**  A stale FV, a
missing driver or a depex that cannot be met in this volume are all excluded.
The board ran the code.

## 2. What the board's screen meant - the enumeration did work

The reported screen (`Version 0.59 build 99f0f05`, empty table, then `No media
found - plug one in and press R (the menu stays up)`, and the sentence `Only
this menu's own loader is present - plug in another medium`) is not a
no-enumeration screen.  The second sentence is the `self-only` verdict from
`DiagGatherMedia()` (`Sse42HvBootMenu.c`), and that verdict is only reached
when **all** of the following are true:

1. at least one `EFI_BLOCK_IO` handle exists;
2. the fallback scanner read its MBR/GPT and its FAT32 volume through
   `BlockIo->ReadBlocks()`;
3. it found `\EFI\BOOT\BOOTX64.EFI` on that volume (`LoaderVolumes != 0`).

In this firmware the **only** producer of `EFI_BLOCK_IO` is
`Int13BlockIoDxe`.  Therefore the board's INT13 driver did publish a drive,
the BIOS did answer its reads, and the FAT32 volume was found.  What the table
does not show is a *volume row*: the table lists boot **entries**, not
volumes, and the release image has no second loader.  The menu has already
skipped its own `\EFI\BOOT\BOOTX64.EFI` as `self`, so the entry list is empty.

Two presentation defects made that look like an enumeration failure:

* the timeout overwrote the specific `self-only` sentence with the generic
  `No media found - plug one in and press R`, which is false when a volume was
  found;
* the driver's `INT13: disk ...` trace is painted on VGA rows 20-24 at
  dispatch time, and the menu repaints the whole screen afterwards, so the
  trace is gone before anyone can photograph it.

**Proved by the quoted screen** (assuming the quote is exact): the board
enumerated the INT13 volume and read it.  **Inferred:** the driver's drive
number was `0x00` with EDD 3.0 on that board, as the patch's enumeration
comment already records; the new probe prints the number instead of assuming
it.

### 2.1 The count that tells the three failures apart

"No media found" was a message that could not name its own cause.  Every empty
list now prints the four handle counts on the status line, and the same line
goes to COM1 unconditionally:

```
VOLDIAG handles: BlockIo=N DiskIo=N SimpleFs=N Partition=N
VOLDIAG volumes opened=N rejected=N
```

The `[D]` media page carries the same counts **plus** the two lines that
make `blk=11` explain itself (v4):

```
  VOLDIAG: blockio int13=N usb=N ata=N other=N  PciIo=N
  VOLDIAG: 1d fn0-7=PPPP---P  (raw bus 0 dev 1d; P=present)
```

`int13` counts `BlockIo` handles whose device path carries the INT13 driver's
vendor node, `usb` a `USB()` node, `ata` an `ATA`/`SATA`/`SCSI` node and
`other` everything else; the four sum to `BlockIo`.  `PciIo` is the number of
`EFI_PCI_IO_PROTOCOL` handles the firmware published (0 means none at all),
and the mask is the root bridge's own `Pci.Read` of `00:1d.0-7`, the same read
the standalone diagnostic prints.  COM1 gets both lines at every enumeration,
so a serial capture answers the PCI question without opening `[D]`.

| counts | meaning | where the fix is |
|---|---|---|
| `BlockIo=0` | the block producer never bound | `Int13BlockIoDxe`/dispatch/BIOS, not the menu |
| `BlockIo>0 Partition=0` | `PartitionDxe` never bound | partition binding/layout, not the menu |
| `BlockIo>0 SimpleFs=0` | `Fat` never bound | `Partition`/`Fat` binding |
| `SimpleFs>0 opened=0` | a file system was published and **our `OpenVolume()` rejected it** | the menu - each handle's device path and `OpenVolume` status are now logged and shown on `[D]` |
| `opened>0 entries=0` | enumeration is fine; there is simply no second bootable loader | message only (the self-only case) |

The per-handle record is `VOLDIAG sfs%d rejected: OpenVolume=<status>
path=<device path>` on COM1, and `sfs%d opened=... OpenVolume=... path: ...` on
the `[D]` media page.  That is the measurement that distinguishes "the
producer is at fault" from "our own filter is at fault", which the old message
could not do.

## 3. The `[D]` INT13 page - the artefact to photograph

`hw/release/bootmenu/Sse42HvInt13Probe.c` is compiled into the boot manager.
It is a diagnostic, not a second block path: it calls the BIOS's own INT 13h
through the same `BaseLib` `AsmThunk16` transition the driver uses, and it
writes only its own below-1 MB buffer and the BIOS stack.  No sector, CMOS,
flash or NVRAM write.

For every drive number `0x00-0x03` and `0x80-0x8F` it records:

| column | meaning |
|---|---|
| `d%02x` | the BIOS drive number (`DL`) |
| `t%02x` | `AH=15h` drive type (`03` fixed, `04` removable, `00` none, `FF` no answer) |
| `e%x.%x[ x]` | `AH=41h`: EDD version and the extended-access (`AH=42h`) bit; `e--` = no EDD, `e?bx` = answered but no `AA55` signature |
| `n=%lu b=%u` | `AH=48h`: physical sector count and bytes/sector.  A BIOS that rejects the EDD 3.0 `0x42` buffer is retried with the EDD 1.1 `0x1A` size; `n=- b=-` means neither worked |
| `g%u/%u/%u` | `AH=08h` CHS geometry, or `g---` |
| `r=<before>/<after>` | sector 0 read: `42` EDD `AH=42h`, `02` CHS `AH=02h`, `--` failed; a non-zero status is shown when both passes failed (`r=0C/0C`) |
| `55AA55AA` | first four bytes of sector 0 when the read worked |

Then two summary lines:

```
  readable before reset: d00 d80
  readable after reset:  d00 d80 (unchanged)
```

### 3.1 Re-enumeration, measured rather than assumed

On the drives that were **not** readable in the first pass **and that the BIOS
still claims** (a non-zero `AH=15h` type or an EDD answer), the test build
issues the BIOS's own re-scan primitives: `AH=00h` (reset disk system),
`AH=11h` (recalibrate), `AH=0Dh` (reset fixed disk, `0x80+` only) and `AH=15h`
(get drive type).  A completely silent drive number is not reset: four INT 13h
calls on each absent drive is what turns a diagnostic into a long boot on a
real BIOS, and a silent number is not going to re-appear.  It then reads
sector 0 again on every drive and reports the two readable sets.  The boot
volume is deliberately **never reset**: a diagnostic must not take away the
medium that booted the machine.  The shipped build does not compile this half
in at all.

* Sets identical (`unchanged`): this BIOS does not re-enumerate on a reset.
  A newly plugged medium is invisible until the machine is rebooted.  That is
  the normal legacy-USB implementation - the INT13 handler, its drive count
  and its mapping are built at POST.
* The after set gains a number (`RE-ENUMERATED`): this firmware re-scans on
  one of those calls, and `[R]` can find a newly inserted medium.

The first pass runs **once at menu startup, before the hypervisor's entry
point**, because that entry point executes `VMXON` and VMX operation forbids
clearing CR0.PE - the transition `AsmThunk16` needs to enter real mode.  The
`[D]` screen only displays the stored table; it never calls INT 13h after
VMXON.  The reset/re-enumeration half is compiled in only for the test build
(`-DSSE42HV_BOOTMENU_INT13_PROBE=1`), where it also runs before VMXON; the
shipped build leaves it out so a diagnostic cannot slow or disturb a
production boot.  The screen is read-only and can be opened even when the
hypervisor refused to start.

## 4. The UI tells the truth

The rescan (`R`/`Esc`) tears down and re-mounts the file systems on the drives
the firmware already exposes.  It can notice different **contents** on the same
device (the deep-rescan arm proves that: a swapped backing file changes the
label and the FAT entries), but it cannot create a drive the BIOS never
exposed.  The user-facing text therefore says so:

* empty list with a volume present: `Only this menu's own loader - reboot for
  a new medium (R re-walks)`;
* empty list with no storage: `No media found - reboot with the medium
  inserted (R re-walks only)`;
* the key legend and the key hint call it **Re-walk**, not Rescan;
* the timeout keeps the headless marker `no bootable media - the timeout
  expired` and does not print "No media found" when a volume was found.

The probe is the measurement; the message is the honest instruction.

## 5. Does the BIOS end the INT13 emulation when the bootloader starts?

**No.**  The INT13 handler is resident in the F000/EBDA region and remains
callable throughout boot services; that is why this design boots at all.  It
is the same handler the BIOS used to load `Efildr20`, and it stays until the
OS overwrites the IVT or takes the controller.

**It must not be used after `ExitBootServices`.**  After EBS the firmware is
not callable, the OS owns the USB controller, and the boot-services memory
that held the driver and its thunk is no longer promised.  The rule is:

> Our block I/O is **boot-services-only**.  Nothing of ours reads a disk
> after `ExitBootServices`; the OS uses its own drivers from then on.

Where that constrains us: no hotplug and no post-EBS access.  It does **not**
break this firmware's own uses:

| use | phase | path |
|---|---|---|
| read `\Sse42HvDxe.efi`, the menu, the config, `\EFIVAR.BIN` | boot services | INT13 `BlockIo` |
| the install **source** (this boot medium) | boot services | INT13 `BlockIo` |
| the install **target** (internal GPT disk) | boot services | the **same** INT13 `BlockIo` - the BIOS exposes the internal disk too; the FV has no native ATA/AHCI driver |
| the OS's disks after handoff | runtime | the OS's drivers, never ours |

The single-INT13-path design therefore remains viable: no hotplug, no post-EBS
use.  Adding our own USB stack
would be the wrong fix - a native USB driver binding clears the EHCI legacy
(port-routing) bit and can take the controller away from the BIOS, which is
the path that booted us.

## 6. Bochs arms

* `bootmenu-gpt` `two-drives` already boots the image from `0x80` and a second
  copy from `0x81`, so a non-`0x80` drive number is exercised.
* The `diagauto` test build (`-DSSE42HV_BOOTMENU_DIAG_AUTOTEST=1`) opens the
  `[D]` screen with no keyboard and logs every line.  The new probe lines
  (`int13 d80 ...` and `int13 readable before=...`) are asserted there, so a
  probe that stops calling INT13 fails the arm.
* A release image with no second loader is the reproduction of the board's
   *screen*: the screen names the volume and says a reboot is needed for new
   media instead of printing `No media found`.

## 7. What is proved, and what the board still has to answer

**Proved:** the driver and its depex dependency are in the released FV; the FV
in the released `Efildr20` is byte-identical to the committed one; the
`self-only` sentence on the board can only be produced after a successful
`EFI_BLOCK_IO` enumeration and a FAT32 read through it; the released image has
no second bootable loader, so an empty entry table is expected.

**To photograph next:** the `[D]` page 3 (the `BIOS INT13` table) on the
P5G41T-M LX, with the stick still plugged in.  The interesting lines are the
`d00`/`d80` row, `readable before reset`, and whether the after set says
`unchanged` or `RE-ENUMERATED`.  That single photo settles the drive number,
the EDD support and the re-enumeration question, none of which need a serial
port.

## 8. Duplicate block producers: the rule and the shipped reality

The concern is real in principle: if a native ATA/AHCI/SCSI driver and the
INT13 driver both expose the *same* internal disk, the firmware has two
`EFI_BLOCK_IO` handles, two caches and one disk.  In the installer that is a
corruption risk, because a write through one path followed by a read through
the other can return stale sectors.

**The shipped volume now carries the pair, with the content rule.**  Patches
0010-0012 re-add the native ATA/SCSI/NVMe producers and the six depex-gated
USB drivers, and `Int13Dedup.c` suppresses the INT 13h copy of a medium the
native stack also sees, so the duplicate this page warned about is resolved by
identity rather than by pruning.  `tools/fv_block_producers.py` is a
**structural** check now: it parses the FFS file GUIDs and asserts the named
producer set, that the six gated drivers carry exactly six policy-`[Depex]`
sections, and that the dedup trace strings are compiled in.  It fails on a
volume that lost a producer (it was run against the INT 13h-less test volume
used for the `[U]` measurement and failed, which is how that arm proves the
driver was absent), so removing the dedup or the INT 13h driver is a red check
rather than a silent duplicate.

**The rule if a native path ever returns** is one `BlockIo` per physical
medium, produced by the best available path, and the match must be by
**content**, not drive number or geometry:

1. enumerate the INT13 drive numbers;
2. read sector 0 of each and compare it byte-for-byte with sector 0 of every
   natively-enumerated disk at the same absolute LBA (the same comparison
   `NvAtaFindStore` already uses);
3. on a match, do not publish the INT13 device - the native path owns that
   medium;
4. on no match (the USB stick against the ATA channels), publish it.

The geometry test is not enough: a BIOS will report the same CHS for a USB
stick and an ATA disk, and drive numbers differ per board.  The content
comparison is self-configuring in both directions.

**Which path owns the USB stick when a native USB stack exists:** the native
one would bind the controller and clear the EHCI legacy (port-routing) bit,
which is the BIOS emulation that booted us.  That is why the design forbids
re-adding a native USB stack: it does not just duplicate the stick, it can
kill the INT13 path.  If such a stack were ever added, INT13 must stand down
for the stick by the same content match - but the honest answer is not to add
it.

**What the volume list looks like:**

## History notes

### Provenance moved out of the body

* 2026-12-09: this page was opened as the round answer to the board's
  volume-enumeration report.
* 2026-12-10: the v4 `[D]` media page added the `VOLDIAG` blockio counts and
  the `1d fn0-7` presence line so `blk=11` could explain itself.  Before that
  change the screen printed `No media found`; it now names the volume and says
  a reboot is needed for new media.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 2a56b09 | duet: publish a sane BlockSize for a no-media USB LUN |
| 2026-12-10 | 3ba9799 | duet: publish no-media LUNs as empty, refuse short FAT BPB |
| 2026-12-10 | 55f5618 | fix(duet): keep the diagnostic report visible after BDS leaves VGA text |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | bbc622f | docs(int13): cite the landed volume and the structural producer guard |
| 2026-12-09 | 0a75c47 | diag(int13): never read a floppy-type drive; guard the FV's single block producer |
| 2026-12-09 | 309e0a8 | diag(bootmenu): only the test build resets drives; shipped boot does the read-only first pass |
| 2026-12-09 | f162061 | diag(bootmenu): probe INT13 before VMXON; [D] only displays the stored table |
| 2026-12-09 | 70d24a7 | diag(bootmenu): name the four volume failures, probe INT13 live, stop promising a rescan can hotplug |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
