# VT-x gating in two Phoenix-Award 6.00PG self-extracting BIOS updates

Scope: two OEM BIOS update utilities of the same generation, both reported to hide the
VT-x setup item on CPUs that support it, analysed the same way the ASUS/AMI P5G41T-M LX
image was (`docs/ASUS_AMI_MSR3A_VTX_TRACE.md`).  The point of this document is not the two
ROMs; it is the **decision procedure** in §7 and what it implies for a detector (§8).

Everything below is static analysis of files that were only ever read.  No ROM, no decoded
module and no firmware byte is committed — only hashes, offsets and findings, per the rule
already in force for the ASUS ROM.

---

## 0. Answers first

| question | answer |
|---|---|
| Is the user's extraction method sound? | **Yes in result, wrong in reasoning.** `0x28 0x91` *is* a legal zlib header (CINFO=2, 1 KiB window); skipping it and inflating raw deflate works only because it is one. Moreover what the method produces is the **package**, not the ROM: the ROM starts **0x130 bytes later**. |
| ROM sizes / hashes | both **2,097,152 bytes**; `713D1S50` = `093426DC…F655C05`, `713D1P53` = `C92151B7…052DE77` |
| Core | **Phoenix-Award 6.00PG** — `Phoenix - AwardBIOS v6.00PG`, `Copyright (C) 1984-2007, Phoenix Technologies, LTD`, OEM string `Dell System 200`. Not a pure PhoenixBIOS 4.0, not a 4.51PG. |
| Does the BIOS write `IA32_FEATURE_CONTROL`? | **Yes — 6 `mov ecx,0x3A` sites per ROM, 4 of them `wrmsr`, and every writer sets `LOCK` (bit 0).** This is the single biggest difference from the AMI sample *before* its container was decoded: here the code is plaintext inside one LH5 component and needs no container archaeology. |
| The gate | CPUID.1:ECX[5] (`VT-x`) **and** a setup-variable read decide a RAM flag (`ES:[0xD85C]` bit 5, module-relative); the flag is then applied at MSR-lock time: set → `wrmsr(0x3A, msr\|4\|1)` = `0x5`, clear → `wrmsr(0x3A, msr\|1)` = `0x1`. **[proved by decode]** |
| Setup item | the string **`Virtualization Technology`** exists in the setup string module `_EN_CODE.BIN` (component type `0x4029`), with its help text, as entry 9 of a 23-entry `CPU Feature` string block. **[proved]** |
| Its attribute byte / CMOS bit | **Not recovered for these ROMs**, but the record layout is now known from `awdbedit`'s source (§6.1): a 25-byte `ItemAward` with `status`, `cmosIndex`/`cmosMask`, defaults and Fseg string pointers. The ROM stores it packed/relocated in `_ITEM.BIN`, so the values are not readable without unpacking it (a POST/Fseg dump or an expander). The bit awdbedit calls hidden is `0x8000`; the APPEND/HIDDEN caveat is in §6.1. |
| Case | **Case A** for both ROMs (item present, and the writer consults a setup value). |
| Safe route | Setup value, not a ROM patch — *and only if the polarity in §5.4 is confirmed on hardware first*, because the branch as decoded is counter-intuitive. |

---

## 1. Inputs and the no-write rule

| input | size | SHA-256 (before **and** after) |
|---|---|---|
| `200-1016.exe` | 708,608 | `6DC1C9DE48AA94B9F0CE1A65BDEBEDBCE3AB3D249C9607C2BF7A9F31219B5DA8` |
| `530_1018.EXE` | 741,376 | `ADEFD56D22CB6F361542943A551C01DB3654036AF911A9E1ACB70C608F580659` |
| `713D1P53.BIN` | 2,097,456 | `CE9130B3BA3E266848304753B4102233044D19DF55163917A24A73F9D0B1C4F4` |

