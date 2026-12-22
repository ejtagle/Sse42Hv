# V58 - real-hardware boot chain: what the "7" is, and the image set that decodes the next attempt

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round 2026-12-04/05.  Tree `work\Sse42HvDxe_hw` (branch `hw-serial`).  **No
driver code and no PCD changed this round** (the delivered driver is still the
v57 hardware build, sha256 `62ACD4C6...D0042`, 563,584 B).

Artifacts:
`out\Sse42Hv_USB_chain_marker.img`, `out\Sse42Hv_USB_chain_clover_only.img`,
`out\Sse42Hv_USB_chain_clover_drv.img`,
`out\Sse42Hv_USB_chain_clover_drv_boot6.img`, `out\Sse42Hv_USB_legacy_v58.img`,
user-facing README `out\Sse42Hv_USB_legacy_v58_README.md`.

---

## 1. JOB 1 - the "7" is Clover's own stage marker, printed on the normal path

**It is not an error code and it is not ours.**  Clover's X64 legacy boot file
(`\BOOT`, a.k.a. `boot7`) prints the character **'7'** unconditionally at the end
of its 16-bit preamble, immediately before `cli` / protected mode.

### Source

`clover_new\CloverBootloader-master\CloverEFI\BootSector\st32_64.S`

```
342  .ifndef CHARACTER_TO_SHOW
343  .equ                 CHARACTER_TO_SHOW, 0x37        ; 0x37 = ASCII '7'
344  .endif
...
431  A20GateEnabled:
...
436          movl    $0x000F, %ebx
437          movl    $(0x0E00 | (CHARACTER_TO_SHOW & 255)), %eax
438          movl    $0x0010, %ecx
439          int     $0x10
440
441          cli                        ; <-- protected mode starts here
```

`CloverEFI\BootSector\start.nasm` L25-31 / L173-178 is the same marker in the
other stub (`X64` -> `'7'`, IA32 -> `'3'`).

### Delivered bytes

`\BOOT` extracted from the v57b image `out\Sse42Hv_USB_legacy.img` (the one
the board ran; partition 1, LBA 2048,
cluster 19): 450,048 B, sha256
`35E78BEAE42111DB4B2974D30E37B8DDF2A1E19F898497EC9FCDDA278DC20063` - byte
identical to the stock 5176 release file
`clover_src\CloverV2-5176\CloverV2\Bootloaders\x64\boot7`.

`ndisasm -b16` of that file (it is loaded at 0x2000:0x0200 = linear 0x20200):

```
000202a1  66bb0f000000   mov ebx,0xf
000202a7  66b8370e0000   mov eax,0xe37        ; AH=0Eh teletype, AL='7'
000202ad  66b910000000   mov ecx,0x10
000202b3  cd10           int 0x10
```

The marker is the **only** `mov eax,0x0E3x` in the file, at file offset 0xA7.
The sibling loader `boot6` has `0x36` ('6') at the same offset - the digit is
just the boot-file generation number (`boot6` prints `6`, `boot7` prints `7`).

### The other two stages cannot print it

* MBR `boot0af` (stock `BootSectors\boot0af`, and the code in our MBR is
  byte-identical for all 446 bytes): exactly one `int 10h`, AH=0Eh, reached only
  through `print_string`, whose only payload is `"\r\nboot0af: "` + `"error"`.
  A failure paints **`boot0af: error`** and halts.  It cannot print a bare digit.
* VBR `boot1f32`: **zero** `int 10h` and no `0xB8000` reference in its 512
  bytes.  On every error path it does `hlt; jmp $`.  It cannot print anything.

Corroboration in SeaBIOS, from the previous round's captured text
(`symbols\kd\legacytext\vga_legacytext.txt`): the same delivered image prints
`Booting from Hard Disk...` then `7`, and Clover boots.  The hardware screen and
the SeaBIOS screen show the same character at the same stage.

### What the "7" therefore proves

| # | stage | proven by the "7" |
|---|---|---|
| 1 | BIOS loads and runs the MBR from the stick | yes |
| 2 | `boot0af` finds the active partition, reads the VBR (3 sectors), checks the `BOOT` magic at 0x5A and `0xAA55`, jumps | yes (no `boot0af: error` on screen) |
| 3 | `boot1f32` parses the FAT32 BPB, reads the root directory, finds the file `BOOT`, follows the cluster chain, loads all 879 sectors to 0x20000, jumps | yes |
| 4 | `boot7` real-mode preamble: INT 15h/E820 map, A20 (`INT 15h 2401`), GDT setup, INT 10h teletype | yes (that is exactly where the `7` is printed) |
| 5 | `cli` -> CR0.PE -> long mode -> EfiLoader (C) -> read `\EFI\CLOVER\CLOVERX64.EFI` via INT 13h -> CloverX64 startup | yes - the failure is here |

