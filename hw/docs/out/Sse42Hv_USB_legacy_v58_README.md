> **SUPERSEDED - DO NOT BURN.** v58 is an older diagnostic round and is not the
> production artifact. Burn `Sse42Hv_USB_boot7trace_lo.img` next; use
> `Sse42Hv_USB_v60.img` as production. Read `Sse42Hv_USB_v60_README.md`.
# Sse42Hv - legacy-BIOS USB images v58 (ASUS P5G41T-M LX, G41/ICH7, no UEFI)

Round 2026-12-05.  The board fails **before** Clover's menu: the screen clears, a
single **`7`** appears top-left in text mode, and the machine reboots in about a
second.  This round found out what that `7` is and built a set of small images
that make the next attempt decodable instead of a guess.

**The driver is unchanged** (still the v57 hardware build,
sha256 `62ACD4C66CAAEE3888CCD563D8A90BCD6252F195F9FCE3CD3DD9FA6AA40D0042`,
563,584 B).  No PCD and no driver code changed.

---

## 1. The `7` is Clover's own stage marker, not an error

`\BOOT` on the stick is Clover's `boot7` (stock Clover 5176, 450,048 B,
sha256 `35E78BEA...C20063`).  At the end of its 16-bit preamble - after the BIOS
memory map (INT 15h/E820), after A20, and immediately before it switches the CPU
into protected mode - `boot7` prints one character:

```
CloverEFI/BootSector/st32_64.S
  .equ CHARACTER_TO_SHOW, 0x37          ; 0x37 = ASCII '7'
  ...
  movl $0x000F, %ebx
  movl $(0x0E00 | (CHARACTER_TO_SHOW & 255)), %eax    ; INT 10h, AH=0Eh, AL='7'
  int  $0x10
  cli                                   ; <- protected mode begins here
```

and the delivered file contains exactly that code at file offset 0xA7
(`66 BB 0F 00 00 00 / 66 B8 37 0E 00 00 / 66 B9 10 00 00 00 / CD 10`).  The
sibling loader `boot6` has `0x36` ('6') in the same place, so the digit is just
the boot file's generation number.  **It is printed on every successful X64
Clover legacy boot**, SeaBIOS included.

So the `7` means the MBR (`boot0af`), the VBR (`boot1f32`), the FAT32 root
search, the cluster-chain read of `\BOOT`, and boot7's real-mode preamble (E820,
A20, INT 10h) **all worked**.  The reboot happens after that point, inside
boot7's long-mode EfiLoader or CloverEFI's own early startup.  Neither `boot0af`
(which would paint **`boot0af: error`**) nor `boot1f32` (which prints nothing at
all) can produce a bare digit, so this is not a chain/partition failure.

Also note: the previous image had `Boot/Fast = true`, so **it could never have
shown a menu even if Clover had started** - Clover skips the GUI and boots the
default entry directly.  "No menu" was therefore not evidence of a crash.  The
new images set `Fast = false`, so a working Clover **must** show its menu.

---

## 2. Write mode: **DD/image mode is mandatory - ISO mode gives exactly this symptom**

> ### WARNING: **A Rufus "ISO Image mode" write of any of these files produces exactly
> the reported failure - black screen, a stray character, then a reboot. Rufus
> must be set to "Write in DD image mode" (or use balenaEtcher / `dd`, which
> always write verbatim). If Windows offers to format the stick after writing,
> or the stick shows as a CD/DVD/UDF volume, the write was wrong.**

These are raw disk images, not ISO9660 files.  Choosing the ISO path makes Rufus
put the image's bytes under an El-Torito/UDF wrapper instead of writing sectors
0..N of the stick, so the BIOS finds no valid MBR/VBR chain at all.

For this particular board report the write was **already verified correct**: the
stick was written in image mode, Windows shows the expected FAT32 partition(s)
with drive letters, and the BIOS lists it as **USB-HDD**.  So the failure is
genuinely in the boot chain on this BIOS and not a write-mode artifact.  The
warning stays because it is the first thing to rule out on the *next* attempt.

### Verify the stick on Windows

Admin PowerShell (`<N>` = the disk number from step 1, `<X>` = a partition
letter):

