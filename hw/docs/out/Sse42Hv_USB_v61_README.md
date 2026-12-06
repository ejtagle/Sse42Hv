# Sse42Hv v61 — the production image (ASUS P5G41T-M LX, G41/ICH7, legacy BIOS, no UEFI)

> **This file is the only "use this" document for this round.**  It supersedes
> `Sse42Hv_USB_v60_README.md` — v60 is renamed
> **`Sse42Hv_USB_v60-SUPERSEDED.img`, DO NOT BURN** — and the older
> `Sse42Hv_USB_legacy*_README.md` files.
>
> The production artifact is **`out\Sse42Hv_USB_v61.img`**.  Its Clover
> partition is the **4 KiB-cluster geometry that is proven on the board**
> (`Sse42Hv_USB_boot7trace_lo.img`/`_hi`: trace completes `A B C.. … U V`,
> Clover 5176 banner appears).  v60's 512-byte-cluster "load fix" is reverted:
> the hardware A/B says it is exactly the geometry that fails (`7` then an
> instant reboot).

## 0. Burn order — read this first

| order | image | size | why |
|---|---|---|---|
| **1st** | `Sse42Hv_USB_v61.img` | 1,074,790,400 B (1,025 MiB) | **the production image**: proven 4 KiB Clover geometry + Clover `boot7` + v57d driver + the unchanged WinPE partition. |
| 2nd | `Sse42Hv_USB_prodgeom_drv.img` | 537,919,488 B (513 MiB) | **belt-and-braces / isolation**: the *same* proven geometry, loader, config and driver, but **no WinPE partition**.  If v61 fails while this one boots to the driver banner, the difference is the second partition, not the driver or the geometry. |
| 3rd | `Sse42Hv_USB_boot7trace_lo.img` | 537,919,488 B | the proven **load instrument**.  Row 22 traces `boot7` from its first instruction to `V`.  Use it if the screen dies before Clover, to say *where*. |
| 4th | `Sse42Hv_USB_boot7trace_hi.img` | 537,919,488 B | same instrument, page tables at `0x90000` (`USE_LOW_EBDA` off).  Use it if `lo` stops at `S`/`T`. |
| 5th | `Sse42Hv_USB_chain_bigstub450k.img` | 537,919,488 B | last-resort decoder: proves whether the 450 KB `\BOOT` load runs at all (prints `load=12345678`). |

The panic screen and the entry banner live in the driver, which is loaded by
**Clover** — i.e. after `boot7` has run.  No driver-side screen can cover a
failure *inside* `boot7`; that window is what the two `boot7trace` images are
for.

**What to photograph on each burn** is in §4 (production) and §3 (instruments).

---

## 1. What changed, and why the geometry is 4 KiB

The decisive hardware A/B (same board, same stick, same driver):

| image | Clover cluster size | board result |
|---|---|---|
| `Sse42Hv_USB_boot7trace_lo.img` / `_hi` | **4 KiB** (`spc=8`) | trace completes `A B C0Ce E20000 DK F P Q R S T U V`; **Clover 5176 banner appears** |
| `Sse42Hv_USB_chain_bigstub450k.img` | 4 KiB | all 450,048 B loaded (`load=12345678`) — 8-sector `AH=42h` reads are fine on this board |
| `Sse42Hv_USB_v60-SUPERSEDED.img` (old production) | **512 B** (`spc=1`) | **`7`, then instant reboot** |

The 512-byte-cluster "load fix" that v60 shipped was wrong: it is the one
geometry the board fails on.  Everything that boots on the board does so with
**4 KiB clusters**, so v61 reproduces that geometry exactly on the Clover
partition:

* partition 1 starts at **LBA 2048**, is **512 MiB** (1,048,576 sectors),
  `spc=8`, **hidden sectors 2048**, SPT 63 / heads 255;
* the resulting **BPB is byte-identical (first 90 bytes of the boot sector) to
  the proven trace image's partition 1** — the builder and the verifier both
  assert this, so the geometry is not "similar", it is the same;
* the VBR is the **stock `boot1f32`** (the proven 8-sector reads), not v60's
  `maxSectorCount 64→1` patch.  The patch is gone;
* the rest of the tree is v60's, byte-for-byte: stock Clover 5176 `boot7` as
  `\BOOT`, `EFI/CLOVER/CLOVERX64.efi`, the full rig config with
  `Fast=false`/`Timeout=15`/`Debug=true`, and the **v57d driver unchanged**
  (`4C099B62…`, 571,296 B).

### Why partition 1 had to grow from 96 MiB to 512 MiB

FAT32 by convention requires **≥ 65,525 clusters**.  At 4 KiB the smallest
partition that formats to that is **257 MiB** (65,659 clusters; 256 MiB gives
65,404, 121 short); a 96 MiB volume at `spc=8` holds only **24,524 clusters** and is
not a valid FAT32 volume.  The 640 MiB total the task hoped for is therefore
**impossible** with a valid 4 KiB Clover partition plus the unchanged 512 MiB
WinPE volume:

