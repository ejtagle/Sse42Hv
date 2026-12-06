# Sse42Hv v60 — SUPERSEDED, DO NOT BURN (ASUS P5G41T-M LX, G41/ICH7, legacy BIOS, no UEFI)

> **SUPERSEDED — DO NOT BURN.**  The image was renamed
> `Sse42Hv_USB_v60-SUPERSEDED.img` and is kept as history only.  Its Clover
> partition uses **512-byte clusters** (spc=1), which is exactly the geometry
> the board fails on (`7`, then an instant reboot), while the 4 KiB trace
> images complete.  The production image is now **`Sse42Hv_USB_v61.img`** —
> read `Sse42Hv_USB_v61_README.md` for the burn order, the geometry rationale
> and the root-cause analysis of `boot1f32` (§2 there).

**This file is the only "use this" document for this round.**  It supersedes
`Sse42Hv_USB_legacy_README.md` (v57d), `Sse42Hv_USB_legacy_v58_README.md` and
`Sse42Hv_USB_legacy_v59_README.md`.  Those images were renamed
`…-SUPERSEDED.img` (v57d, v59) or left only as history (v58); none of them is
the production artifact any more.

## 0. Burn order — read this first

| order | image | why |
|---|---|---|
| **1st** | `Sse42Hv_USB_boot7trace_lo.img` | **burn this next.** It boots an instrumented `boot7` that prints a one-line progress trace (row 22). If the board dies inside `boot7`, this image says *where*. |
| 2nd | `Sse42Hv_USB_boot7trace_hi.img` | same instrument, page tables at `0x90000` instead of `0x88000` (`USE_LOW_EBDA` off). Use it if the first trace stops at `T`, or as a cross-check. |
| 3rd | `Sse42Hv_USB_v60.img` | **the production image**: v57d panic-screen/entry-banner driver + the load fix, two partitions, WinPE. Burn it only after a trace image reaches `V` (or Clover). |
| 4th | `Sse42Hv_USB_chain_bigstub450k.img` | unchanged diagnostic. If a trace image prints **nothing at all**, this decoder proves whether the 450 KB load runs; it is the best single-burn decoder. |

The panic screen and the entry banner live in the driver.  **The driver is
loaded by Clover, i.e. *after* `boot7` has run — so no driver-side screen can
cover a failure inside `boot7` itself.**  That window is exactly what the two
`boot7trace` images exist for.

---

## 1. Why this round changed the plan: the `bigstub450k` hardware result

The 450 KB diagnostic stub was burned on the board and printed:

```
Sse42Hv: 450048-byte BOOT stub ran
CS=2000 DL=80 EBDA=9FC0 load=12345678 E820=0Be A20=K DONE
Sse42Hv: halting
```

Decoded (`tmp\v59\bigstub.asm`):

* `load=12345678` — all 450,048 bytes arrived, with **4 KiB clusters / 8-sector
  `INT 13h AH=42h` reads**.  The cluster-chain load path works on this board.
  **The cluster-size / `maxSectorCount` theory is dead as the *cause*.**
* `E820=0Be` — 11 E820 entries, loop ended normally (EBX=0).  E820 is fine.
* `A20=K` — `INT 15h AX=2401` succeeded, so `boot7` never executes its
  port-`0x92` fallback; A20 is fine.
* `EBDA=9FC0` — EBDA at linear `0x9FC00`, above `boot7`'s `0x88000–0x8E000`
  page tables; the `USE_LOW_EBDA` overlap theory is dead too.

MBR, VBR, FAT32, cluster chain, the 450 KB load, E820, A20 and EBDA are all
proven good on this board, and the `\BOOT` payload executes.  The remaining
suspect is **`boot7`'s own early code** — which is why the next burn is an
instrumented `boot7`, not the production image.

The load fix is still **kept** in the production image as belt-and-braces (the
512-byte-cluster geometry of the only image that printed `7` on this board, plus
a 1-sector VBR); it is no longer claimed to be the root cause.

---

## 2. What each image is

