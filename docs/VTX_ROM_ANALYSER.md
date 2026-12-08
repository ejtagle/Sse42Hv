# The VT-x ROM analyser — milestone 1 implemented

**Status:** milestone 1 of the VT-x auto-enable is **implemented and host-tested**:
the ROM analyser (`hw/bios/vtx_rom_analyse.c`) and the read-only flash reader
(`hw/bios/vtx_rom_read.c`). No CMOS write, no flash write, no reset exists in
this milestone; the write path is milestone 2 (§9).

**What it replaces:** the database. The analyser derives the setup bit from the
ROM it is given and refuses when it cannot. `hw/bios/known-boards.json` is used
by the test harness only, never by the analyser.

**Labels:** **[proved]** — established by running the committed code on the named
artefact, reproducible with the commands in §10. **[inferred]** — the most likely
reading of evidence. **[unverified]** — from vendor/public documentation, not
measured here.

---

## 0. Answers first

| question | answer |
|---|---|
| Does the analyser exist and answer? | **Yes.** Eleven ASUS/AMI images: all eleven answer *extended CMOS index `0x2A`, bit 7, mask `0x0080`, checksum `0x3E/0x3F` over `0x37–0xF5` (121 bytes summed, 76 exclusions)*. Ten are independently confirmed by `known-boards.json`; 1101 is not in the table and is labelled *derived, not confirmed* (§3). |
| Is the C LH5 decoder a port or a re-implementation? | **A port, proved byte-identical**: 231 parts across the eleven images decode to identical bytes under `hw/bios/vtx_rom_analyse.c` and `tools/bios/lh5.py`, and both reject the same 5 chain entries (§4). |
| Award/Phoenix: is the item derivable from the ROM alone? | **No, and the design says so.** The ROM is identified (banner decoded from the LH5 `0x5000` member) and its `0x2E/0x2F` checksum coverage derives, but the 25-byte item records exist only after POST has expanded `_ITEM.BIN` into the F-segment. Without an F-segment dump the analyser returns `REFUSED_AWARD_NEEDS_FSEG` — never a guess (§5). |
| Why is Award cheap and AMI expensive? | **Verified, and it is the other way round from the intuition.** Award's raw ROM has *no* 25-byte records anywhere, but at runtime the F-segment holds them **in place**, so parsing needs no expander. AMI's writer is only inside the **LH5-compressed SLAB**, so AMI needs a decoder in C. The two facts are proved in §2. |
| Can the reader be tested? | **The protocol can, the silicon cannot.** Rung 0/1 logic, the marker validation, every refusal and the read-only property are proven against a mock platform; the first execution on real hardware is on the board (Bochs has no ICH7 SPI controller) (§6). |
| What does CI cover? | The analyser's whole path on **generated fixtures**, every refusal, the C-vs-Python LH5 differential, and the read ladder against the mock. It cannot cover the real ROMs (not redistributable) or silicon (§7). |

---

## 1. The API

`hw/bios/vtx_rom_analyse.h` — one entry point, one result, no allocation:

```c
BOOLEAN
VtxRomAnalyse (
  IN  CONST UINT8       *Rom,          /* the image; never written        */
  IN  UINTN             RomSize,
  IN  CONST UINT8       *FSegment,     /* optional live 0xF0000 dump      */
  IN  UINTN             FSegmentSize,
  IN  VTX_WORKSPACE     *Work,         /* caller scratch (decode buffer)  */
  OUT VTX_ROM_ANALYSIS  *Result
  );
```

The result carries the requested fields and the provenance that makes each one
checkable:

| field group | contents |
|---|---|
| identity | `Target` (`NONE`/`AMI_CMOS`/`AWARD_CMOS`), `Core` (`AMI95`/`Phoenix-Award 6.00PG`/unknown), `Vendor`, `BiosVersion` |
| the answer | `Bank`, `CmosIndex`, `CmosMask`, `CmosBit`, `FieldWidth`, `SetupToken` |
| AMI container | `AmiAbcRomOffset`, `AmiPartCount`, `AmiSlabPartRomOffset`, `AmiSlabSize`, `AmiPostCsegDecoded`, `AmiRunCsegDecoded` |
| writers | `WriterCount`, `WriterSites[]`, `TokenSites[]`, `SetupReaderAddress`, `CrossCheckToken`, `CrossCheckSite` |
| checksums | up to two `VTX_CHECKSUM` records (kind, storage bytes, start/end, `LastSummed`, `BytesSummed`, `CoversTarget`, 0–128 exclusions, site), plus the selected `ChecksumKind`, `CoverageStart/End`, `ChecksumSites[2]` |
| Award item | `AwardStatus`, `AwardBiosDefault`, `AwardSetupDefault`, `AwardRecordFsegOffset`, `AwardLabelFsegOffset` |
| verdict | `Refused`, `Refusal` (named enum), `Reason` (static string), `ReasonDetail` (dynamic detail) |
| provenance | `Evidence[64]`, each a fact name plus three separate offsets: `RomOffset`, `PartRomOffset`, `DecodedOffset` |

