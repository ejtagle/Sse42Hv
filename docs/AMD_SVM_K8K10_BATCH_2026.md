# AMD SVM on a K8/K10 batch: 33 packages, 34 ROMs, and the two parser gaps closed

**Outcome: 16 of the 34 ROMs answer after the two gap fixes (§0.1).**  The first run's 9 answers and 25 refusals are the counterfactual that motivated the fixes; the "operand drift" of §4.2-4.3 is record-offset drift (the item-table is re-laid-out between releases), not a changing bit (§9.1).

**Status:** branch **`bios/amd-v-enable`**, analyser result version 4.  Every
input was copied to `tmp/amd_batch/inputs/` and read only; every extracted ROM
was hashed before and after its analysis, in both runs.  No ROM, archive or
decoded image is committed: this file carries sizes and SHA-256 only.

**Labels:** **[proved]** — the committed analyser's output on the named, hashed
image.  **[derived]** — a field the analyser prints.  **[inferred]** — the best
reading of bytes not yet run through the analyser.  **[applied]** — a gap that
the current analyser closes, with the re-run and the fixtures that prove it
(§0.1, §4.6).  Each applied section keeps the byte evidence that motivated the
fix next to what the analyser now does with it.

---

## 0. Answers first

| question | answer (first run) |
|---|---|
| How many inputs? | **33**, not 35: the brief lists 9 ALiveNF6G and 11 MA78GM revisions, but `C:\Users\ejtagle\Downloads` holds **8** and **10**.  No file matching the missing names exists (case-insensitive scan of the whole directory). |
| How many ROMs? | **34**: the P965 package carries a Biostar `ORIG`/`771` pair, so one zip yields two ROMs.  All 34 extracted; 0 extraction failures. |
| Which extraction shapes? | 15 ASRock AMI ROMs (8 bare inside the zip, 7 inside an AMI UCP `@UAF` container in a DOS self-extractor), **17 Gigabyte PE + appended 7z**, 2 Biostar Award ROMs in a zip.  The documented `$_BIN_FILE_$` Award/Phoenix shape is **absent from all 17 Gigabyte files**; a different shape was handled explicitly (§2). |
| Verdicts | **9 answers** (7 x ASRock 880GM-LE, 2 x Biostar P965) and **25 refusals** (8 x ALiveNF6G-DVI, 17 x Gigabyte). |
| The one AMD answer | 880GM-LE, all 7 revisions: **standard CMOS `0x4D`, bit 1, mask `0x0002`**, `VM_CR = 0x18` on the disabled path and `0x08` on the enabled path, checksum **covered** by the AMI `0x3E/0x3F` loop.  Identical gate and writer bytes on all seven. |
| Revision consistency | 880GM-LE: **complete agreement** (§4.1).  Gigabyte: **operand drift on every revision and a gate-shape change** (§4.2-4.3); ALive: the CPUID test and the item title appear at 1.60 (§4.4). |
| Refusals that look like our gap | **Two**, both named with bytes: the ALive `NO_GATE` identity gate (§5.1) and the Award scanner's raw-only VM_CR search plus the Intel-spelled item title (§5.2).  Both are **closed** in the re-run (§0.1, §4.6). |
| Intel control | **No regression.** 1287 images / 1288 cores / 1229 answers before and after; **0** summary-field and **0** common-value differences; the 13 new AMD fields are the only additions vs the version-3 baseline (§6). |

### 0.1 After the two fixes: 7 more answers, 17 refusals renamed

The same 34 ROMs, the same instructions (`analyse`, no F-segment), the same
SHA-256 before and after; **no ROM changed** (all 34 hashed in both runs).

| | first run | re-run (gap fixes) |
|---|---:|---:|
| rows | 34 | 34 |
| **answers** | **9** | **16** |
| `REFUSED_AMI_NO_WRITER` | 8 | 1 |
| `REFUSED_AWARD_NEEDS_FSEG` | 17 | 0 |
| `REFUSED_AMD_GATE_SHAPE` | 0 | 17 |
| answer set | 880GM-LE x7, P965 x2 | 880GM-LE x7, P965 x2, **ALiveNF6G-DVI x7** |

* **ALiveNF6G-DVI 1.60-2.20 (7 ROMs) now answer `NO_GATE`** — `Target =
  AMD_SVM`, `Refused = FALSE`, `SvmNoGate = TRUE`, **no CMOS bit**
  (`bank=none`, `mask=0x0000`), `VM_CR` never written.  Identity comes from the
  decoded `0x21` title `Secure Virtual Machine` (2.20: part payload at ROM
  `194340`, decoded `+0x301A`), not from `AuthenticAMD`, which these images do
  not carry.  1.40 is unchanged: it has neither the title nor the CPUID test.
* **Gigabyte (17 ROMs) moved from `REFUSED_AWARD_NEEDS_FSEG` to
  `REFUSED_AMD_GATE_SHAPE`.**  The writer is now found where it lives (the
  decoded `0x5000` member) and the refusal names the real remaining gap: the
  gate operand is `mov si,0x1246` (F4; `BE imm16; call <setup reader>`), a shape
  the gate reader does not decode, so **no CMOS bit is claimed**.  Two writers
  on the UD4P and on F1/F2/F8/F10/F11/F12b (`0x08`/`0x18`), one on
  F3/F4/F5/F7 (`0x18`) — the shapes in §4.2-4.3, now attributed to the member.
* **880GM-LE x7 and P965 x2 are byte-identical** to their first-run rows:
  same bit, mask, `VM_CR`, checksum, coverage and writer sites.

The fixture matrix grew by the two rules' positives and negatives: **856
checks, 0 failures**, LH5 differential **123 parts** (was 791 / 111).

---

## 1. Inputs, and what they actually are

| board | inputs | archive | what is inside |
|---|---:|---|---|
| ASRock 880GM-LE | 7 | `.zip` | one DOS `.EXE` each; ROM in an AMI UCP `@UAF`/`@ROM` module |
| ASRock ALiveNF6G-DVI | 8 | `.zip` | a bare 512 KiB AMI ROM (`ALiveN6...`) plus `ASRflash.exe` |
| Gigabyte GA-MA790XT-UD4P | 7 | `.exe` | Win32 PE with a 7z archive appended at the end of `.rsrc` |
| Gigabyte GA-MA78GM-S2H | 10 | `.exe` | same PE + 7z shape |
| Biostar P965 775 Ver. 5.x | 1 | `.zip` | `ORIG/` and `771/` copies of a 512 KiB Award ROM |
| **total** | **33** | | **34 ROMs** |

All 33 inputs were copied byte-for-byte to `tmp/amd_batch/inputs/`; SHA-256 of
the copy and of the file in `Downloads` were compared before and after the run
and every pair is equal (`extract_report.json.input_recheck`).  No input was
written by any tool.

**Files that are not quite what the brief says**

* the counts, above: 33, not 35.  The brief's ALive list names 9 revisions but
  supplies 8; the MA78GM list names 11 but supplies 10;
* `P965_775_Ver._5.x (1).zip` is a **Biostar** board (`P965 775 Ver. 5.x`), and
  both of its ROMs are already entries in the 1287-image Intel corpus
  (`biostar/P965_775_Ver._5.x/...`).  It is a legitimate Intel control, but not
  an independent one;
* in the 880GM-LE set, **1.50 is a different wrapper** (plain MZ, not PMW1) and
  its UCP identifies flash-utility version 3 rather than 2.  Its ROM still says
  `880GM-LE BIOS P1.50`, so it is the claimed revision (§2.1);
* the ALive file for 1.40 is named `ALiveN61.40` and the 880GM EXE is
  `88GMLE10.EXE` for 1.00 but `880GMLE1.60.EXE` for 1.60 — file names are not
  the revision authority; the in-ROM BIOS ID is (§2.2).

### 1.1 Identity check inside each ROM

The AMI ROMs carry their board and revision in the decoded SLAB:

```
880GM-LE 1.00   "880GM-LE BIOS P1.00"        ...
880GM-LE 1.70   "880GM-LE BIOS P1.70"
ALiveNF6G 1.40  "ALiveNF6G-DVI BIOS P1.40"
ALiveNF6G 2.20  "ALiveNF6G-DVI BIOS P2.20"
```

The Gigabyte ROMs carry their 7z member name (`M79XTUD4.F4`, `MA78GS2H.F12b`)
and the Biostar ROMs carry `P965A917`; all match the input they came from.

---

## 2. Extraction

### 2.1 ASRock 880GM-LE: zip -> DOS EXE -> AMI UCP -> EFI decompression

The zip holds one DOS flash EXE.  Six of seven are **PMW1** (PMODE/W 1.33,
`e_lfanew` -> `PMW1`, two objects); **1.50 is a plain MZ DOS self-extractor**
(no PE/PMW1 image at `e_lfanew`).  The wrapper does not matter, because the ROM
is in the same container in both:

```
last @UAF module, ending exactly at EOF
  module header: tag[4], size u32, checksum u16, unk, unk, reserved[4]
  sub-modules: @UII (utility info), @CMD, @ROM
  @ROM: CompressSize/OriginalSize, then an EFI 1.1 compressed section
        8-byte {compressed size, original size} header + stream
```

`TianoCompress -d <section> -o <rom> --uefi` (EDK2 BaseTools, the same tool
BIOSUtilities' `AMI_UCP_Extract` uses) inflates the 1 MiB image.  In every one
of these packages the declared compressed size runs **6 bytes past** the module
end; the documented tolerant zero-pad was applied (the exact tolerance
BIOSUtilities implements).  Result:

```
880GM-LE 1.00: @ROM comp 721,774  orig 1,048,576 -> 1,048,576 bytes
               reset vector EA AA FF 00 F0, AMIBIOSC x2
```

All seven produced 1 MiB images with an `AMIBIOSC` ABC header, the AMI95 part
chain (14 parts) and the expected `880GM-LE BIOS P1.xx` string.  The 7z/zip CRCs
were checked with `zipfile.testzip()`: no archive failed.

### 2.2 ASRock ALiveNF6G-DVI: bare ROM in the zip

Each zip carries a 512 KiB image (e.g. `ALiveN61.40`) plus `ASRflash.exe`; the
image is copied and structurally checked (`AMIBIOSC`, 14 parts, reset vector,
`ALiveNF6G-DVI BIOS P1.xx`).

### 2.3 Gigabyte: PE + appended 7z (not the `$_BIN_FILE_$` shape)

The established Award/Phoenix method was tried first on all 17 files:
`award_se.py` found **no `$_BIN_FILE_$` candidate with a valid zlib header** in
any of them.  The actual shape is:

```
Win32 PE, sections end at 0x20400 or 0x22400
7z signature 37 7A BC AF 27 1C at that offset, archive runs to EOF
entries: autoexec.bat (20-21 B), <board>.<rev> (1,048,576 B), FLASHSPI.EXE
```

`py7zr` extracted each archive; the 1 MiB ROM has the Award reset vector
`EA 5B E0 00 F0`, `*MRB*` at EOF-11, `Award`/`Phoenix` banners and 25 `-lh5-`
members.  This is a **different self-extractor shape**, handled explicitly;
nothing about the `$_BIN_FILE_$` layout was assumed.

### 2.4 Biostar P965: the ORIG/771 pair

Both files are 512 KiB Award ROMs; `ORIG` and `771` differ (different SHA-256),
and both are already in the Intel corpus.  They are run as the Intel reference
control separately (§6) and appear in the per-board table.

---

## 3. Per-board results (analyser v4, no F-segment)

| board | rev | core | verdict | CMOS byte/bit (mask) | `VM_CR` expected / other | checksum |
|---|---|---|---|---|---|---|
| 880GM-LE | 1.00 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDA |
| 880GM-LE | 1.10 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDA |
| 880GM-LE | 1.20 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDF |
| 880GM-LE | 1.40 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDF |
| 880GM-LE | 1.50 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDF |
| 880GM-LE | 1.60 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDF |
| 880GM-LE | 1.70 | AMI95 | **ANSWER** | standard 0x4D/1 (0x0002) | 0x18 / 0x08 | AMI 0x3E/0x3F, covered 0x37-0xDF |
| ALiveNF6G-DVI | 1.40 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 1.60 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 1.70 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 1.80 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 1.90 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 2.00 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 2.10 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| ALiveNF6G-DVI | 2.20 | AMI95 | REFUSED `REFUSED_AMI_NO_WRITER` | - | - | - |
| GA-MA790XT-UD4P | F4 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F4i | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F5 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F6 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F7 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F8 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA790XT-UD4P | F9b | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F1 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F10 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F11 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F12b | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F2 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F3 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F4 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F5 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F7 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| GA-MA78GM-S2H | F8 | Phoenix-Award 6.00PG | REFUSED `REFUSED_AWARD_NEEDS_FSEG` | - | - | - |
| P965_775 | ORIG | Phoenix-Award 6.00PG | **ANSWER** | standard 0x44/4 (0x0010) | - | Award CMOS loop, covered 0x44-0x7C |
| P965_775 | 771 | Phoenix-Award 6.00PG | **ANSWER** | standard 0x44/4 (0x0010) | - | Award CMOS loop, covered 0x44-0x7C |

**Reading the table.**  `ANSWER` is the analyser's own verdict; `REFUSED` names
the static refusal code.  `VM_CR expected / other` is
`SvmCrValueExpected / SvmCrValueOther`; the "other" path exists only when the
writer has two paths.  `checksum` is the located kind and whether the derived
gate byte is inside its window.  The two P965 rows are Award (Intel) answers,
not AMD.

The 880GM answer is identical in every derived field to the ASUS
M3A32-MVP Deluxe answer in `AMD_SVM_ROM_ANALYSIS.md` (§4.1): **standard CMOS
`0x4D`, bit 1, `0x0002`, `0x18`/`0x08`, covered by `0x3E/0x3F`** — but this
image's title is `Secure Virtual Machine` (22 characters), not
`Secure Virtual Machine Mode` (27), and its gate is the inline shape, not
M3A32's `mov ax` call gate.

---

## 4. Revision consistency, board by board

§4.1-4.5 are the first-run measurements, kept as the byte evidence
the two fixes were derived from.  §4.6 is the re-run after those fixes, and the
only places where the verdicts below changed.

### 4.1 ASRock 880GM-LE: agreement, byte-identical gate

| rev | gate site | writer site | bank/byte/bit | mask | `VM_CR` | checksum window | map |
|---|---|---|---|---|---|---|---|
| 1.00 | 995076 | 995088 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDA | free (108 claims) |
| 1.10 | 995076 | 995088 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDA | free (106 claims) |
| 1.20 | 995145 | 995157 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDF | free (106 claims) |
| 1.40 | 995204 | 995216 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDF | free (106 claims) |
| 1.50 | 995972 | 995984 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDF | free (106 claims) |
| 1.60 | 995972 | 995984 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDF | free (106 claims) |
| 1.70 | 995988 | 996000 | standard 0x4D/1 | 0x0002 | 0x18 | 0x37-0xDF | free (106 claims) |

The gate and writer **bytes are identical on all seven revisions**; only their
file offsets move (all seven ROMs are 1 MiB; between 1.00/1.10 and 1.20 the
build shifted the site by 69 bytes, and between 1.40 and 1.50 by 768).  The byte
sequence is the M3A32 inline shape:

```
66 b8 01 00 00 80        mov eax,80000001h
0f a2                    cpuid
0f ba e1 02              bt  ecx,2          ; SVM capable?
73 2c                    jae done
b0 4d                    mov al,4Dh        ; CMOS 0x4D
e6 70 e4 71              out 70h / in 71h
0f ba e0 01              bt  ax,1
73 0e                    jae disable
... btr eax,4 / bts eax,3 / wrmsr   -> VM_CR = 0x08 (enabled)
... bts eax,4 / bts eax,3 / wrmsr   -> VM_CR = 0x18 (disabled)
```

**Two derived-metadata drifts, no answer drift:** the AMI checksum window end
moves `0xDA -> 0xDF` at 1.20 (`coverage_end 218 -> 223`), and the item-map claim
count moves 108 -> 106 at 1.10 and stays there.  The bit, mask, bank, `VM_CR`
values, gate source (`cmos-inline`) and gate value (0) do not move.  That is
**corroboration**, not a transfer: seven independent revisions derive the same
bit from the same bytes.

### 4.2 Gigabyte GA-MA790XT-UD4P: the writer is there, the scanner does not look

All seven revisions refuse `REFUSED_AWARD_NEEDS_FSEG`, and the analyser's AMD
fields are all zero.  That is **not** because the image has no SVM code.  The
raw 1 MiB image has **0** `mov ecx,0C0010114h` bytes; the decoded `0x5000`
System BIOS member (`M79XTUD4.BIN`, 131,072 bytes, `-lh5-`) has **2**.  The
Award AMD scanner only searches the raw image, so it sees nothing.  The member
offsets and operands below are **[inferred]**: they come from decoding the
`0x5000` member with the committed Python decoders (`award_parts.py` +
`lh5.py`), not from the analyser.

| rev | writer sites (member offsets) | gate operand | shape |
|---|---|---|---|
| F4 | 2 (`0x44EA`, `0x451E`) | `mov si,0x1246` | clear -> 0x18; set -> 0x08 |
| F4i | 2 (`0x45BA`, `0x45DF`) | `mov si,0x11C9` | same |
| F5 | 2 (`0x45EA`, `0x460F`) | `mov si,0x11CD` | same |
| F6 | 2 (`0x45EA`, `0x460F`) | `mov si,0x11CD` | same |
| F7 | 2 (`0x45EA`, `0x460F`) | `mov si,0x11E1` | same |
| F8 | 2 (`0x4571`, `0x4596`) | `mov si,0x1163` | same |
| F9b | 2 (`0x4571`, `0x4596`) | `mov si,0x1163` | same |

The operand is not stable across revisions: `0x1246 -> 0x11C9 -> 0x11CD ->
0x11E1 -> 0x1163`.  It is a 16-bit setup operand — §9.1 decodes it as the byte
offset of the 25-byte `sysbiosMenuStruct` record for the AMD item inside the
image's own F-segment item table (neither a plain `(mask<<8)|index` pair —
`0x12/0x46` and `0x46/0x12` both have multi-bit masks — nor the AMI token
arithmetic).  The table is re-laid-out between releases, so **the value the
gate reads changes between releases**, and a bit derived from one revision must
not be transferred to another.  The same routine shape (two `VM_CR` writes,
`btr`/`bts` on bits 4 and 3) is present in all seven.

