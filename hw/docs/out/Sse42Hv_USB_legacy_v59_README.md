> **SUPERSEDED - DO NOT BURN.** This describes the v59 images
> (`Sse42Hv_USB_legacy_v59.img`, now renamed `Sse42Hv_USB_legacy_v59-SUPERSEDED.img`).
> Its driver predates the panic screen/entry banner and its cluster-size hypothesis was
> refuted by the bigstub450k hardware result. The one production artifact is
> `Sse42Hv_USB_v60.img`; the next thing to burn is `Sse42Hv_USB_boot7trace_lo.img`.
> Read `Sse42Hv_USB_v60_README.md`.
# Sse42Hv â€” legacy-BIOS USB images v59 (ASUS P5G41T-M LX, G41/ICH7, no UEFI)

Round 2026-12-05.  Two hardware results (**our 512-byte `\BOOT` stub prints, stock
Clover `boot7` prints nothing**) pin the failure to the difference between the two
image *geometries*, not to Clover's code.  This round ships one decisive diagnostic
image plus two independent fixes for that difference, one full image, and two
controls.

**The driver is unchanged and pinned**: the v57 hardware build, sha256
`62ACD4C66CAAEE3888CCD563D8A90BCD6252F195F9FCE3DD3DD9FA6AA40D0042` (563,584 B),
extracted byte-for-byte from the v58 image.  No PCD and no driver code changed.
(`bochstest\Sse42HvDxe_hw_hw.efi` in this tree is now a *different*, 571,296-byte
build from other work â€” it is deliberately **not** used here.)

---

## 1. What the two hardware results actually prove

Both images carry the **same** `\BOOT` file â€” stock Clover 5176 `boot7`,
450,048 B, sha256 `35E78BEAâ€¦C20063`.  I re-hashed the payload out of
`out\Sse42Hv_USB_legacy.img` (the image that showed `7`) and out of
`out\Sse42Hv_USB_chain_clover_only.img` (the image that shows nothing): both are
that file, byte for byte.  So "boot7 is bad" is not available as an explanation.

The two images differ in the volume they put it in:

| | old image (reached `7`) | new image (silent) |
|---|---|---|
| partitions | 2 (96 MiB + 514 MiB) | 1 (512 MiB) |
| BPB hidden sectors | **0** | 2048 |
| **clusters / FS** | **512 B (spc=1)** | **4 KiB (spc=8)** |
| clusters per `\BOOT` | 879 | 110 |
| **sectors per INT 13h AH=42h** | **1** | **8** |

`boot1f32` reads `\BOOT` **one cluster at a time** and only jumps to it after the
chain ends; a failed read lands in its silent `error: hlt` loop, so the screen
shows *nothing at all* â€” exactly the new image's symptom.  The 512-byte marker
stub image, which works, uses 2 KiB clusters â†’ **4-sector** reads.  So this board
is known to survive 1-sector and 4-sector `AH=42h` transfers and the only image
that fails is the one that asks for **8-sector** transfers.

`boot7`'s own pre-marker code is short and BIOS-call-free apart from E820/A20/
INT 10h (section 5), and the old image proves that code executes on this board â€”
so a *load* failure, not the preamble, is the leading explanation.  The E820
buffer bound and the port-0x92 write are the two real preamble hazards, and image
**A** measures both.

Two further facts from the sources (they kill two of the four hypotheses):

* **`boot6` and `boot7` have byte-identical real-mode preambles.**  The first
  differing byte in the first 7,688 bytes is offset `0x0A9` â€” the character
  `'6'` vs `'7'`.  `boot6` cannot behave differently before the marker; it can
  only differ afterwards (its compressed CloverEFI payload differs).  Both files
  are also x64; there is no IA32 loader in the 5176 package.
* **`boot1f32alt` is `boot1f32` plus a 2-second keyboard poll** that replaces the
  5th character of `BOOT       ` so you can pick `\BOOT2`, `\BOOT6`, â€¦  Its read
  path is identical (`maxSectorCount` 64, same `readLBA`).  It cannot fix a load
  problem; it is a control, and it can select a different boot file.

---

## 2. Write mode: **DD / image mode only**