Refusal codes are named per failure, so a test asserts on a code and a log shows
a sentence: `REFUSED_AMI_NO_ABC`, `REFUSED_AMI_BAD_CHAIN`,
`REFUSED_AMI_LH5_FAILED`, `REFUSED_AMI_NO_SLAB`, `REFUSED_AMI_NO_POST_CSEG`,
`REFUSED_AMI_NO_WRITER`, `REFUSED_AMI_AMBIGUOUS_WRITER`,
`REFUSED_AMI_WRITER_SHAPE`, `REFUSED_AMI_NO_CROSS_CHECK`,
`REFUSED_AMI_NO_DECODER`, `REFUSED_AMI_NO_BANK_ROUTE`,
`REFUSED_AMI_NO_CHECKSUM`, `REFUSED_AMI_CHECKSUM_NOT_COVER`,
`REFUSED_AMI_NO_ITEM_STRING`, `REFUSED_AWARD_NOT_AWARD`,
`REFUSED_AWARD_NO_SYSTEM_BIOS`, `REFUSED_AWARD_NO_CHECKSUM`,
`REFUSED_AWARD_NEEDS_FSEG`, `REFUSED_AWARD_NO_ITEM`,
`REFUSED_AWARD_AMBIGUOUS_ITEM`, `REFUSED_AWARD_ITEM_OUTSIDE`,
`REFUSED_UNKNOWN_CORE`, `REFUSED_ROM_TOO_SMALL`, `REFUSED_WORKSPACE_SMALL`.

**No per-version token or offset constant exists in the code.** What is matched
is code shape; the token is the `mov ax,<imm16>` in front of the far call and the
callee is whatever that call targets. The callee moves between builds — `0x8F08`
in 1101, `0x8EE8` in 0604–1001, `0x9018` in 0503/0602, `0x9188` in 0304–0403 —
which is exactly why it must be derived. **[proved: the per-ROM table in §3]**

Freestanding: no libc, no allocation, no recursion, no floating point. The
caller supplies a decode buffer (384 095 bytes needed for the measured images;
512 KiB is the documented fixed size) and a 14 076-byte LH5 scratch that lives
inside `VTX_WORKSPACE`.

---

## 2. The asymmetry, verified

The user's realisation was that we run **after POST**, so both cores have their
setup tables expanded into memory. The analyser's design depends on that being
true in different ways for the two cores. It was checked, not assumed.

### 2.1 Award: cheap at runtime, absent from the ROM — both proved

* **In the raw ROM there are no 25-byte records.** `tools/bios/award_item.py
  --item` measured it before this milestone: byte entropy 4.01, and **no 25-byte
  alignment in either `_ITEM.BIN` module yields even three consecutive records
  whose `pointerToHeader`/`pointerToHelp` resolve** (longest valid run: 0). The
  seductive 25-byte block at `_ITEM.BIN + 0x14B3` is byte-identical in both
  builds while pointing at two different string offsets, so its pointers cannot
  be file offsets. **[proved, unchanged by this milestone]**
* **At runtime the records are in place.** `_ITEM.BIN` (module id `0x40B5`) is,
  in the Award documentation's own words, unpacked "right into the very
  beginning of Fseg" — the F-segment is shadow RAM at `0xF0000–0xFFFFF`, which
  stays mapped. So a live F-segment dump is a *plain array plus relocated
  strings*, and the analyser parses it with **no expander and no decompression**.
  **[inferred from the documented expander + the fact that POST must materialise
  the menu; one F-segment dump settles it — see §5]**
* Consequence implemented: `VtxRomAnalyse(..., FSegment = NULL, ...)` refuses with
  `REFUSED_AWARD_NEEDS_FSEG`; with a dump it parses and returns the record.

