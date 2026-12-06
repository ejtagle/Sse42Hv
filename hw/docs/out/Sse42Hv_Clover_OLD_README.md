# Sse42Hv — older Clover for ASUS P5G41T-M LX (G41/ICH7, legacy BIOS)

**Deliverable:** `out\Sse42Hv_Clover_OLD.img` — a 1,074,790,400-byte (1,025 MiB)
raw DD image, recommended for the board.  It carries **Clover r4428** (the
oldest complete tree obtained), **standard FAT32** (MBR type `0x0B`, not
`0x0C`), **4 KiB clusters**, `boot0af` + `boot1f32`, the unchanged
`Sse42HvDxe` driver (`4C099B62…`) and the unchanged WinPE payload.

> **Why r4428 and not r4961?**  Both were obtained prebuilt (see §1).  r4961
> was built into the exact requested image and **does load the driver**, but in
> Bochs/SeaBIOS Clover r4961 then stops at its first post-driver
> `GetAcpiTablesList` and never reaches `StartLoader`.  r4428 — older, same
> layout, same driver — proceeds through volume scan, `StartLoader` and
> `Loading bootmgfw.efi status=Success`.  The r4961 image is still delivered as
> `Sse42Hv_Clover_OLD_r4961.img` for the board experiment; the r4428 image is
> the one to burn first.

---

## 0. Do this first — the BDU experiment (no waiting on us)

The community route that names r4961 is **BootDiskUtility (BDU) v2.1.2018.023b**
with **`CloverISO-4961.tar.lzma`**, both in the Win-Raid attachment
`CLOVER.zip` (post #833 of “Guide NVMe-boot w/o modding the BIOS (Clover-EFI
method)”, https://winraid.level1techs.com/t/guide-nvme-boot-w-o-modding-the-bios-clover-efi-method/31665/833 ;
mirrored in the GitHub discussion `CloverHackyColor/CloverBootloader#491`).
The exact pair is staged here as **`out\Clover_r4961_BDU.zip`** (4,243,419 B,
sha256 `D95F4652563D9BF840CBC38B8834481F5AD5CBC5908BBA55FAFA5EBD388C52CE`).

1. Put `BDUtility.exe` and `CloverISO-4961.tar.lzma` in one folder.
2. Run BDU → **Options → Configuration**.
3. Clover Bootloader Source: **Local** + `CloverISO-4961.tar.lzma`; the Rev must
   show **4961**.
4. Boot records: **Clover**.  **Format: FAT32 — not `FAT32-LBA`.**
5. Multi Partitioning: Boot Partition, 200 MB.  OK.
6. Select the USB stick, **Format**, wait for “All Done”.
7. Test that stick on the board. If it reaches the Clover menu / WinPE, r4961
   works on this BIOS and our r4961 image is worth burning next.  BDU may pick
   `boot6` by default; that is a different (32-bit) loader and is fine for the
   experiment.

BDU itself says, in its own strings, *“FAT32 for old BIOS/OS ver. | FAT32-LBA
for Modern USB Flash/Hard drives”* and *“Correction MBR here $0B -> $0C for
FAT32”* — i.e. the community’s “standard FAT32” is MBR partition type **0x0B**
and “FAT32-LBA” is type **0x0C**.  Our primary image uses 0x0B.

---

## 1. Which Clover, where it came from

### r4961 (requested target)