All three were hashed before the analysis and re-hashed after it; sizes and modification
times are unchanged, so nothing wrote to them.  All work happened on copies under
`tmp\bios\awd\`.  `713D1P53.BIN`'s hash is also the answer to a question the user did not
ask: it is **byte-identical** to the zlib output of `530_1018.EXE` (§2.3), so the hand
extraction was reproducible to the byte.

At the end of the `awdbedit`-source pass the two extracted ROM copies were re-hashed and
still match the table (`C92151B7…DE77`, `093426DC…5C05`), with the same sizes and
modification times.  The two `.EXE`s and the `713D1P53.BIN` package are not present under
`tmp\bios` in this workspace, so those three hashes are the values recorded in this table
and in `tmp\bios\awd\extract.json` (they were never opened in this pass).

---

## 2. The container: what the self-extractor actually is

### 2.1 The `.EXE` shell

Both files are ordinary Win32 PE32 images (`e_lfanew = 0x11050`, machine `0x014C`,
4 sections).  The first 0x1D000 bytes of the two files are identical; they differ only in
`.rsrc` size (`0x8F928` vs `0x973F8`).  Inside `.rsrc`, at file offset **0x326D8 in both
files**, is the payload:

```
000326D8  24 5f 42 49 4e 5f 46 49 4c 45 5f 24 f6 76 07 00  $_BIN_FILE_$.v..
000326E8  28 91 ec d0 cb 2a 45 61 14 07 f0 b5 b7 13 47 91  (....*Ea......G.
```

So the header is 16 bytes:

| offset | bytes | meaning |
|---|---|---|
| +0x00 | `$_BIN_FILE_$` | 12-byte ASCII marker |
| +0x0C | `u32` LE | **length of the compressed stream that follows** |
| +0x10 | … | the stream itself |

The `u32` claim is not a guess: for `200-1016.exe` it is `0x776F6` (489,206) and the zlib
decoder consumes **exactly** 489,206 bytes; for `530_1018.EXE` it is `0x7F1C8` (520,648)
and exactly 520,648 bytes are consumed.  Two independent exact fits.  **[proved]**

### 2.2 `0x28 0x91` *is* a zlib header — the premise is wrong

The assignment states that `0x28 0x91` is not a zlib header and that only `78 01/9C/DA`
are.  That is not correct.  RFC 1950 encodes the window in `CINFO`:

```
CMF = 0x28  ->  CM = 8 (deflate), CINFO = 2  -> window = 2^(2+8) = 1024 bytes
FLG = 0x91  ->  FLEVEL = 2, FDICT = 0, FCHECK = 0x11
(CMF<<8 | FLG) = 0x2891 = 10385 = 31 * 335  ->  FCHECK valid
```

`78 01`/`78 9C`/`78 DA` are simply the *usual* cases (`CINFO = 7`, a 32 KiB window).  A
1 KiB-window deflate stream is unusual but legal, and zlib inflates it without complaint.
Measured:

| attempt | result |
|---|---|
| `zlib.decompressobj()` from marker+16 (header kept) | **2,097,456 bytes, `eof=True`** |
| raw deflate `-15` from marker+16 (header kept) | fails: "invalid stored block lengths" |
| raw deflate `-15` from marker+18 (2 bytes skipped) | **2,097,456 bytes, `eof=True`** |
| raw deflate `-15`, skip 1 / 3 / 4 bytes | fails |

So the user's step "skip 16-byte header + 2-byte zlib header, then inflate raw deflate" is
**the same thing as keeping the header and letting zlib parse it**.  It works because the
bytes are a valid zlib header, not by luck.  If the two bytes had been anything else, the
"skip 2 and go raw" recipe would have failed while plain zlib would still have worked — the
correct generic rule is *"treat marker+16 as a zlib stream"*, not *"skip two bytes"*.

### 2.3 The inflated blob is a package, not the ROM

Both inflate to exactly **2,097,456 bytes = 0x200130**.  That number is the giveaway:
`0x200130 = 0x130 + 0x200000`.  The first 0x130 bytes are a package header:

```
00000000  01 00 00 00 00 00 00 00 00 34 00 00 10 0d ff 62
00000010  1f 8c c9 01 37 4a 1d 62 15 96 c9 01 50 f0 e0 e1
00000020  14 96 c9 01 00 00 00 00 00 00 20 00 37 31 33 44
00000030  31 50 35 33 2e 42 49 4e ...
```

| offset | value | meaning |
|---|---|---|
| +0x28 | `0x00200000` | declared image size |
| +0x2C | `713D1P53.BIN` / `713D1s50.BIN` | payload file name, NUL-padded |
| — | `0x130 + 0x200000 = 0x200130` | exact fit, both packages |

And the last 16 bytes of the image are the classic Award end-marker:

```
0x1FFFF0  EA 5B E0 00 F0   jmp far F000:E05B   (reset vector, Award style)
0x1FFFF5  2A 4D 52 42 2A   "*MRB*"
0x1FFFE8  36 41 37 39 4F 30 30 39   "6A79O009"  (Award BIOS ID string)
```

`6A79O009` sits 8 bytes below `F000:FFF0`, where an Award image keeps its ID, and
`EA 5B E0 00 F0` is the canonical Award reset vector.  **[proved: the last 2 MiB of the
inflated blob is an Award flash image; the first 0x130 bytes are not code]**

**Consequence for the user's `.BIN`:** it is the *package*, so the ROM is
`713D1P53.BIN[0x130:]`.  Two structural checks make that unambiguous — the reset vector only
lands on `0x1FFFF0` after the 0x130 shift, and `0x130 + 0x200000` is an exact fit — and they
are exactly the checks a size/marker validation is supposed to perform, which "skip 16 + 2
and inflate" does not.

### 2.4 Result

| package | inflated | package header | ROM | ROM size | ROM SHA-256 |
|---|---|---|---|---|---|
| `200-1016.exe` | 2,097,456 | 0x130 | `713D1S50.rom` | 2,097,152 | `093426DCB7CE037408535CE293D293DD86C944ECBD61A1FBBD84C2CC5F655C05` |
| `530_1018.EXE` | 2,097,456 | 0x130 | `713D1P53.rom` | 2,097,152 | `C92151B74CFB78AE1BC67F7FB1C470AE1F1B674B823FDA40FE08236B8052DE77` |

Reproduce with `python tools/bios/award_se.py <exe> --rom-dir DIR`.

---

## 3. Core identification

### 3.1 What the strings say

| evidence | where | text |
|---|---|---|
| core banner | component `0x5000`, offset `0x12DF7` (length-prefixed, `0x1D`) | `Phoenix - AwardBIOS v6.00PG` |
| copyright | same component, offset `0x12E15` (`0x34`) | `Copyright (C) 1984-2007, Phoenix Technologies, LTD` |
| OEM / model | same component, offset `0x1E065` (`0x14` = `Phoenix - AwardBIOS`, then `0x9C`) | `Dell System 200` |
| setup banner | `awardext.rom`, offset `0x4B47` | `Phoenix - AwardBIOS CMOS Setup Utility` |
| BIOS ID | ROM `0x1FFFE8` | `6A79O009` |

The length-prefixed record at `0x1E060` in the `0x5000` component is the one
`awdbedit`'s `biosGetVersion()` reads (it looks at `+0x1E060`, takes the first byte as the
length, and scans that many bytes for `v4.51PG` / `v6.00PG` / `v6.0`).  In **both of these
ROMs that record is `0x14 "Phoenix - AwardBIOS"`**, not `v6.00PG`, so `biosGetVersion()`
returns `Unknown` and the editor refuses the image before parsing anything (§6.1).  The
actual `Phoenix - AwardBIOS v6.00PG` string is the separate length-prefixed record at
`0x12DF7` (length `0x1D` at `0x12DF6`).  So the version is still a string in a decoded
component, but it is **not** the record `awdbedit` reads — an important correction to the
first reading of `biosGetVersion()`.

`v4.51PG` is absent from both images; `Phoenix` appears only in the `Phoenix - AwardBIOS`
banner pair, never as a standalone PhoenixBIOS core banner.  So:

> **Core: Phoenix-Award 6.00PG** — i.e. Award BIOS 6.00PG carrying the post-1998 Phoenix
> banner.  The `awardext.rom` / `awardeyt.rom` / `_EN_CODE.BIN` / `_ITEM.BIN` component set
> is the 6.00PG family, not 4.51PG. **[proved by the strings above plus the component
> inventory in §4]**

Release date: the images carry no `MM/DD/YYYY` Award ID line (the ID is only `6A79O009`),
so the only date evidence is the copyright year **2007** and the LHA member timestamps,
which are a fixed `1996-02-16` build-tool constant and are *not* a release date.  The two
packages are two OEM builds of the same BIOS, not two vendors.

### 3.2 They are the same board with two builds

`713D1S50` and `713D1P53` differ in 407,841 bytes over 3,033 runs; the first difference is
at 0x1016 and the rest is confined to the component payload area and the upper 1 MiB.  Both
carry the identical Award header block at ROM 0, the identical `Award BootBlock BIOS v1.0` /
`= Award Decompression Bios =` blocks at the top of the image, and the same component names.
Treat them as one board family, two BIOS builds.

---

## 4. The Award 6.00PG container (how the code was reached)

The LZH component table starts at the first offset whose `ptr+2` begins with `-lh`
(`awdbedit`'s `biosOpenFile()` rule), here **0x120000** in both images.  Each member header is

```
+0  u8  headerSize          (counts from +2, so payload = 2 + headerSize)
+1  u8  headerSum           LHA calc_sum over headerSize bytes at +2
+2  "-lh5-"/"-lh0-"         5 bytes
+7  u32 compressedSize
+11 u32 originalSize
+15 u16 reserved
+17 u16 typeID
+19 u8  0x20
+20 u8  0x01
+21 u8  nameLen
+22 name[nameLen]
    u16 crc, u8 0x20, u16 extHeaderSize
```

Members are separated by 1 or 2 filler bytes; in both ROMs the first gap is 2 and every
later gap is 1 (`awdbedit`'s `LAYOUT_2_1_1`).  The table ends at a member whose
`headerSize` is `0x00`.

**Both ROMs parse cleanly and every member decodes:** 18/18 members in `P53` (terminator at
`0x17827A`), 16/16 in `S50` (terminator at `0x1701FD`); every header checksum matches and
every LHA CRC-16 matches the decoded payload.  The VT-x code is in the `0x5000` member and
the VT-x string is in `_EN_CODE.BIN` — **neither is compressed at the byte level once the
LH5 container is expanded, and the expansion is a solved, verified step**, which is the
practical difference from the AMI image.

`713D1P53` inventory (type, name, packed, original):

```
0x120000  0x5000 713D1P53.BIN     88004   131072
0x1357ED  0x407F awardext.rom     36811    52816     <- setup/menu engine
0x13E7E0  0x4003 ACPITBL.BIN       8882    20396
0x140AB9  0x400E awardeyt.rom     27579    54400
0x14769C  0x4029 _EN_CODE.BIN      9448    21696     <- setup strings  ("Virtualization Technology")
0x149BAC  0x40B5 _ITEM.BIN         3117     7840     <- 25-byte records, role NOT proved (see §6)
0x14A7FE  0x4077 SPIFLASH.BIN      2924     8128
0x14B392  0x40B9 EXTFGRP.BIN       5284    10496     <- "Press DEL to enter SETUP"
0x14C85D  0x4080 BLB_1471.DAT     30878    49152
0x154123  0x407B BMRC1000.BIN     24695    24641     (-lh0-, stored)
0x15A1C2  0x40B7 SMI32COD.BIN        16       16     (-lh0-, stored)
0x15A1FA  0x4067 PPMINIT.ROM       3452     9901
0x15AF9D  0x4046 dell3.bmp        17098  1440061
0x15F28C  0x4047 dell5.bmp        15844  1440061
0x163095  0x4048 ESTAR.BMP         2692    10580
0x163B3E  0x4086 RAID1017.BIN     36498    58368
0x16C9F8  0x40A4 AH_A135S.BIN     10870    18432
0x16F496  0x4087 BA1250L2.LOM     36285    58368
```

`713D1S50` is the same list minus `EXTFGRP.BIN` and with a single `DELL.BMP` instead of the
two `dell*.bmp` members.

Not everything above 1 MiB is a component: the file table ends at `0x17827A`, the image is
`0xFF`-filled from there to the boot block, and the boot block
(`Award BootBlock BIOS v1.0` at `0x1FE000`, `= Award Decompression Bios =` at `0x1EEF90`) is
plain code at the top of the image.  The lower 1 MiB of the 2 MiB image is unprogrammed
(`0xFF`) except for the 4 KiB header at offset 0.

Reproduce with `python tools/bios/award_parts.py <rom>`.

---

## 5. The VT-x gate

### 5.1 The setup item — present, with help text

`_EN_CODE.BIN` is a pool of string blocks, each `u16 count` followed by `count` `u16`
offsets.  The `CPU Feature` block table is at `0x4242` (23 entries, strings immediately
before it); entry 9 is the VT-x item:

```
0x3FD3  "Virtualization Technology"
0x3FED  "When enabled, a VMM can utilize the additional hardware capabilities
         provided by Vanderpool Technology."
```

In `713D1P53` the title is at `0x3FD3`, in `713D1S50` at `0x4043` (the block moved with the
build; the wording is identical).  Neighbouring entries in the same block — `Limit CPUID
Value`, `C1E Function`, `Execute Disable Bit`, `Thermal Management`, `TM2 Bus Ratio`, `Core
Multi-Processing`, `CPU N/2 Ratio`, `CPU Clock Ratio` — place it exactly where a firmware
engineer would expect the VT-x item to live.  **[proved: the item exists, its exact text,
and that it is the `CPU Feature` submenu's VT-x entry]**

This also settles part of the assignment's framing: the item is **not absent**, so the era's
"BIOS hides VT-x" is at worst a menu-visibility/stored-value problem, i.e. case A, not C.

### 5.2 Does the BIOS write `IA32_FEATURE_CONTROL`? **Yes.**

Searching the *decoded* components for `66 B9 3A 00 00 00` (`mov ecx,0x3A`) finds six sites,
all in the `0x5000` component, in both ROMs:

| `713D1P53` | `713D1S50` | role |
|---|---|---|
| `0x442B` | `0x48AB` | `rdmsr`; `test al,1` (LOCK) → bail out |
| `0x4441` | `0x48C1` | `wrmsr` — sets bit 2 **and** LOCK |
| `0x4475` | `0x48F5` | `wrmsr` — sets LOCK only |
| `0x85FB` | `0x895B` | `rdmsr`; `test al,1` (LOCK) → bail out |
| `0x8610` | `0x8970` | `wrmsr` — sets bit 2 **and** LOCK |
| `0x8620` | `0x8980` | `wrmsr` — sets LOCK only |

Component-relative offsets.  The component's own far calls (`ljmp 0xe000:0x5884`,
`lcall 0xe000,0x8d45`, `lcall 0xe000,0xd7bd`) address it as segment `0xE000`, so offset *X*
executes at physical `0xE0000 + X` for `X < 0x10000` and `0xF000:X-0x10000` above that;
`ES:[0xD85C]` in the listings below is therefore a **module-relative static variable**, not
RAM.  The RAM data segment used by the setup accessors is `DS = 0x2000` (§6).

### 5.3 The two routines, decoded

**A. `0x4411` — the policy routine (sets the "VT-x on" flag), `713D1P53`**

```
E000:4411  680020          push 0x2000
E000:4414  1f              pop  ds                ; DS = 0x2000 (RAM data segment)
E000:4415  56              push si
E000:4416  66B801000000    mov  eax, 1
E000:441C  0FA2            cpuid
E000:441E  F6C120          test cl, 0x20          ; CPUID.1:ECX[5] = VT-x
E000:4421  7508            jne  0x442B
E000:4423  BE BF14         mov  si, 0x14BF        ; CPU feature-flags word
E000:4426  830C08          or   word [si], 8      ; flag "no VT-x"
E000:4429  EB3B            jmp  0x4466
E000:442B  66B93A000000    mov  ecx, 0x3A
E000:4431  0F32            rdmsr
E000:4433  A801            test al, 1             ; already LOCKed?
E000:4435  752F            jne  0x4466            ; yes -> leave it alone
E000:4437  BE BF14         mov  si, 0x14BF
E000:443A  E84F1E          call 0x628C            ; CPU feature-policy call
E000:443D  3C01            cmp  al, 1
E000:443F  7434            je   0x4475            ; AL == 1  -> LOCK only
E000:4441  66B93A000000    mov  ecx, 0x3A         ; otherwise -> ENABLE
E000:4447  0C04            or   al, 4
E000:4449  0F30            wrmsr
E000:444B  0C01            or   al, 1
E000:444D  0F30            wrmsr
E000:444F  06              push es
E000:4450  9A0C9900F0      lcall F000:990C
E000:4455  6800E0          push 0xE000
E000:4458  07              pop  es
E000:4459  BE5CD8          mov  si, 0xD85C
E000:445C  26800C20        or   byte es:[si], 0x20   ; *** set the "VT-x on" flag ***
E000:4460  9A109900F0      lcall F000:9910
E000:4465  07              pop  es
E000:4466  5E              pop  si
...
E000:4475  66B93A000000    mov  ecx, 0x3A         ; AL == 1 path
E000:447B  0C01            or   al, 1             ; LOCK, leave VT-x off
E000:447D  0F30            wrmsr
```

**B. `0x85E9` — the applier (runs from the CPU-init path), `713D1P53`**

```
E000:85E9  06              push es
E000:85EA  6800E0          push 0xE000
E000:85ED  07              pop  es
E000:85EE  66B801000000    mov  eax, 1
E000:85F4  0FA2            cpuid
E000:85F6  F6C120          test cl, 0x20          ; VT-x in the CPU?
E000:85F9  7423            je   0x861E            ; no -> return
E000:85FB  66B93A000000    mov  ecx, 0x3A
E000:8601  0F32            rdmsr
E000:8603  A801            test al, 1             ; LOCK already set?
E000:8605  7517            jne  0x861E            ; yes -> return
E000:8607  BE5CD8          mov  si, 0xD85C
E000:860A  26F60420        test byte es:[si], 0x20   ; the flag from routine A
E000:860E  7410            je   0x8620
E000:8610  66B93A000000    mov  ecx, 0x3A         ; flag SET -> enable + lock
E000:8616  0C04            or   al, 4
E000:8618  0F30            wrmsr
E000:861A  0C01            or   al, 1
E000:861C  0F30            wrmsr
E000:861E  07              pop  es
E000:861F  C3              ret
E000:8620  66B93A000000    mov  ecx, 0x3A         ; flag CLEAR -> lock only
E000:8626  0C01            or   al, 1
E000:8628  0F30            wrmsr
E000:862A  07              pop  es
E000:862B  C3              ret
```

So the outcome is exactly one of two values, and `LOCK` is **always** set:

| flag `ES:[0xD85C]` bit 5 | MSR 0x3A becomes | meaning |
|---|---|---|
| clear | `0x00000001` | locked, VT-x off — **irreversible until reset** |
| set | `0x00000005` | locked, `VMXON` outside SMX enabled |

That is the same shape as the AMI gate (§6.1 of the ASUS document: `0x1` vs `0x5`, always
locked) — different code, same failure mode, and the same conclusion: *a ring-0 driver that
arrives after POST cannot fix `0x1`.*

### 5.4 The polarity, and why it must be confirmed before anyone flips a bit

Read literally, routine A takes the **`AL == 1`** branch to "LOCK only" (VT-x off) and the
**`AL != 1`** branch to "enable".  `AL` is the return value of `call 0x628C`, which resolves
to module offset `0x10E30` (`push 0xEC31 / push 0x0E30 / ljmp F000:EC30`, where `F000:EC30`
is a one-byte `ret` at the image's `0x1EC30`, so the target is `F000:0E30` = module
`0x10E30`).  That routine tests bits in the flags word at `[si]`:

```
10E30  ...  f7040800      test word [si], 8
10E5A  ...  f7040040      test word [si], 0x4000
10E68  ...  f7042000      test word [si], 0x20
10E75  ffd6              call si
```

i.e. it is a feature-policy dispatcher, and `AL == 1` is most plausibly "the setup says this
feature is disabled".  Under that reading the logic is sensible: *disabled → leave VT-x off
and lock it; enabled (or no usable setup data) → turn VT-x on and lock it.*

**But that is an inference, not a proof.**  Nothing in these two images ties the returned
code to the `Virtualization Technology` item's stored value; the item id passed to the
policy call (`SI = 0x14BF`, a pointer to a RAM flags word, not an id) is not a setup
question number like the AMI `0x1557`.  The honest statement is:

> the code path and both possible MSR outcomes are **[proved]**; which menu value lands in
> which branch is **[inferred]**.

Anyone about to change a stored setup value should settle it with one `rdmsr(0x3A)` before
and after — see §7.

---

## 6. What I could **not** prove — attribute byte, CMOS bit, checksum

The assignment asks for the item's attribute byte with the hidden/disabled bit, its CMOS
location, and the `0x2E/0x2F` checksum over `0x10–0x2D`.  **The attribute byte and the CMOS
location were not established; the checksum was, in a later pass (§6(d)).**  The record
*layout* is no longer unknown: §6.1 recovers the 25-byte `ItemAward` from `awdbedit`'s
source, including the `status` bits, `cmosIndex`/`cmosMask` and both defaults.  What is
still missing is the **expanded Fseg image**: the BIOS stores the records
packed/relocated in `_ITEM.BIN`, so the 25-byte records are not visible in the ROM.  Here
is exactly what was tried and what the evidence does and does not support.

**(a) No classic item table with attribute bytes was located in the ROM.**  The 6.00PG
setup data is split across modules (`_EN_CODE.BIN` strings, `_ITEM.BIN`, `EXTFGRP.BIN`,
`awardext.rom` code) rather than concentrated in the single 4.51PG-style item table that
`modbin` edits.  §6.1 now supplies the record layout from `awdbedit`'s source, and the
reason this census failed is that `_ITEM.BIN` is the packed/relocated image the BIOS expands
into Fseg, not the 25-byte array itself.  The old 25-byte observation is reproduced and
explained there: `_ITEM.BIN` is 7,840 bytes and *looks* structured (the first records show a
25-byte regularity with an index byte running `00, 01, 02, 03` at `0x12, 0x2B, 0x44, 0x5D`,
and one-hot values that look like a CMOS bit allocation), but **it does not survive a
census**.  Testing the stride across the whole file, `_ITEM.BIN[0x12 + 25k] == k & 0xFF`
holds for only **7 of 312** records, and a strict `ItemAward` scan finds **no run of even
three** valid records in either module.  So the 25-byte regularity is a local property of a
few leading bytes, not the file's record structure.

**(b) The strings are not referenced by raw offset from outside `_EN_CODE.BIN`.**  The u16
`0x3FD3` (the VT-x string's offset in `713D1P53`) occurs **exactly once** in that image's 18
decoded components: at `_EN_CODE.BIN + 0x4254`, inside its own block table.  It does not
occur at all in `713D1S50`, whose VT-x string is at `0x4043` instead — which is itself the
point: the offset moved between two builds of the same board, so nothing outside the string
module could have held it as a constant.  §6.1 explains why: `ItemAward.pointerToHeader` is
a **load-relative offset** added after the module is expanded/relocated, so a raw `0x3FD3`
can only appear in an expanded Fseg image, not in the packed `_ITEM.BIN` bytes.  There is no
direct `string → item record` edge to follow in the ROM without first expanding it.

**(c) The one setup accessor that *was* found operates on RAM, not CMOS.**
In the `0x5000` component at offset `0x14BA`:

```
14BA  56            push si
14BB  BE 67 03      mov  si, 0x0367
14BE  03 F2         add  si, dx          ; byte index in DX
14C0  8A 02         mov  al, [si]        ; read setup byte
14C2  5E            pop  si
14C3  C3            ret
14C4  60            pusha
14C5  BE 67 03      mov  si, 0x0367
14C8  03 F2         add  si, dx
14CA  88 02         mov  [si], al        ; write setup byte
14CC  61            popa
14CD  C3            ret
```

with `DS = 0x2000`, so the setup image lives at `DS:0x0367` in RAM and items are addressed by
**byte index + bit**, the classic Award shape — but the *table that maps an item to its
index/bit* is the piece that was not found, so the VT-x item's index is unknown.

**(d) The `0x2E/0x2F` CMOS checksum *was* found (later pass).**  It is in the raw
`E000` block, not in the LZH components: both ROMs contain the same routine at
**`E000:EF40` (ROM `0x1EEF40`, byte-identical in `713D1P53` and `713D1S50`)**.  It sums
logical CMOS `0x10–0x2D` (30 bytes) into `BX`, reads `0x2E` into `AH` and `0x2F` into
`AL`, and executes `cmp bx,ax`: equal jumps to `0x1EE927` (continue boot), not-equal
jumps to `0x1EEEDC` (the CMOS-invalidate/defaults path, which sets the CMOS `0x51`
status bits and clears `0x92–0xFF`/extended `0x80–0xFF`).  So the Award convention is
confirmed, not assumed:

* coverage: logical `0x10–0x2D`, no exclusions;
* algorithm: plain 16-bit sum, no complement;
* storage: `0x2E` = high byte, `0x2F` = low byte (big-endian).

The caveat is honest: the routine is not the target of any direct near/far branch in the
image (it sits behind an unconditional `jmp 0x1EEF6A` at `0x1EEF3E`; entry is through the
decompression module's stack-based state machine), so **the algorithm is [proved], its
reachability at every boot is [inferred]**.  It does not supply the item location either:
it protects exactly `0x10–0x2D`, and whether the VT-x byte lives in that block is still
unknown.  Full listing and the consequences: `docs/CMOS_TOGGLE_DESIGN.md` §3.


**What would settle (a)–(d), in order of cost:** (1) run the setup engine in an emulator
with an INT/port trace and watch which `DS:0x0367+n` byte changes when the item is toggled
— that yields the index directly, and then the bit; (2) obtain a `modbin`-era 6.00PG item
layout description for this OEM build; (3) diff a BIOS build where the item is known to be
visible against one where it is hidden and diff `_ITEM.BIN`/`EXTFGRP.BIN` — but these two
samples are *both* hidden, which is exactly why they cannot answer it.

**On `awdbedit`:** the tool is usable as *documentation* (`awdbedit/bios.cpp`
`biosOpenFile()` and `awdbedit/lzh.h` gave the member/header/layout rules used in §4,
`biosGetVersion()` showed the `0x1E060` record is *not* the `v6.00PG` one in these images
(§3.1), and `awdbe_builtins/sysbios_menu.h` gives the setup-item record in §6.1) but not as
an *editor* for this job:

* it is a **Win32 GUI** application (dialog templates, `CreateDialog`, `HWND`, plugin DLLs);
  there is no CLI;
* `biosOpenFile()` rejects any image whose size is `> 1024*1024` — these are 2 MiB images;
* it **does** have a Setup Menu tab (`awdbe_builtins/sysbios_menu.cpp`), contrary to the
  earlier reading of the GUI: it parses the 25-byte `sysbiosMenuStruct`, shows the
  `Active / Show-only / Disabled` state and the CMOS index/mask, and can *simulate* the menu
  in a console.  But it is **read-only** (no code assigns `status`; `sysbiosUpdateDialog`
  does not touch the menu; the source itself says changes "will not be applied to the BIOS
  image"), and its parser is the 4.51PG Fseg-table parser — it does not match these 6.00PG
  images (§6.1).  So the assignment's "awdbedit/modbin can flip it" remains true only of
  `modbin`.

Per the assignment's own instruction, the analysis was done with Python + `capstone`
instead of fighting a GUI build.

### 6.1 What `awdbedit`'s source encodes — and what it does not

`awdbedit` was cloned read-only to `tmp\bios\awd\awdbedit` from
`https://codeberg.org/KOLANICH-mirrors/awdbedit`, commit
**`8159a66a076dde22aff00278c0a0410979cdc424`** (2022-08-05, "Create a basic workflow for
building").  The mirror is a **single squashed import** of the SourceForge tree (every file
still carries `$Id: ... 2004/04/11`); its GitHub twin is archived and points at Codeberg,
and SourceForge answered this host with HTTP 403, so there is no newer source to use.  The
licence is **GPL-2.0-or-later** (`COPYING.md`, `LICENSES/`).  Only its text was read for
format knowledge; the scripts here are independently written, and the quotes below are
short identification snippets, not code taken for reuse.

The relevant files are:

| file | role |
|---|---|
| `awdbe_builtins/sysbios_menu.h` | the setup-item record (`sysbiosMenuStruct`, 25 bytes, packed) and the menu-definition record |
| `awdbe_builtins/modbin.h` | the status bits (`STATUS_HIDDEN`, `STATUS_ITEMDISABLE`, …) |
| `awdbe_builtins/sysbios_menu.cpp` | parser: strings, option lists, CMOS read/write, defaults, the console menu simulator |
| `awdbe_builtins/builtins.cpp` | binds that editor to component type `0x5000` ("System BIOS") and `0x6000` ("BIOS Setup Menu") |
| `awdbe_builtins/sysbios.cpp` | version detection, tab dispatch, checksum |

#### The record — certain from the code

`sysbios_menu.h:45-61`:

```c
typedef struct
{
	uint16_t	status;
	uint16_t	pointerToHeader;
	uint16_t	chipRegIndex;
	uint16_t	chipRegMask;
	uint8_t		cmosIndex;
	uint16_t	cmosMask;
	uint16_t	pointerToItemTable;
	uint16_t	itemMinIndex;
	uint16_t	itemMaxIndex;
	uint8_t		xPosition;
	uint8_t		yPosition;
	uint16_t	biosDefaultIdx;
	uint16_t	setupDefaultIdx;
	uint16_t	pointerToHelp;
} sysbiosMenuStruct;
```

It is inside `#pragma pack(push, 1)` (`sysbios_menu.h:40-44` and `:69-73`), so the offsets
below are exact and there is no padding:

| offset | size | field | what the code does with it |
|---|---|---|---|
| `0x00` | 2 | `status` | bit flags; see below |
| `0x02` | 2 | `pointerToHeader` | `(biosPtr + base) + value` — the label string |
| `0x04` | 2 | `chipRegIndex` | chipset register index |
| `0x06` | 2 | `chipRegMask` | chipset register mask |
| `0x08` | 1 | `cmosIndex` | CMOS byte index |
| `0x09` | 2 | `cmosMask` | bit mask inside that byte (deliberately unaligned) |
| `0x0B` | 2 | `pointerToItemTable` | offset of the option-string list |
| `0x0D` | 2 | `itemMinIndex` | first valid option index |
| `0x0F` | 2 | `itemMaxIndex` | last valid option index (`0xFFFF` = not enumerated) |
| `0x11` | 1 | `xPosition` | menu column |
| `0x12` | 1 | `yPosition` | menu row |
| `0x13` | 2 | `biosDefaultIdx` | default option under "BIOS defaults" |
| `0x15` | 2 | `setupDefaultIdx` | default option under "Setup defaults" |
| `0x17` | 2 | `pointerToHelp` | `(biosPtr + base) + value` — the help string |

The record is **25 bytes (0x19)**.  Because `cmosMask` starts at `0x09`, a record is not a
naturally aligned C struct; it must be read as packed bytes or with explicit offsets.

#### Status bits — certain for awdbedit's model, inferred for 6.00PG

`modbin.h:57-72`:

```c
#define STATUS_SHOWONLY			0x0004
#define STATUS_ITEMDISABLE		0x0008
#define STATUS_NOMODBIN			0x0080		// disallow item editing by modbin
#define STATUS_INPUT			0x0100
#define STATUS_TYPENUM			0x0200
#define STATUS_TYPEHEX			0x0400
#define STATUS_DIGIT2			0x0000
#define STATUS_DIGIT3			0x0800
#define STATUS_DIGIT4			0x1000
#define STATUS_DIGIT5			0x1800
#define STATUS_DIGIT_MASK		0x1800
#define STATUS_HIDDEN			0x8000
```

`sysbios_menu.cpp:644-645` is the test that decides whether an item is drawn at all, and
`:775`/`:791` the same test for keyboard navigation:

```c
if ((me->menuPtr->status & STATUS_ITEMDISABLE) || (me->menuPtr->status & STATUS_HIDDEN))
	return;
```

So, **in awdbedit's model**, bit `0x8000` means "not shown and not selectable", `0x0008` is
"disabled", and `0x0004` is "show-only".  That is the field that "enables" an item, and
`0x8000` is the bit the code names `STATUS_HIDDEN`.

Caveat, and it matters: the rom.by Award documentation names the **same bit `APPEND`** and
has no `HIDDEN` at all (`Award Inside`, ItemAward status list).  There is no record from
these two 6.00PG images that can be read to settle which semantic applies (see below), so
"`0x8000` hides a 6.00PG item" is **[inferred]**, while "awdbedit's `sysbios_menu.cpp`
treats `0x8000` as hidden" is **[proved from the source]**.  A visibility-diff pair would
settle the former.

#### CMOS and defaults — certain from the code

`sysbios_menu.cpp:1290-1308`:

```c
uint16_t sysbiosCMOSRead(uint8_t index, uint16_t mask)
{
	uint16_t val;

	if (mask & 0xFF00)
	{
		val   = (cmosTable[index] << 8) | (cmosTable[index + 1]);
		val  &= mask;
		val >>= sysbiosGetMaskShift(mask);
	}
	else
	{
		val   = cmosTable[index] & mask;
		val >>= sysbiosGetMaskShift(mask);
	}
	return val;
}
```

So a one-hot `cmosMask` selects bit 0, 1, 2, … of `cmosIndex` (`0x0004` = bit 2), and a mask
with a high byte selects the 16-bit field at `cmosIndex`/`cmosIndex+1`.  The default path is
`sysbiosCMOSLoadDefaults` (`sysbios_menu.cpp:1336-1367`): `cmosTable[cmosIndex]` is set to
`biosDefaultIdx` (BIOS defaults) or `setupDefaultIdx` (Setup defaults) through the same
mask, clamped to `itemList->itemCount - 1`.

The record therefore **does carry a CMOS location and a default value**; that is the format
answer the previous section could not give.

#### How a record is tied to its string — certain from the code

`sysbiosAddToMenuEntryList` (`sysbios_menu.cpp:143-190`) does:

```c
ptr16 = (uint16_t *)&pMenu->pointerToHeader;
ptr   = (uint8_t *)((biosPtr + biosBaseOffset) + *ptr16);
...
ptr16 = (uint16_t *)&pMenu->pointerToHelp;
ptr   = (uint8_t *)((biosPtr + biosBaseOffset) + *ptr16);
```

It is an **offset added to the setup module's load base**, not an index and not a file
offset.  `sysbiosCreateMenuItems` (`:242-323`) uses the same formula for
`pointerToItemTable` and parses the target as a run of `MENU_DONE`-terminated strings.  In
the 4.51PG path `biosPtr` is the `0x5000` component and `biosBaseOffset` is `0x10000`; in
the `awdbeBIOSVer60` path ("v6.0", not 6.00PG) the base is the `0x6000` component with
offset 0 (`:1102-1114`).  This is why looking for `0x3FD3` as a raw u16 in `_ITEM.BIN` could
not work: the value is a segment offset after relocation, not a file offset.

#### What "enable" means in awdbedit: nothing is written

This is the decisive negative for the "unhide" route.  The Setup Menu tab is a **viewer and
a simulator**, not an editor:

* `sysbiosConfigMenuFunc` reads `status` into the `Active / Show-only / Disabled` radio
  buttons (`sysbios_menu.cpp:988-998`) and reads the CMOS/register index and mask into
  fields (`:1026-1037`), but there is **no assignment to `status` anywhere in the plugin**
  (grep for `menuPtr->status =` finds nothing) and `awdbeSetModified` is called only by the
  main/timing/options/chipset/drive/IRQ tabs, never by `sysbios_menu.cpp`.
* `sysbiosUpdateDialog` (`sysbios.cpp:410-437`) calls `sysbiosUpdateMain`,
  `sysbiosUpdateBIOSTiming` and `sysbiosUpdateBIOSOptions`; there is **no**
  `sysbiosUpdateMenu`.
* The only command handled in the menu dialog is `IDC_MENU_RUN`
  (`sysbios_menu.cpp:1044-1063`), which starts `runSetupMenu`; that fills a
  `static uint8_t cmosTable[0x80]` (`:49`) with defaults in **RAM** (`:1244`) and lets the
  user navigate a console window.  It never touches `fe->data`.
* The disabled block at `sysbios_menu.cpp:177-192` says it outright: "any changes made in
  any of the controls will not be applied to the BIOS image".

There is therefore **no "enable item" transformation to copy** from awdbedit: it can name
the bit (`0x8000`), and it can show the CMOS location and default, but it cannot unhide an
item or write the item table back.

#### Why this layout does not directly apply to these two ROMs

* `sysbiosRefreshDialog` (`sysbios.cpp:355-408`) is bound to component type `0x5000`
  (`builtins.cpp:258`, `:349-352`).  `sysbiosVersion` comes from `biosGetVersion()`; that
  function (`awdbedit/bios.cpp:3145-3184`) reads the length byte at `0x1E060` and scans only
  that one record for `v4.51PG`/`v6.00PG`/`v6.0`.  In both ROMs the record there is
  `0x14 "Phoenix - AwardBIOS"`, so it returns **`awdbeBIOSVerUnknown`** and
  `sysbiosRefreshDialog` bails out at `sysbios.cpp:363-367` ("Unable to determine the System
  BIOS's version!") before any menu parsing.  The actual `v6.00PG` string is the separate
  record at `0x12DF7`.  So awdbedit does not even recognise these images as 6.00PG; the
  bullets below are the counterfactual for a version override.
* If it got past that, `sysbiosRefreshMenu` (`sysbios_menu.cpp:1072-1207`) would take the
  **else** branch (the 4.51PG-style multi-page path) and compute
  `menuDefPtr = (ptr + 0x10000) + *(uint16_t *)(ptr + 0x1F85D)`.
  In both ROMs `*(uint16_t *)(0x5000 + 0x1F85D)` is `0x0AB3`, so the target is `0x10AB3` of
  the `0x5000` component — which is code (`90 01 9D 03 00 00 …`), not a `sysbiosMenuDef`.
  The tab would render garbage for these images.
* The `awdbeBIOSVer60` branch that *does* look for a separate setup component
  (`awdbeSearchForID(myID, 0x6000)`) is never taken: these are 6.00PG, and the images
  contain no `0x6000` component.
* Most importantly, the 25-byte `ItemAward` records are **not present uncompressed in
  `_ITEM.BIN`**.  `_ITEM.BIN` (module ID `0x40B5`) is the packed image that the BIOS expands
  into the start of Fseg, with relocation (`Award Inside`: "if the BIOS finds a module with
  ID = 40B5:0000 it unpacks it right into the very beginning of Fseg"; *BIOS Disassembly
  Ninjutsu Uncovered* lists `_ITEM.BIN and _EN_CODE.BIN` under "decompression (with
  relocation)").  Measured (`tools/bios/award_item.py`): byte entropy 4.010/4.007, and **no
  25-byte alignment in either module yields even three consecutive records whose
  `pointerToHeader`/`pointerToHelp` resolve to a string start in `_EN_CODE`** — the longest
  valid run is 0.  A plain `ItemAward` array would yield hundreds.
* The one seductive hit is `713D1S50` `_ITEM.BIN + 0x14B3`: the 25-byte block there contains
  `0x4043`, the VT title offset in S50, and parses as `status=0x0004`, `cmos=0x00/0x0001`,
  `itemMin/itemMax=0/0`, `biosDefault/setupDefault=0x0000/0x0A07`, `help=0xFFFF`.  But the
  **same 25 bytes occur at `713D1P53` `_ITEM.BIN + 0x1493`**, and in P53 `0x4043` is
  *inside* "Vanderpool Technology" (the VT title is at `0x3FD3`), not a string start.  A
  block that is identical in two builds cannot hold a direct pointer to two different
  string offsets; the value must be relocated at load time.  Its fields also do not describe
  a coherent VT item: `cmosIndex=0`, `cmosMask=0x0001` would put it at bit 0 of CMOS byte 0
  (the seconds field), and `setupDefault=0x0A07` is outside the 0/1 range of an
  Enable/Disable item.  It is **not** the VT record.  [proved by the two-ROM comparison]

**What that leaves.**  The layout is no longer the unknown; the missing piece is the
expanded Fseg image.  Three routes, in increasing cost: (1) a **visibility-diff pair** —
one build with the item visible, one without, diff the expanded `_ITEM.BIN`/Fseg; (2) a
**setup-engine trace or emulator run** that lets POST expand `_ITEM.BIN` and then dumps Fseg;
(3) find/port the `_ITEM.BIN` expander itself.  `tools/bios/award_item.py --fseg` is written
for the first two: give it a dump and a label, and it reports `status` (with the `0x8000`
and `0x0008` bits), `cmosIndex`, `cmosMask`, the bit number and both defaults.


---

## 7. The generic decision procedure

The two samples, plus the AMI sample, collapse to one procedure.  Inputs are a flash image
and (for the last step) one `rdmsr(0x3A)`.

```
STEP 0  classify the image
        - 0x55AA at 0xFFFE of some 64 KiB block, "$Award"/"AMIBIOSC"/"AMIBOOT" strings,
          "= Award Decompression Bios =", "*MRB*" at EOF-11, EA at EOF-16,
          or a Phoenix "$PnP"/"BCPSYS" header.
        -> AMI95 | Award 4.51PG | Award/Phoenix 6.00PG | PhoenixBIOS 4.0 | Insyde | unknown

STEP 1  unpack the container
        Award 6.00PG : LZH table at the first "-lh" (ptr+2), LH5 members, 1-2 byte gaps
        Award 4.51PG : same, older layout
        AMI95        : AMIBIOSC part chain, LH5 parts
        Phoenix 4.0  : Phoenix module chain
        SFX .EXE     : "$_BIN_FILE_$" + u32 + zlib  (then a 0x130-byte package header)

STEP 2  identify
        core banner (v6.00PG / v4.51PG / AMIBIOS), copyright year, BIOS ID at EOF-8,
        OEM string.  Never trust the file name.

STEP 3  find the item      -> case C if absent
        search the DECODED string components for
        "Virtualization Technology" | "Intel(R) Virtualization Tech" | "VT-x" |
        "Vanderpool" | "Intel VT" | the localisation's wording.

STEP 4  find the writer    -> case B if nobody writes MSR 0x3A or a writer ignores setup
        scan decoded code for mov ecx,0x3A (66 B9 3A 00 00 00 / B9 3A 00 00 00 / 6A 3A 59)
        and classify each site: rdmsr-only, write+lock, write-without-setup.

STEP 5  derive the gate    -> case A
        does the writer read a setup value (call into the setup subsystem, a question
        number, or a CMOS read) before programming?  then the gate is (value, CPUID).

STEP 6  act
```

### Case A — item present and its value drives the gate

Two routes, and **the safer one is the stored value, not the ROM**:

| route | risk | why |
|---|---|---|
| **flip the stored value** (CMOS, or the setup variable the ROM copies from CMOS) | low, reversible by clearing CMOS | no flash write, no checksum recomputation *if* the value is stored in the standard CMOS block whose checksum the BIOS recomputes on the next setup save |
| **unhide/repatch the ROM** | high, not reversible without an external programmer | rewriting a compressed member means re-LH5-compressing it and fixing `compressedSize`/`CRC-16`/`headerSum`, then flashing the whole 2 MiB image |

**The stored-value route is safer, and not only because it touches no flash:** the ROM route
here requires *recompressing an LH5 member* (§4).  Unlike the AMI case — where the patch
point sits in an LH5 payload too but the surrounding part chain is a fixed structure — a
6.00PG member carries its own `compressedSize`, `originalSize`, LHA CRC-16 **and** header
sum, and every one of those is verified by any tool that reads the image (and by the boot
block's own decompressor if the checksum is not updated).  A partial patch bricks the
image silently.

Caveat that must not be dropped: in these images the polarity is inferred (§5.4).  The
correct order of operations is **read `rdmsr(0x3A)` → make the change → power-cycle →
read `rdmsr(0x3A)` again**, and treat `0x1 → 0x5` as success and `0x1 → 0x1` as "the value
was the wrong one, revert".

### Case B — the BIOS locks VT-x off regardless

If step 4 finds a `wrmsr` that sets `LOCK` without consulting any setup value, no CMOS or
menu change can help: `IA32_FEATURE_CONTROL` bit 0 is a one-way latch for the lifetime of
the boot.  Only a ROM patch of the writer works, and the patch point is exactly the
instruction that performs the store:

* the `or al,1` immediately before the `wrmsr` — patch it to force the value that enables
  `VMXON` (`or al,5`) **before** the lock is written, not after (writing after the lock
  faults);
* or the branch that selects "LOCK only" — patch the conditional jump so the enable path is
  always taken.

For these ROMs, if §5.4's inference turns out backwards, the patch points would be
`0x443D` (`cmp al,1`) / `0x443F` (`je 0x4475`) and the sibling at `0x8607`/`0x860E`, in the
`0x5000` member — but that is a *conditional* statement, not a recommendation, precisely
because the polarity is not proved.

### Case C — the item is absent entirely

No software fix.  If the setup string is not in any decoded component, the menu item does
not exist in this build; there is nothing to unhide and nothing to store.  Do not invent an
item id: the only remaining options are (i) a CPU with VT-x enabled by default and a BIOS
that does not lock the MSR (won't apply here, §5.3), or (ii) transplant/rebuild — out of
scope.  Say so and stop.

### What a single tool needs

| capability | why the two samples demand it |
|---|---|
| **core detection** | the same `mov ecx,0x3A` idiom means different things in AMI95/Award/Phoenix; §3 shows the version lives in a decoded component at a core-specific offset |
| **container unpacking per core** | Award 6.00PG is an LZH member table with 1–2 byte gaps and `-lh5-`/`-lh0-` members; AMI95 is a backwards part chain; a "one decompressor" design fails on the gap bytes alone |
| **setup-item lookup by string** | the only reliable anchor: the item's title text.  It survives layout shifts (`0x3FD3` → `0x4043` between two builds of the *same* board) |
| **attribute/CMOS derivation** | this is the part that is **not solved**: needs either a per-core item-table decoder or an emulator-driven trace.  A tool that hard-codes a bit offset would be wrong on the next build |
| **checksum handling** | any write path must recompute the structure it invalidates: LHA `headerSum` + CRC-16 for Award members, AMI part CRCs, and the CMOS `0x10–0x2D`/`0x2E–0x2F` sum if the value route is used |
| **a per-core knowledge table** | *where* the strings live, *what* a writer looks like, *what* the lock idiom is, and *which* container holds the setup code.  Everything else can be derived |

So: **not one tool — one framework with per-core backends.**  The evidence is that the three
cores already seen disagree on *every* stage: container (LZH member table vs AMI part chain
vs compressed SLAB), string location (plaintext component vs LH5 SLAB vs Multi-language
part), gate shape (question token `0x1557` in AMI vs a policy call + RAM flag in
Phoenix-Award), and even the polarity idiom.  What is shared — and therefore belongs in the
framework, not a backend — is the *shape of the answer*: `(item present?, writer present?,
writer consults a value?, lock always set?)` → case A/B/C, plus one `rdmsr` to confirm.
That shared layer is small and worth building; the backends are where the work is.

---

## 8. Honest limits of two samples

* **Two ROMs, one vendor, one core, one year.**  Both are Phoenix-Award 6.00PG from a
  single OEM (`Dell System 200`, copyright 2007) and are two builds of the same board.  They
  are *one data point about the era*, not a survey.  Nothing here proves that other
  6.00PG builds, other OEMs, 4.51PG, PhoenixBIOS 4.0 or Insyde gate VT-x the same way.
* **The decisive derivation failed on both.**  The attribute byte and the CMOS bit were not
  found (§6).  The `0x2E/0x2F` checksum *was* found in the later pass (§6(d)), but it does
  not supply the item location: it protects `0x10–0x2D` and says nothing about which byte
  the item occupies.  A method that cannot produce the item byte on its two calibration
  samples has not earned the right to claim it works "across the era".
* **The polarity is inferred.**  Everything downstream of §5.4 — including the advice about
  which way to flip the value — inherits that.
* **No hardware.**  Not one `rdmsr(0x3A)` was executed.  The AMI document is explicit that
  its `0x1`/`0x5` prediction needs one hardware read to become fact; the same applies here,
  and more so because the branch is ambiguous.
* **What would strengthen it:**
  1. **more ROMs** — at least one per (core × vendor × year) cell: another 6.00PG from a
     different OEM, a 4.51PG, a PhoenixBIOS 4.0, and a 2009-2011 6.00PG.  Ten images would
     turn "a method" into "a trend";
  2. **a visibility diff** — a pair of builds differing only in whether the item is shown.
     That is the cheapest way to find the attribute byte, and it is exactly what these two
     samples cannot provide;
  3. **one hardware confirmation** — `rdmsr(0x3A)` before and after flipping the stored
     value, on a board with a VT-x-capable CPU.  One bit of ground truth is worth more than
     any amount of further static analysis of the branch;
  4. **an emulator trace** of the setup engine (§6) to get item → (byte, bit) mechanically.

---

## 9. Artefacts and reproduction

Scripts (committed, no firmware):

| script | does |
|---|---|
| `tools/bios/award_se.py` | unpacks the self-extracting `.EXE`: marker, compressed length, zlib/raw-deflate fallback, 0x130-byte package split, structural checks on the ROM |
| `tools/bios/award_parts.py` | walks the Award LZH member table (gap-aware), decodes `-lh5-` members with the repo's `lh5.py`, verifies LHA CRC-16 and header sums |
| `tools/bios/award_vtx.py` | end-to-end: core/version detect, component inventory, VT-x string locate, every `mov ecx,0x3A` site with a write/lock/setup-read classification, and the A/B/C verdict |
| `tools/bios/award_item.py` | implements the 25-byte `ItemAward` from §6.1; `--item` proves the raw `_ITEM.BIN` is not a plain array, `--fseg` recovers `status`/`cmosIndex`/`cmosMask`/defaults from a POST/Fseg dump |

```
python tools/bios/award_se.py     200-1016.exe 530_1018.EXE --rom-dir OUT
python tools/bios/award_parts.py  OUT/713D1P53.rom -o MODS
python tools/bios/award_vtx.py    OUT/713D1P53.rom --json vtx.json
python tools/bios/award_item.py   --item MODS/40B5__ITEM.BIN --strings MODS/4029__EN_CODE.BIN
python tools/bios/award_item.py   --fseg fseg.bin --find "Virtualization Technology"
```

Working copies, decoded members and JSON dumps live under `tmp\bios\awd\` and are not
committed.  `awdbedit` was cloned (read-only reference) to `tmp\bios\awd\awdbedit` from
`https://codeberg.org/KOLANICH-mirrors/awdbedit` at commit
`8159a66a076dde22aff00278c0a0410979cdc424`; only its source was read, it was not built, and
it is GPL-2.0-or-later (see §6.1).

Nothing in this document is committed as firmware: the two ROMs and all 34 decoded members
stay in `tmp\`.