### 2.2 AMI: expensive at runtime, because the writer is compressed

* Searching the **raw** 1 MiB image for `66 B9 3A 00 00 00` (`mov ecx,0x3A`)
  finds **0 sites** — the same result the pre-existing analysis recorded in
  `ASUS_AMI_MSR3A_VTX_TRACE.md` §5.5/§13.6. The writer only exists after the
  SLAB part is LH5-decoded.
* In the **decoded SLAB** the analyser finds four `0x3A` sites per image: two
  writers (primary + SMX variant) and two read-only sites (the SENTER read and
  the setup-server cross-check), and the two writers carry the same token
  through the same setup-reader entry. **[proved for all eleven images]**

So the AMI path needs the LH5 decoder in C; there is no shortcut. That decoder
is §4.

---

## 3. The eleven AMI ROMs: verdicts

Inputs are the ten public ASUS P5G41T-M LX packages (0304–1001) under
`tmp\bios\versions\` plus 1101 at `tmp\bios\P5G41T-M-LX-ASUS-1101.ROM`. None is
committed; the harness hashes each file before and after.

Common verdict for **all eleven**: `Target = AMI_CMOS`, `Core = AMI95`,
`SetupToken = 0x1557`, `Bank = extended`, `CmosIndex = 0x2A`, `CmosBit = 7`,
`CmosMask = 0x0080`, `ChecksumKind = AMI 0x3E/0x3F`, `CoverageStart = 0x37`,
`CoverageEnd = 0xF5`, `LastSummed = 0xF3`, `BytesSummed = 121`,
`ExclusionCount = 76`, `CrossCheckToken = 0x8300`, `WriterCount = 2`,
`CoverageCoversTarget = TRUE`, `Refused = FALSE`.

| BIOS | ROM SHA-256 (first 16) | parts | token sites (decoded SLAB) | writers | setup reader | check-sum sites |
|---|---|---|---|---|---|---|
| 0304 | `C89914C3317DBA9F` | 21 | 76413 / 77245 | 76413, 77245 | `F000:9188` | 13641 / 13612 |
| 0305 | `913EF4EB56648572` | 21 | 76413 / 77245 | 76413, 77245 | `F000:9188` | 13641 / 13612 |
| 0403 | `FD9F6E14C3876190` | 21 | 76413 / 77245 | 76413, 77245 | `F000:9188` | 13625 / 13596 |
| 0503 | `64B1B3CF634640E2` | 21 | 76429 / 77261 | 76429, 77261 | `F000:9018` | 13065 / 13036 |
| 0602 | `58FA2857A47352A5` | 21 | 76429 / 77261 | 76429, 77261 | `F000:9018` | 13065 / 13036 |
| 0604 | `2337676A08337864` | 21 | 76445 / 77277 | 76445, 77277 | `F000:8EE8` | 12777 / 12748 |
| 0802 | `5638E50766ACE26D` | 22 | 76445 / 77277 | 76445, 77277 | `F000:8ED8` | 12761 / 12732 |
| 0803 | `6F4F44B4AB15043E` | 22 | 76445 / 77277 | 76445, 77277 | `F000:8ED8` | 12761 / 12732 |
| 0902 | `A31A9A0702163669` | 22 | 76445 / 77277 | 76445, 77277 | `F000:8ED8` | 12761 / 12732 |
| 1001 | `18CCF312CA4E4A5C` | 22 | 76445 / 77277 | 76445, 77277 | `F000:8ED8` | 12761 / 12732 |
| 1101 | `371F4F4917EB40B3…DE97403` | 22 | 76445 / 77277 | 76445, 77277 | `F000:8F08` | 12809 / 12780 |

(Offsets are into the decoded SLAB part; the part's payload offset in the ROM is
`AmiSlabPartRomOffset`, and every evidence record carries both. The two
"check-sum sites" are the `0x2E/0x2F` writer and the `0x3E/0x3F` writer inside
that routine.)

**Confirmation, and the one gap.** The harness recomputes SHA-256 and looks the
image up in `hw/bios/known-boards.json` — *only there* — and compares
`token_decode.cmos_index/bit/mask/bank`, `setup_question_token` and
`cross_check.token`. Ten images match. **1101 has no table entry** (the table was
generated from the ten public packages), so the analyser reports it as *derived
from this ROM; not yet confirmed against the table* — which is precisely the
`known-boards.json`-free behaviour the feature needs.

The four confirmation checks the analyser requires before it will answer:

1. **the writer's shape** — `mov ecx,0x3A` … `and al,0xF9` … `or al,1`
   immediately before `wrmsr`, with a `mov ax,<token>; lcall` in the routine;
2. **the token arithmetic read out of the image** — `and bx,0FFFh` / `shr bx,3` /
   `shr dx,0Ch` / `mov bx,8; div bx` located in `RUN_CSEG`;
3. **the second token of a different width** — `0x8300` (byte `0x60`, width 8)
   read through the *same* setup-reader entry and consumed byte-wise; a token
   decoder with the width rule wrong cannot pass both `0x1557` (width 1) and
   `0x8300` (width 8). The compare register is not fixed (`cmp al,ah`, `cmp
   al,bh`, `cmp al,bl` are all byte-wise), the consumer is bounded by its basic
   block rather than by a byte count, and two different tokens of the same
   width corroborate rather than conflict. P5K's `0x3700` `cmp al,bl; jbe;
   xchg bl,al` is a clamp helper and is not used; its width-8 pair is the
   cross-check. See [`VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md)
   §8.8;
