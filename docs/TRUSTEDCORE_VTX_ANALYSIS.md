# Phoenix / TrustedCore: the fourth core (HP dv6000/dv9000 class)

**Status:** implemented as `VTX_CORE_PHOENIX_TRUSTEDCORE`, analysis version **5**.
The three measured HP images stop being `REFUSED_UNKNOWN_CORE`; they now return
**`REFUSED_TC_GATE_NOT_VM_CR`**, a named refusal that carries the structure it
decoded and the MSR the firmware's virtualization item actually writes.

The short version, before the evidence:

* the `.WPH` file is **a 1 MiB PhoenixBIOS 4.0 Release 6.1 flash image followed
  by the WinPhlash flasher's own PE payload** — not a header plus an image;
* the flash image has a **BCP module chain**: `BCPSEGMENT`/`BCPSYS`,
  `BCPSYS+0x77` names the first module, and each 27-byte header's `Prev` field
  links backwards to the previous one.  **34 modules, 21 of them LZINT**
  (LHA `-lh5-` with an 8 KiB dictionary pre-filled with spaces);
* the setup item is a **Phoenix TEMPLAT "code chain"**, not an AMI token and not
  an Award 25-byte record: the item title resolves through the `STRINGS` module's
  2-byte pointer table, and the item carries a 16-bit **NVRAM token**
  (`0x0120` on both measured builds);
* **the image never writes `VM_CR` (MSR `0xC0010114`)**.  Its `Virtualization
  Technology` item is consumed by code that writes **MSR `0xC0011000` bit 12**
  (the K7-era "microcode control" MSR; not an SVM control in the AMD K8/K10
  BKDGs).  Therefore the "HP sets `SVMDIS | LOCK`" claim is **not supported by
  these bytes**, and no `VM_CR`-derived CMOS bit can be honest for them.

---

## 0. Answers first

| question | answer |
|---|---|
| core | `Phoenix-TrustedCore` |
| container | `.WPH` = 1 MiB flash image + WinPhlash PE payload; image starts at 0 |
| compression | 21 × LZINT (`isPacked=5`, LHA `-lh5-`, 8 KiB space-filled dictionary), 13 × raw |
| setup item | Phoenix TEMPLAT 20-byte `Pick Field` code chain + STRINGS pointer table |
| item token | `0x0120` on both builds |
| does it write `VM_CR`? | **no** — zero occurrences of `mov ecx,0xC0010114` / `14 01 01 C0` |
| what does the item write? | `mov ecx,0xC0011000; rdmsr; bts eax,12; wrmsr` (B.01 decoded `0x1039…0x106E`) |
| verdict | `REFUSED_TC_GATE_NOT_VM_CR`, detail `token 0x0120 -> MSR 0xC0011000, not VM_CR 0xC0010114` |
| derived CMOS bit | none claimed (the gate is not `VM_CR`; the refusal is the result) |

---

## 1. The images and their hashes

The images were extracted earlier from HP SoftPaq **`sp48125.exe`**
(3 277 728 B, SHA-256
`FBCF3AF769FF4D35C919934035E845D109B928CB552C388873B79F82B0CF035A`), the
"WinFlash for HP Notebook System BIOS (for Notebooks with AMD Processors)"
package.  The package's own log file names the target families:

```
--- Log started: 07/03/07 15:58:50
Resource file  : ...\SWinFlash\PHLASHLC.DLL
App name       : Phoenix Secure WinFlash
```

and the HP package page lists **Compaq Presario V6000, HP Pavilion dv6000 and
HP Pavilion dv9000**.  The three measured files are:

| file | bytes | SHA-256 |
|---|---:|---|
| `30B7F43.WPH` | 1 109 666 | `2C5E82EB3A1C88A9C2C2499B6817CF1757339F8BA1003613AF9CCCE51E54E2B6` |
| `SWinFlash/BIOS.WPH` | 1 109 554 | `0ACACF07ECC75CA38F95E35FA0D37B3392BF00F27BA39E78279FA1F4C0BB52A1` |
| first 1 MiB of `30B7F43.WPH` | 1 048 576 | `2EC1D62F3E45A674B729CEE884786FE166C14BC8F442620B59838588F63BFF0F` |

All three hashes were re-computed from the files before the analysis; the
analyser never writes them (the corpus driver re-hashes every input, see §10).

The two WPHs are **different builds**, not duplicates: their first 1 MiB differ
in 645 224 bytes.  Their `BCPSYS` dates are **03/22/10 13:01:13** (`30B7F43`)
and **06/20/07 15:18:21** (`BIOS.WPH`), and their banners sit 0x21 bytes apart.