### 4.3 Gigabyte GA-MA78GM-S2H: operand drift and a gate-shape change

*[inferred]* — same decoded-member evidence as §4.2.

| rev | member | writer sites | gate operand | shape |
|---|---|---|---|---|
| F1 | `MA78GS2H.BIN` | 2 | `0x155F / 0x155F` | 2: enable 0x08 / disable 0x18 |
| F2 | `MA78GS2H.BIN` | 2 | `0x157F / 0x157F` | 2: enable 0x08 / disable 0x18 |
| F3 | `ma78gs2h.BIN` | 1 | `0x163F` | 1: disable 0x18 only; enable path leaves VM_CR alone |
| F4 | `MA78GS2H.BIN` | 1 | `0x15D8` | 1: disable 0x18 only; enable path leaves VM_CR alone |
| F5 | `ma78gs2h.BIN` | 1 | `0x15E6` | 1: disable 0x18 only; enable path leaves VM_CR alone |
| F7 | `MA78GS2H.BIN` | 1 | `0x163D` | 1: disable 0x18 only; enable path leaves VM_CR alone |
| F8 | `MA78GS2H.BIN` | 2 | `0x145A / 0x145A` | 2: enable 0x08 / disable 0x18 |
| F10 | `MA78GS2H.BIN` | 2 | `0x12FD / 0x12FD` | 2: enable 0x08 / disable 0x18 |
| F11 | `MA78GS2H.BIN` | 2 | `0x12FD / 0x12FD` | 2: enable 0x08 / disable 0x18 |
| F12b | `MA78GS2H.BIN` | 2 | `0x12E9 / 0x12E9` | 2: enable 0x08 / disable 0x18 |

The ten revisions split into two shapes:

* **two writers** (F1, F2, F8, F10, F11, F12b): enable path `btr4 / bts3`
  (`VM_CR = 0x08`, sets `EFER.SVME`) and disable path `bts4 / bts3`
  (`VM_CR = 0x18`, clears `EFER.SVME`).  Gate value 0 selects the disable path,
  the same polarity as M3A32;
* **one writer only** (F3, F4, F5, F7): the disable path still writes
  `0x18`, but the enable path **does not touch `VM_CR` at all** — it only
  clears `EFER.SVME`.  This is not a polarity flip: item-clear still means
  "set SVMDIS and LOCK".  It is a **gate/handler change inside one board's
  lifetime**, and it is exactly the kind of change that makes cross-revision
  transfer unsafe.

The operands also drift: `0x155F -> 0x157F -> 0x163F -> 0x15D8 -> 0x15E6 ->
0x163D -> 0x145A -> 0x12FD -> 0x12E9`.  F10 and F11 share `0x12FD`; every
other revision differs.  No CMOS byte/bit can be claimed from the analyser,
because it never reaches the writer.

### 4.4 ASRock ALiveNF6G-DVI: capability and title appear at 1.60

| rev | AMD title in part 0x21 | CPUID.80000001H:ECX[2] | `VM_CR` writer | verdict |
|---|---|---|---|---|
| 1.40 | absent | no | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 1.60 | `Secure Virtual Machine` | yes @ 469050 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 1.70 | `Secure Virtual Machine` | yes @ 469129 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 1.80 | `Secure Virtual Machine` | yes @ 469117 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 1.90 | `Secure Virtual Machine` | yes @ 469117 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 2.00 | `Secure Virtual Machine` | yes @ 469117 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 2.10 | `Secure Virtual Machine` | yes @ 469197 | none anywhere | `REFUSED_AMI_NO_WRITER` |
| 2.20 | `Secure Virtual Machine` | yes @ 469197 | none anywhere | `REFUSED_AMI_NO_WRITER` |

1.40 has no AMD title, no CPUID test and no writer: the item is genuinely
**absent**.  Every later revision adds the architectural SVM capability test
(`66 b8 01 00 00 80 0f a2 f7 c1 04 00` in the decoded SLAB, at `+0x31977` in
2.20) and the title `Secure Virtual Machine` in the decoded Multilanguage part
(`0x21`, at `+0x301A` in 2.20), and still never writes `VM_CR` anywhere (raw,
SLAB or any other decoded part: 0 sites).  Under the analyser's own definition
that is the positive **`NO_GATE`** case, but the run refuses it (§5.1).

### 4.5 Two cores in the batch, but not within one board

The batch contains both cores: **AMI95** (15 ASRock ROMs) and
**Phoenix-Award 6.00PG** (17 Gigabyte + 2 Biostar).  Unlike the ASUS pair in
`AMD_SVM_ROM_ANALYSIS.md` (M2A-VM Award vs M3A32 AMI), no single board here
changes core across its revisions; the 880GM-LE stays AMI95 from 1.00 to 1.70,
and both Gigabyte boards stay Award.  So the "two cores in one board's life"
warning does not fire in this batch, but the cross-vendor difference does: the
same revision series that answers on ASRock AMI refuses on Gigabyte Award,
because of the scanner gap in §5.2, not because the gate is absent.

### 4.6 Re-run after the two fixes: what moved

Same 34 ROMs, same `analyse` invocation, SHA-256 taken before and after every
analysis.  **All 34 ROM hashes are unchanged** and equal to Appendix B in both
runs.

**ALiveNF6G-DVI** (Gap 1, §5.1): 1.60-2.20 answer, 1.40 does not.

| rev | verdict | target | `SvmNoGate` | CPUID site | title evidence | CMOS |
|---|---|---|---|---|---|---|
| 1.40 | `REFUSED_AMI_NO_WRITER` | none | 0 | - | none | - |
| 1.60 | **ANSWER** | `AMD_SVM` | 1 | 469050 (raw) | part `0x21` | none (`mask=0`) |
| 1.70 | **ANSWER** | `AMD_SVM` | 1 | 469129 (raw) | part `0x21` | none |
| 1.80 | **ANSWER** | `AMD_SVM` | 1 | 469117 (raw) | part `0x21` | none |
| 1.90 | **ANSWER** | `AMD_SVM` | 1 | 469117 (raw) | part `0x21` | none |
| 2.00 | **ANSWER** | `AMD_SVM` | 1 | 469117 (raw) | part `0x21` | none |
| 2.10 | **ANSWER** | `AMD_SVM` | 1 | 469197 (raw) | part `0x21` | none |
| 2.20 | **ANSWER** | `AMD_SVM` | 1 | 469197 (raw) | part `0x21` | none |

2.20's title evidence is `amd.item_string`: part payload at ROM offset `194340`
(decoded offset `+0x301A`, 22-byte string), the same string `AmdApplyAmi`
already read; the answer carries `amd.no_vm_cr_writer` and `amd.cpuid.svm`
besides.  `VM_CR` is never written (`svm_writer_count=0`), so there is no
`VM_CR` value to predict and no CMOS bit to flip.

**Gigabyte** (Gap 2, §5.2): the writer is now found in the decoded `0x5000`
member; the refusal is now `REFUSED_AMD_GATE_SHAPE`, because the gate operand is
`BE imm16` (`mov si,<setup operand>`), not one of the three decoded shapes.
`SvmWriterSites` are decoded-member offsets at the `66 B9` prefix, i.e. one byte
before the `B9` offsets used in §4.2/§4.3.