| layout | Clover | WinPE | total |
|---|---|---|---|
| v60 (invalid at 4 KiB) | 96 MiB, `spc=1`, 193,550 clusters | 512 MiB | 610 MiB |
| minimum valid at 4 KiB | 257 MiB, 65,659 clusters | 512 MiB | 770 MiB |
| **v61 (chosen)** | **512 MiB — the proven trace size**, 130,812 clusters | 512 MiB | **1,025 MiB** |

Candidates smaller than 512 MiB would all be > 640 MiB anyway, and would stop
being the proven geometry.  v61 therefore uses the trace image's 512 MiB
partition, and the artifact is ~1.0 GiB: **use a 2 GB (or larger) stick.**

---

## 2. Root cause of the cluster-size sensitivity: `boot1f32` has **no cluster counter**

The hypothesis that `boot1f32` counts clusters in an 8-bit register (so a
`\BOOT` of more than 255 clusters truncates: 879 clusters at 512 B vs 110 at
4 KiB) is **false for this boot loader**.  The loader is 512 bytes and was
disassembled instruction by instruction.

### 2.1 What the code actually does

Shipped `boot1f32`: 512 B, sha256
`135A00207B894E74D77F7532FC81D4A36FAF5AACB31E7A137E65F459EDABF728`
(the exact VBR inside v61, the belt image and both trace images; v60 used this
same file with the two `maxSectorCount` bytes changed 0x40→1; source
`clover_new\CloverBootloader-master\BootHFS\boot1f32.s`, disassembly
`tmp\v61\boot1f32.dis2.txt`).  The whole load loop is:

```
; cont_read: one iteration per cluster, terminated ONLY by the FAT chain
00007CE0  6652            push edx                     ; destination
00007CE2  E82100          call 0x7D06                  ; readCluster: data + next FAT entry
00007CE5  665A            pop edx
00007CE7  9C              pushf                        ; CF set by readCluster = EOC
00007CE8  6631DB          xor ebx,ebx
00007CEB  8A1E0D7C        mov bl,[0x7c0d]              ; gSPC  (8-bit: sectors per cluster)
00007CEF  66C1E309        shl ebx,byte 0x9             ; ebx = spc * 512
00007CF3  6601DA          add edx,ebx                  ; edx += cluster bytes
00007CF6  9D              popf
00007CF7  73E7            jnc 0x7CE0                   ; loop while the chain continues

; readCluster
00007D06  663DF8FFFF0F    cmp eax,0x0FFFFFF8           ; 32-bit cluster number vs EOC
00007D0C  7202            jc 0x7D10                    ; below EOC -> read it
00007D0E  F9              stc                          ; EOC -> stop the loop
00007D0F  C3              ret
00007D10  6650            push eax
...
00007D19  8A0E0D7C        mov cl,[0x7c0d]              ; cl = gSPC
00007D1F  66F7E1          mul ecx                      ; 32-bit multiply
00007D24  660306247C      add eax,[0x7c24]             ; + data start
00007D31  E82E00          call 0x7D62                  ; read the data cluster
00007D36  6659            pop ecx                      ; ecx = cluster number (32-bit)
00007D39  66C1E907        shr ecx,byte 0x7             ; FAT sector = cluster / 128
00007D3F  40              inc ax                       ; 1 sector
00007D46  E81900          call 0x7D62                  ; read the FAT sector to 0x7000
00007D4B  5E              pop si
00007D4C  83E67F          and si,0x7f                  ; entry inside the sector
00007D4F  C1E602          shl si,byte 0x2
00007D52  668B840070      mov eax,[si+0x7000]
00007D57  6625FFFFFF0F    and eax,0x0fffffff           ; next cluster (32-bit)
```

Conclusion:

* **The cluster number is 32-bit `EAX`.**  There is **no iteration counter of
  any width** — not 8, not 16: the loop is driven by the FAT chain alone and
  stops when the FAT entry is ≥ `0x0FFFFFF8` (`cmp eax,0x0FFFFFF8` / `stc`).
  There is no `inc reg8`, `cmp reg8,imm8`, `dec` counter or `and reg,0xFF`
  anywhere in the chain-following path.
* The only 8/16-bit quantities in the read path are per-call, not cumulative:
  `AL` = sectors for one `INT 13h` call (≤ `maxSectorCount` = 0x40),
  `BX` = sectors left in *one cluster read* (reloaded from `gSPC` every
  cluster), `CL/BL` = `gSPC`.
* `readSectors` (0x7D62) is `mov bx,ax` / `cmp bx,0x40` / `mov al,0x40` —
  16-bit remaining count, 8-bit per-call count, and it is re-entered for every
  cluster.

### 2.2 The empirical check