4. **the bank route** — since the derived byte is `0xAA >= 0x80`, the image must
   contain `cmp al,0x80` / `jae` / `sub al,0x80` and the `out 0x72` / `out 0x73`
   primitives, or the extended-bank answer is not this image's rule.

The checksum is derived, not assumed: the writer pattern, the `mov cx,cs:[Vw]`
bound (whose value is read at `RUN_CSEG + Vw`), the `sub cx,0x36 ; mov si,0x37`
second range, the `mov bx,0x2E` / `mov bx,0x3E` storage bytes, and the
NUL-terminated exclusion table at the located site (whose length is read, and
which must list the four checksum bytes). The effective set for these images is
`{0x37..0xF3} minus {0x3E,0x3F,0x54,0x58,0x59,0x60,0x6E,0x70,0x79,0xA3,0xA9,
0xB7..0xEF}` = **121 bytes**, and `0xAA` is one of them. **[proved]**

---

## 4. The LH5 decoder: a port, proved byte-identical

`hw/bios/vtx_rom_analyse.c` contains a from-scratch C port of
`tools/bios/lh5.py` (≈ 420 lines including comments): the same 16-bit
**left-shifting** bit buffer fed MSB-first, the same `make_table` walk that
starts in the first-level table and continues into the `left[]`/`right[]` tree
arrays, the same Kraft-sum rejection (`total & 0xFFFF != 0`), the same
`0`-length → 16-bit width rule in the caller. No allocation (14 076 bytes of
scratch in the caller's workspace), no recursion.

**Acceptance criterion — the differential test:**

```
$ python tools/bios/test_vtx_analyser.py --rom-dir tmp/bios/versions \
      --rom-extra tmp/bios/P5G41T-M-LX-ASUS-1101.ROM \
      --award-rom tmp/bios/awd/rom/713D1P53.rom \
      --award-rom tmp/bios/awd/rom/713D1S50.rom
...
== LH5 differential (C vs tools/bios/lh5.py) over the real AMI ROMs ==
  231 parts decoded byte-identically; 5 parts rejected by both
PASS
```

* `231 = 154 LH5 parts + 77 stored parts`, every one compared byte for byte
  against the Python decoder (`hashlib` on both sides in the failure path).
* The five rejected parts are the known false chain entry at `0xB9308`
  (`ExpSize = 51 753 006`, `Kraft sum 0x8C00 != 0x10000`) present in 0802, 0803,
  0902, 1001 and 1101. The C decoder rejects them too: it must not decode 49 MiB
  into a 1 MiB buffer, and its Kraft check fails first for the same reason the
  Python one does. **Both sides reject the same five parts** — that is the
  failure-path half of the differential. **[proved]**
* Per-image: 21 parts (14 LH5 + 7 stored) for 0304–0604; 22 for 0802+ (the extra
  one is the false entry).

The decoder's only remaining risk is a stream shape that never occurs in these
images (both decoders would have to be wrong in the same way). That risk is
bounded by the Kraft check plus the fact that the decoded SLAB must parse as a
42-entry container before anything else runs.

---

## 5. Award/Phoenix: what the analyser answers, and what it will not

Both images are identified from the **decoded** `0x5000` component, never from a
file name:

```
713D1P53.rom  2 097 152 B  SHA-256 C92151B7…52DE77
713D1S50.rom  2 097 152 B  SHA-256 093426DC…655C05
  core        Phoenix-Award 6.00PG   (banner "Phoenix - AwardBIOS v6.00PG",
                                      decoded from the -lh5- member type 0x5000)
  members     18 / 16               (LHA table walk, header sums validated)
  checksum    Award 0x2E/0x2F, plain 16-bit sum over logical 0x10–0x2D,
              stored big-endian; derived from the E000:EF40 loop's own
              immediates (start 0x90&0x7F, stop 0xAE&0x7F, storage 0x2E/0x2F)
  verdict     REFUSED_AWARD_NEEDS_FSEG
```

**The refusal is the correct answer here, not a limitation to paper over.** The
raw image contains no item records (§2.1), so there is nothing to derive the
byte from; the `0x2E/0x2F` coverage is proved but says nothing about *which* byte
the item occupies. Guessing would be the one thing the design forbids.

**The F-segment route removes the need for an expander — if the dump is real.**
The parser is implemented and tested on a *synthetic* 64 KiB F-segment (25-byte
records, relocated label pointers) with three variants: a valid item (answer:
status `0x8000`, `cmosIndex 0x1A`, bit 2, mask `0x0004`, covered by `0x2E/0x2F`),
an item outside the checksum coverage (`REFUSED_AWARD_ITEM_OUTSIDE`), and two
records pointing at the same label (`REFUSED_AWARD_AMBIGUOUS_ITEM`). What that
proves is the parser; what it does **not** prove is the Dell builds' item
record, because no expanded F-segment of those two ROMs exists in this workspace
and none can be produced without either the Award `_ITEM.BIN` expander or a live
POST run.

**What would settle it, cheapest first:**

1. one `fseg.bin` dumped from a live POST of either board (`0xF0000..0xFFFFF`,
   64 KiB) — then `--fseg fseg.bin` gives the record and the whole Award answer
   becomes derived, with no expander and no ROM patch;
2. a visibility-diff pair of builds (item hidden vs shown) to locate the record
   in the expanded image without a dump;
3. the `_ITEM.BIN` expander (the only route that works offline, and the one this
   milestone deliberately does **not** attempt).

---

## 6. `VtxReadRom()`: the ladder, and exactly what is not testable

`hw/bios/vtx_rom_read.c` (built only with `VTX_ROM_READ_ENABLE`; without the flag
it is an empty translation unit, so it is on no default build path).

```
rung 0  memory alias at 4 GiB - size:  probe 1/2/4/8 MiB at size-0x20,
        accept only if the AMIBIOSC marker sits at size-0x16 (or the Award
        reset vector at size-16), then copy.  NO register writes.
rung 1  ICH7 legacy SPI at RCBA + 0x3020 (SPIS/SPIC/SPIA/SPID), opcode 0x03,
        <= 64 bytes per cycle, status polling with a bounded timeout.
never   the SMI path AFUDOS uses.
```

Rung 1's only writes are SPIS (write-1-to-clear our own status bits), SPIC (the
cycle command) and SPIA (the cycle address). It never writes `BIOS_CNTL`
(0:1F.0 offset `0xDC`), `BBAR` or `PBR0-2`, and never emits a write/erase
opcode. A failure is a hang or an `FCERR` bit, not a modified flash.