These are raw disk images, not ISO9660.  Rufus **must** be in "Write in DD image
mode"; balenaEtcher and `dd` always write verbatim.  A Rufus ISO-mode write of
any of these files produces a black screen, a stray character and a reboot.

Verify on the stick (admin PowerShell, `<N>` = disk number, `<X>` = letter):

```powershell
Get-Disk | Format-Table Number,FriendlyName,Size,PartitionStyle,BusType
Get-Partition -DiskNumber <N> | Format-Table PartitionNumber,DriveLetter,Size,Type,IsActive
$fs = [IO.File]::OpenRead("\\.\PhysicalDrive<N>"); $b = New-Object byte[] (8MB)
$null = $fs.Read($b, 0, $b.Length); $fs.Close()
(Get-FileHash -InputStream (New-Object IO.MemoryStream(,$b)) -Algorithm SHA256).Hash
(Get-Item X:\BOOT).Length ; (Get-FileHash X:\BOOT -Algorithm SHA256).Hash
```

The expected numbers are in section 4 and in `out\Sse42Hv_USB_v59.sha256.txt`.
`IsActive` shows the boot flag.

---

## 3. The images â€” burn them in this order

All are raw DD images.  Every one is one FAT32 partition at LBA 2048 with
`boot0af` in the MBR and `BOOT       ` magic in the VBR, i.e. the stock Clover
layout, so the same chain is exercised by all of them.

| order | file | size | tests |
|---|---|---|---|
| **1st** | `Sse42Hv_USB_chain_bigstub450k.img` | 513.0 MiB | **does the 450 KB / 110-cluster / 8-sector load work** + replays boot7's preamble |
| **2nd** | `Sse42Hv_USB_chain_clover_1sect.img` | 513.0 MiB | **fix**: same 4 KiB layout, VBR reads **1 sector per INT 13h** |
| **3rd** | `Sse42Hv_USB_chain_clover_spc1.img` | 513.0 MiB | **fix**: 512-byte clusters (the geometry that reached `7`) |
| **4th** | `Sse42Hv_USB_legacy_v59.img` | 610.3 MiB | **the real thing**: both fixes, Clover + driver + WinPE |
| 5th | `Sse42Hv_USB_chain_boot6.img` | 513.0 MiB | control: `boot6` as `\BOOT` (screen must show `6`) |
| 6th | `Sse42Hv_USB_chain_boot1f32alt.img` | 513.0 MiB | control: `boot1f32alt` VBR; also holds `\BOOT2`/`\BOOT6` |

Only one image is strictly needed to decide the question (number 1), and only one
more to test the fix (2 or 3).

### 1 â€” `bigstub450k` (513.0 MiB) â€” **the decisive one**

This is a **byte-exact A/B of the image that failed**: same MBR, same VBR, same FAT,
same directory entries, `\BOOT` in the same clusters 9â€¦118, same size 450,048 B.
I verified that only 293,049 bytes differ and every one of them is inside the
`\BOOT` clusters.  The only change is *what* the 450 KB contains.

`\BOOT` is our own stub.  It is loaded exactly like `boot7`, then prints:

```
Sse42Hv: 450048-byte BOOT stub ran
CS=2000 DL=80 EBDA=9FC0 load=12345678 E820=05e A20=K DONE
Sse42Hv: halting (no Clover in this image)
```

Field by field:

* `load=12345678` â€” the stub checks a magic word at 8 fixed offsets spread
  through the file (`0x1000 â€¦ 0x6DC00`, i.e. clusters 2, 5, 9, 17, 33, 65, 97 and
  the last).  `12345678` = **the whole 450 KB arrived**.  `1.......` = only the
  first cluster arrived (a chain that ended early without an INT 13h error);
  `12......` = it stopped after 8 KB; etc.  This tells you *how far* the load got.
* `E820=05e` â€” `05` = number of BIOS memory-map entries, `e` = the loop ended
  because the BIOS returned EBX=0 (`c` = it returned carry, `L` = our 40-entry
  safety bound was hit).