The same `boot1f32` follows **879 clusters** (a 450,048-byte `\BOOT` at
`spc=1`) correctly in Bochs: the previous round's v60 image (96 MiB Clover,
`spc=1`, `\BOOT` = stock `boot7` = **879 clusters**) reached Clover, loaded the
driver and reached `Loading bootmgfw.efi` (`tmp\v60\clover_v60v2.log`,
`tmp\v60\V60_EVIDENCE.txt`).  A guest-code 8-bit counter would have truncated
that load at 256 clusters = 131,072 B, and `boot7` would have died at
`CR0.PE`/`CR3` exactly like the board — it did not.  (An 8-bit-counter bug is
BIOS-independent, so Bochs *is* decisive for it; the caveat "SeaBIOS may be
better than the board" applies only to BIOS-behaviour theories.)

Measured cluster counts of `\BOOT` (450,048 B) from the FAT chains
(`tmp\v61\cluster_count.py`):

| volume | `spc` | cluster | `\BOOT` clusters |
|---|---|---|---|
| v60 / `chain_clover_spc1` | 1 | 512 B | **879** |
| v61 / trace / belt / bigstub | 8 | 4,096 B | **110** |

### 2.3 What the real limit is

There is **no cluster-count limit**.  The loader copies the file contiguously
from linear `0x20200`, `EDX += spc*512` per cluster, with **no size check at
all** (`kBoot2Sectors = 959` sectors = 491,008 B is defined in the source but
never referenced by `boot1f32`).  The practical ceiling is memory:

* load start `0x20200`, first thing it would overwrite is the EBDA/video area
  at `0x9FC00` → **≈ 522 KB** maximum `\BOOT` — at *any* cluster size;
* stock `boot7`'s own layout ends at `0x8E000` (its page tables are the last
  `0x6000` bytes of the file), i.e. 450,048 B.

So the correct statement is: **the `\BOOT` limit is ~512 KB of memory, not a
cluster count.**  A future `boot7` larger than ~500 KB would need a loader
change, not a different cluster size.

### 2.4 Then why does 512 B fail on the board?

Not because of the loader.  On the board the 512 B image printed `7`, so
`boot1f32` never took its error path (`jc error` → `hlt`): every `INT 13h`
returned CF=0 and the chain ran to its EOC.  The difference between the two
geometries is in the **BIOS read path**, and it is measured, not guessed:

| | 512 B clusters | 4 KiB clusters |
|---|---|---|
| `INT 13h AH=42h` calls for `\BOOT` | **~886** (879 data + 7 FAT sectors), 1 sector each | **~111** (110 data + 1 FAT sector), 8 sectors each |
| transfer buffer offset in its 4 KiB page | cycles `0x200 … 0xE00` | always `0x200` |
| FAT sectors re-read while walking the chain | 7 | 1 |

`boot1f32` trusts the BIOS completely: it checks only CF, never the DAP's
returned sector count, and never re-reads.  A USB-legacy BIOS that returns
"success" while transferring fewer sectors (or a stale buffer) therefore
produces silently wrong data — and with 8× more calls, 8× more chances to hit
it; a corrupted FAT sector read is especially dangerous because a garbage
entry ≥ `0x0FFFFFF8` looks like a legal end-of-chain and truncates the load
with **no error at all**.  We cannot identify the exact BIOS defect from here
(no board access), but it is not in `boot1f32`, and the fix that matters is the
one v61 makes: use the geometry the board has been proven to boot.

Only `\BOOT` goes through `boot1f32`.  Everything else — `CLOVERX64.efi`, the
driver, `bootmgfw.efi` — is read by Clover's/Windows' own EFI FAT drivers, and
the cluster size does not limit them (the driver is loaded by Clover, not by
`boot1f32`; the v61 log shows it).

---

## 3. What each image is

| image | bytes | partitions | `\BOOT` | clusters | config | driver |
|---|---|---|---|---|---|---|
| **`Sse42Hv_USB_v61.img`** | 1,074,790,400 | 2: **512 MiB CLOVER** + 512 MiB WINPE | stock Clover 5176 `35E78BEA…` | **4 KiB** (spc=8) | full rig config, Fast=false, Timeout 15 | v57d `4C099B62…` |
| `Sse42Hv_USB_prodgeom_drv.img` | 537,919,488 | 1 × 512 MiB CLOVER | stock Clover 5176 `35E78BEA…` | 4 KiB | same config, no WINPE volume | v57d `4C099B62…` |
| `Sse42Hv_USB_boot7trace_lo.img` | 537,919,488 | 1 × 512 MiB CLOVER | **instrumented** `2C291136…` (trace) | 4 KiB | minimal (UEFI Shell) | v57d in tree¹ |
| `Sse42Hv_USB_boot7trace_hi.img` | 537,919,488 | 1 × 512 MiB CLOVER | instrumented, tables `0x90000` `4A0E196E…` | 4 KiB | minimal | v57d in tree¹ |
| `Sse42Hv_USB_chain_bigstub450k.img` | 537,919,488 | 1 × 512 MiB CLOVER | our 450,048-byte diagnostic stub | 4 KiB | n/a | none |