The machine **resets**, so the fault is a triple fault (the placeholder IDT in
`st32_64.S` has every entry offset 0, so any early exception vectors to 0 and
triple-faults into a reset) or an explicit reset - not a hang and not a print.

### Consequence for the earlier diagnosis

The v57b hypothesis "the chain fails at MBR/VBR, so fix the partition layout"
is **wrong**: the chain reaches boot7's protected-mode transition.  Two further
facts matter:

* **The v57b image could never have shown a menu even on success.**  Its
  `config.plist` had `Boot/Fast = true`, and Clover with `Fast=true` skips the
  GUI and boots the default entry directly.  "No menu" is therefore not
  evidence that Clover never started.
* The failure window is boot7's 64-bit EfiLoader / CloverX64 early init, i.e.
  **before any graphics mode** (Clover sets the graphical console later), which
  is consistent with "text mode, no graphics, no menu".

---

## 2. Defects found in the v57b image (fixed in the v58 images)

| # | defect | effect | fix |
|---|---|---|---|
| 1 | partition 1 BPB `BPB_HiddSec = 0` although the partition starts at LBA 2048 | any loader/BIOS that derives the volume base from the BPB reads LBA 0; a spec violation regardless | `hidden = 2048` (partition 2 already had 198656) |
| 2 | partition 1 root directory had **no volume-label entry** (only the BPB label `CLOVERBOOT`) | FAT32 volume labels are root-directory entries; Windows/Clover read them there | label entry `CLOVER` added |
| 3 | `Boot/Fast = true` + `DefaultLoader` + `DefaultVolume` | no menu on success; an empty/incorrect default entry is indistinguishable from a crash | `Fast = false`, `Timeout = 10..15`, explicit GUI entries |
| 4 | CHS fields implied 16 heads while the BPB said 16 heads (mkfs default) | 2010 BIOSes sometimes sanity-check CHS even with LBA | CHS and BPB both use the normal USB geometry 63 spt / 255 heads; CHS<->LBA round-trips exactly for both partitions |
| 5 | no marker we control anywhere before Clover | the "7" is all the screen gives | new chain-marker image: `\BOOT` is our own 512-byte stub that prints `Sse42Hv: BIOS chain OK` |