| board | rev | writers | site 0 | site 1 | `VM_CR` written |
|---|---|---:|---|---|---|
| GA-MA790XT-UD4P | F4 | 2 | `0x44E9` | `0x451D` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F4i | 2 | `0x45B9` | `0x45DE` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F5 | 2 | `0x45E9` | `0x460E` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F6 | 2 | `0x45E9` | `0x460E` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F7 | 2 | `0x45E9` | `0x460E` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F8 | 2 | `0x4570` | `0x4595` | `0x08` / `0x18` |
| GA-MA790XT-UD4P | F9b | 2 | `0x4570` | `0x4595` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F1 | 2 | `0x4526` | `0x455A` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F2 | 2 | `0x4526` | `0x455A` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F3 | 1 | `0x4537` | - | `0x18` |
| GA-MA78GM-S2H | F4 | 1 | `0x4537` | - | `0x18` |
| GA-MA78GM-S2H | F5 | 1 | `0x44C7` | - | `0x18` |
| GA-MA78GM-S2H | F7 | 1 | `0x42C8` | - | `0x18` |
| GA-MA78GM-S2H | F8 | 2 | `0x438E` | `0x43B3` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F10 | 2 | `0x43EE` | `0x4413` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F11 | 2 | `0x43EE` | `0x4413` | `0x08` / `0x18` |
| GA-MA78GM-S2H | F12b | 2 | `0x43EF` | `0x4414` | `0x08` / `0x18` |

The evidence record for each writer is `amd.vm_cr.writer` with
`PartRomOffset = <the 0x5000 member payload>` and `DecodedOffset = <the site>`:
the fact is now attributable to one part, not to the whole file.  The two
writers remain two conditional paths of one gate (`btr 4; bts 3` -> `0x08`,
`bts 4; bts 3` -> `0x18` on the UD4P), which is why the report prints
`SvmCrValueExpected = 0x08` (the first writer) and does not claim an answer.

**880GM-LE and P965**: byte-identical rows, no movement.  Their answers still
carry the same `derived` fields as §4.1 and §3.

---

## 5. Refusals, and the two gaps they named — both applied

First-run counts; §4.6 is the same table after the fixes.

| refusal | count (first run) | what the image really contains | after the fixes |
|---|---:|---|---|
| `REFUSED_AMI_NO_WRITER` (ALive) | 8 | 1.40: nothing; 1.60+: SVM CPUID test + title, no `VM_CR` writer anywhere | 7 answer `NO_GATE`, 1.40 unchanged |
| `REFUSED_AWARD_NEEDS_FSEG` (Gigabyte) | 17 | `VM_CR` writer inside the decoded `0x5000` member; raw image has none | `REFUSED_AMD_GATE_SHAPE` (writer proved, operand not decoded) |
| — (880GM, P965) | 0 | answered | unchanged |

Neither refusal was caused by a weakened or widened gate; the four Intel gates
were untouched.  Both were **coverage** gaps: the image contains the evidence,
the scan did not reach it.

### 5.1 ALive `NO_GATE` identity gate — [applied]

The analyser's `NO_GATE` decision on AMI required the literal string
`AuthenticAMD` in the raw image or the decoded SLAB.  The ALive images do not
carry it (their CPU vendor string is not in the clear), so the CPUID test was
recorded (`svm_cpuid_check=1`) but the result fell through to the Intel
"no MSR 0x3A writer" refusal.  Yet the same image carries, in the decoded
`0x21` part, the exact AMD title the AMI answer path already accepts:

```
2.20, decoded part 0x21, +0x301A: "Secure Virtual Machine\0"
2.20, decoded SLAB,      +0x31977: 66 b8 01 00 00 80 0f a2 f7 c1 04 00
                                    mov eax,80000001h; cpuid; test cx,4
```

**Applied.**  The AMI `NO_GATE` branch now takes AMD identity from **either**
`AuthenticAMD` **or** the image's own decoded `0x21` AMD item title - the same
evidence `AmdApplyAmi` derives `Presence` from (`AmiFindAmdItemTitle`).  The
decision still requires all three facts, and each is a separate gate:

* the title (or the vendor string) is identity;
* `CPUID.80000001H:ECX[2]` is the capability proof - an image with the title but
  no CPUID test never enters the identity branch;
* **no `VM_CR` writer anywhere** is the no-lock condition - not the evidence.

The title decode is deliberately done last, because it reuses the workspace
buffer the SLAB was decoded into; the vendor-string answer is cached first and
every fact the later refusals need is read out before the decode.  The title
evidence is attributed to the part it came from (`amd.item_string` with
`PartRomOffset`/`DecodedOffset`; 2.20: part payload `194340`), so the identity
is auditable.

Negatives that now have fixtures: title without the CPUID test
(`ami_amd_no_cpuid_test.rom`, refuses `AMI_NO_WRITER`, `svm_cpuid_check=0`);
CPUID test without the title (`ami_amd_no_gate_no_title.rom`, refuses
`AMI_NO_WRITER` while still recording `svm_cpuid_check=1`); the title only
inside a help sentence (`ami_amd_no_gate_help_title.rom`, refuses); and the
existing `AuthenticAMD` positive (`ami_amd_no_gate.rom`), unchanged.

### 5.2 Gigabyte Award writer in a decoded member — [applied]

`AmdScanWriters` was called with `Rom, RomSize` in the Award path, after the
Award checksum was located and before the Award item route.  The Gigabyte
writer is not in the raw image; it is in the decoded `0x5000` System BIOS
member that the same function already decodes for the banner and checksum:

```
GA-MA790XT-UD4P F4, M79XTUD4.BIN +0x44EA:
  66 b9 14 01 01 c0   mov ecx,0C0010114h
  0f 32               rdmsr
  66 0f ba f0 04      btr eax,4
  ...
GA-MA790XT-UD4P F4, M79XTUD4.BIN +0x451E:
  66 b9 14 01 01 c0   mov ecx,0C0010114h
  0f 32               rdmsr
  66 0f ba e8 04      bts eax,4
  66 0f ba e8 03      bts eax,3
  0f 30               wrmsr
```

**Applied (a).**  When the raw scan finds no writer, the Award path scans the
**decoded System BIOS member** - exactly the member it resolved for the banner,
checksum and embedded item table - and no other member.  The scan is therefore
bounded to one part, and every hit names that part: `amd.vm_cr.writer` carries
`PartRomOffset = <0x5000 payload>` and `DecodedOffset = <site>`.  A writer in
another decoded member is not found (`award_amd_other_member.rom`: refuses,
`svm_writer_count=0`).  On this batch the writer is proved for all 17 Gigabyte
ROMs; the refusal moves to `REFUSED_AMD_GATE_SHAPE` because the gate operand is
`BE imm16` (`mov si,<setup operand>`), which is not one of the three decoded
gate shapes, so no CMOS bit is claimed (the remaining gap, §7.2).

**Applied (b), writer-gated.**  The Gigabyte `_EN_CODE.BIN` names the item
**`Virtualization Technology`** (the Intel spelling), not an AMD spelling:

```
_EN_CODE.BIN +0x5748 (F4): "... Virtualization Technology which help improve p..."
```

`AmdApplyAward` required an AMD title and would refuse `AMD_NO_ITEM_STRING`
even after (a).  On an image whose writer is provably `VM_CR` (MSR
`0xC0010114`), the generic `Virtualization Technology` title is the AMD item
too.  **Applied:** `AmdApplyAward` - which is only reachable after a `VM_CR`
writer *and* a decoded setup gate are already proved - prefers the AMD
spelling, and otherwise accepts the **unprefixed** `Virtualization
Technology`/`Virtualization Tech` title as corroboration, recorded as
`amd.item_string.generic`.  The title is never identity: a generic title with
no writer (`award_amd_generic_no_writer.rom`) still refuses, and the entry
decisions that do not already have a proved writer (`AwardHasOnlyAmdTitle`,
the NO_GATE branch) keep the strict grammar, so a generic title alone cannot
answer.  The fixture with a member-only writer and this title
(`award_amd_member_writer.rom`) answers extended `0x18`/bit 0/`0x0001`,
`VM_CR=0x18`, `Presence=visible`.

Neither change is a gate weakening: both only add evidence to a decision that
is already conditional on a proved `VM_CR` writer or a proved CPUID test.

---

## 6. Intel control: 1287 images, 1288 cores, byte-identical answers

The round-9 corpus manifest (`tmp/fc/manifest_all.json`, 1287 rows) was re-run
with the same analyser source:

```
1287 rows in, 1287 rows out; 1288 cores in, 1288 cores out
1229 answers before, 1229 after
0 summary-field differences (verdict, reason, core, target, bank, index,
  bit, mask, token, checksum, coverage, presence, map, award, writer)
0 common value-field differences
13 new svm_* value keys, present on all 1288 cores (the version-4 fields)
```

The old result is version 3 and therefore has no `svm_*` keys; the only
differences are those new keys (default `0`/`none` on every Intel image).  That
is the "do not weaken Intel" proof for this batch: no Intel image selects the
AMD path and no old answer moved.

**Re-run after the two fixes** (same manifest, same driver, the rebuilt CLI;
`tmp/amd_batch/fc_after.json`), compared against the pre-fix version-4 result
(`tmp/amd_batch/fc_amd.json`) field by field:

```
1287 rows in, 1287 rows out; 1288 cores in, 1288 cores out
1229 answers before, 1229 after
0 summary-field differences; 0 common value differences; 0 new value keys
0 core-count changes; 0 input files changed (SHA-256 before/after on all 1287)
```

Against the version-3 round-9 result the difference is still exactly the same
13 `svm_*` keys on all 1288 cores, with **0** summary-field and **0** common
value differences.  So neither the decoded-member scan nor the identity/title
changes moved a single Intel answer, evidence offset or wording.  That matters
for Gap 2 in particular: the Award decoded-member scan runs on every Award
image that has no raw writer, and it found no `VM_CR` writer in the Intel
corpus.

Method note: the corpus driver's build step is replaced by an explicit
`VTX_EXE`; the CLI source and analyser are the branch's own, built by the host
`clang` with the same `-Wall -Wextra -Werror` command
`tools/bios/test_vtx_analyser.py` uses.  The drivers are
`tmp/amd_batch/corpus_run.py`, `tmp/amd_batch/compare_runs.py` (this re-run) and
`tmp/amd_batch/compare_corpus3.py` (the first run); the first run used the MSVC
build of the same commit.

The Biostar P965 pair is part of that corpus and answers **standard `0x44`,
bit 4, mask `0x0010`, Award CMOS loop covered** — the same as its corpus row,
and ORIG/771 agree with each other.  It is an Intel reference, not an AMD
sample.

---

## 7. What remains unproven

1. **No bit was flipped on hardware.**  Every AMD answer is a derived gate;
   the confirmation remains a CMOS flip, cold boot and
   `rdmsr(0xC0010114)`/`EFER.SVME`.  The ALive answer claims there is **no**
   CMOS byte to flip; confirming that is the same measurement.
2. **The Gigabyte bit is derived, and it is one bit for all 17.**  The gate
   operand is the offset of a 25-byte Award item record, not a setup token;
   section 9 decodes the callee and derives **standard CMOS 0x60, bit 7,
   mask 0x0080** on every one of the 17 ROMs, outside the 0x2E/0x2F sum.
   What is still *inferred* is the option polarity: the branch is proved,
   but the label of each option value is not read out of the menu strings.
   And, as item 1 says, no bit has been flipped on hardware.
3. **The ALive `NO_GATE` is firmware-proved, not silicon-proved.**  The image
   tests `CPUID.80000001H:ECX[2]`, titles the item and never writes `VM_CR`;
   the answer now derives from those three facts.  What remains is the cold
   boot and `EFER.SVME` measurement, not the parse.
4. **The generic title on AMD is fixture-proven only.**  `_EN_CODE.BIN` string
   pools are shared between Intel and AMD Award images, so `Virtualization
   Technology` is accepted only inside `AmdApplyAward`, i.e. after a `VM_CR`
   writer *and* its setup gate are proved; the fixtures prove that a title
   without a writer still refuses and that a writer in another member is not
   found.  No real board in this batch reaches `AmdApplyAward` (the Gigabyte
   ones stop at `GATE_SHAPE`), so no real answer exercises the rule yet.
5. **The `VM_CR` reset value.**  `SvmCrValueExpected` reconstructs the value
   from the bits the writer touches; the untouched bits are assumed to reset
   to 0 as the AMD APM says.  It is a prediction, not a measured MSR.
6. **The CPU in the box.**  These are firmware facts.  A board shipped with a
   Sempron/Athlon without SVM can hide the item even when the ROM has it; the
   analyser's `svm_cpuid_check` records the ROM's own test, not the installed
   CPU.
7. **Why the 880GM checksum window moved at 1.20.**  The analyser derives the
   window from the image's own checksum routine; the routine changed between
   1.10 and 1.20, so the end moved `0xDA -> 0xDF`.  The gate byte stays inside
   it in both cases.

---

## 8. Reproduction

All work is under `tmp/amd_batch/` (not committed):

```
python tmp/amd_batch/extract_batch.py     # hashes, 33 inputs -> 34 ROMs
python tmp/amd_batch/run_batch.py         # analyser over every ROM, hash before/after
python tmp/amd_batch/gap_delta.py         # the §0.1/§4.6 delta, before vs after
python tmp/amd_batch/compare_runs.py A B  # Intel control: two runs, field by field
python tmp/amd_batch/compare_corpus3.py   # first-run control vs tmp/fc9/results_r9.json
```

The analyser is built from `work/Sse42HvDxe_amd/hw/bios/vtx_rom_analyse.c` at
the branch tip with the same command the fixture test uses (clang,
`-std=c99 -Wall -Wextra -Werror -O2 -DVTX_HOST_BUILD`):

```
build/vtx_rom_analyse_cli.exe analyse <rom>        # no --fseg
```

The Intel control run is
`VTX_EXE=<exe> python tmp/amd_batch/corpus_run.py --manifest tmp/fc/manifest_all.json --out tmp/amd_batch/fc_after.json`.

`doc_data.json` holds the fields used to render this report; the full SHA-256
of every input and ROM is in the appendices.

---

## 9. The fourth gate shape: an Award item-record selector

**Status:** branch `bios/amd-v-enable`, analyser result version 4 (the answer
shape is unchanged; only a new gate source and a new refusal code were added).
Every number below is the committed analyser's output on the named, hashed ROM
from `tmp/amd_batch/roms/`.

### 9.1 The operand is not a token. It is a record offset.

§4.2/§4.3 record the operand values per revision.  The decoding: **the operand
drift is not operand drift at all.** The operand is the
**byte offset of the 25-byte `sysbiosMenuStruct` record** for the AMD item
inside the image's own F-segment item table, and it moves between releases
because the table is re-laid-out, not because the item or its bit changed.

The proof is structural and holds on all 17 ROMs: every operand lands exactly on
a 25-byte phase inside a page range that the image's **own** page table names
(the pointer is the u16 at member offset `0x1F85D`, F000:F85D), and every
resolved record carries the same, sane contents:

```
record +0x00 status   0x0000     (neither STATUS_ITEMDISABLE 0x0008 nor STATUS_HIDDEN 0x8000)
record +0x02 label index,  +0x03 label group   -> "Virtualization"
record +0x08 cmosIndex 0x60
record +0x09 cmosMask  0x0080     (bit 7)
record +0x0D/+0x0F itemMin/itemMax  0/1
```

A 16-bit setup token has no reason to land on a 25-byte phase of a page table,
17 times out of 17, with identical record contents.

### 9.2 The callee, decoded

The gate, from the decoded `0x5000` member of GA-MA790XT-UD4P F4
(`M79XTUD4.BIN`, 131,072 bytes):

```
E000:44DD  74 52                je   0x4531            ; CPUID.1 feature test
E000:44DF  BE 46 12             mov  si,0x1246         ; <- the operand
E000:44E2  E8 4C 45             call 0x8A31            ; the far-call thunk
E000:44E5  0A C0                or   al,al
E000:44E7  74 25                je   0x450E             ; item 0 -> SVMDIS path
E000:44E9  66 B9 14 01 01 C0    mov  ecx,0xC0010114    ; writer 0: btr4/bts3 -> 0x08
E000:44EF  0F 32                rdmsr
E000:44F1  66 0F BA F0 04       btr  eax,4
E000:44F6  66 0F BA E8 03       bts  eax,3
E000:44FB  0F 30                wrmsr
...
E000:451D  66 B9 14 01 01 C0    mov  ecx,0xC0010114    ; writer 1: bts4/bts3 -> 0x18
E000:4523  0F 32                rdmsr
E000:4525  66 0F BA E8 04       bts  eax,4
E000:452A  66 0F BA E8 03       bts  eax,3
E000:452F  0F 30                wrmsr
```

`E000:8A31` is a stub in the E-segment's call table:

```
E000:8A31  68 24 18             push 0x1824
E000:8A34  E8 15 4C             call 0xD64C
E000:8A37  C3                   ret
E000:D64C  68 31 73 0E 68 00 F0 68 30 73   push 0x7331; push cs; push 0xF000; push 0x7330
E000:D656  EB 0E                jmp  0xD666
E000:D666  50 9C FA             push ax; pushf; cli
E000:D669  87 EC                xchg sp,bp
E000:D66B  8B 46 08             mov  ax,[bp+8]          ; the caller's cs
E000:D66E  87 46 0E             xchg [bp+0xE],ax        ; swap in the pushed offset
E000:D671  89 46 08             mov  [bp+8],ax
E000:D674  87 EC 9D 58 CB       xchg sp,bp; popf; pop ax; retf
```

which far-transfers to `F000:7330` — a bare `C3` whose `ret` **pops the pushed
0x1824 as the target**, leaving `F000:7331` (`CB`) as the procedure's far
return. So the real callee of the gate is `F000:1824`, and it is another stub:

```
F000:1824  68 6A 30             push 0x306A
F000:1827  E8 1B 5B             call 0x17345
F000:182A  C3                   ret
F000:7345  EA 01 41 00 20       ljmp 0x2000:0x4101
```

**Segment 0x2000 is not in the flash image.** It is the setup engine's RAM
segment: installed Award 6.00PG copies the module that holds the item table
there and runs it with `DS = 0x2000` and with `SI` as an offset into it. The
image proves that itself, inside `ggroup.bin` (type `0x403B`), whose item getter
is the routine the `mov si,<record>` calling convention feeds:

```
031F6  1E                push ds
031F7  68 00 F0          push 0xF000
031FA  1F                pop  ds                 ; DS = F000: the item table
031FB  8B 44 13          mov  ax,[si+0x13]       ; biosDefaultIdx
031FE  F7 04 08 00       test word [si],8        ; STATUS_ITEMDISABLE
03202  75 10             jne  0x3214             ; disabled -> the default
03204  8A 44 08          mov  al,[si+8]          ; cmosIndex
03207  FE C0             inc  al
03209  E8 14 FC          call 0x2E20             ; read CMOS[index+1]
0320C  8A E0             mov  ah,al
0320E  8A 44 08          mov  al,[si+8]          ; cmosIndex
03211  E8 0C FC          call 0x2E20             ; read CMOS[index]
03214  E8 02 00          call 0x3219
03217  1F                pop  ds
03218  C3                ret
03219  51                push cx
0321A  8B 4C 09          mov  cx,[si+9]          ; cmosMask
0321D  E3 0A             jcxz 0x3229
0321F  23 C1             and  ax,cx              ; value &= mask
03221  D1 E9             shr  cx,1
03223  72 04             jb   0x3229
03225  D1 E8             shr  ax,1               ; value >>= lowest_set_bit
03227  EB F8             jmp  0x3221
03229  59                pop  cx
0322A  C3                ret
```

So the arithmetic is a **record lookup**, not the AMI token arithmetic:

```
byte   = record[+8]                        (cmosIndex, 0..0xFF flat table)
mask   = u16 at record[+9]                 (cmosMask)
value  = (CMOS[byte+1] << 8 | CMOS[byte]) & mask
value >>= lowest_set_bit(mask)
if (record[+0] & 0x0008) value = record[+0x0D]   (STATUS_ITEMDISABLE)
```

The same calling convention is used by the setup engine itself: `ggroup.bin`
0x2E07 is `mov si,0x1246; lcall 0x2000,0x34E0` — **the same 0x1246 record
offset, into the same 0x2000 segment.** That is the independent corroboration
that `SI` is a record offset and that the getter above is the routine family.