¹ The trace images do contain the v57d driver, but their **instrumented
`boot7` perturbs Clover's later startup**: in Bochs Clover prints its banner
and never reaches `LoadDrivers` (the driver's first instruction paints row 0,
and it is absent).  The **stock**-`boot7` images (`v61`, `prodgeom_drv`) load
it normally.  The trace images are **load/boot7 instruments only** — do not
read "Clover banner" on them as "driver ran".

`Sse42Hv_USB_prodgeom_drv.img` is therefore the belt-and-braces image: same
geometry, same loader, same config, same driver, one partition.  It boots the
driver to `stage 7` in Bochs (row 0 banner + all milestones, §8).

---

## 4. The production image `Sse42Hv_USB_v61.img`

Raw disk image, **DD / image mode only**.  Two FAT32 partitions, partition 1
active, partition 2 = the unchanged WinPE volume.

Expected screen on a good boot:

1. `boot7` prints `7` (row 17).
2. The driver's **entry banner** — the first instruction of the driver, before
   any VMX work:
   * **row 0**: `Sse42Hv: driver entry` with a one-character progress tick at
     column 79 (`0` → `7`);
   * **row 1**: `stage N: <last milestone>`; a full run ends at
     `stage 7: handing off to the OS loader (display held 15000 ms)`;
   * below the banner: `PREVIOUS RUN: …` (cold boot: `none`; Bochs: `no free
     record page`) — a record, not an error;
   * then the milestone block, held 15 s:
     ```
     Sse42Hv: CPU gate PASS
     Sse42Hv: KAT PASS
     Sse42Hv: VMX up on 2 of 2 CPU(s)
     Sse42Hv: launching guest (VMLAUNCH)...
     Sse42Hv: launch OK - guest running in VMX non-root
     Sse42Hv: S3 ARMED - suspend enabled (RISK: real-HW S3 unvalidated)
     Sse42Hv: handing off to the OS loader (display held 15000 ms)
     ```
3. Clover's menu (`Fast=false`, `Timeout=15`) with **Windows PE (Sse42Hv)**
   as entry 0; then `Windows is loading files…` and the WinPE console
   `X:\Windows\System32>`.  **That prompt is the success criterion.**

**Photograph the whole screen**, especially row 0 (banner + tick) and the
milestone block; then whether Clover appears and whether the WinPE prompt is
reached.  If the machine reboots, note *exactly* how far it got (see §7).

### The panic screen

Every fatal route paints one 80×25 text screen and then **freezes** — the old
`out 0x64,0xFE` reset is off (`PcdSse42HvPanicReset=FALSE`).  Read `FATAL:`
and `POST=` first; `last stage:` says how far it got.  `Sse42HvPanic.c` is in
this driver (source `work\Sse42HvDxe_hw\Sse42HvPanic.c`, 26,532 B;
`Sse42HvPanic.obj` in the build map with `Sse42HvPanicBanner` /
`Sse42HvPanicRecordInit`; strings `PANIC - CPU HALTED`, `FATAL:`,
`PHOTOGRAPH THIS SCREEN` in the .efi).

If the machine reboots with **only `7` and no row-0 banner**, the driver never
ran: that is the `boot7`/load window — burn a trace image (§3).

---

## 5. Geometry — computed from `(total_sectors, spc)` and asserted, never patched

The image is written by `tmp\v61\build_v61.py` on top of `tools\mkfat32.py`'s
writer.  The writer computes the FAT size from `(total_sectors, spc)` by fixed
point (`fatsz = ceil(((clusters+2)*4)/512)`,
`clusters = (total − 32 − 2·fatsz)/spc`); the builder then **re-derives**
cluster count, FAT size, first data sector and root span from the written bytes
and asserts them, and `tmp\v61\verify_v61.py` re-reads the file from disk and
asserts them again.  Only the disk-position fields (hidden sectors, SPT, heads)
and the volume labels are written — into **both** the main and the backup boot
sector.

| volume | total sectors | spc | cluster | clusters | FAT (sectors) | first data sector | root dir | hidden |
|---|---|---|---|---|---|---|---|---|
| **v61 part 1** `CLOVER` | 1,048,576 (512 MiB) | **8** | **4,096 B** | **130,812** | **1,022** | **2,076** | 8 sectors (root = cluster 2) | **2,048** |
| **v61 part 2** `WINPE` | 1,048,576 (512 MiB) | 1 | 512 B | 1,032,412 | 8,066 | 16,164 | 1 sector | **1,050,624** |
| `boot7trace_lo/hi`, `bigstub450k` part 1 | 1,048,576 | 8 | 4,096 B | 130,812 | 1,022 | 2,076 | 8 sectors | 2,048 |
| v60 part 1 (superseded) | 196,608 | 1 | 512 B | 193,550 | 1,513 | 3,058 | 1 sector | 2,048 |
| hypothetical 96 MiB spc=8 | 196,608 | 8 | 4,096 B | 24,524 | 192 | 416 | 8 sectors | — |