| item | value |
|---|---|
| package | `CLOVER.zip` (4,243,419 B, sha256 `D95F4652563D9BF840CBC38B8834481F5AD5CBC5908BBA55FAFA5EBD388C52CE`), Win-Raid attachment `7GiMNSWMeXGtaZBX2pgXWAXPJVs.zip` |
| inside | `BDUtility.exe` v2.1.2018.023b (2,066,432 B) + `CloverISO-4961.tar.lzma` |
| `CloverISO-4961.tar.lzma` | 2,839,770 B, sha256 `8E53C23A79F9509FE22977594977C4BDEAAA55E4E36FF5DE751AAD2F965ED83D` |
| ISO inside | `Clover-v2.4k-4961-X64.iso`, 10,653,696 B, sha256 `58173FBB7693CA7C2658E650A50CE823253608AA9C89D4A3B1029DD50C906621` |
| `CLOVERX64.EFI` | 926,752 B, sha256 `DD97A6B41FB59923F0FA85B7B419BC3A789A2B21A5AFC2768CE7E6F9632FE87C` — string `Clover revision: 4961` |
| `BOOT7` | 450,048 B, sha256 `F298D4E30E0B7638C57DF20DC1910D1F5DD2891DA040736636D9456747779DBD` — string `Clover revision: 4961` |
| boot sectors | `BOOT0AF`/`BOOT0SS`/`BOOT1F32`/`BOOT1F32ALT` (the 0x0B/0x0C code is the same as 5176 for `boot0af`/`boot1f32`) |
| provenance | **prebuilt**, obtained from the Win-Raid attachment; not built here |

### r4428 (delivered production image)

| item | value |
|---|---|
| package | `Clover-v2.4k-4428-X64.iso`, 13,510,656 B, sha256 `CCBA7F80A603F767589AD6E348D1502A28DFBDE97BE12B8367A4376770E2B010` |
| source | archive.org item `clover-bdu-installer-2018-2022-v-2-lzma.-7z` (35,500,339 B), file `Clover_BDU_Installer/NewVersion_CloverV2-ISO/repo/…` |
| `CLOVERX64.EFI` | 740,032 B, sha256 `7FF61BB1A92686B89FECF8C5EE36E1FF6BBCC820881E5F54104964F5CB367774` — string `Clover revision: 4428` |
| `BOOT7` | 450,048 B, sha256 `728A84A534BD53B0EFA829336C64CB5FF4CC9BA4B58714DFF8E6E002F5AF553B` — string `Clover revision: 4428` |
| provenance | **prebuilt**, not built here |

Both are complete prebuilt Clover trees.  No Clover code was synthesised or
rebuilt in this round.  The common 2019+ layout `EFI/CLOVER/drivers/BIOS` does
**not** exist in either release; both load legacy x64 drivers from
**`EFI/CLOVER/drivers64`**, which is where the driver is placed.

---

## 2. FAT32 vs FAT32-LBA — what we actually produce

All images use the same BPB; only the MBR partition-type byte differs.

| property | primary (standard FAT32) | `_LBA` fallback |
|---|---|---|
| MBR partition type | **0x0B** | **0x0C** |
| BPB_Media | `0xF8` | `0xF8` |
| BPB_RootEntCnt | `0` | `0` |
| BPB_TotSec16 | `0` | `0` |
| BPB_FATSz32 | `1022` sectors | `1022` sectors |
| BPB_TotSec32 | `1,048,576` | `1,048,576` |
| BPB_HiddenSectors | **`2048`** (real start LBA) | `2048` |
| extended boot signature | **`0x29`** | `0x29` |
| FS type / label | `FAT32   ` / `CLOVER` | same |
| clusters | **130,812 × 4,096 B** | same |
| VBR | stock `boot1f32` | same |

`boot1f32` is an **LBA** VBR: its only `INT 13h` read is `AH=42h`, and it adds
`BPB_HiddenSectors` (`[0x7C1C]`) to every access.  `boot1f32alt` is the same
LBA read path with an extra keyboard/timeout prologue (a `0x7D0`-iteration
`INT 16h`/`INT 15h` wait).  Neither is a CHS-only “plain” VBR, so the
“FAT32-LBA” label in BDU is the **partition type 0x0C**, not a different BPB.
The main and backup boot sectors both carry hidden sectors = 2048 (verified).

---

## 3. Images delivered