| image | bytes | partition(s) | `\BOOT` (`boot7`) | clusters | Clover config | driver |
|---|---|---|---|---|---|---|
| `Sse42Hv_USB_boot7trace_lo.img` | 537,919,488 | 1 × 512 MiB | **instrumented** (`2C291136…`) | 4 KiB (spc=8, 8-sector reads) | Fast=false, menu forced, no WinPE | v57d (`4C099B62…`) |
| `Sse42Hv_USB_boot7trace_hi.img` | 537,919,488 | 1 × 512 MiB | **instrumented, page tables `0x90000`** (`4A0E196E…`) | 4 KiB (spc=8) | Fast=false, no WinPE | v57d (`4C099B62…`) |
| `Sse42Hv_USB_v60.img` | 639,959,040 | 2 × FAT32: 96 MiB CLOVER + 514 MiB WINPE | stock Clover 5176 (`35E78BEA…`) | 512 B (spc=1, 1-sector reads) | Fast=false, Timeout 15, Debug=true | v57d (`4C099B62…`) |
| `Sse42Hv_USB_chain_bigstub450k.img` | 537,919,488 | 1 × 512 MiB | our 450,048-byte stub | 4 KiB | n/a | none |

The two trace images deliberately use the **same geometry as `bigstub450k`**
(the layout proven on hardware), so the trace cannot be blamed on the loader.
The production image keeps the requested two-partition layout: partition 1
(`96 MiB`, active, label `CLOVER`, hidden sectors 2048) holds Clover + `boot7`
+ the driver; partition 2 (`514 MiB`, label `WINPE`) holds
`\EFI\Microsoft\Boot\bootmgfw.efi` + BCD + `\SOURCES\BOOT.WIM`.

The driver inside both is the v57d build
`sse42hvdxe_hw_hw.efi`, 571,296 B,
`4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF`
(entry banner row 0, stage line row 1, panic screen on every fatal route,
`PcdSse42HvPanicReset=FALSE`, POST `0x50..0x57` ticks).

---

## 3. The instrumented `boot7` — how to read row 22

`boot7` = Clover's 32-bit pre-loader.  The images above replace only its first
3,584-byte start block; the stock payload (`efi64.com3` + Efildr + the 6-page
page table) is untouched and stays at its original load address.  The trace is
written straight into the 80×25 VGA text buffer, **row 22**, and the original
`7` is still printed at row 17 when `boot7` gets that far.

A surviving screen looks like (exact string captured in Bochs; the label has no
trailing space, so `A` follows it directly and each mark carries its field with
no separating space):

```
row 17: 7
row 22: BOOT7 TRACEA B C06e E20000 DK F         P Q R S T U V
```

(On this board `bigstub450k` reported 11 E820 entries, so expect `C0B`, not
`C06` as in Bochs — `06` was the Bochs/SeaBIOS count.  The `E` field follows
`C` because the GDT/IDT rebase happens before the A20 call.)

| marker | written after | field |
|---|---|---|
| `A` | first instructions of the start block; `DS`/`SS`/`SP` set | — |
| `B` | `ES` set, immediately before the `E820` loop | — |
| `C` | `E820` loop returned | 2 hex digits = entry count (`MemoryMapSize/20`), then `e` = ended on EBX=0 (normal), `c` = ended on carry |
| `D` | `INT 15h AX=2401` | `K` = succeeded (port `0x92` never touched); `F` = failed, followed by 2 hex digits = the **raw port `0x92` byte read before the `or 2` write** |
| `E` | GDT/IDT rebased | 5 hex digits = `CS<<4` (segment base; `20000` is the normal load at `0x2000:0x0200`) |
| `F` | just before `boot7`'s own `7` | — |
| `P` | `CR0.PE` set and the 32-bit far jump taken | — |
| `Q` | `CR4.PAE` set | — |
| `R` | `CR3` loaded (`0x88000` in `lo`, `0x90000` in `hi`) | — |
| `S` | `EFER.LME` set | — |
| `T` | `CR0.PG` set (paging on) | — |
| `U` | `lidt` executed in long mode | — |
| `V` | immediately before the `ret` to `0x21000` (the Clover payload) | — |

The trace is written with `pushf`/`pusha` around every write, so it does not
change the code's register or flag state.  One behavioural difference is
documented: the `E820` buffer was shortened from 53 to 38 entries (760 B) to
make room for the trace code; the loop itself is untouched and the board
returns 11 entries, so it cannot be hit.

### What each outcome means