Asserts in the builder **and** the verifier:

* `clusters == (TotSec32 − data_start) // spc`;
* `FATSz32 == ceil((clusters+2)*4 / 512)`;
* `clusters >= 65,525` (valid FAT32);
* `TotSec32 == partition sectors` for both volumes;
* main boot sector BPB == backup boot sector BPB (bytes 3..89);
* **`part1` boot-sector bytes 0..89 are byte-identical to the proven trace
  image's partition 1** — the same BPB, the same `maxSectorCount` (0x40) VBR;
* VBR `0x16B..0x172 == 83 FB 40 72 02 B0 40` (stock `boot1f32`, 8-sector
  reads), `BOOT       ` magic at `0x5A`, `55 AA` signature;
* MBR: `boot0af` code, slot 1 active type 0x0C LBA 2,048 / 1,048,576 sectors,
  slot 2 type 0x0C LBA 1,050,624 / 1,048,576 sectors, last used sector == image
  size (2,099,200);
* every WinPE payload file is byte-identical to
  `bochstest\winpe_m2_pristine.img` (only hidden sectors / label / backup BPB
  differ);
* the driver inside the image hashes `4C099B62…`.

Total image: `2,048 (MBR gap) + 1,048,576 + 1,048,576 = 2,099,200` sectors =
**1,074,790,400 B**.

---

## 6. Writing the stick — DD / image mode only

Raw disk image, not ISO9660.  Rufus **must** be in **"Write in DD image
mode"**; balenaEtcher and `dd` write verbatim.  An ISO-mode write produces a
black screen / stray character.

* Rufus: select the `.img`, choose **DD mode**, start.
* Linux/macOS: `sudo dd if=Sse42Hv_USB_v61.img of=/dev/sdX bs=4M status=progress conv=fsync`
  (check the device: this erases it).
* **Size: the production image is 1.0 GiB — use a 2 GB (or larger) stick.**
  The belt/trace images are 513 MiB and fit a 1 GB stick.

Verify the write (admin PowerShell, `<N>` = disk number):

```powershell
Get-Disk | Format-Table Number,FriendlyName,Size,BusType
$fs = [IO.File]::OpenRead("\\.\PhysicalDrive<N>"); $b = New-Object byte[] (8MB)
$null = $fs.Read($b, 0, $b.Length); $fs.Close()
(Get-FileHash -InputStream (New-Object IO.MemoryStream(,$b)) -Algorithm SHA256).Hash
```

The first-8-MiB value must match `out\Sse42Hv_USB_v61.sha256.txt`.  After a
correct write the production stick has **two FAT32 partitions** (`CLOVER`,
`WINPE`); the belt/trace sticks have one `CLOVER` partition.  If Windows offers
to format anything, the write mode was wrong.

---

## 7. Failure matrix

| screen | meaning | report / next burn |
|---|---|---|
| BIOS does not try the stick | boot order / Legacy USB / wrong write | boot-order page + how you wrote it |
| black screen after `Booting from USB…` | MBR/`boot1f32`/`\BOOT` chain failed | photo; did Clover ever appear? |
| only `7`, then reboot (production) | `boot7` ran its start block but the payload/page tables were not usable, or Clover died before `LoadDrivers` | burn `boot7trace_lo` — the row-22 trace says where |
| trace row 22 stops at a letter | `boot7` reached that letter and died | photo + letter (and its `C`/`D`/`E` fields) |
| trace `… U V`, `7`, Clover banner, but no row-0 driver banner | instrumented boot7's known limit (see §3, footnote 1) — **not** a production result | use `prodgeom_drv` / `v61` |
| row-0 `Sse42Hv: driver entry`, then reboot | driver ran, died before `CPU gate PASS` | photo of rows 0–1 |
| milestones stop at a `FAILED`/`REFUSED` line | driver refused; WinPE would boot natively | full block text |
| frozen at `launching guest (VMLAUNCH)...` | CPU never returned | last line + POST code |
| **panic screen** (§4) | a fatal route fired; screen freezes | whole screen; `FATAL:` + `POST=` + `last stage:` |
| milestones complete, then Clover menu but no WinPE | second partition/BCD/bootmgfw chain | burn `prodgeom_drv`: if *it* boots, the difference is partition 2 |
| milestones complete, then `X:\Windows\System32>` | **success** | photo of the prompt |
| milestones complete, then BSOD | Windows bugchecked under VMX | stop-code photo |
| reboot at suspend | port-`0x92` A20 path on ICH7 | model + POST code |