* `A20=K` / `A20=F<xx>` â€” `K` = `INT 15h AX=2401` succeeded.  `F` = it failed, and
  then `<xx>` is the **raw port 0x92 value**.  `boot7` does
  `in al,0x92 / or al,2 / out 0x92,al` on that path, and bit 0 of port 0x92 is
  the CPU reset/INIT bit on ICH7 â€” if the board reports `xx` with bit 0 set, that
  single instruction in `boot7` reboots the machine before the `7` ever prints.
  (Our stub masks bit 0 first; `boot7` does not.)
* `EBDA=9FC0` â€” the EBDA segment from `0:040E`.  `boot7` writes its page tables at
  `0x88000-0x8E000`; an EBDA segment below `0x8E00` means boot7 overwrites
  BIOS-owned memory.  This is the one number that decides hypothesis H2 for the
  *post*-`7` reset.
* `CS=2000 DL=80` â€” confirms `boot1f32` entered the file at `0x2000:0x0200` with
  the BIOS drive number, i.e. the chain is what we think it is.

**What a pass looks like:** the three lines above, with `load=12345678`.
Then write down `E820=`, `A20=` and `EBDA=` exactly as printed.

**What each outcome proves**

| screen | meaning |
|---|---|
| the block above, `load=12345678` | 8-sector reads and the 450 KB load are **fine**. The load is not the cause; `E820=`/`A20=`/`EBDA=` then say which part of boot7's preamble misbehaves on this board. |
| block appears, `load=1â€¦â€¦.` (few digits) | the chain ended early without an INT 13h error â†’ the board returns a premature end-of-chain FAT entry. |
| block appears, `E820=Lâ€¦` or a huge count | the BIOS floods the memory map; boot7's un-bounded loop walks into its own stack (buffer `0xB54â€¦0xF80`, stack top `0xFE0`) â†’ that alone can be the pre-`7` crash. |
| block appears, `A20=F` and `<xx>` has bit 0 set | **found it**: `boot7`'s port-0x92 write resets the CPU. |
| block appears, `EBDA` â‰¤ `9FC0`â€¦ specifically < `8E00` | boot7's page tables at `0x88000` land in BIOS memory (explains a reset *after* the `7`). |
| **nothing at all** | the 450 KB load itself fails on this board â†’ the 8-sector read is the cause; burn image 2 or 3. |

### 2 â€” `clover_1sect` (513.0 MiB) â€” fix, isolates the per-call sector count

Identical to the failing image (4 KiB clusters, hidden sectors 2048, stock `boot7`,
Clover tree) **except the VBR**: stock `boot1f32` with two immediate bytes changed,
`maxSectorCount` 64 â†’ 1, so every `INT 13h AH=42h` transfers exactly one sector
(`cmp bx,0x40` â†’ `cmp bx,0x1`, `mov al,0x40` â†’ `mov al,0x1`; nothing else changes,
`BOOT       ` magic and `55AA` stay put).  The volume layout, the FAT and the file
are untouched.

**What a pass looks like:** if this shows the Clover menu (or gets further than the
failing image), the granularity of the INT 13h transfer is the cause, and this image
*is* the fix â€” no repartitioning needed.

### 3 â€” `clover_spc1` (513.0 MiB) â€” the same fix by formatting

Same Clover tree and `boot7`, no VBR patch, but the volume uses **512-byte
clusters** exactly like the image that reached the `7` marker.  This is the
"known-good on this board" load path.

**What a pass looks like:** same as image 2 (menu or further).  If 2 works and 3
does not (or vice versa) the conclusion narrows accordingly.

### 4 â€” `legacy_v59` (610.3 MiB) â€” the real thing

Corrected two-partition layout, now with **both** fixes: partition 1 (96 MiB,
active, 512-byte clusters, hidden sectors 2048) holds Clover + stock `boot7` + the
pinned v57 driver `drivers\BIOS\Sse42HvDxe.efi`; its VBR is the 1-sector
`boot1f32`.  Partition 2 (514 MiB) is the WinPE payload unchanged.  `Fast=false`,
so a working Clover **must** show its menu; the two entries are "Windows PE
(Sse42Hv)" and "UEFI Shell".

**What a pass looks like:** Clover's menu appears (then the seven `Sse42Hv:`
milestone lines in text rows 8â€“14 during the 15 s hold), and after picking
Windows PE, `Windows is loading files...`.

### 5 â€” `clover_boot6` (513.0 MiB) â€” control