```powershell
# 1) the layout must match the image
Get-Disk | Format-Table Number,FriendlyName,Size,PartitionStyle,BusType
Get-Partition -DiskNumber <N> | Format-Table PartitionNumber,DriveLetter,Size,Type,IsActive

# 2) the first 8 MiB must hash to the value published for that image
$fs = [IO.File]::OpenRead("\\.\PhysicalDrive<N>")
$b  = New-Object byte[] (8MB)
$null = $fs.Read($b, 0, $b.Length)
$fs.Close()
(Get-FileHash -InputStream (New-Object IO.MemoryStream(,$b)) -Algorithm SHA256).Hash

# 3) the payload files on the mounted partition must be the published ones
(Get-Item X:\BOOT).Length
(Get-FileHash X:\BOOT -Algorithm SHA256).Hash
(Get-FileHash X:\EFI\CLOVER\CLOVERX64.EFI -Algorithm SHA256).Hash
```

Expected values are in section 3.  `IsActive` shows the boot flag on an MBR disk.

---

## 3. The images - try them in this order

All are raw disk images, all are smaller than the previous 610 MiB image except
the last one, which is exactly the same size as before.

| order | file | size | sha256 (whole image) | first-8-MiB sha256 |
|---|---|---|---|---|
| **1st** | `Sse42Hv_USB_chain_marker.img` | 269,484,032 B (257.0 MiB) | `6F0EAC6D24B7220CBD3F41B79E431F82851A3E6B669F062FDC7E65D3CE0D0C5B` | `BF25910DEEC4C453B4AD7D5C0069A56C61A4CE3BDEBEA70D0566EB87672F2D56` |
| **2nd** | `Sse42Hv_USB_chain_clover_only.img` | 537,919,488 B (513.0 MiB) | `3B7D7CA86C6B8F71A67ED6826795B6EFDD9DB8F5E7B918343918A0E3D7C35346` | `7B59AE7FF7E15E7851E9359B50D4D04D37E20A5E0699B5A925001CDE5C445F9D` |
| **3rd** | `Sse42Hv_USB_chain_clover_drv.img` | 537,919,488 B (513.0 MiB) | `3189F61FA23A57C238A850FF959DBB75578771B13FDC6D4F0EC32BC3B8B320C6` | `3E4F1BD41298F8B200E454F3AC7753B67A0E78A418AACE306573D12A6BAB5657` |
| 4th | `Sse42Hv_USB_chain_clover_drv_boot6.img` | 537,919,488 B (513.0 MiB) | `46928E153F0F7C8BF805E5BA25FFD54B87123AD15A66352D4198F7C4AE71ED10` | `33336CF401F8589F8CE76B3F0F3314642E77471802383BE5C43D97EEFDD96950` |
| 5th | `Sse42Hv_USB_legacy_v58.img` | 639,959,040 B (610.3 MiB) | `781C14A8F9ABFB9362DA9FF7CED013CB57D887EBF5BFF718C1B11B9F2C075AA7` | `9A3F657DCC49DDDB62025207B2FF7C8744B8116A389B547CCDDBE0A15AB2E584` |

Payload hashes (identical in every image that contains them):

| file on the stick | size | sha256 |
|---|---|---|
| `\BOOT` (Clover boot7) | 450,048 | `35E78BEAE42111DB4B2974D30E37B8DDF2A1E19F898497EC9FCDDA278DC20063` |
| `\BOOT` (Clover boot6, image 4) | 450,048 | `F2B49373E72E0EE59E115A7E51DE568A9C8960AE38B2D6D7C9D2EC34802BB7E6` |
| `\EFI\CLOVER\CLOVERX64.EFI` | 1,569,920 | `62320B98E72AB7C22F75B2896CFE384894E7200FDEFC6D901C154C5BD56E135D` |
| `\EFI\CLOVER\drivers\BIOS\Sse42HvDxe.efi` (images 3, 4, 5) | 563,584 | `62ACD4C66CAAEE3888CCD563D8A90BCD6252F195F9FCE3CD3DD9FA6AA40D0042` |
| `\EFI\Microsoft\Boot\bootmgfw.efi` (image 5 only) | 2,756,512 | (WinPE payload, unchanged) |

### What each image is for