POST codes: `0x50..0x57` = driver milestones; `0xDE/0xDF` VM-entry failure;
`0xAD` VMRESUME; `0xEE` triple fault/generic fatal; `0xE2` root #PF/bad state;
`0xE3` split-brain; `0xE4` S3 park refusal; `0xE5` untrusted ACPI; `0xE6/0xE7`
MADT/x2APIC; `0xE8/0xE9` S3 wake; `0xEF` root #GP.  The panic halt loop
toggles `0xE0/0xE1` at ~1 Hz if the text screen is invisible.

---

## 8. Evidence (Bochs 3.1 / SeaBIOS, exact delivered bytes)

Every run boots a **private copy**; the delivered file is never written by the
guest.  SeaBIOS, `-q`, 80×25 text page captured through the instrumented Bochs
(`BX_VGA_DUMP`); 1 or 2 vCPUs, 1024 MB.

| run | image (bytes / sha256) | vCPU / wall | stop | result |
|---|---|---|---|---|
| `v61prod` | `v61` 1,074,790,400 / `861679F4…` | 2 / 240.2 s | budget (killed, exit 0) | row 0 `Sse42Hv: driver entry … 7`, `stage 7`, seven milestone lines, `7`; Clover log: driver `status=Success`, volume `WINPE` **match** at `HD(2,…,0x100800,0x100000)`, `Loading bootmgfw.efi status=Success`, **`start image 'bootmgfw.efi'`** |
| `v61panic` | v61 layout + `-Profile panic` driver 1,074,790,400 / `938224E7…` | 2 / 150.2 s | budget (no reset) | full panic screen, `FATAL: guest triple fault`, `POST=0xEE`, `last stage: KAT PASS`, `PcdSse42HvPanicReset=FALSE` |
| `v61prodbelt` | `prodgeom_drv` 537,919,488 / `D914418B…` | 2 / 26 s | budget | row 0 banner + tick `7`, `stage 7`, all milestones (driver loaded on the one-partition production geometry) |
| `v61belt` (instrumented boot7, superseded attempt) | 537,919,488 / `08901430…` | 2 / 180.2 s | budget | row 22 trace `A B C06e E20000 DK F … U V`, `7`, Clover 5176 banner, **no driver banner** → the trace loader's limit (§3 fn.1); image withdrawn |
| `v61spc1` | `chain_clover_spc1` 537,919,488 / `F01CDE4B…` | 1 / 200.1 s | budget | `7` only; Clover not reached inside 200 s (its 512 MiB/512 B volume has a 4.1 MB FAT; not evidence either way for the counter question — see §2.2 for the decisive 879-cluster run) |
| `v61beltstock` (control) | same bytes as `prodgeom_drv` | 2 / 15.1 s | budget | row 0 banner + `stage 7` + milestones → single-partition layout is fine; the *instrumented* boot7 was the difference |

Clover's own log from the `v61prod` probe copy (11,692 B, saved as
`tmp\v61\clover_v61prod.log`):

```
=== [ LoadDrivers ] =============================
Loading sse42hvdxe_hw_hw.efi status=Success
        label : WINPE
    Checking volume "WINPE" (PciRoot(0x0)\Pci(0x1,0x1)\Ata(0x0)\HD(2,MBR,0x00000000,0x100800,0x100000)) ... match!
      Loader entry created for '…\EFI\Microsoft\Boot\bootmgfw.efi'
=== [ StartLoader ] =============================
Starting …\EFI\Microsoft\Boot\bootmgfw.efi
Loading bootmgfw.efi status=Success
start image 'bootmgfw.efi'
```

`0x100800` = 1,050,624 = the WinPE partition LBA, i.e. Clover found partition 2
at the address this image gives it.

### Driver / PCDs (unchanged — the v57d build)

| item | value |
|---|---|
| driver file in every image | `EFI/CLOVER/DRIVERS/BIOS/sse42hvdxe_hw_hw.efi`, 571,296 B, `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` |
| identity proofs | `tmp\v60\Sse42HvDxe_v57d.efi`, `bochstest\Sse42HvDxe_hw_hw.efi`, and `edkenv\edk2\Build\Sse42HvHW\RELEASE_CLANGPDB\X64\Sse42HvHW\Sse42HvDxe\Sse42HvDxe\OUTPUT\Sse42HvDxe.efi` — **all four hash `4C099B62…`** |
| PCDs (private DSC + `AutoGen.h` of that build) | `PcdDebugPropertyMask=0x6`, `SerialLog=FALSE`, `HwConsole=TRUE`, `HwConsoleHoldMs=15000`, `S3Enable=TRUE`, `S3TestArm=TRUE`, `S3WakeChainPorts=FALSE`, `ForceX2ApicPlatform=FALSE` (xAPIC), `PanicScreen=TRUE`, `PanicReset=FALSE`, `PanicTest=0`, `DebugTransport=0` |
| panic driver (test only) | `bochstest\Sse42HvDxe_hw_panic.efi`, 571,904 B, `4314869EC77204B4AD1584AFACDE66A2CFBE59E85C5E195FD5D7E346BA5174C3` |