---

## 2. The container: `.WPH` is image + flasher

The first 1 MiB of both files is a complete Phoenix flash image: the reset
vector at file `0xFFFF0` is `E9 0F D7` (near jump to `F000:D702`, the
decompressor entry), the far jump is at `0xFFFF8` (`EA 75 D7 00 F0`), and the
`PhoenixBIOS 4.0 Release 6.1` banner is in the F-segment (`0xF6D38` /
`0xF6D17`).  Everything after `0x100000` is the **WinPhlash payload**:

* PE32+ images at `0x101000`, `0x104600`, `0x105BD0` ("This program cannot be
  run in DOS mode"), including `WINFLASH64`, `FLASHDXE`, `FlashPla`, `FlashChi`;
* PDB paths `f:\QUANTA\TT8\OEM.TWN\FLASH.DXE\x64\Release\platform.pdb` and
  `x:\PSI\SILICON\NVIDIA\MCP51\FLASH.DXE\x64\Release\chipset.pdb`;
* a 16-byte digest and a small trailer at the very end.

So the flash half is the file's **largest power-of-two prefix**, which is how
the analyser finds it (`TcLocate`): 1 MiB for both WPHs and the carved prefix.
No offset table in the WPH is needed, and the flasher's presence does not
change the image.

### 2.1 Inside the image

| range | what it is | evidence |
|---|---|---|
| `0x00000–0x0FFFF` | 64 KiB **8051 embedded-controller firmware** | `02 01 08` = `LJMP 0x0108`; `90 F4 00 E0 …` = `MOV DPTR,#0xF400; MOVX A,@DPTR` at `0x26`; 8051 code at `0x108` |
| `0x10000–0x1FFFF` | `RSA1` signature block, then `0xFF` | `52 53 41 31` at `0x10010`, `00 04 00 00 01 00 01 00` (0x400-byte key, exponent 1) |
| `0x20000–0xEFFFF` | BCP modules (compressed and raw) | the chain in §4 |
| `0xF0000–0xFFFFF` | F-segment: `X.00`, `B.00`, `G.00`, boot block | banner, `BCPSYS`, reset vector |
| `0xFA000–0xFFFFF` | uncompressed boot block | `0xFD702` decompressor entry, reset vector |

The 8051 block and the `RSA1` signature are **not** part of the x86 analysis;
the module chain starts in the F-segment and reaches down to `0x253DD`.

---

## 3. The BCP module chain

`BCPSEGMENT` is at `0xF8C9D` (`30B7F43`) / `0xF8C8D` (`BIOS.WPH`).  Ten bytes
after the name, the component table begins with `BCPDMI`, then `BCPQBT`,
`BCPSCN`, `BCPFWS`, `BCPSYS`, `BCPOST`, …  The block the analyser uses is
**`BCPSYS`** at `0xF8CFE` / `0xF8CEE`; `BCPSYS+0x77` is a dword
`0xFFFF9BA5`, i.e. the first module at **file `0xF9BA5`** in both builds.

Each module header is 27 bytes (`HeadLen = 0x1B`):

```
+0x00  dword  Prev      0xFFF00000 + previous module's file offset; 0 = end
+0x04  3     00 31 31   ("\0" "1" "1", what phnxdeco searches for)
+0x07  byte   ID_HI
+0x08  byte   ID_LO     A=ACPI B=BIOSCODE C=UPDATE D=DISPLAY E=SETUP
                        G=DECOMPCODE L=LOGO M=MISER Q/H/K=TCPA R=OPROM
                        S=STRINGS T=TEMPLATE U=USER X=ROMEXEC
+0x09  byte   HeadLen   0x1B
+0x0A  byte   isPacked   0 = raw, 5 = LZINT
+0x0B  word   Offset    (load address / evidence)
+0x0D  word   Segment
+0x0F  dword  ExpLen
+0x13  dword  PackedLen
+0x17  dword  Packed2
+0x1B         payload
```

The chain is a **backwards linked list**: `Prev` of `0xF9BA5` is `0xFFFF9B7D`,
whose module is `0xF9B7D`; the last module (`B.05` at `0x253DD`) has
`Prev = 0`.  The walk is bounded (64) and requires strictly decreasing offsets,
so a link into data is a named failure, not a loop.

Both builds carry the same **34 modules**:

```
G.0 U.1 A.1 *.0 B.0 X.0 D.0 E.0 L.0 L.2 X.1 S.0 T.0 C.0 R.0 R.1 R.3 L.1
R.2 R.4 U.0 M.0 Q.0 H.0 A.0 L.3 L.4 L.5 K.0 B.1 B.2 B.3 B.4 B.5
```

21 are `isPacked=5`, 13 are raw.  The two builds differ in size and offsets
(`X.00` is `0x76FE` vs `0x7714`; `S.00` is at `0xD42C2` vs `0xD4337`), which is
why every fact is carried as an offset, not a constant.

---

## 4. LZINT: LHA `-lh5-` with a space-filled dictionary

`isPacked=5` is LZINT: an LHA `-lh5-` stream (13-bit dictionary, `NC=510`,
`NP=14`, `NT=19`).  The packed payload repeats `ExpLen` as a dword and then
carries the stream:

```
payload+0  dword  ExpLen
payload+4  ...    LHA -lh5- stream, PackedLen-4 bytes
```

The one difference from the AMI decoder is the **initial dictionary**: the
Phoenix BIOS fills its 8 KiB ring with spaces (`memset(text, ' ', dicsiz)`), so
a match in the first 8 KiB may legitimately reach "before the start" and must
produce `0x20`, not `0x00`.  Without that fill, module `B.00` fails at output
byte 889 with a match offset of 7 168 — the exact signature of the difference.

The C decoder now has one `FillByte` parameter: the AMI/Award path passes `0`
(its measured behaviour, unchanged) and the TrustedCore path passes `0x20`.
All 21 LZINT modules of both builds decode; the raw modules copy `ExpLen`
bytes.  Decoded total is ~1.12 MB per image.

---

## 5. The setup item: a Phoenix TEMPLAT code chain

This is **not** the Award 25-byte `sysbiosMenuStruct` record and **not** an AMI
setup token.  It is the Phoenix `TEMPLAT` module's 20-byte `Pick Field` record:

```
00 14 c2 03 c4 03 67 3a 94 3a a0 3a ab 3a 20 01 94 04 96 04
│  │  │     │     └──────────────┬──────────────┘ │     └──┬──┘
│  │  │     │                    │                │        └ option string calls
│  │  │     │                    │                └ token = 0x0120
│  │  │     │                    └ jump table (4 words, the item's handlers)
│  │  │     └ description string call (0x03C4)
│  │  └ item string call (0x03C2)
│  └ length = 0x14 (20 bytes)
└ mode = 0x00 ("Pick Field")
```

The record is at decoded `T.00:0x0BAD` (`30B7F43`) / `0x0BA9` (`BIOS.WPH`).

### 5.1 STRINGS: a header and a 2-byte pointer table

`S.00` starts with `STRPACK-BIOS` and a **0x1C-byte header**.  A string call is a
**trimmed offset** (module offset − 0x1C) into a 2-byte pointer table; the
entry at that offset is the trimmed offset of the NUL-terminated text:

```
trimmed 0x3C2 -> 0x31C3  ->  full S.00:0x31DF  "Virtualization Technology"
trimmed 0x3C4 -> 0x31DD  ->  full S.00:0x31F9  "Hardware VT enables a\rprocessor…"
```

The title is present in four languages; the same two-byte tag `JH` precedes the
title in each, but it is not needed: the **English pointer entry** is what the
`TEMPLAT` record calls, and the analyser resolves the call through the table.
The option calls resolve to `Disabled` and `Enabled` (`0x0494`/`0x0496`).

The item is real and visible: `Presence = visible`, title id `0x03C2`, token
`0x0120`, options `0`/`1`.

### 5.2 The token is a 16-bit NVRAM token

It is not a CMOS index: `0x0120` is a token number in the setup engine's NVRAM
space (the same space `symcmos` prints as `(xxxx)`), and the engine maps it to
a CMOS byte/bit internally.  That mapping is **not** stated by this image in a
form the analyser decodes; the token is preserved as evidence, not projected
onto a CMOS index.  (This is exactly why a token-gated `VM_CR` writer would be
`REFUSED_TC_TOKEN_UNRESOLVED` rather than a guessed bit.)

---

## 6. The gate: no `VM_CR` write

The brief's premise was that HP sets `SVMDIS | LOCK`.  The bytes say otherwise
for these three images:

* **zero** occurrences of `mov ecx,0xC0010114` (5- or 6-byte encoding) and
  **zero** occurrences of the immediate `14 01 01 C0` in
  * all 34 decoded modules (raw and LZINT), and
  * the whole 1 MiB flash image;
* the only `MSR 0xC00101xx` in the image is absent too: no `C0010114`,
  no `C0010118` (SVM_KEY);
* the virtualization item's token *is* consumed, by `B.01` at decoded
  `0x1039` (module `0x428E5` on `30B7F43`; `0x42B71`/`0x0FC9` on `BIOS.WPH`):

```
0x1039  B8 20 01              mov  ax, 0x0120        ; the item's token
0x103C  9A 42 6B 00 F0        lcall F000:6B42        ; the setup engine's token read
0x1041  75 05                 jne  ...
0x1048  E8 ...                call 0x2B3E            ; CPUID.1 EAX (family)
0x104B  25 00 0E 00 00        test eax, 0x0E00
0x1051  74 1F                 je   ...
0x1053  66 60                 pushad
0x1055  66 BE 0F CB 0D 38     mov  esi, 0x380DCB0F
0x105B  66 BF 3A 20 5A 9C     mov  edi, 0x9C5A203A
0x1061  66 B9 00 10 01 C0     mov  ecx, 0xC0011000   ; *** not VM_CR ***
0x1067  0F 32                 rdmsr
0x1069  66 0F BA E8 0C        bts  eax, 12
0x106E  0F 30                 wrmsr
```

The write is additionally gated on a **model/stepping table** (`B.01` at
`0x36FD`/`0x3699`, entries such as `02 04 14 04`, `12 04 14 04`, …), which is
the shape of a CPU-feature enable, not an unconditional lock.  MSR `0xC0011000`
is named `AmdK7MicrocodeCtl` in VirtualBox's MSR table and is not listed as an
SVM control in the AMD K8 (26094) or AMD NPT Family 0Fh (32559) BKDGs; `VM_CR`
is `0xC0010114` and `EFER.SVME` is `0xC0000080` bit 12.

**Proved:** the image has a real `Virtualization Technology` setup item with
token `0x0120`, and the token's consumer writes `0xC0011000` bit 12.
**Proved:** the image has no `VM_CR` access.
**Inferred:** the item is HP's "enable virtualization" control for the CPUs in
the whitelist; the MSR is not documented as an SVM control, so its precise CPU
effect is not claimed here.

**Conclusion:** the "HP sets `SVMDIS | LOCK`" claim is **[unverified]** by this
firmware, and for these images it is **[not supported]**.  Any CMOS bit derived
from this item would be a plausible lie of exactly the Award `mov si,0x1246`
kind: the item exists, but it does not prove a `VM_CR` lock.

---

## 7. What the analyser does

`VTX_CORE_PHOENIX_TRUSTEDCORE` (version 5) is added as the fourth core.  It is
reached only after the AMI and Award routes decline; detection needs all of:

1. a `BCPSYS` block in the **top 64 KiB** of the flash image;
2. a `BCPSEGMENT` table and a `PhoenixBIOS 4.0` / `Phoenix FirstBIOS` banner in
   that top 64 KiB;
3. `BCPSYS+0x77` naming a plausible first BCP module (`Prev` high bits,
   `HeadLen`, `ExpLen`, `PackedLen` inside the image).

The analysis then:

* walks the whole `Prev` chain (bounded to 64, strictly decreasing);
* decodes every module (raw copy or LZINT with the space-filled dictionary);
* scans every decoded module, and the raw image, for a literal `VM_CR` access;
* resolves the `STRINGS` title through the pointer table, then the `TEMPLAT`
  record and its token;
* finds the `mov ax,<token>; lcall …; mov ecx,<msr>; …; wrmsr` consumer;
* returns one of the named outcomes below.

### 7.1 Refusals, and why each is specific

| reason | meaning |
|---|---|
| `REFUSED_TC_NOT_PHOENIX` | no `BCPSYS`/`BCPSEGMENT`/Phoenix banner in the top 64 KiB |
| `REFUSED_TC_NO_CHAIN` | `BCPSYS+0x77` names no walkable, strictly decreasing chain |
| `REFUSED_TC_BAD_MODULE` | a header or payload is outside the image |
| `REFUSED_TC_COMPRESSION` | a module declares a codec this module does not decode |
| `REFUSED_TC_LZINT_FAILED` | an `isPacked=5` module is not a decodable LZINT stream |
| `REFUSED_TC_NO_ITEM` | no `TEMPLAT` title resolves to a virtualization string |
| `REFUSED_TC_ITEM_NO_CONSUMER` | the item's token is never read by a `mov ax,<token>; lcall` site |
| `REFUSED_TC_GATE_NOT_VM_CR` | the token's consumer writes an MSR other than `0xC0010114` |
| `REFUSED_TC_GATE_SHAPE` | a literal `VM_CR` access exists but no setup-token consumer writes it |
| `REFUSED_TC_TOKEN_UNRESOLVED` | a token-gated `VM_CR` writer exists, but the image states no token→CMOS map |

The three measured images return `REFUSED_TC_GATE_NOT_VM_CR` with
`reason_detail`:

```
token 0x0120 -> MSR 0xC0011000, not VM_CR 0xC0010114
```

On `30B7F43.WPH` the evidence fields are:

```
tc_image_size=1048576
tc_bcpsys_offset=1019134          (0xF8CFE)
tc_module_count=34
tc_modules_decoded=34
tc_lzint_modules=21
tc_string_module_offset=869058    (0xD42C2, S.00)
tc_template_module_offset=856261  (0xD10C5, T.00)
tc_item_template_offset=2989      (0xBAD)
tc_item_string_call=962           (0x3C2)
tc_item_title_offset=12767        (0x31DF)
tc_item_token=0x0120
tc_item_option_enabled=1174       (0x496, "Enabled")
tc_consumer_module_offset=272613  (0x428E5, B.01)
tc_consumer_site=4153             (0x1039)
tc_gate_msr=0xC0011000
tc_vmcr_writer_found=0
```

`BIOS.WPH` and the 1 MiB prefix return the same core and reason with their own
offsets (`BCPSYS` `0xF8CEE`, `S.00` `0xD4337`, `T.00` `0xD115E`, item `0xBA9`,
title `0x31D9`, consumer `0x0FC9`).

---

## 8. Fixtures and CI

Seven synthetic fixtures (never a real ROM; generated by
`tools/bios/mk_vtx_fixture.py`):

| fixture | what it proves | expected |
|---|---|---|
| `tc_ok.rom` | the measured HP shape: BCP chain, LZINT module, `Virtualization Technology` title, token `0x0120`, consumer writes `0xC0011000` | `REFUSED_TC_GATE_NOT_VM_CR` |
| `tc_vmcr.rom` | the negative control: the same item, consumer writes `0xC0010114` | `REFUSED_TC_TOKEN_UNRESOLVED` (writer found, no CMOS map) |
| `tc_no_item.rom` | a BCP chain with no virtualization title | `REFUSED_TC_NO_ITEM` |
| `tc_no_consumer.rom` | title and token, but no `mov ax,<token>` | `REFUSED_TC_ITEM_NO_CONSUMER` |
| `tc_bad_chain.rom` | first module `Prev` points upwards | `REFUSED_TC_NO_CHAIN` |
| `tc_bad_lzint.rom` | `isPacked=5` with a corrupt stream | `REFUSED_TC_LZINT_FAILED` |
| `tc_no_bcpsys.rom` | a Phoenix banner without `BCPSYS` | still `REFUSED_UNKNOWN_CORE` (negative control for detection) |

Every fixture is a 1 MiB image with the banner, `BCPSEGMENT`/`BCPSYS` and a
three-module chain at the measured offsets; the `B` module is LZINT in the
positive cases, so the space-filled dictionary is exercised by the gate path
itself.  `tc_ok` is also run through `scan` to prove one 1 MiB
`Phoenix-TrustedCore` region, not a smaller size class.

**CI matrix: 928 checks, 0 failures** (`python tools/bios/test_vtx_analyser.py`;
885 before this change, +43 for the TrustedCore cases).  The 115 read-path
checks are unchanged.  No ROM is committed; the fixtures are generated into the
test's temporary directory.

---

## 9. The Intel control

The 1287-image archive (`tmp/bios_all`, 1288 firmware cores) was re-run with the
same driver and compared field by field against the round-10 result:

```
python tools/bios/corpus_vtx_analyse.py \
    --manifest tmp/fc/manifest_all.json \
    --out tmp/fc/results_tc.json --markdown tmp/fc/results_tc.md --timeout 60
```

The baseline is the same commit's analyser before this change
(`243ddec`, version 4): `tmp/fc/results_v4.json`.  The version-5 run is
`tmp/fc/results_tc.json`.  Comparing all 1288 cores by row/core index:

* **1287 images / 1288 cores / 1229 answers (95.4%) / 59 refusals** — the same
  counts and the same six refusal reasons as version 4;
* **0 differences across every common field** — core, target, bank, index, bit,
  mask, token, checksum kind/window/coverage, map verdict/claims, presence,
  provenance, refusal and every evidence record (offset, value and wording);
* the only new keys are 19 `tc_*` fields, and on every Intel core they are
  their zero/default values (verified: 0 non-zero `tc_*` fields out of 1288);
* the only common key that moved is `version` 4 → 5.

The added detection is a `BCPSYS` scan that no AMI/Award image contains a valid
chain for, so no Intel image is reclassified; `tc_no_bcpsys.rom` pins that
negative.  Each driver run re-hashes every input before and after its own
analysis, and all 1287 `rom_unchanged` flags are true.

The detailed tables are `tmp/fc/results_v4.md` and `tmp/fc/results_tc.md`
(local, not committed).

---

## 10. Generalises beyond HP? What is structural, what is OEM-specific

**Structural (implemented, not fitted to one OEM):**

* the `.WPH` image/flasher split (largest power-of-two prefix);
* the `BCPSEGMENT` → `BCPSYS+0x77` → `Prev` chain and the 27-byte header;
* LZINT `isPacked=5` with the space-filled dictionary;
* the `STRPACK-BIOS` 0x1C header and the 2-byte string pointer table;
* the `TEMPLAT` code chain (`[mode][len][title][desc][jumps][token][options]`);
* the consumer shape (`mov ax,<token>; lcall …; mov ecx,<msr>; …; wrmsr`).

These were exercised on **two independent builds** (`30B7F43`, `BIOS.WPH`) with
different dates, sizes and offsets, plus the carved 1 MiB prefix.  A different
TrustedCore OEM image would go through the same parser and the same named
refusals; it is not hard-coded to `0x0120`, `0xC0011000` or these offsets.

**OEM-specific (not generalised):**

* **the gate result.**  The item is HP's (`Virtualization Technology`, token
  `0x0120`) and the MSR its consumer writes is `0xC0011000`.  Another vendor's
  TrustedCore image could write `VM_CR`, or nothing; the analyser classifies
  what it finds, but it does not claim HP's MSR is an AMD-V control.