| screen | meaning | what to do / report |
|---|---|---|
| **nothing at all** (no row-22 text, no `7`) | `boot7` did not execute its first instruction, or the VBR/load failed | burn `bigstub450k`: if *it* prints, the load is fine and the failure is at `boot7`'s first instruction; if it does not, the BIOS/chain/write is the problem |
| trace ends at `A` | died between entry and the `E820` call | photo; BIOS/`boot1f32` context |
| ends at `C` | died inside/around the `E820` call | report the count and `e`/`c` |
| ends at `D`/`E`/`F` (no `P`) | died in the real-mode part (A20, rebase, `INT 10h`, or the PE switch) | report the last letter and any `D`/`E` fields |
| ends at `P`/`Q`/`R`/`S` (no `T`) | died before/while enabling paging | if it stops at `S` in `lo`, try `hi` (page-table placement) |
| ends at `T` (no `U`/`V`) | paging enabled, died entering/exiting long mode or on `lidt`/`ret` | report; `hi`/`lo` comparison matters |
| **`… U V` and `7`, then Clover's menu** | `boot7` completed; the fault (if any) is *after* `boot7`, in the Clover payload/`CloverX64`/driver | photograph the menu; production image is worth a try |
| **`… U V`, `7`, then reboot** | `boot7` handed off and something after it reset the box | this is the old "`7` then reset" window — the trace says it is *not* the real-mode start block |
| trace complete but row 22 looks blank | Clover's graphics mode overwrote the text page | the Clover menu on screen is the success signal |

Photograph the **whole screen**, and note whether the machine froze or
rebooted.  Row 22 plus row 17 (`7`) is the decisive part.

---

## 4. The production image `Sse42Hv_USB_v60.img`

Raw disk image, **DD / image mode only**.  Two FAT32 partitions; partition 1 is
active.

Expected screen on a good boot:

1. Clover's `boot7` prints `7` (row 17) and, immediately after, the driver's
   **entry banner**:
   * **row 0**: `Sse42Hv: driver entry` with a one-character progress tick at
     column 79 (`0` → `7`);
   * **row 1**: `stage N: <last milestone>`; a full run ends at
     `stage 7: handing off to the OS loader (display held 15000 ms)`;
   * rows 3–5: `PREVIOUS RUN: no free record page (record disabled)` is the
     expected Bochs/legacy result, not an error;
   * **rows 8–14**: the milestone block, held 15 s:
     ```
     Sse42Hv: CPU gate PASS
     Sse42Hv: KAT PASS
     Sse42Hv: VMX up on 2 of 2 CPU(s)
     Sse42Hv: launching guest (VMLAUNCH)...
     Sse42Hv: launch OK - guest running in VMX non-root
     Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
     Sse42Hv: handing off to the OS loader (display held 15000 ms)
     ```
2. Clover's menu (`Fast=false`, `Timeout=15`) with **Windows PE (Sse42Hv)**
   as entry 0.  The menu is reachable on purpose.
3. `Windows is loading files…`, then the WinPE console
   `X:\Windows\System32>`.  **That prompt is the success criterion.**

### The panic screen

Every fatal route paints the same 80×25 text screen and then **freezes** — the
old `out 0x64,0xFE` reset is off by default (`PcdSse42HvPanicReset=FALSE`).
Read `FATAL:` and `POST=` first; `last stage:` says how far the driver got.
This is the same screen the v57d round proved (`legacypanic5`); it is painted
by `Sse42HvPanic.c`, which **is** in this driver (verified: strings and
`Sse42HvPanic.obj` in the build map of the exact 571,296-byte build).

If the machine reboots with **only `7` and no row-0 banner**, the driver never
ran: that is the `boot7`-window failure, and no panic screen can catch it —
use the trace images (§3).

---

## 5. Geometry / BPB (recomputed, not hand-patched)

The image is written by `tmp\v60\build_v60.py` on top of `tools\mkfat32.py`'s
writer.  The writer computes the FAT size from `(total_sectors, spc)` by fixed
point (`fatsz = ceil(((clusters+2)*4)/512)`, `clusters = (total − 32 − 2·fatsz)/spc`);
the builder then independently re-derives cluster count, FAT size and the
root-directory span and asserts they agree.  Only the disk-position fields
(hidden sectors = 2048 / 198656, SPT 63, heads 255) and the volume labels are
patched — into **both** the main and the backup boot sector.