Burn **one**.  Sizes are all 1,074,790,400 B (1,025 MiB, 2,099,200 sectors), so
a 2 GB stick is enough.  Raw DD only.

| burn order | file | Clover | MBR type | boot sectors | sha256 (full) | what it tests |
|---|---|---|---|---|---|---|
| **1st** | **`Sse42Hv_Clover_OLD.img`** | **r4428** | 0x0B | `boot0af` + `boot1f32` | `05CD2659AB3F2FC927318B700897868612EE4F670A4BBE9E782AE615D3C0FEA7` | the recommended image; Bochs reaches `Loading bootmgfw.efi status=Success` |
| 2nd | `Sse42Hv_Clover_OLD_r4961.img` | r4961 | 0x0B | `boot0af` + `boot1f32` | `0E1AB5323B8E29A5CD632729105248C84544F9EE57C9AD6F2445F1FF3DB284D4` | the community-requested 4961; driver loads, Clover 4961 then hangs at post-driver ACPI scan in Bochs |
| 3rd | `Sse42Hv_Clover_OLD_LBA.img` | r4428 | **0x0C** | `boot0af` + `boot1f32` | `3115FA967A0FDABD6D440F3E886DA3412E3D92429D30BFEB8F2037D5C782D190` | isolates the “FAT32-LBA” advice |
| 4th | `Sse42Hv_Clover_OLD_boot0ss.img` | r4428 | 0x0B | **`boot0ss`** + `boot1f32` | `5CF2CDAD864FC89EB18156F3450AC85AB881A15B547E6926A9D53DE46A5A59EE` | isolates the MBR (`boot0ss` prints `boot0ss: error` on failure) |
| 5th | `Sse42Hv_Clover_OLD_boot1f32alt.img` | r4428 | 0x0B | `boot0af` + **`boot1f32alt`** | `80D618180436E0FD89EB179703DBF637BA4E884C5CEEB25637E7388FAB1B16FD` | isolates the VBR (silent `hlt` on failure) |

First-8-MiB hashes for write verification:

| file | first 8 MiB sha256 |
|---|---|
| `Sse42Hv_Clover_OLD.img` | `4B035085220FE8931B535AAD732218836825ECF561F210DDF21DE8FC7C4FD0C7` |
| `Sse42Hv_Clover_OLD_r4961.img` | `8138DCD8FE421E7FA7401AB450E293DF54D869957F67BE1EA8D53FE51012EE93` |
| `Sse42Hv_Clover_OLD_LBA.img` | `D4AAD898964315362CBC60A55BABFB645C5B23B0D454363A33F7A4A7BAB4BDD2` |
| `Sse42Hv_Clover_OLD_boot0ss.img` | `3696BBC1D453E7D8DEF6A59C75638CE0C77A34D0127CCA69AA684EAEC1C8C723` |
| `Sse42Hv_Clover_OLD_boot1f32alt.img` | `7C55A3F64B5EAB1B46BDA0A92BA2E03F8046B2199944929B0C6DD7D9C6AE585E` |

Structural verification (`tmp\oldclover\verify_old.py`) passes for all five:
MBR signature/active/type/CHS, `HiddSec` 2048/1,050,624, main == backup BPB,
4 KiB clusters, 130,812 clusters (≥ 65,525), label, VBR code, `\BOOT` hash,
`CLOVERX64.EFI` hash, driver hash, config keys and the unchanged WinPE payload.

---

## 4. Layout and tree

```
LBA 0            MBR  boot0af (or boot0ss), partition 1 ACTIVE
LBA 2048         part 1  512 MiB, type 0x0B (or 0x0C), FAT32, 4 KiB clusters
                   VBR  boot1f32 (or boot1f32alt)
                   \BOOT                              = boot7 (450,048 B)
                   \EFI\CLOVER\CLOVERX64.EFI          = 740,032 (r4428) / 926,752 (r4961)
                   \EFI\CLOVER\config.plist
                   \EFI\CLOVER\drivers64\sse42hvdxe_hw_hw.efi   (571,296 B)
                   \EFI\CLOVER\misc\                   (pre-created; DEBUG.LOG lands here)
LBA 1,050,624    part 2  512 MiB, WinPE payload, label WINPE, hidden 1,050,624
                   \EFI\Microsoft\Boot\bootmgfw.efi, BCD, \SOURCES\BOOT.WIM (unchanged)
```