**Is this Gigabyte-specific?** No. The record layout, the page table, the
`add bx,0x19` stride and the getter arithmetic are the Award 6.00PG setup-item
format — the same format this project already reads for the Intel VT-x item
(`docs/AWARD_PHOENIX_VTX_TRACE.md` §6, where the ASUS Award build's getter is
`F000:0E30`/`F000:0E0C` with exactly this `([cmosIndex] & cmosMask) >> bit`
arithmetic and the same `STATUS_ITEMDISABLE` override). What is specific to
these images is only **where** the record selector appears (in the `0x5000`
member's AMD gate) and the RAM-segment indirection in the callee chain.

### 9.3 The shape, as implemented

`VTX_AMD_GATE_AWARD_RECORD` (`"award-record"`) is a fourth `VTX_AMD_GATE_SOURCE`.
`AmdFindGate` recognises it as `BE imm16` (a `mov si,<imm16>`, i.e. a setup
operand in a register **narrower than AX**) followed at +3 by `E8 rel16` or
`9A`, with the immediate below `0x10000` (only an F-segment offset can be a
record), scored by distance to the writer exactly like the other three shapes.

The conversion is a **distinct converter**, not the AMI one, and it is applied
in `AmdApplyAward` because that is where the page table and the decoded members
live. All four legs must hold, and each has a named failure:

| leg | what must be true | refusal if not |
|---|---|---|
| record | the operand is a 25-byte phase inside a page the image's own table names | `REFUSED_AMD_RECORD_SHAPE` |
| record | the record is not `STATUS_ITEMDISABLE` and its mask is non-zero, one byte wide | `REFUSED_AMD_RECORD_SHAPE` |
| getter | a decoded member carries the getter's arithmetic (`mov al,[si+8]`, `mov cx,[si+9]`, `and ax,cx`/`shr cx,1`, `ret`) | `REFUSED_AMD_RECORD_SHAPE` |
| claim | no other record of the table claims the same CMOS bit | `REFUSED_AMD_MAP_COLLIDES` |

The getter is searched by **shape, not by member name and not by offset**,
because the carrier differs between releases (F8/F9b have no `awardext.rom` at
all). The AMI token converter is never consulted for this shape: it would decode
`0x1246` as byte `0x48`/bit 6, which is a plausible lie.

The item's label is not taken from a pool-wide scan either. The record carries
its own `(index, group)` selector at +2/+3, and that selector is resolved
through `_EN_CODE.BIN`'s group directory — the same index space the Intel item
route uses. This matters on the real pools: F4i/F10 write the label as
`... 0x01 "Virtualization" 0x00`, so a scan that requires a NUL before the
string misses it, while the selector reaches it exactly.

**Polarity.** The two VM_CR writers of a shared gate sit one per path, so the
`je` target of the first writer is past *its own* `wrmsr`. `AmdFindGate` now
walks an `award-record` branch target forward to the next VM_CR site before
deciding which path sets SVMDIS; without that the first writer would call its
sibling path "no writer" and the ambiguity gate would refuse valid boards. The
direction is unchanged for the other three shapes.

### 9.4 The 17 boards

Uniform result: **standard CMOS byte `0x60`, bit 7, mask `0x0080`, one bit.**
The operand (record offset) and the writer count are what move.

| board | rev | operand = record | writers | `VM_CR` | gate value 0 selects |
|---|---|---:|---:|---|---|
| GA-MA790XT-UD4P | F4 | `0x1246` | 2 | `0x08` / `0x18` | SVMDIS (`0x18`) |
| GA-MA790XT-UD4P | F4i | `0x11C9` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA790XT-UD4P | F5 | `0x11CD` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA790XT-UD4P | F6 | `0x11CD` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA790XT-UD4P | F7 | `0x11E1` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA790XT-UD4P | F8 | `0x1163` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA790XT-UD4P | F9b | `0x1163` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F1 | `0x155F` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F2 | `0x157F` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F3 | `0x163F` | 1 | `0x18` (only) | SVMDIS |
| GA-MA78GM-S2H | F4 | `0x15D8` | 1 | `0x18` (only) | SVMDIS |
| GA-MA78GM-S2H | F5 | `0x15E6` | 1 | `0x18` (only) | SVMDIS |
| GA-MA78GM-S2H | F7 | `0x163D` | 1 | `0x18` (only) | SVMDIS |
| GA-MA78GM-S2H | F8 | `0x145A` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F10 | `0x12FD` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F11 | `0x12FD` | 2 | `0x08` / `0x18` | SVMDIS |
| GA-MA78GM-S2H | F12b | `0x12E9` | 2 | `0x08` / `0x18` | SVMDIS |

`0x18` = SVMDIS (bit 4) + LOCK (bit 3), the locked-off state; `0x08` = LOCK only.
The four one-writer revisions (F3/F4/F5/F7 of the S2H) keep the disable path and
drop the enable path's `VM_CR` write entirely — recorded, not smoothed over.

**Checksum coverage.** The Award `0x2E/0x2F` shape matcher (`AwardFindChecksum`)
locates one loop per image: window **`0x10..0x2C`**, storage `0x2E`/`0x2F`,
29 bytes summed, no exclusions. The derived byte `0x60` is **outside** that
window, so `coverage_covers_target = 0` and **the flip needs no checksum
update** — the same outcome as the Intel Award route's `0x44` item, and for the
same reason: Award's `0x2E/0x2F` sum only covers the packed setup area.

### 9.5 Fixtures and the delta

Five synthetic fixtures (`tools/bios/mk_vtx_fixture.py`), each isolating one leg:

| fixture | what it is | expected |
|---|---|---|
| `award_amd_record.rom` | page-table record + getter + label selector + 2 writers | **ANSWER** `0x60`/bit 7/`0x0080`, `award-record` |
| `award_amd_record_no_writer.rom` | the same shape, no `VM_CR` write | refuses, no AMD target |
| `award_amd_record_no_getter.rom` | record + writers, no member carries the getter | `REFUSED_AMD_RECORD_SHAPE` |
| `award_amd_record_bad_operand.rom` | operand inside the page but 3 bytes off the 25-byte phase | `REFUSED_AMD_RECORD_SHAPE` |
| `award_amd_record_collides.rom` | a second record claims `0x60`/`0x0080` | `REFUSED_AMD_MAP_COLLIDES` |

**Fixture matrix:** 882 checks, 0 failures (was 856/0 before this change).

**34-ROM batch** (same hashes in and out, all 34 ROMs unchanged):

| | before this change | after |
|---|---:|---:|
| answers | 16 | **33** |
| `REFUSED_AMD_GATE_SHAPE` | 17 | 0 |
| `REFUSED_AMI_NO_WRITER` | 1 | 1 |

Only the 17 Gigabyte rows moved. 880GM-LE ×7, ALiveNF6G-DVI ×7 and P965 ×2 are
byte-identical to their previous rows.

**Intel control** (`tmp/fc/manifest_all.json`, 1287 rows, 1288 cores):

```
1287 rows in, 1287 rows out; 1288 cores in, 1288 cores out
1229 answers before, 1229 after
0 summary-field differences; 0 value-field differences
0 new value keys; 0 dropped value keys; 0 rows whose ROM hash changed
```

`docs/VTX_ROM_ANALYSER.md` lists the gate shapes; it gains `award-record`.


---

## Appendix A — every input (SHA-256 + size)

| vendor | board | rev | input | bytes | SHA-256 |
|---|---|---|---|---:|---|
| ASRock | 880GM-LE | 1.00 | `880GM-LE(1.00)DOS.zip` | 866553 | `426CA6832132A1EE18D3C89574034CB54B648BD239532BBFA391392C996636C9` |
| ASRock | 880GM-LE | 1.10 | `880GM-LE(1.10)DOS.zip` | 836548 | `AD6F6A75350A92E95FDCD5885DB1D4F32F0F57FDACD3CF3662CE9DF8507DBDA9` |
| ASRock | 880GM-LE | 1.20 | `880GM-LE(1.20)DOS.zip` | 837471 | `DF1D56AD05C790445DD910DDD060094076369D49C45ED37D86815C86A55462CF` |
| ASRock | 880GM-LE | 1.40 | `880GM-LE(1.40)DOS.zip` | 848947 | `68E6543EA4D7D267A2ADF377E19E7320816DFEA84352552375D5B318EB98D860` |
| ASRock | 880GM-LE | 1.50 | `880GM-LE(1.50)DOS.zip` | 769004 | `E28514136DAA47853DCFB54D0F3833708EC1431A1E2DDDAF27CCFBDE880E6ADE` |
| ASRock | 880GM-LE | 1.60 | `880GM-LE(1.60)DOS.zip` | 849791 | `2BBD55A9EEE61A809674142C1C69839648CAC02A742B2A4DD122D7A2618F0AAA` |
| ASRock | 880GM-LE | 1.70 | `880GM-LE(1.70)DOS.zip` | 849814 | `FD6FA5832F9EB0A154542950A3DAA378CA1B76FC7623F4CB49A1925F7C3B6CF3` |
| ASRock | ALiveNF6G-DVI | 1.40 | `ALiveNF6G-DVI(1.40).zip` | 563116 | `587952C86D13AF3FC943C778C0C2DB0C2A29F76E47D7BEDB0DA43016786A08F8` |
| ASRock | ALiveNF6G-DVI | 1.60 | `ALiveNF6G-DVI(1.60).zip` | 571015 | `6AB5E40C51C6C3C4E88D24DC022C0FB8730625D91E33E3D122EF5D3A8477A246` |
| ASRock | ALiveNF6G-DVI | 1.70 | `ALiveNF6G-DVI(1.70).zip` | 571586 | `DA5CC850B863F7A77D94828CBC3F796E41426BD04DF2CA398FB2F641A6B5D8C9` |
| ASRock | ALiveNF6G-DVI | 1.80 | `ALiveNF6G-DVI(1.80).zip` | 572007 | `0D0B733CE9DBA8A26AE0681CA3F80E77ABD3DFAD0E72EC46B09DDD78007CF231` |
| ASRock | ALiveNF6G-DVI | 1.90 | `ALiveNF6G-DVI(1.90).zip` | 572020 | `DAAA0C0D8E5CD5CC5662DCE4280E143F6176761397338397268E4972E1B3F4BB` |
| ASRock | ALiveNF6G-DVI | 2.00 | `ALiveNF6G-DVI(2.00).zip` | 572029 | `6B6D6D5548747DF120E69E6AA7728F07A14D1BF633C46BDBF9FED65F345E2EF8` |
| ASRock | ALiveNF6G-DVI | 2.10 | `ALiveNF6G-DVI(2.10).zip` | 572108 | `781F609C95F91B7D8A2EB2AC3E07FE45379EAC412E291E149C13B028EBCC541E` |
| ASRock | ALiveNF6G-DVI | 2.20 | `ALiveNF6G-DVI(2.20).zip` | 572194 | `63C706EE596B38A495795B1065C5927867533FF2F25459735B8BD5D6640943FC` |
| Gigabyte | GA-MA790XT-UD4P | F4 | `motherboard_bios_ga-ma790xt-ud4p_f4.exe` | 651940 | `4BE50848005794D3F8E30AA439520DFFC84598A1DBBBEB74BD54E09F30890EFD` |
| Gigabyte | GA-MA790XT-UD4P | F4i | `motherboard_bios_ga-ma790xt-ud4p_f4i.exe` | 658238 | `7BEEE38B32D513B3F87886F76C9EFECF7C7F9E7FC3624601CC214CC1AAB90E34` |
| Gigabyte | GA-MA790XT-UD4P | F5 | `mb_bios_ga-ma790xt-ud4p_f5.exe` | 657885 | `7BD6148BAAB5B10B0C47E124E31CF6B87FF2695D3E2444223CDAB739E45CDE61` |
| Gigabyte | GA-MA790XT-UD4P | F6 | `mb_bios_ga-ma790xt-ud4p_f6.exe` | 658540 | `EF4F049AA1A4FA0593EA52A73166F50310C155C17F76E01922744A575028854E` |
| Gigabyte | GA-MA790XT-UD4P | F7 | `mb_bios_ga-ma790xt-ud4p_f7.exe` | 683253 | `56AE6F10F25B08A0868A33F6BCFB05C4E1895A0CAECAA8554D86C96971858F63` |
| Gigabyte | GA-MA790XT-UD4P | F8 | `mb_bios_ga-ma790xt-ud4p_f8.exe` | 696592 | `F0ABE76D999C493F181837F1B1180A3CDB5946D32B1DFB3DFC236ABB7E748D21` |
| Gigabyte | GA-MA790XT-UD4P | F9b | `mb_bios_ga-ma790xt-ud4p_f9b.exe` | 680065 | `C3E240C9A21781632CD9ECFF7070057285BC9D1EDA24F98132935D3741A76030` |
| Gigabyte | GA-MA78GM-S2H | F1 | `motherboard_bios_ga-ma78gm-s2h_f1.exe` | 757635 | `E420FA1091594634F383DC3C0ECC17ACB17E65863EED7FAA4C5422A1EFD1D58F` |
| Gigabyte | GA-MA78GM-S2H | F2 | `motherboard_bios_ga-ma78gm-s2h_f2.exe` | 758800 | `E5666D267CC51E9F54FDE2F4505B2CB5C79827F900AE5CE2EAFC2D49B056DD70` |
| Gigabyte | GA-MA78GM-S2H | F3 | `motherboard_bios_ga-ma78gm-s2h_f3.exe` | 754639 | `81DCB4CBC0575FA73D1B1AB36E770B48A2AF26D0AC5C0F45DC74CB267FC9A653` |
| Gigabyte | GA-MA78GM-S2H | F4 | `motherboard_bios_ga-ma78gm-s2h_f4.exe` | 763224 | `4FB5A12110EE39D8A787F7D0B11FDD641760E878621AA76D440CA7260C3E4E35` |
| Gigabyte | GA-MA78GM-S2H | F5 | `motherboard_bios_ga-ma78gm-s2h_f5.exe` | 633643 | `86F232B594D0FAD76D78A5FDC2572055FDB093B12C7ABDBD3B878A476CD91C9C` |
| Gigabyte | GA-MA78GM-S2H | F7 | `motherboard_bios_ga-ma78gm-s2h_f7.exe` | 641333 | `BF3A0CC75F3BD2EF2D3F1F39520B6968F115AA78A6727BF34AD3F10E84579310` |
| Gigabyte | GA-MA78GM-S2H | F8 | `motherboard_bios_ga-ma78gm-s2h_f8.exe` | 651757 | `D8FDCA4CCF1567A108F5D038F21D086CABB21ADD0A85CCC0435A39375984B5D0` |
| Gigabyte | GA-MA78GM-S2H | F10 | `mb_bios_ga-ma78gm-s2h_f10.exe` | 653944 | `5ED23B855B3B55779EED7061D9A1DBE451700111271B096C36C9CBEC4C8649CA` |
| Gigabyte | GA-MA78GM-S2H | F11 | `mb_bios_ga-ma78gm-s2h_f11.exe` | 654325 | `920D2EEE47D5B759CA648475DDDF065B0492E0DCDE8880E9A75C6AA035BDB910` |
| Gigabyte | GA-MA78GM-S2H | F12b | `mb_bios_ga-ma78gm-s2h_f12b.exe` | 691589 | `992BCEDFEAE11458CDFE3AC1E8EBD9CA97C922BC42E46C409E11E04038953C9E` |
| Intel | P965_775 | 5.x-ORIG | `P965_775_Ver._5.x (1).zip` | 709236 | `9DE383EEE64A58FB5B2F4BB753A82B35CDB8B5DCE6A5A73C69CBE66BC10441E5` |

## Appendix B — every extracted ROM (SHA-256 + size)

| board | rev | source | bytes | SHA-256 |
|---|---|---|---:|---|
| 880GM-LE | 1.00 | `ucp-@ROM` | 1048576 | `E46CC049E2691A7157A09AC23AC014D89FC1215D2B5CAE43895F3330CD0B6C5E` |
| 880GM-LE | 1.10 | `ucp-@ROM` | 1048576 | `A3F2049CECED0CDB0921083C0349EFE806A012EE3A31CA2F0DD35E7C2C4D3B10` |
| 880GM-LE | 1.20 | `ucp-@ROM` | 1048576 | `EACF57C1D801021A64E4776AB863EC1A99B7372BA873E10A4F85ABC3358E6FD9` |
| 880GM-LE | 1.40 | `ucp-@ROM` | 1048576 | `69F50BDD482279B6F14A0732CD3D534415B6D1125C3703E42132F12DDE2A0881` |
| 880GM-LE | 1.50 | `ucp-@ROM` | 1048576 | `C74579E2F56ECCF4E3F6FA799EA709CCCCEE49930774D066BA034174453902A3` |
| 880GM-LE | 1.60 | `ucp-@ROM` | 1048576 | `EA18EFDB4B4AC04BB94BD702192E91FDED7EAB1AC8210BC3564786ABBA8709AD` |
| 880GM-LE | 1.70 | `ucp-@ROM` | 1048576 | `6ADD255B8C97EC55104DA4E12FB1F320DC567185F878867F22939605AC8574BC` |
| ALiveNF6G-DVI | 1.40 | `ALiveN61.40` | 524288 | `7F31A5D4E4BB6F0441D67A4C23ECDC422A9F13FF235C608A254A07193C11449A` |
| ALiveNF6G-DVI | 1.60 | `ALiveN61.60` | 524288 | `222710579A7D241C963692F6BBA6AF8FEC1852D44D0BA9E28BE3631936B1CF69` |
| ALiveNF6G-DVI | 1.70 | `ALiveN61.70` | 524288 | `0B69109345190C70175947E341035823F5E4D8ECE6B0162AAFCF5F0CDB218C75` |
| ALiveNF6G-DVI | 1.80 | `ALiveN61.80` | 524288 | `FA1C3E826286FDEEFAD23A67AC932292A1C384841BB49E24F5196B5BF1387D2D` |
| ALiveNF6G-DVI | 1.90 | `ALiveN61.90` | 524288 | `E91B6A0F7CA83E60E9963B924BAB067FC4573C36D1F2F439D28812602E989EAA` |
| ALiveNF6G-DVI | 2.00 | `ALiveN62.00` | 524288 | `350875CC52345877F33527C6A20ADC6D2104586556EAC7BB0085A1A4F4A73F7C` |
| ALiveNF6G-DVI | 2.10 | `ALiveN62.10` | 524288 | `BB66452ED992014687029295046D588ED56A578FB8C37E7E4A5B6C649608CC4D` |
| ALiveNF6G-DVI | 2.20 | `ALiveN62.20` | 524288 | `2D3B8F0ECDF68295163F8E69137529905887B95B38AD868A70BC5DD6678E8F09` |
| GA-MA790XT-UD4P | F4 | `M79XTUD4.F4` | 1048576 | `CF8B15B21CC5F1B346C8C43E3947A97342BC6030476C116F4343428588DE4E27` |
| GA-MA790XT-UD4P | F4i | `M79XTUD4.F4I` | 1048576 | `DA180C7B6C738FD8813D1BD30F484E32152B631874D136FD9C83D436EC5C4045` |
| GA-MA790XT-UD4P | F5 | `M79XTUD4.F5` | 1048576 | `72C876511B839E7E950C99E2A35BB80C4389DA2D1D018A7031F1534ECC62625B` |
| GA-MA790XT-UD4P | F6 | `M79XTUD4.F6` | 1048576 | `BF47AD33C3BA9FA050C1A51FA311DF1513AF09BD86786C92C1700067927957AF` |
| GA-MA790XT-UD4P | F7 | `M79XTUD4.F7` | 1048576 | `8104816C3ECEC8C0A11A6395C93CE937E3DF5BE76B946EB081B902257AC473F2` |
| GA-MA790XT-UD4P | F8 | `M79XTUD4.F8` | 1048576 | `8F0C5DDBE7A07916972A87FCFE5998F1B69F943C23616DD84C1790AD401D4AC0` |
| GA-MA790XT-UD4P | F9b | `M79XTUD4.F9b` | 1048576 | `70527D13D38A6BCB2D3E3A1CB4E21027C11BCF4F88485B09E7B59E10C73C2CE8` |
| GA-MA78GM-S2H | F1 | `ma78gs2h.f1` | 1048576 | `0A9D2A3C562373B99ECF809E27998AD0900CF963CC1E6BA9B2407C80A6529C22` |
| GA-MA78GM-S2H | F2 | `ma78gs2h.f2` | 1048576 | `175017510E7A881EEFA0DC09B01D728406B5E372A97D81A1CAE554014A313BA6` |
| GA-MA78GM-S2H | F3 | `ma78gs2h.f3` | 1048576 | `83849AD79EDB64AF38EED02CD769A8D861817283C0DB785D6E64BB2DDED8F676` |
| GA-MA78GM-S2H | F4 | `ma78gs2h.f4` | 1048576 | `697A1F89D655DCE37FFC90D669FF935E5CC816BB7CFEC4E35E2A3071370073E2` |
| GA-MA78GM-S2H | F5 | `ma78gs2h.f5` | 1048576 | `3CAE659290223E06281DF824E57C84C0DA0981BAC313D07BA432236451F0C556` |
| GA-MA78GM-S2H | F7 | `ma78gs2h.f7` | 1048576 | `251CB1CACC6B0956DE62A8DC94EE2B6003FE989D75A01A4C3AF3E460145EB0CC` |
| GA-MA78GM-S2H | F8 | `MA78GS2H.F8` | 1048576 | `BF516CC0090F30456A350A7AE77E025786C48A93629DB79A87A5F204AAA50EDE` |
| GA-MA78GM-S2H | F10 | `MA78GS2H.F10` | 1048576 | `A13831D49DF379902BF111BC224411E88A2507DD2DD483F936260B37F1967B9D` |
| GA-MA78GM-S2H | F11 | `MA78GS2H.F11` | 1048576 | `F278D1293C00774C96114D5A97EF187321A90BDC7D97AF95BED31444A75A84F6` |
| GA-MA78GM-S2H | F12b | `MA78GS2H.12b` | 1048576 | `3B92AC2782713F37938C0D67BC62F1B9E918E821ECD61F99BE8B631958CF17FB` |
| P965_775 | ORIG | `P965a917.bs` | 524288 | `E9368BA22F62F571715CA4B44D0F74777009F828DED3FBA01F7F52AA21E0C043` |
| P965_775 | 771 | `P965a917.bs` | 524288 | `ADA6873C7C1F997BF13FA384902356DC13A731B592F2B6940A87FD121141B209` |

---

## Appendix C — hashes of the packages inside the containers

The Gigabyte `.exe` files are PE + 7z; the archive payload is the `source`
column above.  The ASRock 880GM ROMs are the `@ROM` EFI section after
decompression; the UCP module table (offsets, declared sizes, checksums) is in
`tmp/amd_batch/extract_report.json`.  No archive, ROM, decoded module or
F-segment dump is committed.

## History notes

* The first run was on branch **`bios/amd-v-enable`** at `2988469` (feature
  commit `4f62ecc`); the re-run after the two gap fixes was on the same branch at
  the commit that carries this file (parent `2487d1c`), analyser result version 4,
  2026-12-09.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-09 | 22419b6 | fix(bios): decode the fourth AMD gate shape (Award item record) |
| 2026-12-09 | c8df692 | fix(bios): close the two AMD gaps the K8/K10 batch named |
| 2026-12-09 | 2487d1c | docs(bios): K8/K10 batch - 34 ROMs, 9 answers, two named AMD gaps |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