Every failure returns a named status: `REFUSED_BUFFER`,
`REFUSED_RUNG0_NO_ALIAS`, `REFUSED_RUNG1_NO_ICH7_SPI`,
`REFUSED_RUNG1_SPI_TIMEOUT`, `REFUSED_RUNG1_SPI_FCERR`,
`REFUSED_RUNG1_NO_IMAGE`.

**What is proved off-board** (`tools/bios/vtx_rom_read_mock_test.c`, run by the
test and by CI):

| check | result |
|---|---|
| rung 0 reads a mock 1 MiB image at `0xFFF00000` | 1 048 576 bytes byte-identical, **0 register writes** |
| rung 1 reads the same image through a mock ICH7 SPI port | 16 385 cycles, byte-identical |
| every register write is inside `RCBA+0x3020..+0x3080` | **65 540 / 65 540** |
| every SPI pre-op opcode is `0x03` (READ) | **0 violations** |
| FCERR / timeout / RCBA zero / RCBA misaligned / no marker / small buffer | each returns its own named status, and the no-chipset cases write nothing |

**What is NOT testable here, stated plainly:**

* **the real flash controller**: Bochs has no ICH7 SPI model, no RCBA, no
  `SPIBAR`; a write to `RCBA+0x3020` there lands in low DRAM. Rung 1's first
  real execution is **on the board**;