| volume | total sectors | spc | cluster | clusters | FAT (sectors) | first data sector | root dir | valid FAT32 |
|---|---|---|---|---|---|---|---|---|
| v60 part 1 (`CLOVER`, hidd 2048) | 196,608 (96 MiB) | **1** | **512 B** | **193,550** | **1,513** | **3,058** | 1 sector (root = cluster 2) | yes |
| v60 part 2 (`WINPE`, hidd 198,656) | 1,048,576 (512 MiB inside a 1,050,304-sector slot) | 1 | 512 B | 1,032,412 | 8,066 | 16,164 | 1 sector | yes |
| v57d image part 1 (for comparison) | 196,608 | 1 | 512 B | 193,550 | 1,513 | 3,058 | 1 sector | yes |
| `bigstub450k` 512 MiB volume (4 KiB) | 1,048,576 | 8 | 4,096 B | 130,812 | 1,022 | 2,076 | 8 sectors | yes |
| hypothetical 96 MiB spc=8 | 196,608 | 8 | 4,096 B | 24,524 | 192 | 416 | 8 sectors | **no** (< 65,525 clusters) |

So the cluster-size change did **not** alter the other BPB fields of the
production partition: v60 part 1 has exactly the same cluster count, FAT size,
first data sector and root span as the v57d image's part 1 (512-byte clusters);
only hidden sectors (0 → 2048), label (`CLOVERBOOT` → `CLOVER`) and the VBR code
differ.  The 4 KiB numbers belong to the 512 MiB single-partition chain images,
which also differ in volume size.  Forcing 4 KiB clusters on the 96 MiB
partition would drop it to 24,524 clusters, below the FAT32 minimum — that is
why the production part 1 must stay at 512-byte clusters.

---

## 6. Writing the stick — DD / image mode only

These are raw disk images, not ISO9660.  Rufus **must** be in **"Write in DD
image mode"**; balenaEtcher and `dd` write verbatim.  A Rufus ISO-mode write
produces a black screen / stray character.

* Rufus: select the `.img`, choose **DD mode**, start.
* Linux/macOS: `sudo dd if=Sse42Hv_USB_boot7trace_lo.img of=/dev/sdX bs=4M status=progress conv=fsync`
  (check the device: this erases it).
* A 1 GiB stick is just big enough for the 513 MiB trace images; use 2 GiB+
  for the 610 MiB production image.

Verify the write (admin PowerShell, `<N>` = disk number):

```powershell
Get-Disk | Format-Table Number,FriendlyName,Size,BusType
$fs = [IO.File]::OpenRead("\\.\PhysicalDrive<N>"); $b = New-Object byte[] (8MB)
$null = $fs.Read($b, 0, $b.Length); $fs.Close()
(Get-FileHash -InputStream (New-Object IO.MemoryStream(,$b)) -Algorithm SHA256).Hash
```

The first-8-MiB value must match `out\Sse42Hv_USB_v60.sha256.txt`.  After a
correct write the production stick has **two FAT32 partitions**, the first
labelled `CLOVER`, the second `WINPE`; the trace sticks have one `CLOVER`
partition.  If Windows offers to format anything, the write mode was wrong.

---

## 7. Failure matrix

| screen | meaning | report |
|---|---|---|
| BIOS does not try the stick | boot order / Legacy USB / wrong write | boot-order page + how you wrote it |
| black screen after "Booting from USB…" | MBR/boot1f32/`\BOOT` chain failed | photo; whether Clover ever appears |
| **trace row 22 stops at some letter** | `boot7` reached that letter and died | photo + the letter (and `C`/`D`/`E` fields) |
| only `7`, no row-0 banner (production image) | driver never ran; `boot7`/Clover window | photo; use the trace images |
| row-0 `Sse42Hv: driver entry`, then reboot | driver ran, died before `CPU gate PASS` | photo of rows 0–1 |
| milestones stop at a `FAILED`/`REFUSED` line | driver refused; WinPE would boot natively | full block text |
| frozen at `launching guest (VMLAUNCH)...` | CPU never returned | last line + POST code |
| **panic screen** (§4) | a fatal route fired; screen freezes | whole screen; `FATAL:` + `POST=` + `last stage:` |
| milestones complete, then `X:\Windows\System32>` | **success** | photo of the prompt |
| milestones complete, then BSOD | Windows bugchecked under VMX | stop-code photo |
| reboot at suspend | port-`0x92` A20 path on ICH7 | model + POST code |