`config.plist` is deliberately minimal (1,200 B): `Boot/Timeout=15`,
`Fast=false`, `Debug=true`, `DefaultVolume=WINPE`,
`DefaultLoader=\EFI\Microsoft\Boot\bootmgfw.efi`, `Legacy=PBR`;
`GUI/TextOnly=true`, `ConsoleMode=0`, `Theme=embedded`,
`EmbeddedThemeType=Daytime`, `Scan` disabled, and one custom entry
“Windows PE (Sse42Hv)” → `\EFI\Microsoft\Boot\bootmgfw.efi` on volume `WINPE`.
Clover reports `Console modes: 80x25 (current mode)` and `Using embedded font:
Success`, so the driver’s `0xB8000` screen is visible.  The full sample
`ACPI`/DSDT patch set was **removed**; the Clovy SVG theme was also removed
(it crashes r4961’s SVG font renderer in Bochs).

The WinPE payload is byte-identical to `bochstest\winpe_m2_pristine.img`
(only hidden sectors, label, root label entry and backup BPB differ), so a good
boot continues to `X:\Windows\System32>`.

---

## 5. Bochs / SeaBIOS probe evidence (exact delivered bytes)

Bochs 3.1 + SeaBIOS, `-q`, 1024 MB, 2 vCPUs, `BX_VGA_DUMP`; image copied to a
private probe file, never booted in place.  Tags and wall times:

| tag | image | wall | exit | result |
|---|---|---|---|---|
| `r4428c` | `Sse42Hv_Clover_OLD.img` (r4428) | 420.8 s | killed at budget (`-1`) | driver banner + all milestones; Clover log reaches `Loading bootmgfw.efi status=Success` |
| `min2` | `Sse42Hv_Clover_OLD_r4961.img` (r4961) | 300.9 s | killed at budget (`-1`) | driver banner + all milestones; Clover log stops at `GetAcpiTablesList` |
| `nodrv` | r4961 image without driver | 150.6 s | killed at budget (`-1`) | Clover reaches `GUI ready`, custom entry matches `WINPE` (proves layout/config) |
| `pLBA` | `_LBA` | 70.8 s | killed at budget (`-1`) | chain + driver banner/stage 7 (1 vCPU, `VMX up on 1 of 1`) |
| `pSS` | `_boot0ss` | 70.7 s | killed at budget (`-1`) | chain + driver banner/stage 7 (1 vCPU, `VMX up on 1 of 1`) |
| `pALT` | `_boot1f32alt` | 70.7 s | killed at budget (`-1`) | chain + driver banner/stage 7 (1 vCPU, `VMX up on 1 of 1`; the VBR’s keyboard wait delays the banner to ~17 s) |

All three alternate images reach the row-0 driver banner and `stage 7` under
Bochs/SeaBIOS, so the MBR/VBR alternatives do not break the chain; they were
not run to `bootmgfw` (70 s budget).

VGA 80×25 text dump of the r4428 image (`tmp\oldclover\vga_r4428c.txt`):

```
Sse42Hv: driver entry                                                          7
stage 7: handing off to the OS loader (display held 15000 ms)
PREVIOUS RUN: no free record page (record disabled)
Sse42Hv: CPU gate PASS
Sse42Hv: KAT PASS
Sse42Hv: VMX up on 2 of 2 CPU(s)
Sse42Hv: launching guest (VMLAUNCH)...
Sse42Hv: launch OK - guest running in VMX non-root
Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
Sse42Hv: handing off to the OS loader (display held 15000 ms)
```