* **the token→CMOS map.**  The analyser does not decode the setup engine's
  NVRAM token table, so even a `VM_CR`-writing TrustedCore image returns
  `REFUSED_TC_TOKEN_UNRESOLVED` rather than a CMOS bit.  That is a named gap,
  not a guess, and it is the next structural piece needed for a full
  TrustedCore answer.

**Not claimed:** that the `Virtualization Technology` menu item was flipped on
hardware; that MSR `0xC0011000` bit 12 is called "SVM enable" by AMD (it is not
in the K8/K10 BKDGs); or that any HP build outside these two writes the same
MSR.

---

## 11. Reproduction

```
# the real images (not committed; from sp48125.exe)
tmp\amd\sp48125\30B7F43.WPH            2C5E82EB…E54E2B6
tmp\amd\sp48125\SWinFlash\BIOS.WPH     0ACACF07…C0BB52A1

# the analyser
vtx_analyse analyse tmp\amd\sp48125\30B7F43.WPH
vtx_analyse scan    tmp\amd\sp48125\30B7F43.WPH

# the CI matrix
python tools/bios/test_vtx_analyser.py        # 928 checks, 0 failures

# the Intel control
python tools/bios/corpus_vtx_analyse.py --manifest tmp/fc/manifest_all.json \
    --out tmp/fc/results_tc.json --timeout 60
```

The analyser is read-only: every driver hashes each image before and after its
own analysis and fails if it changes.  No ROM, decoded module or WPH is
committed.

---

## 12. Artefacts and labels

| fact | label |
|---|---|
| the file is image + WinPhlash PE payload | **proved** (reset vector, banner, PE headers, PDB paths) |
| the 34-module chain and 21 LZINT modules | **proved** (chain walk, byte-identical two-decoder decode) |
| the `TEMPLAT` 20-byte item and token `0x0120` | **proved** (record bytes, string pointer table) |
| the token's consumer writes `0xC0011000` bit 12 | **proved** (`B.01` disassembly, both builds) |
| no `VM_CR` write in the image | **proved** (zero literal occurrences in decoded modules and raw image; no `C0010114`/`C0010118`) |
| the item is HP's virtualization enable | **inferred** (title + token consumer + CPU model whitelist) |
| the MSR's exact CPU effect | **unproven** (undocumented in the K8/K10 BKDGs) |
| the item→CMOS bit | **not claimed** (the token table is not decoded) |