* **1 - chain marker (257 MiB).**  Contains **no Clover and no Windows**.  The
  file `\BOOT` is a 512-byte stub that prints
  `Sse42Hv: BIOS chain OK` and stops.  If that text appears, the whole BIOS
  chain (MBR -> active FAT32 partition -> VBR -> FAT32 root -> `\BOOT`) is proven on
  this board in one shot.  This is the cheapest, most decisive test and the
  recommended first attempt.
* **2 - Clover only (513 MiB).**  Stock Clover 5176 layout on one FAT32
  partition (the layout Clover's own `makeusb.bat` produces), **driver removed**.
  Clover will show its menu with one entry ("UEFI Shell").  If this shows a
  menu, Clover 5176 is fine on this board and the problem is our driver or the
  WinPE payload.  If this also prints `7` and reboots, Clover 5176 itself does
  not start here and the answer is a different Clover build/loader.
* **3 - Clover + driver (513 MiB).**  Same as 2 with
  `\EFI\CLOVER\drivers\BIOS\Sse42HvDxe.efi`.  Clover loads that driver
  *before* it draws the GUI, so:
  * menu appears and the seven milestone lines are printed in text rows 8-14
    -> Clover **and** the driver are fine, and the remaining problem is WinPE;
  * menu appears, no milestone lines, then a reboot -> our driver crashes
    Clover's startup;
  * same `7`-then-reboot as the old image -> the failure is in Clover's own
    early startup, not in the driver.
* **4 - same as 3 with `boot6`** instead of `boot7` as `\BOOT`.  The screen shows
  **`6`** instead of `7` when this loader runs, which also proves which boot
  file the BIOS actually executed.  Use it if image 3 shows `7` and reboots: a
  different loader generation in the same Clover release sometimes behaves
  differently on old BIOSes.
* **5 - the real thing (610 MiB).**  Corrected two-partition image: partition 1
  (active, 96 MiB) = Clover + driver, partition 2 (514 MiB) = WinPE.  Two
  partitions are unavoidable here because WinPE owns a **directory** `\boot`
  (it contains `BOOT.SDI`, which its BCD references) while Clover's BIOS chain
  loads a **file** `\BOOT`; one FAT32 root cannot hold both names.  Unlike the
  previous image this one shows Clover's menu (`Fast = false`) with
  "Windows PE (Sse42Hv)" and "UEFI Shell" entries.

### What changed versus the previous legacy image

1. Partition 1's FAT32 boot sector said **hidden sectors = 0** although the
   partition starts at LBA 2048 (partition 2 was correct).  Any loader that
   derives the volume base from that field would read sector 0.  Now 2048.
2. Partition 1 had **no volume-label directory entry** (only the BPB label).  A
   FAT32 label is a root-directory entry; `CLOVER` is now present.
3. `Boot/Fast` is **false** (menu visible) and the WinPE entry points at a loader
   that exists on the volume; a "UEFI Shell" entry guarantees a non-empty menu.
4. CHS fields and the BPB now use the normal USB geometry (63 sectors/track,
   255 heads) and the CHSa?"LBA mapping is exact for every partition.
5. The single-partition images are a **plain stock layout**: one active type-0x0C
   FAT32 partition starting at LBA 2048, 512 MiB, 4 KiB clusters (131,072
   clusters - a normal FAT32, not the 96 MiB/512-byte-cluster volume of the
   previous image), `0x55AA` present, `boot0af` in the MBR, `boot1f32` in the
   VBR with the `BOOT` magic at 0x5A.

---

## 4. Decode the screen - every symptom maps to one stage

| what the screen shows | what it means |
|---|---|
| BIOS does not try the stick at all | boot order / Legacy USB support / stick not written |
| `boot0af: error` | MBR ran, but could not read or recognise the partition's boot sector (INT 13h error, no active partition, missing `0x55AA`) |
| screen clears, then a silent hang | `boot1f32` ran but could not read the FAT32 root or the `\BOOT` file (it prints nothing and halts) |
| **`7`** (or **`6`**) top-left, then reboot | boot7/boot6's real-mode stage completed; failure is inside CloverEFI's long-mode loader or CloverX64 startup |
| `Sse42Hv: BIOS chain OK` | image 1: the whole BIOS chain works |
| Clover's graphical menu | CloverX64 started (images 2-5 set `Fast = false`, so a working Clover always shows it) |
| the seven `Sse42Hv:` lines in text rows 8-14, 15 s hold | our driver executed (image 3/4/5) |
| `Windows is loading files...` | WinPE's boot manager started |
| `X:\Windows\System32>` | full success |

On a failed boot, also check the stick afterwards for
`\EFI\CLOVER\misc\debug.log` (Clover is configured with `Debug = true`).  If
Clover got far enough to write it, its last lines say exactly how far it got -
please copy that file back with the photo.


## 4b. Verified in Bochs/SeaBIOS (the same legacy chain, different BIOS)

Each image was booted in Bochs 3.1 with SeaBIOS and the guest's own screen,
Clover log and serial output were captured:

| image | what SeaBIOS showed |
|---|---|
| 1 chain marker | the screen printed `Sse42Hv: BIOS chain OK` / `boot0af + boot1f32 + FAT32 + \BOOT all executed` - the whole chain executed from the delivered bytes |
| 2 Clover only | `7`, then Clover's log: `=== [ InitXTheme ] ... theme inited`, `- [00]: 'UEFI Shell'`, `Checking volume "CLOVER" ... match!`, `Loader entry created for ...SHELL64.EFI` (menu built) |
| 3 Clover + driver | `7`, Clover log `Loading Sse42HvDxe.efi status=Success`, a 20 s gap (the driver's 15 s hold), then the same menu lines; the seven milestone lines are in the captured text screen |
| 4 boot6 + driver | `6` (not `7`) and the milestone lines - the digit identifies which boot file ran |
| 5 two-partition | `7`, the milestone lines, and Clover continued |

**SeaBIOS faithfully executing the chain does not prove this BIOS will.**  A
2010 AMI BIOS serves INT 13h through USB legacy emulation (its own CHS/LBA
translation, retries and EDD geometry report) and owns SMM/PAM/EBDA memory that
SeaBIOS does not, so the board can still differ anywhere between the `7` and the
menu.  The stage table above is how the next attempt tells us where.

---


## 5. Board settings (unchanged)

* **Boot -> Boot Device Priority**: **USB-HDD** (the stick's model) first.  If it
  is not listed, enable **Legacy USB Support**, save, re-enter the BIOS.
* No UEFI/CSM option exists on this board; there is no Secure Boot to disable.
* Use a USB 2.0 port on the back panel (the G41 has no USB 3).
* SATA mode does not matter for reaching Clover; leave "Quick Boot" alone unless
  the stick is not tried at all.
* Any USB-related compatibility option the BIOS offers (USB mass-storage
  emulation / USB-HDD vs USB-ZIP / EHCI hand-off) is worth testing only if the
  stick is not tried at all - the images here are plain USB-HDD images.

---

## 6. What to report back

1. Which image was written, and the photo of the screen (or "same `7` and
   reboot").
2. If image 1 was tried: whether `Sse42Hv: BIOS chain OK` appeared.
3. If image 2 or 3 was tried: whether Clover's menu appeared, and whether the
   seven milestone lines appeared.
4. `\EFI\CLOVER\misc\debug.log` from the stick, if it exists after the failure.
5. Whether the machine reboots or hangs (a hang is a different bug from a reset).

The S3 warning from the previous README still applies unchanged: the hardware
profile has S3 armed; real-hardware S3 is unvalidated and the first suspend may
reset the machine instead of sleeping.  Test it only after a successful boot.

---

## Appendix - how the images were built

Stock Clover 5176 package (`clover_src\CloverV2-5176\CloverV2\`): `boot0af` in
the MBR, `boot1f32` merged with each volume's freshly written BPB in the VBR
(the same operation Clover's `GenBootSector` + `BootSectImage` do), `boot7` (or
`boot6`) as `\BOOT`, the stock `CLOVERX64.EFI` and `themes`/`tools` tree, a
minimal `config.plist` (`Fast = false`, `Debug = true`, explicit entries), and
the v57 hardware driver in `drivers\BIOS`.  Image 5 adds the WinPE partition
verbatim from the rig payload with its BPB hidden/label fields corrected.
Builder: `tmp\v58\build_v58.py`; structural verifier: `tmp\v58\verify.py`.