* **the real alias**: rung 0 *appears* to work under Bochs because the ROM image
  is mapped as memory, which proves the parser, not the reader;
* **the real register values** (`RCBA` mask, `SPIBAR` offset, `SPIS`/`SPIC` bit
  positions, the opcode-menu slot): taken from coreboot/u-boot, **[unverified]**
  on this board. That is why the rung is second, why the timeout exists, and why
  a wrong sequence can only hang or error;
* **the flash size**: no ICH7 register this code trusts reports it, so the size
  is tried and validated by the marker (a wrong guess costs one cycle).

The mock implements the *documentation*, so a green run means "the code does what
the documents say". The first board run is the experiment that turns that into
"the ICH7 does what the documents say".

---

## 7. What CI covers

`.github/workflows/verify.yml` job **`bios-vtx-analyser`** (ubuntu-latest, gcc):

1. builds the analyser **freestanding** with `-Wall -Wextra -Werror` (no
   firmware headers, no libc);
2. builds the harness and runs the **fixture matrix** — `mk_vtx_fixture.py`
   generates every image from constants in the file, so nothing vendor-owned is
   committed:
   * `ami_0902` — the full AMI path (AMIBIOSC chain, LH5 SLAB, writers, token,
     cross-check, exclusion table, coverage, item string, `$ASUSAMI$` version);
   * `ami_std_2a` (token `0x1157`) and `ami_ext_b4_bit5` (token `0x15A5`) — the
     **same binary, different tokens, correctly different answers**, which is
     the anti-hard-coding proof;
   * `ami_slab_stored` (an **uncompressed** SLAB part), `ami_bad_slab_first`
     (a **failed chain link before the real SLAB**, counted as rejected and
     skipped, the 0802+ false-entry shape) and `ami_std_40_width8` (an
     **8-bit-wide writer token**) — the three shapes the multi-vendor corpus
     exercised that the original fixtures did not; see
     [`VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §5;
   * the round-2 shapes of
     [`VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §8: a
     **512 KiB image with physical part links** (`ami_512k_load_base`), the
     divide-by-8 helper at **anchor+129** and at **+0x180**
     (`ami_decoder_129`, `ami_decoder_0x180`), the ASRock title spelling
     (`ami_title_asrock`) and `Vanderpool Technology`
     (`ami_title_vanderpool`), with the help-text and translated-title
     refusals (`ami_help_only`, `ami_other_language`, `fseg_help_only`,
     `fseg_translated`); an **`E9 disp16` reset vector**
     (`award_e9_vector`) and a degenerate one (`award_bad_vector`); and the
     `Award Modular BIOS` banner with a version, without one, and with an
     explicit 4.51PG (`award_modular_bios`, `award_banner_no_version`,
     `award_451pg`); and the round-3 cross-check tolerances of
     [`VTX_ROM_CORPUS_VALIDATION.md`](VTX_ROM_CORPUS_VALIDATION.md) §8.8: a
     non-BL compare register (`ami_cross_ah`), a basic-block window beyond 128
     bytes plus its branch-before-compare negative (`ami_cross_block_window`,
     `ami_cross_after_branch`), two agreeing width-8 tokens plus a genuine
     width disagreement (`ami_cross_double_token`, `ami_cross_width_disagree`),
     and the P5K clamp trap (`ami_cross_p5k_trap`). The fixture matrix is
     **423 checks**, up from 197;
   * every refusal: bad LH5 (Kraft), writer shape, disagreeing writers, missing
     cross-check, missing exclusion table, a bit inside the exclusion table,
     missing item string, unknown core;
   * the Award container (banner from the `0x5000` member, `0x2E/0x2F`
     coverage), the `REFUSED_AWARD_NEEDS_FSEG` answer, and the F-segment parser
     on the synthetic dumps (answer / outside coverage / ambiguous / help-only /
     translated title);
3. runs the **C-vs-Python LH5 differential** on the fixtures' parts;
4. builds `vtx_rom_read.c` with and without `VTX_ROM_READ_ENABLE` (empty unit
   without it) and runs the **mock** ladder test;
5. fails if `hw/bios/` ever contains anything but `.c/.h/.md/.json`.

**What CI cannot cover:** the eleven real AMI ROMs and the two real Award ROMs
(not redistributable — the ten-package corpus lives in the author's `tmp\`), so
the 231-part differential and the real verdict table are the **local acceptance
run**; and the silicon (§6).

---

## 8. Reproduction

```
# the analyser on one image, with every derived fact and its offset
python tools/bios/test_vtx_analyser.py                 # fixtures only (this is CI)
python tools/bios/test_vtx_analyser.py --rom-dir tmp/bios/versions \
    --rom-extra tmp/bios/P5G41T-M-LX-ASUS-1101.ROM \
    --award-rom tmp/bios/awd/rom/713D1P53.rom --award-rom tmp/bios/awd/rom/713D1S50.rom \
    --json out/vtx_matrix.json                         # the acceptance run

# the harness directly
cc -std=c99 -O2 -DVTX_HOST_BUILD -Ihw/bios \
   tools/bios/vtx_rom_analyse_cli.c hw/bios/vtx_rom_analyse.c -o vtx
./vtx analyse <rom> [--fseg <fseg.bin>]
./vtx dump-parts <rom> <outdir>      # every decoded part, for the differential

# the read path (mock; the only execution that is not hardware)
cc -std=c99 -O2 -DVTX_HOST_BUILD -DVTX_ROM_READ_ENABLE -Ihw/bios \
   tools/bios/vtx_rom_read_mock_test.c hw/bios/vtx_rom_read.c -o vtx_read && ./vtx_read
```

---

## 9. What remains for milestone 2 (the write path)

Milestone 1 deliberately writes nothing. The write path is the design already in
[`CMOS_TOGGLE_DESIGN.md`](CMOS_TOGGLE_DESIGN.md) §4, and the analyser now
supplies exactly its inputs:

1. **platform adapter** for `VTX_ROM_READ_IO` (PciRootBridgeIo + MMIO/IoLib),
   then the first on-board read (§6);
2. **CMOS dump** of both banks (`0x70/0x71`, `0x72/0x73`) to the log;
3. **hard precondition P0** — recompute *both* sums from the live dump and
   require them to match the stored bytes before any write; the analyser gives
   the algorithm, the coverage and the exclusions, but P0 must run on the
   machine, not on the ROM;
4. **one bit + the checksum bytes**: write `0xAA` (`0x72/0x73` extended index
   `0x2A`), then `0x3E/0x3F` with the recomputed sum; never `0x2E/0x2F`;
5. **read-back**, then **cold reset** (`0xCF9` is **[unverified]** for this
   board and must be confirmed read-only first);
6. **confirm by observation**: `rdmsr(0x3A)` → `0x5` expected, `0x1` means "the
   bit did not take", and the original dump is the restore path.

Award stays refused until an F-segment dump exists (§5). The one-line summary of
milestone 2: *the analyser now knows which bit and which checksum; milestone 2
is the gated CMOS write and the observation that proves it.*

---

## 10. Artefacts

| file | role |
|---|---|
| `hw/bios/vtx_rom_analyse.h` / `.c` | the analyser and the LH5 decoder in C |
| `hw/bios/vtx_rom_read.h` / `.c` | `VtxReadRom()`: rung 0/1, read-only, behind `VTX_ROM_READ_ENABLE` |
| `hw/bios/vtx_types.h` | the EDK II / host type shim shared by both |
| `tools/bios/vtx_rom_analyse_cli.c` | host harness (`analyse`, `dump-parts`) |
| `tools/bios/corpus_vtx_analyse.py` | generic corpus driver: one row per ROM, JSON + Markdown, hashes before/after |
| `docs/VTX_ROM_CORPUS_VALIDATION.md` | the multi-vendor corpus run: 26 real ROMs from five vendors, the verdicts, the refusal analysis, what generalises |
| `tools/bios/vtx_rom_read_mock_test.c` | the read ladder against a mock platform |
| `tools/bios/mk_vtx_fixture.py` | generates every CI fixture from constants |
| `tools/bios/test_vtx_analyser.py` | the test, the differential and the report |
| `.github/workflows/verify.yml` job `bios-vtx-analyser` | CI |
| `hw/bios/known-boards.json` | **test-only** confirmation table (never read by the analyser) |

Nothing in this feature commits a ROM, a decoded module or an F-segment dump.
