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
| Its attribute byte / CMOS bit | **NOT located.** Section 6 says exactly what was searched and why nothing is claimed. This is the one deliverable the samples did **not** yield. |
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

The length-prefixed record at `0x1E060` in the `0x5000` component is exactly the structure
`awdbedit`'s `biosGetVersion()` reads (it looks at `+0x1E060` of component `0x5000` and
scans for `v4.51PG` / `v6.00PG` / `v6.0`).  That is a second, independent path to the same
verdict, and it is the reason the version is a **string in a decoded component**, not a
guess from the file name.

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
location, and the `0x2E/0x2F` checksum over `0x10–0x2D`.  **I did not establish any of the
three, and I am not going to manufacture them.**  Here is exactly what was tried and what
the evidence does and does not support.

**(a) No classic item table with attribute bytes was located.**  The 6.00PG setup data is
split across modules (`_EN_CODE.BIN` strings, `_ITEM.BIN`, `EXTFGRP.BIN`, `awardext.rom`
code) rather than concentrated in the single 4.51PG-style item table that `modbin` edits.
`_ITEM.BIN` is 7,840 bytes and *looks* structured: the first records show a 25-byte
regularity with an index byte running `00, 01, 02, 03` at `0x12, 0x2B, 0x44, 0x5D`, and the
early records carry one-hot values (`0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0080`) that
look exactly like a CMOS bit allocation.  **It does not survive a census.**  Testing the
stride across the whole file, `_ITEM.BIN[0x12 + 25k] == k & 0xFF` holds for only **7 of 312**
records; the candidate mask field at body offset 13 is one-hot in only **34/312** records;
and the field at body offset 12 takes 25 distinct values.  So the 25-byte regularity is a
local property of a few leading records, not the file's record structure, and the
"bit-allocation" reading is an artefact of looking at those few.  Reporting a bit from that
layout would be numerology, so none is reported.

**(b) The strings are not referenced by raw offset from outside `_EN_CODE.BIN`.**  The u16
`0x3FD3` (the VT-x string's offset in `713D1P53`) occurs **exactly once** in that image's 18
decoded components: at `_EN_CODE.BIN + 0x4254`, inside its own block table.  It does not
occur at all in `713D1S50`, whose VT-x string is at `0x4043` instead — which is itself the
point: the offset moved between two builds of the same board, so nothing outside the string
module could have held it as a constant.  The setup engine therefore resolves strings
through indices, not pointers, and there is no direct `string → item record` edge to follow
statically without first decoding the index scheme.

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

**(d) The `0x2E/0x2F` CMOS checksum was not found.**  Immediate-compare searches for
`cmp al,0x2e` / `cmp al,0x2f` / `cmp dh,0x2e` / `cmp dh,0x2d` across all decoded components
produced only unrelated hits — `cmp al,0x2f` at `0x7A1` and `0xC4E` of the `0x5000` module
are a slot/length comparison and a PCI-ish identifier test, and neither is preceded by a
`0x10–0x2D` read loop.  A loop that reads CMOS `0x10..0x2D` through ports `0x70/0x71` and
accumulates into `0x2E/0x2F` was **not** located.  Absence of a hit is not proof of absence —
the loop may be table-driven or live in a module that is not in the component table — so the
statement is "not found", not "not present".

**What would settle (a)–(d), in order of cost:** (1) run the setup engine in an emulator
with an INT/port trace and watch which `DS:0x0367+n` byte changes when the item is toggled
— that yields the index directly, and then the bit; (2) obtain a `modbin`-era 6.00PG item
layout description for this OEM build; (3) diff a BIOS build where the item is known to be
visible against one where it is hidden and diff `_ITEM.BIN`/`EXTFGRP.BIN` — but these two
samples are *both* hidden, which is exactly why they cannot answer it.

**On `awdbedit`:** the tool is usable as *documentation* (`awdbedit/bios.cpp`
`biosOpenFile()` and `awdbedit/lzh.h` gave the member/header/layout rules used in §4, and
`biosGetVersion()` gave the `0x1E060` rule in §3) but not as an *editor* for this job:

* it is a **Win32 GUI** application (dialog templates, `CreateDialog`, `HWND`, plugin DLLs);
  there is no CLI;
* `biosOpenFile()` rejects any image whose size is `> 1024*1024` — these are 2 MiB images;
* it has **no setup-item editor**.  Its plugins are `awdbe_builtins` (EPA / fullscreen logo)
  and `awdbe_wavedit` (startup WAVE sounds); it edits LZH *components*, not setup
  attributes.  So the assignment's "awdbedit/modbin can flip it" is only true of `modbin`,
  not of `awdbedit`.

Per the assignment's own instruction, the analysis was done with Python + `capstone`
instead of fighting a GUI build.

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
  found (§6).  A method that cannot produce them on its two calibration samples has not
  earned the right to claim it works "across the era".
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

```
python tools/bios/award_se.py     200-1016.exe 530_1018.EXE --rom-dir OUT
python tools/bios/award_parts.py  OUT/713D1P53.rom -o MODS
python tools/bios/award_vtx.py    OUT/713D1P53.rom --json vtx.json
```

Working copies, decoded members and JSON dumps live under `tmp\bios\awd\` and are not
committed.  `awdbedit` was cloned (read-only reference) to `tmp\bios\awd\awdbedit` from
`https://codeberg.org/KOLANICH-mirrors/awdbedit`; only its source was read, it was not
built.

Nothing in this document is committed as firmware: the two ROMs and all 34 decoded members
stay in `tmp\`.