POST codes: `0x50..0x57` = driver milestones; `0xDE/0xDF` VM-entry failure;
`0xAD` VMRESUME; `0xEE` triple fault/generic fatal; `0xE2` root #PF/bad state;
`0xE3` split-brain; `0xE4` S3 park refusal; `0xE5` untrusted ACPI; `0xE6/0xE7`
MADT/x2APIC; `0xE8/0xE9` S3 wake; `0xEF` root #GP.  The panic halt loop toggles
`0xE0/0xE1` at ~1 Hz if the text screen is invisible.

---

## 8. Evidence (Bochs 3.1 / SeaBIOS, exact delivered bytes)

Every run boots a **private copy**; the delivered file is never written by the
guest.  1 or 2 vCPUs, 1024 MB, SeaBIOS, `-q`; the 80×25 text page is captured
through the instrumented Bochs (`BX_VGA_DUMP`).

| run | image | bytes / sha256 | wall | stop | result |
|---|---|---|---|---|---|
| `v60b7lo2` | `boot7trace_lo` | 537,919,488 / `5413F721…` | 120.1 s | budget (killed, exit 0) | row 22: `BOOT7 TRACEA B C06e E20000 DK F  P Q R S T U V`; row 17 `7`; Clover 5176 banner |
| `v60b7hi` | `boot7trace_hi` | 537,919,488 / `A60508B2…` | 120.1 s | budget | identical trace incl. `P..V`; Clover 5176 banner |
| `v60v2` | `v60` production | 639,959,040 / `E8E1B626…` | 150.2 s | budget | row 0 banner + tick `7`, stage 7, seven milestone lines, `7`; Clover log reaches `Starting …\EFI\Microsoft\Boot\bootmgfw.efi` / `Loading bootmgfw.efi` |
| `v60b7lo` (first attempt) | `boot7trace_lo` (broken trace encoding) | — | 90 s | budget | CPU triple fault at `P`; fixed by emitting mode-correct 32/64-bit marker encodings |
| `v60panic3` | `v60` + `-Profile panic` driver | 639,959,040 / `6C9419A1…` | 120.0 s | budget (no reset) | full panic screen, `FATAL: guest triple fault`, `POST=0xEE`, `last stage: KAT PASS` |

Clover's own log from the `v60v2` probe copy
(`\EFI\CLOVER\misc\2026-12-05_02-07_CLOVERX64.EFI.log`, 11,014 B) contains:

```
Loading sse42hvdxe_hw_hw.efi status=Success
label : WINPE
Checking volume "WINPE" (...) ... match!
Loader entry created for '...\EFI\Microsoft\Boot\bootmgfw.efi'
=== [ StartLoader ] =============================
Starting ...\EFI\Microsoft\Boot\bootmgfw.efi
Loading bootmgfw.efi
```