FAT32 geometry of the new single-partition images is deliberately **normal**:
512 MiB, 4 KiB clusters, 131,072 clusters (the FAT32 minimum is 65,525), the
partition starts at LBA 2048, hidden = 2048, one active type-0x0C partition,
`0x55AA` present.  This removes the "96 MiB / 512-byte-cluster FAT32" variable
(the lead's H1) from the experiment.

---

## 3. The image set

All images are raw disk images (write with **DD/img mode only** - see the
user README).  Every image uses the **stock Clover 5176** boot files
(`boot0af`, `boot1f32`, `boot6`/`boot7`, `CLOVERX64.efi` = `62320B98...135D`)
and the stock Clover tree.

| id | file | size (B) | sha256 | what it isolates |
|---|---|---|---|---|
| **E** | `Sse42Hv_USB_chain_marker.img` | 269,484,032 (257.0 MiB) | `6F0EAC6D24B7220CBD3F41B79E431F82851A3E6B669F062FDC7E65D3CE0D0C5B` | **the BIOS chain alone**: `\BOOT` is our stub; it prints `Sse42Hv: BIOS chain OK` and halts. No Clover, no EFI. |
| **C** | `Sse42Hv_USB_chain_clover_only.img` | 537,919,488 (513.0 MiB) | `3B7D7CA86C6B8F71A67ED6826795B6EFDD9DB8F5E7B918343918A0E3D7C35346` | **Clover with the driver removed** - decisive split "Clover doesn't start here" vs "our driver breaks Clover" |
| **B** | `Sse42Hv_USB_chain_clover_drv.img` | 537,919,488 (513.0 MiB) | `3189F61FA23A57C238A850FF959DBB75578771B13FDC6D4F0EC32BC3B8B320C6` | Clover + driver, single partition, no WinPE (chain-only test with a menu) |
| **D** | `Sse42Hv_USB_chain_clover_drv_boot6.img` | 537,919,488 (513.0 MiB) | `46928E153F0F7C8BF805E5BA25FFD54B87123AD15A66352D4198F7C4AE71ED10` | the same with **`boot6`** as `\BOOT` instead of `boot7` - tests the loader generation (screen shows `6` instead of `7`) |
| **A** | `Sse42Hv_USB_legacy_v58.img` | 639,959,040 (610.3 MiB) | `781C14A8F9ABFB9362DA9FF7CED013CB57D887EBF5BFF718C1B11B9F2C075AA7` | the corrected two-partition Clover + driver + WinPE image (stock layout otherwise) |

`A` keeps the v57b size exactly (1,249,920 sectors) so it still fits the same
stick.  All five images were verified structurally (`tmp\v58\verify.py`): MBR
`0x55AA`, boot0af code identical to stock, one active partition, CHS<->LBA exact,
BPB hidden = real LBA, `tot == partition sectors`, VBR signature + `BOOT` magic
at 0x5A, root volume-label entry, `\BOOT` hash equals stock boot6/boot7, driver
hash `62ACD4C6...`, `CLOVERX64.efi` hash `62320B98...`, config parses with
`Fast=false`.

### Why two partitions are still needed for WinPE (lead's H2)

The WinPE payload in `winpe_m2_pristine.img` is a **UEFI** WinPE:
`\EFI\Microsoft\Boot\bootmgfw.efi` (2,756,512 B) + `\EFI\Microsoft\Boot\BCD`
(16,384 B) + `\EFI\Boot\BOOTX64.EFI` + `\sources\BOOT.WIM` (340,134,390 B) +
`\boot\BOOT.SDI` (3,170,304 B).  The `\boot` directory is *not* only the BIOS
`bootmgr` path: the BCD's ramdisk SDI is `\boot\BOOT.SDI`.  Dropping `\boot`
would need a BCD edit plus a moved SDI, and FAT cannot hold a *file* `\BOOT`
and a *directory* `\boot` in one root.  So the two-partition split is kept for
`A`; the single-partition images deliberately carry **no WinPE**, which is also
what makes C/B/D cheap and unambiguous.  (The chain-only case needs no second
volume at all - that is the layout every stock Clover BIOS stick has.)

---

## 4. Verification

See section 5 for the SeaBIOS/Bochs results and section 6 for the rigs.

---

## 5. SeaBIOS/Bochs legacy probe (all candidate images)

Runner `bochstest\par\launch_par.ps1`, Clover mode, SeaBIOS 3.1, 2 vCPU, config
`bochstest\bc_usb_v58.txt` (the legacy probe config with the disk geometry left
to Bochs so each image's own size is used; the older `bc_usb_legacy.txt` pins
1240/16/63 and only fits the 610 MiB image).  Pool `pool_20261205_002413` plus
the single marker run of `pool_20261205_001529`; every run exited 0.

| image | tag | wall | evidence from the captured bytes |
|---|---|---|---|
| E chain marker | `v58p_marker` | 86 s | VGA text: `Sse42Hv: BIOS chain OK` / `boot0af + boot1f32 + FAT32 + \BOOT all executed` / `stopping here on purpose` |
| C Clover only | `v58q_nodrv` | 102 s | VGA text ends at `7`; Clover's own log on the volume: `=== [ InitXTheme ]`, `theme inited`, `Chosen embedded theme`, `- [00]: 'UEFI Shell'`, `Checking volume "CLOVER" ... match!`, `Loader entry created for ...\EFI\CLOVER\tools\SHELL64.EFI` |
| B Clover+driver | `v58q_drv` | 125 s | VGA text: the seven-line milestone block **and** `7`; Clover log: `=== [ LoadDrivers ]`, `Loading Sse42HvDxe.efi status=Success`, then a 20 s gap (the driver's 15 s display hold) before the theme/menu lines |
| D boot6+driver | `v58q_boot6` | 95 s | VGA text: milestone block + **`6`** instead of `7` |
| A two-partition | `v58q_usb2p` | 165 s | VGA text: milestone block + `7`; the driver ran and Clover continued |

The VGA text for image B (`symbols\kd\v58q_drv\vga_v58q_drv.txt`) is the same
block the hardware showed in the previous round - plus the `7`:

```
Sse42Hv: CPU gate PASS
Sse42Hv: KAT PASS
Sse42Hv: VMX up on 2 of 2 CPU(s)
Sse42Hv: launching guest (VMLAUNCH)...
Sse42Hv: launch OK - guest running in VMX non-root
Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
Sse42Hv: handing off to the OS loader (display held 15000 ms)

Booting from Hard Disk...
7
```

**What this proves.**  The images are structurally bootable; Clover 5176 starts
from the chain-only layout, initialises its theme and builds its menu; our
driver loads, runs its milestone block and its 15 s hold, and Clover continues
to the menu afterwards; `boot6`/`boot7` print their own generation digit.

**What it does not prove.**  That this board's AMI USB-HDD BIOS behaves like
SeaBIOS.  The differences that matter here:

* SeaBIOS serves INT 13h AH=42h from its own flat disk model.  A 2010 AMI BIOS
  serves it through USB legacy emulation with its own CHS/LBA translation, its
  own retry/timeout behaviour and its own EDD 3.0 parameter packet (the geometry
  it reports can differ from the BPB and from the partition table).
* The real BIOS owns SMM, PAM/shadow RAM and the EBDA.  Clover's
  `LegacyRegion2`/PAM programming and boot7's long-mode trampoline write to
  those regions; SeaBIOS has no equivalent, so a PAM/EBDA conflict can only show
  up on the board.
* boot7 is a 64-bit Clover build with `-D USE_LOW_EBDA` (its own log records the
  build args).  That option places the 4G page tables at 0x88000 instead of
  0x90000 - a low-memory address a real BIOS may already be using.  This is the
  most board-specific hazard in the window between the `7` and the reset; image
  D's `boot6` is the same release, so it tests the loader generation, not the
  build option.

## 6. Rigs

Pool `pool_20261205_000057` (the v57 hardware battery re-run; 8 arms, 3 workers,
contended).  KAT is **171/0 in every Clover arm**; all OVMF arms reached
`Run /init`:

| tag | mode | KAT | /init | WAKE-OK | exits | stop |
|---|---|---|---|---|---|---|
| v58hwv_kat | OVMF 2-CPU | 171/0 | yes | - | 72,000 | marker |
| v58hwv_lin | OVMF 2-CPU | n/a | yes | - | - | marker |
| v58hwv_x2 | OVMF 2-CPU | n/a | yes | - | - | marker |
| v58hwv_silent | OVMF 2-CPU | silent | yes | - | - | marker |
| v58hwv_clov | Clover 2-CPU | 171/0 | no | - | 130,000 | budget (260 s) |
| v58hwv_s3c2 | Clover 2-CPU | 171/0 | yes | no | 132,000 | budget (320 s) |
| v58hwv_s3c1 | Clover 1-CPU | 171/0 | no | - | 164,000 | budget (320 s) |
| v58hwv_clov_silent | Clover 2-CPU | - | - | - | - | refused: a concurrent agent's edk2 build was running |

The Clover arms ran with 3 workers on 8 logical CPUs (12 guest vCPUs) and were
slowed below their stop markers; guest progress (130k-164k VM exits, KAT 171/0)
shows they were alive, not faulting.  The clean re-run of the six required arms
at 2 workers is in section 6b.

## 6b. Clean six-arm re-run - blocked by the parallel agent

Attempt `pool_20261205_003349` (2 workers, `tmp\v58\pool_v58rigs6.log`):
`v58r_kat` and `v58r_lin` started, then the shared Bochs rig was taken over by
the parallel `hw-panic-screen` agent (`bc_legacypanic1.txt`, `bc_legacyhw1.txt`
appeared while my instances were live).  My two Bochs processes were killed from
outside at 62 s (`bochs_exit = -1`, `stop_reason = process-exited`,
`exit_count = 2000`, driver COM2 log mid-boot), and every later start was
refused by the pool guard ("refusing to start a pool: bochs already running").
The run was aborted rather than left fighting for the rig.

What that leaves as rig evidence for this round:

* the eight-arm battery of §6: **KAT 171/0 in all four Clover arms**, all OVMF
  arms at `Run /init`, Clover guests alive with 130k-164k VM exits (only the
  stop markers were missed, under 3-worker contention);
* **the driver binaries are byte-identical to the v57 set** that produced the
  green six-rig pool (hw `4E33F9B6`-family: diag `A6A4A29D`, lin `60BE425B`,
  x2 `8FE3AC2C`, s3test `EFAD7F53`, silent `F1639C1C`; the copy used by these
  runs is snapshotted as `bochstest\v58_hw_*.efi`), and no driver code or PCD
  changed, so the v57 green result (`pool v57hw`: KAT 171/0, 2-CPU S3
  `WAKE-OK (0x3)`, `Brought up 1 node, 2 CPUs`) still applies to the delivered
  driver;
* a real-hardware boot does not depend on these rigs being re-run, but the
  next round should re-run the six arms alone (no concurrent agent on the rig)
  to re-pin `WAKE-OK` explicitly.

## 7. What cannot be validated here

* Whether CloverX64 5176 starts on the G41 board.  Nothing in this environment
  is that BIOS; the SeaBIOS result only proves the **image structure** is
  bootable, not that AMI's USB-HDD BIOS + ICH7 behaves like SeaBIOS.
* The exact fault inside boot7's long-mode/EfiLoader stage.  It needs the
  board.