**The driver was not rebuilt or changed in this round.**  The six rig arms were
therefore **not re-run**; their v57d results carry over (driver bytes
identical).  Container hashes re-checked on disk, all six match the "after"
column of the v57d record:

| container | sha256 |
|---|---|
| `bochstest\par\lb_hw_kat.bin` (35,271,120) | `F0842DBC7F7830489981FA26BD291BE7D666901F1F7601B3DC8CA3F5FBADD89F` |
| `bochstest\par\lb_hw_lin.bin` (35,269,488) | `DCDD630081689FCF7DBDE220E71A345DC38291E2DB220E0FFC697B8F1E99A695` |
| `bochstest\par\lb_hw_x2.bin` (35,269,488) | `597BAB59FC448410047E43E23DF032B873F2E89193A1260C0688F49156AF248B` |
| `bochstest\par\lb_hw_s3.bin` (35,273,133) | `E80DF44B06DB2C2FED8217B45B5B3C418CFCA407076AB441E50590BEAADA6B57` |
| `bochstest\par\lb_hw_silent.bin` (35,269,552) | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |
| `bochstest\par\lb_hw_view.bin` (35,269,552) | `C61A92C8F4FACD30A83BE543F636C3D331AA58A5CAB1E0F152A3647A06C0CD22` |

Inherited rig results (v57d round, unchanged driver): KAT 171/0 on the
2-vCPU diag/Clover/S3 arms; 2-CPU S3 and 1-CPU S3 both `WAKE-OK (0x3)`;
silent Clover COM2 = 0 bytes.

### Wall time / exit codes of this round's builds and probes

| step | wall | exit |
|---|---|---|
| `build_v61.py prod` | 10.6 s | 0 |
| `build_v61.py panic` | 53.0 s | 0 |
| `build_v61.py belt` | 45.6 s | 0 |
| `verify_v61.py` (v61 / panic / belt) | 7.8 s / 8 s / 8 s | 0 |
| Bochs probes `v61prod` 240.2 s, `v61panic` 150.2 s, `v61prodbelt` 26 s, `v61belt` 180.2 s, `v61spc1` 200.1 s, `v61beltstock` 15.1 s | — | 0 (Bochs killed at budget in every case; no guest reset observed) |

---

## 9. Unverified / limits

* **No real-hardware run this round.**  Every result above is Bochs 3.1/SeaBIOS;
  the emulator cannot reproduce this board's USB-legacy `INT 13h`.  Only the
  board can confirm v61.
* **The exact BIOS defect at 512 B is not identified.**  §2.4 gives the
  measured difference (≈886 one-sector calls vs ≈111 eight-sector calls, and
  the varying ES:BX offsets); the mechanism cannot be pinned down without the
  board.  What is proven is that it is *not* a `boot1f32` counter.
* WinPE reaching `X:\Windows\System32>` is **not** observed in Bochs **on this
  legacy/Clover path**; the chain is proven to `start image 'bootmgfw.efi'`.
  Neither `Windows is loading files…` nor the prompt has been observed on real
  hardware; the prompt has been reached only on the OVMF Bochs rig
  (`docs/V56_AUDIT_FIXES.md` §6).
* The instrumented `boot7` (trace images) is a rebuild of the start block
  spliced onto the stock payload; in Bochs it boots Clover but Clover never
  reaches `LoadDrivers` with it (§3 fn.1).  That limits what a trace image can
  show; it does not affect v61, which uses the stock loader.
* The belt image has no WinPE volume on purpose, so on hardware Clover will
  show its menu (no `WINPE` entry can boot) — it is a geometry/driver
  instrument, not a bootable production image.
* Real-hardware S3 remains unvalidated (the `WAKE-OK` results are
  Bochs/Clover only).  Test suspend **last**, after a successful WinPE boot.
* The panic screen assumes the VGA text mode present at driver-load time; in a
  graphics mode the text may be invisible (POST toggle `0xE0/0xE1` is the
  fallback).
* `Sse42Hv_USB_legacy_v58.img` remains obsolete history; `…v57d-SUPERSEDED` and
  `…v59-SUPERSEDED` are superseded; `Sse42Hv_USB_v60-SUPERSEDED.img` is
  superseded **because its 512-byte-cluster geometry is the failing one**.

---

## 10. Files and hashes

Full list with first-8-MiB hashes: `out\Sse42Hv_USB_v61.sha256.txt`.