Clover’s own `\EFI\CLOVER\misc\DEBUG.LOG` from the same probe (key lines):

```
LoadDrivers: Loading Sse42HvDxe_hw_hw.efi  status=Success
Console modes reported: 1, available modes:
 - [01]: 80x25 (current mode)
Using embedded font: Success
ScanVolumes: Found 3 volumes with blockIO
 - [02]: Volume: PciRoot(0x0)\Pci(0x1,0x1)\Ata(0x0)\HD(2,MBR,0x00000000,0x100800,0x100000)
Checking volume "WINPE" (...HD(2,...,0x100800,0x100000)) ... match!
GUI ready
=== [ StartLoader ] ===
Loading bootmgfw.efi  status=Success
Closing events for Windows
OtherOS: Found Acpi 2.0 RSDP 0x3FC5C000
Closing log
```

`0x100800` = 1,050,624 = the WinPE partition LBA, i.e. Clover found partition 2
exactly where this image puts it.  `Loading bootmgfw.efi status=Success` followed
by `Closing events for Windows` is Clover 4428’s last log record before it calls
`StartImage` (this release closes the log before the transfer, so no separate
`start image` line exists).

r4961, by contrast, loads the driver (`status=Success`, same 80×25 console) and
then stops here — it never reaches `ScanVolumes`/`StartLoader`:

```
=== [ GetAcpiTablesList ] =================================
```

The no-driver control on the same r4961 image reaches `GUI ready` and matches
the custom `WINPE` entry, so the image, geometry, config and volume labels are
correct; the stop is the interaction between the driver’s VMX handoff and
Clover 4961’s post-driver ACPI scan.  r4428 does not have that stop.

---

## 6. What a good boot looks like, and what to photograph on failure

**One line:** `7` → Clover r4428 menu with “Windows PE (Sse42Hv)” → row 0
`Sse42Hv: driver entry …7` + the seven milestone lines → `Windows is loading
files…` → `X:\Windows\System32>`.

Photograph the **whole screen** at each of these points:

1. The first `7` and anything printed before it.
2. The Clover menu / banner (note the revision string).
3. Row 0 `Sse42Hv: driver entry` and its right-edge tick `0`…`7`.
4. The full milestone block, especially the last line.
5. Any `FATAL:`, `PANIC`, `PHOTOGRAPH THIS SCREEN`, exception screen or POST code.
6. Whether `Windows is loading files…` appears and whether the WinPE prompt is reached.

| screen | meaning / next burn |
|---|---|
| `boot0af: error` / `boot0ss: error` | MBR code ran and failed; try the other MBR image (`_boot0ss` vs primary) |
| only `7`, silence, then reset | `boot1f32`/VBR or `\BOOT` load; try `_boot1f32alt` |
| Clover menu appears, then no driver banner | driver not loaded; confirm the stick’s `\EFI\CLOVER\drivers64\sse42hvdxe_hw_hw.efi` exists (not `drivers/BIOS`) |
| driver banner then hang, no `Windows is loading files…` | r4961 post-driver ACPI stop (Bochs); burn the r4428 image |
| `Windows is loading files…` then nothing | bootmgfw/BCD/WIM; photograph the exact point and check the WinPE partition label/hidden sectors |
| `X:\Windows\System32>` | success |

After a failed boot, copy `\EFI\CLOVER\misc\DEBUG.LOG` off the stick — it says
exactly how far Clover got.

---

## 7. Writing the stick

Raw disk image, **DD / image mode only** (Rufus: “Write in DD image mode”;
balenaEtcher or `dd` write verbatim; ISO mode is wrong).

```bash
sudo dd if=Sse42Hv_Clover_OLD.img of=/dev/sdX bs=4M status=progress conv=fsync
```

Verify the first 8 MiB after writing (admin PowerShell, `<N>` = disk number):