`\BOOT` = stock `boot6`.  The screen shows **`6`** instead of `7` when it runs.
Given section 1 this is expected to behave *identically* before the marker; the
value is (a) proving which boot file the BIOS executed and (b) the different
compressed CloverEFI payload (it loads CloverEFI through legacy BIOS block I/O
instead of Clover's own driver).

**What a pass looks like:** `6` on screen, then Clover as in image 2/3 if it works
â€” the point is the digit.

### 6 â€” `clover_boot1f32alt` (513.0 MiB) â€” control

The VBR is `boot1f32alt`, so at boot it polls the keyboard for **2 seconds**:

* press nothing â†’ it loads `\BOOT` = stock `boot7` (same as the failing image, so
  this doubles as a load-path control);
* press `2` â†’ it loads `\BOOT2`, a 512-byte stub that prints
  `Sse42Hv: BIOS chain OK` and halts (a quick chain-only check with this VBR);
* press `6` â†’ it loads `\BOOT6` = stock `boot6` (equivalent to image 5, without
  re-burning).

**What a pass looks like:** no key â†’ `7` then Clover as before; `2` â†’ the chain
message; `6` â†’ `6`.  *(Caveat: I could not exercise the key selector in the
emulator â€” the injected key is consumed by the BIOS POST before the VBR polls.  If
a key press does nothing on the board, use image 5 instead; the "no key" path is
the same image as the failing one plus a 2 s delay.)*

---

## 4. Hashes

Whole-image and first-8-MiB sha256 in `out\Sse42Hv_USB_v59.sha256.txt`.  Summary:

| file | size | sha256 (whole) |
|---|---|---|
| `Sse42Hv_USB_chain_bigstub450k.img` | 537,919,488 | `2EDCBB2A4E34BB45C5A261F1EE251C530133C9CAD6E2C938FBFF2EEB2EEA9952` |
| `Sse42Hv_USB_chain_clover_1sect.img` | 537,919,488 | `81CB8F2AB9D2BAE40BEC9FB3A9BD557433EEC18ED9A6AC778751CC4D1A9DB07F` |
| `Sse42Hv_USB_chain_clover_spc1.img` | 537,919,488 | `F01CDE4BB6DDCB8125FBC3937428F321CEE62443E27F27828EC2FDB1C52A73DC` |
| `Sse42Hv_USB_legacy_v59.img` | 639,959,040 | `14AB5CD2D8A11272790F1972875464EF6C9A41BB32E413DF6F1990BD9A20F983` |
| `Sse42Hv_USB_chain_boot6.img` | 537,919,488 | `1975EA19D2E191201A9844089B11C38C46D55FD19E67E98B06ECD70F225B65FF` |
| `Sse42Hv_USB_chain_boot1f32alt.img` | 537,919,488 | `95FCFE4F726CD1B4E6699F8EBA0CD49AD36EF6174D7EC26F3E01284D31EC6FF6` |

Payloads: `\BOOT` = stock `boot7` `35E78BEAâ€¦C20063` in images 2, 3, 4, 6; stock
`boot6` `F2B49373â€¦2BB7E6` in image 5; our stub `3D0BD461â€¦3EFF81` in image 1;
`CLOVERX64.EFI` `62320B98â€¦6E135D`; driver `62ACD4C6â€¦40D0042` (image 4 only).

---

## 5. The exact code path in `boot7` before the `7`

From the shipped binary (offsets are byte offsets in `\BOOT`, verified by disassembly;
`RVA` = offset + 0x200, the file is loaded at linear `0x20200`):

| file offset | code |
|---|---|
| `0x000` | `EB 24` â€” `jmp start`, over the 18-character `Em64T Unsupported!` string |
| `0x026` | `mov ax,cs` / `ds=es=ss=cs` / `sp=0x0FE0` (the stack top is inside the file's own first 4 KB) |
| `0x037` | E820 loop: `INT 15h` AX=`E820` CX=20 EDX=`'SMAP'`, destination `DS:0B54`, **no entry bound**; the buffer ends at `0xF80`, the stack top is `0x0FE0` |
| `0x06B` | rebase self: `[0x368]=CSbase+0x36C` (GDT), `[0x3B6]=CSbase+0x3C0` (IDT), `EDX=CSbase+0xB50` |
| `0x094` | `mov ax,0x2401; int 15h; jnc A20GateEnabled` â€” else fall through |
| `0x09B` | `in al,0x92; or al,2; out 0x92,al` â€” **no mask of bit 0** |
| `0x0A1` | `mov bx,0x0F; mov eax,0x0E37; mov ecx,0x10; int 10h` â†’ prints **`7`** (the character lives at `0x0A9`; `ebuild.sh`'s `setInitBootMsg` patches exactly that byte, `0x36` for boot6) |
| `0x0B5` | `cli` â€” protected mode begins (nothing but `lgdt`, CR0.PE, CR4.PAE, `cr3=0x88000`, EFER.LME, CR0.PG, `lidt`, `ret` to `0x21000`) |

Which of it can kill a 2010 AMI BIOS **before** the marker:

1. **`out 0x92,al` with bit 0 unmasked** (`0x09B`).  On ICH7 bit 0 of port 0x92 is
   the CPU reset/INIT bit; `or al,2` preserves whatever bit 0 read back.  This is
   the only instruction in the pre-marker path that can reboot the box by itself,
   it does so with nothing on screen, and it is only reached when `INT 15h` AX=2401
   reports failure.  The driver itself already needed this exact fix (`andb $0xFC`
   before its own A20 set, V57 Â§3) â€” the same hazard is unpatched in `boot7`.
   Image 1 prints the raw port-0x92 value if that path is taken.
2. **Unbounded E820** (`0x037`).  A BIOS that returns more than ~53 entries (or
   keeps CF=0 with EBXâ‰ 0) makes boot7 write past its map buffer and into its own
   stack, at `0x0FE0`.  A corrupt stack then takes `INT 10h` with it.
3. `INT 15h` E820 itself: the only call that can enter protected mode / SMM.  A
   fault inside it is handled by the BIOS's own IVT, so the usual symptom is a
   hang, but an SMM/INIT side effect looks exactly like a silent reset.
4. The E820 loop relies on the BIOS preserving `DS`, `ESI`/`EDI` and the segment
   registers, which the spec does not promise.

What can kill it **after** the marker (this is what the old image's "`7` then
reset" was):

5. `boot7` is a **`USE_LOW_EBDA` build** â€” the shipped CloverEFI log says
   `-D USE_LOW_EBDA`, `boot7` does `mov cr3,0x88000`, and its 6-page 4 GB page
   table is literally the last `0x6000` bytes of the file (file offset `0x67E00`
   â†’ linear `0x88000`).  If this board's EBDA starts at or below `0x8E000`,
   installing the page tables destroys BIOS/SMM data and the next BIOS entry
   resets the machine.  Image 1 prints the EBDA segment.
6. Between `CR0.PE=1` (`0x0DA`) and the `lidt` in long mode **the IDT is still the
   real-mode IVT**, so any exception in that window is a triple fault with no
   output.  That window includes the first use of the new page tables.

---

## 6. What was verified in the Bochs 3.1 / SeaBIOS legacy probe

Each delivered image was booted from a **private copy** (the delivered file is
never written by the guest), 80x25 text screen captured through the
instrumented Bochs (`BX_VGA_DUMP`), CPU = 1, 1024 MB, SeaBIOS, `-q`, budget stop.
Wall time and stop reason per run are in `tmp\v59\probe\meta_*.txt`.

| image | tag | wall | stop | screen | reached CloverX64 |
|---|---|---|---|---|---|
| 1 `bigstub450k` | `v59a` | 40.1 s | budget (killed) | `Sse42Hv: 450048-byte BOOT stub ran` / `CS=2000 DL=80 EBDA=9FC0 load=12345678 E820=05e A20=K DONE` / `Sse42Hv: halting` | n/a (no Clover) |
| 2 `clover_1sect` | `v59c` | 100.0 s | budget | SeaBIOS text + `7` | **yes** |
| 3 `clover_spc1` | `v59b` | 100.2 s | budget | SeaBIOS text + `7` | **yes** |
| 4 `legacy_v59` | `v59e2` | 150.2 s | budget | `7` + **all seven** `Sse42Hv:` milestone lines | **yes** + driver + guest mode |
| 5 `clover_boot6` | `v59f` | 110.1 s | budget | SeaBIOS text + `6` | **yes** |
| 6 `boot1f32alt` | `v59d` | 100.0 s | budget | SeaBIOS text + `7` | **yes** |
| 6 + key `6` | `v59d6` | 100.2 s | budget | `7` (key **not** honoured in Bochs) | yes |

"Reached CloverX64" is not visible on the text screen â€” Clover's GUI is VBE
graphics â€” so it is read from the Bochs log: `WRMSR 0x8B` + `RDMSR 0x8B/0x198/0xCD`
in long mode is CloverX64's own CPU detection, the same signal the v58 probe used.
A dead run stops at the `7` with no MSR activity.

Extra proof for image 1: `BX_MEMDUMP` of `0x20200+450,048` was compared with the
stub file â€” **byte-identical except one byte**, the stub's own scratch byte
(`0x1AE`), i.e. all 110 clusters really landed at `0x20200`.

What the probe does **not** prove: it cannot reproduce this board's USB legacy
`INT 13h`.  All six variants boot under SeaBIOS, exactly like the image that fails
on hardware â€” the emulator is a structural check, not a discriminator.  Burn
image 1; only the board can answer.

---

## 7. Decode the screen

| what the screen shows | what it means |
|---|---|
| BIOS does not try the stick | boot order / Legacy USB / wrong write |
| `boot0af: error` | MBR ran, could not read or recognise the partition's boot sector |
| screen clears, silent hang | `boot1f32` ran but a cluster read failed (it prints nothing and halts) |
| `7` (or `6`) top-left, then reset or silence | the load succeeded and `boot7`'s real-mode stage completed; the failure is at/after the protected-mode switch (`cr3=0x88000`, page tables, EfiLoader) |
| **`Sse42Hv: 450048-byte BOOT stub ran`** | image 1: the 450 KB load worked on this board â€” read the `load=/E820=/A20=/EBDA=` line |
| Clover's menu (image 2/3/4/5) | the load fix worked and CloverX64 started |
| the seven `Sse42Hv:` lines, 15 s hold (image 4) | Clover **and** the driver ran; the remaining problem is the OS payload |
| `Windows is loading files...` | WinPE's boot manager started |

---

## 8. What to report back

1. Which image, and a photo (or the exact text) of the screen.
2. For image 1: the complete `load=â€¦ E820=â€¦ A20=â€¦ EBDA=â€¦` line.
3. `7` vs `6` vs `Sse42Hvâ€¦` vs nothing, and reset vs hang.
4. `\EFI\CLOVER\misc\debug.log` from the stick if it exists (`Debug=true`).

---

## 9. Board settings (unchanged)

* **Boot â†’ Boot Device Priority**: the stick as **USB-HDD** first; enable
  **Legacy USB Support** if it is not listed, save, re-enter the BIOS.
* No UEFI/CSM option exists on this board; there is no Secure Boot.
* Use a USB 2.0 port on the back panel (the G41 has no USB 3).
* S3 warning unchanged: the hardware profile has S3 armed, real-hardware S3 is
  unvalidated, and the first suspend may reset the box.  Test it last.

---

## Appendix â€” how these were built

`tmp\v59\build_v59.py` (same FAT32 writer as v58, `tools\mkfat32.py`):
stock Clover 5176 `boot0af` MBR + one active type-0x0C FAT32 partition at LBA 2048
+ stock `boot1f32`/`boot1f32alt` merged with the volume's fresh BPB in the VBR
(`boot1f32_1sector` adds: file offset `0x16D` `40`â†’`01`, `0x171` `40`â†’`01`) +
the Clover tree + `\BOOT`.  Stub: `tmp\v59\bigstub.asm` (`nasm -f bin`), 463 bytes
of code in the first sector, magic words spliced at 8 offsets to make
`tmp\v59\bigstub450.bin`.  Structural verifier `tmp\v59\verify_v59.py`, payload
reader `tmp\v59\payloads.py`, probe runner `tmp\v59\probe_v59.ps1`, Clover-log
reader `tmp\v59\readlog.py`, publisher `tmp\v59\publish.py`.