| file | bytes | sha256 |
|---|---|---|
| **`Sse42Hv_USB_v61.img`** | **1,074,790,400** | **`861679F4561421BDB4FED2A9CAD04BAE4EA2FBAE05D5306E4F36D90D3EE10808`** |
| `Sse42Hv_USB_prodgeom_drv.img` | 537,919,488 | `D914418B393FA838507BA21AAE48BE993FFBE2D256670678E9DA284C0314B388` |
| `Sse42Hv_USB_boot7trace_lo.img` (unchanged) | 537,919,488 | `5413F72170928BEE3AF0FBC9A396E6AB511598962B68602ACAC32D77DA97AF2A` |
| `Sse42Hv_USB_boot7trace_hi.img` (unchanged) | 537,919,488 | `A60508B2DA84ABFD818CBB542E101D934F1D77E3C064B9F6A196AC77DFC18426` |
| `Sse42Hv_USB_chain_bigstub450k.img` (unchanged) | 537,919,488 | `2EDCBB2A4E34BB45C5A261F1EE251C530133C9CAD6E2C938FBFF2EEB2EEA9952` |
| `Sse42Hv_USB_v60-SUPERSEDED.img` (**do not burn**) | 639,959,040 | `E8E1B626642656058C36809DCCDF263930F7FA0AEE8226FF47AB523B8A751FBA` |

Payloads inside `Sse42Hv_USB_v61.img` (read back from the image, not from the
build inputs):

| path | bytes | sha256 |
|---|---|---|
| `\BOOT` (stock Clover 5176 `boot7`) | 450,048 | `35E78BEAE42111DB4B2974D30E37B8DDF2A1E19F898497EC9FCDDA278DC20063` |
| `\EFI\CLOVER\CLOVERX64.efi` | 1,569,920 | `62320B98E72AB7C22F75B2896CFE384894E7200FDEFC6D901C154C5BD56E135D` |
| `\EFI\CLOVER\drivers\BIOS\sse42hvdxe_hw_hw.efi` | 571,296 | `4C099B62ECC063DBFB68B0F2A995043A7091F4930F70F58F5E3AAFB9E4CF12AF` |
| `\EFI\CLOVER\config.plist` | 33,629 | `E006558CF0B7C3A25D634721E0BC36A7A6D7E5C1804082817589246F59E1F478` |
| `\EFI\Microsoft\Boot\bootmgfw.efi` | 2,756,512 | `34347D4B…` (unchanged WinPE payload) |
| `\EFI\Microsoft\Boot\BCD` | 16,384 | `877FA528…` |
| `\SOURCES\BOOT.WIM` | 340,134,390 | `FBCBDB1C…C8197` |

---

## 11. What to report back

1. **Which image** and a photo (or exact text) of the screen.
2. Production image: did the **row-0 banner** appear (and which tick), what was
   the last `stage N`, the full **milestone block**, did the **Clover menu**
   appear, did `Windows is loading files…` appear, and did you reach
   `X:\Windows\System32>`?
3. Trace image: the complete **row-22 string** (and row 17), whether the
   machine froze or rebooted, and the last letter reached; report the `C`, `D`,
   `E` fields verbatim.
4. If it reboots: a photo immediately before it, and the last POST code if a
   card is fitted (`0xE0/0xE1` toggling = frozen in the panic path).
5. The stick's `\EFI\CLOVER\misc\<date>_<time>_CLOVERX64.EFI.log` if it exists.

---

## Appendix — how the artifacts were built

* `tmp\v61\build_v61.py` —
  * `prod`: two partitions.  Partition 1 = the v60 Clover tree (byte-for-byte
    files, driver pinned by hash, config `Fast=false`/`Timeout=15`/`Debug=true`)
    formatted by `tools\mkfat32.Fat32` at **512 MiB, spc=8, hidden 2048**, VBR =
    **stock `boot1f32`** with the volume's BPB; partition 2 = the pristine WinPE
    volume at LBA 1,050,624 with hidden sectors/label/backup BPB fixed; MBR
    `boot0af` with two slots.  Asserts the partition-1 boot sector is
    byte-identical to `Sse42Hv_USB_boot7trace_lo.img`'s.
  * `panic`: the same layout + the `-Profile panic` driver (test only).
  * `belt`: the same single-partition layout + stock `boot7` + the v57d driver.
* `tmp\v61\verify_v61.py` — independent re-read of the image from disk: MBR,
  both BPBs, VBR immediates, FAT-chain file hashes, the WinPE payload compared
  file-by-file with `bochstest\winpe_m2_pristine.img`, geometry asserts.
* `tmp\v61\cluster_count.py` — measures how many clusters `\BOOT` occupies in
  each image (879 at 512 B, 110 at 4 KiB).
* `tmp\v61\boot1f32.dis2.txt` — `ndisasm -b16 -o 0x7C00` of the shipped
  512-byte `boot1f32` (`clover_src\CloverV2-5176\CloverV2\BootSectors\boot1f32`).
* `tmp\v61\readlog_v61.py` — extracts Clover's log and re-hashes the payloads
  from a probe copy.
* Probe runner: `tmp\v61\probe_v61.ps1` (Bochs 3.1 + SeaBIOS, private copy,
  `BX_VGA_DUMP` text-screen capture, wall time + exit code recorded under
  `tmp\v61\probe\`).