```powershell
$fs = [IO.File]::OpenRead("\\.\PhysicalDrive<N>"); $b = New-Object byte[] (8MB)
$null = $fs.Read($b, 0, $b.Length); $fs.Close()
(Get-FileHash -InputStream (New-Object IO.MemoryStream(,$b)) -Algorithm SHA256).Hash
```

The value must match the first-8-MiB table in §3.  A correct write gives two
FAT32 partitions (`CLOVER`, `WINPE`); if Windows offers to format anything, the
write mode was wrong.

---

## 8. Limits / honesty

* **No real-hardware run this round.**  All results are Bochs 3.1/SeaBIOS; only
  the board can confirm.  The board’s USB-legacy `INT 13h` path is exactly what
  the 4 KiB/`boot1f32` geometry was chosen to match.
* **r4961 is delivered but does not reach `bootmgfw` in Bochs.**  It loads the
  driver and prints all milestones, then Clover 4961 stops at its post-driver
  ACPI scan.  r4428 (older, same layout/driver) proceeds to
  `Loading bootmgfw.efi status=Success`.  Burn r4428 first; the r4961 image is
  for the board experiment the community asked for.
* **WinPE reaching `X:\Windows\System32>` is not observed in Bochs on this
  legacy/Clover path**; the chain is proven to
  `Loading bootmgfw.efi status=Success` and Clover’s `Closing events for
  Windows`.  On real hardware neither `Windows is loading files…` nor the
  prompt has been observed; the prompt has been reached only on the OVMF Bochs
  rig (`docs/V56_AUDIT_FIXES.md` §6).
* The alternate boot-sector images are structurally verified and probed to the
  driver banner; if one hangs silently, the failure matrix in §6 points at the
  MBR vs VBR half.
* The driver and PCDs are **unchanged** (`4C099B62…`, 571,296 B); the six rigs
  were therefore **not re-run** (their v57d results carry over).
* No operation in this round wrote to the user’s internal disk; all probes used
  private copies under `tmp\oldclover\`.

---

## 9. File/provenance hashes

| file | bytes | sha256 |
|---|---|---|
| `CLOVER.zip` (Win-Raid attachment) | 4,243,419 | `D95F4652563D9BF840CBC38B8834481F5AD5CBC5908BBA55FAFA5EBD388C52CE` |
| `CloverISO-4961.tar.lzma` | 2,839,770 | `8E53C23A79F9509FE22977594977C4BDEAAA55E4E36FF5DE751AAD2F965ED83D` |
| `Clover-v2.4k-4961-X64.iso` | 10,653,696 | `58173FBB7693CA7C2658E650A50CE823253608AA9C89D4A3B1029DD50C906621` |
| `Clover-v2.4k-4428-X64.iso` | 13,510,656 | `CCBA7F80A603F767589AD6E348D1502A28DFBDE97BE12B8367A4376770E2B010` |
| r4961 `CLOVERX64.EFI` | 926,752 | `DD97A6B41FB59923F0FA85B7B419BC3A789A2B21A5AFC2768CE7E6F9632FE87C` |
| r4961 `BOOT7` | 450,048 | `F298D4E30E0B7638C57DF20DC1910D1F5DD2891DA040736636D9456747779DBD` |
| r4428 `CLOVERX64.EFI` | 740,032 | `7FF61BB1A92686B89FECF8C5EE36E1FF6BBCC820881E5F54104964F5CB367774` |
| r4428 `BOOT7` | 450,048 | `728A84A534BD53B0EFA829336C64CB5FF4CC9BA4B58714DFF8E6E002F5AF553B` |
| driver in every image | 571,296 | `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` |

Build/probe tooling (not deliverables): `tmp\oldclover\build_old.py`,
`verify_old.py`, `probe_old.ps1`, `read_log.py`, extracted trees
`iso4961/`, `iso4428/`.