The later `start image 'bootmgfw.efi'` line was not reached inside the Bochs
time budget (WinPE's boot manager is very slow there); the chain to
`bootmgfw.efi` is proven up to `Loading bootmgfw.efi`.

Panic proof: the trace images and the production image contain the same
`Sse42HvPanic.c` code (strings `PANIC - CPU HALTED`, `FATAL:`, `PHOTOGRAPH THIS
SCREEN` are in the 571,296-byte driver; `Sse42HvPanic.obj` with
`Sse42HvPanicBanner` / `Sse42HvPanicRecordInit` is in the build map of the
byte-identical build).  The forced-panic arm above paints the screen on the
merged layout and freezes instead of resetting.

### Rigs (inherited — the driver bytes are identical)

The delivered driver was exercised by the v57d round on the six serial-on rigs
and the two silent-profile arms (containers repacked with the same kernel/initrd
bytes).  Those results apply unchanged because the driver in every image above
is byte-for-byte the same 571,296-byte `4C099B62…` build, and the containers on
disk still match the "after" hashes:

| tag | rig | wall | KAT | CPUs | result |
|---|---|---|---|---|---|
| `v57d_kat2` | OVMF 2-vCPU diag | 110.8 s | **171/0** | 2 | `Run /init`; 74,000 exits |
| `v57d_lin2` | OVMF 2-vCPU lin | 123.7 s | n/a (prod mask) | 2 | `Run /init` |
| `v57d_x2b` | OVMF 2-vCPU x2APIC | 127.8 s | n/a | 2 | `Run /init` |
| `v57d_clov3` | Clover 2-vCPU | 155.3 s | **171/0** | 2 | `Run /init`; `smp: Brought up 1 node, 2 CPUs` |
| `v57d_s3c2c` | Clover 2-vCPU S3 | 158.8 s | **171/0** | 2 | CPU1 up; **`WAKE-OK (0x3)`** |
| `v57d_s3c1c` | Clover 1-vCPU S3 | 165.9 s | **171/0** | 1 | **`WAKE-OK (0x3)`** |
| `v57d_silent2` | OVMF 2-vCPU, serial off | 118.9 s | silent | 2 | `Run /init` |
| `v57d_clov_silent2` | Clover 2-vCPU, serial off | 125.0 s | silent | 2 | `Run /init`; **COM2 0 bytes** |

Container hashes on disk (must equal the "after" column of
`work\Sse42HvDxe_hw\docs\V57D_PANIC_AND_ENTRY.md`):

| container | on-disk sha256 |
|---|---|
| `bochstest\par\lb_hw_kat.bin` | `F0842DBC7F7830489981FA26BD291BE7D666901F1F7601B3DC8CA3F5FBADD89F` |
| `bochstest\par\lb_hw_lin.bin` | `DCDD630081689FCF7DBDE220E71A345DC38291E2DB220E0FFC697B8F1E99A695` |
| `bochstest\par\lb_hw_x2.bin` | `597BAB59FC448410047E43E23DF032B873F2E89193A1260C0688F49156AF248B` |
| `bochstest\par\lb_hw_s3.bin` | `E80DF44B06DB2C2FED8217B45B5B3C418CFCA407076AB441E50590BEAADA6B57` |
| `bochstest\par\lb_hw_silent.bin` | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |
| `bochstest\par\lb_hw_view.bin` | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |

The rigs were **not re-run** in this round (they belong to the v57d round and the
driver is byte-identical); what was re-checked here is that the containers still
carry those exact bytes.

Configuration of the driver (unchanged, verified in the build's `AutoGen.h`):
`PcdDebugPropertyMask=0x6`, `PcdSse42HvSerialLog=FALSE`, `PcdSse42HvHwConsole=TRUE`,
`PcdSse42HvHwConsoleHoldMs=15000`, `PcdSse42HvS3Enable=TRUE`,
`PcdSse42HvS3TestArm=TRUE`, `PcdSse42HvS3WakeChainPorts=FALSE`,
`PcdSse42HvForceX2ApicPlatform=FALSE`, `PcdSse42HvDebugTransport=0`,
`PcdSse42HvPanicScreen=TRUE`, `PcdSse42HvPanicReset=FALSE`, `PcdSse42HvPanicTest=0`
(the panic arm used the separate `-Profile panic` build with `PanicTest=1`).

---

## 9. Unverified / limits

* **No real-hardware run this round.**  All results above are Bochs 3.1/SeaBIOS;
  the emulator cannot reproduce this board's USB-legacy INT 13h.  The trace
  images exist precisely because only the board can answer.
* The instrumented `boot7` is a rebuild of the *start block* only, spliced onto
  the stock payload.  Besides the trace code and the shorter E820 buffer, the
  `lo` variant keeps the stock page tables at `0x88000`; the `hi` variant moves
  the (regenerated) tables to `0x90000` and is 482,816 B long.  Both reach
  Clover in Bochs.
* The 1-vCPU forced-panic attempt (`v60panic2`) printed
  `KAT FAILED (Device Error)` instead of reaching the panic path; the 2-vCPU
  arm (`v60panic3`) painted the full panic screen.  The panic screen itself is
  proven; the 1-vCPU KAT failure is recorded here as an observation.
* Real-hardware S3 remains unvalidated (the 2-CPU/1-CPU `WAKE-OK` results are
  Bochs/Clover only).  Test suspend **last**, after a successful WinPE boot.
* The panic screen assumes the VGA text mode present at driver-load time; in a
  graphics mode the text may be invisible (POST toggle `0xE0/0xE1` is the
  fallback).  The previous-run record is best effort and was disabled in Bochs.
* WinPE reaching `X:\Windows\System32>` is not observed in Bochs **on this
  legacy/Clover path**; the OVMF 2-vCPU rig reached it in v56g
  (`docs/V56_AUDIT_FIXES.md` §6).

---

## 10. Files and hashes

Full list with first-8-MiB hashes: `out\Sse42Hv_USB_v60.sha256.txt`.

| file | bytes | sha256 |
|---|---|---|
| `Sse42Hv_USB_boot7trace_lo.img` | 537,919,488 | `5413F72170928BEE3AF0FBC9A396E6AB511598962B68602ACAC32D77DA97AF2A` |
| `Sse42Hv_USB_boot7trace_hi.img` | 537,919,488 | `A60508B2DA84ABFD818CBB542E101D934F1D77E3C064B9F6A196AC77DFC18426` |
| `Sse42Hv_USB_v60.img` | 639,959,040 | `E8E1B626642656058C36809DCCDF263930F7FA0AEE8226FF47AB523B8A751FBA` |
| `Sse42Hv_USB_chain_bigstub450k.img` (unchanged) | 537,919,488 | `2EDCBB2A4E34BB45C5A261F1EE251C530133C9CAD6E2C938FBFF2EEB2EEA9952` |

Payloads inside `Sse42Hv_USB_v60.img` (read back from the image):
`\BOOT` 450,048 `35E78BEA…C20063`; `\EFI\CLOVER\CLOVERX64.efi` 1,569,920
`62320B98…6E135D`; `\EFI\CLOVER\drivers\BIOS\sse42hvdxe_hw_hw.efi` 571,296
`4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF`;
`\EFI\Microsoft\Boot\bootmgfw.efi` 2,756,512 `34347D4B…A5384A`;
`\SOURCES\BOOT.WIM` 340,134,390 `FBCBDB1C…C8197`.

Old artifacts renamed so they cannot be mistaken for the deliverable:
`Sse42Hv_USB_legacy.img` → `Sse42Hv_USB_legacy_v57d-SUPERSEDED.img`,
`Sse42Hv_USB_legacy_v59.img` → `Sse42Hv_USB_legacy_v59-SUPERSEDED.img`.
`Sse42Hv_USB_legacy_v58.img` is also obsolete (see its banner).

---

## 11. What to report back

1. **Which image** and a photo (or exact text) of the screen.
2. For a trace image: **the complete row-22 string** (and row 17), whether the
   machine froze or rebooted, and the last letter reached.  If a field is
   present, report `C<count><e|c>` and `E<CSbase>` and `D<K|F<port>>` verbatim.
3. For the production image: whether the row-0 banner appeared, the last
   `stage N` / tick, the full milestone block, whether the Clover menu appeared,
   whether `Windows is loading files…` appeared, and whether you reached
   `X:\Windows\System32>`.
4. If the machine reboots: a photo immediately before it, and the last POST code
   if a card is fitted (`0xE0/0xE1` toggling = frozen in the panic path).
5. `X:\`/stick `\EFI\CLOVER\misc\<date>_<time>_CLOVERX64.EFI.log` if it exists.

---

## Appendix — how the artifacts were built

* `tmp\v60\build_v60.py` — two-partition production image: the v57d image's
  Clover tree (byte-for-byte files) with `Fast=false`, `Timeout=15`; part 1
  96 MiB spc=1 (512-byte clusters), hidden 2048, label `CLOVER`, VBR =
  stock `boot1f32` patched `maxSectorCount 64→1` (file offsets `0x16D`/`0x171`,
  exactly 2 bytes changed); part 2 = the WinPE rig partition with hidden
  sectors/label/backup-BPB fixed; MBR `boot0af`, two slots.
* `tmp\v60\make_trace_src.py` + `tmp\v60\build_boot7.py` — instrumented
  `boot7`: `st32_64.S` start block rebuilt with `clang --target=i386-unknown-elf`
  and `ld.lld -m elf_i386 --oformat=binary` (4096 B .com, `boot7` = `.com[512:]`),
  trace code/data added, E820 buffer shortened, page tables copied from the
  stock boot7 (`lo`) or regenerated for `0x90000` (`hi`); the stock payload and
  load addresses are unchanged.
* `tmp\v60\build_probe_img.py` — the two single-partition trace images, same
  layout as `bigstub450k` (spc=8, stock `boot1f32`, hidden 2048).
* `tmp\v60\analyze.py`, `readlog_v60.py`, `make_sha256.py` — independent FAT32
  reader/verifier, Clover-log extractor, hash publisher.
* Probe runner: `tmp\v60\probe_v60.ps1` (Bochs 3.1 + SeaBIOS, private copy).
