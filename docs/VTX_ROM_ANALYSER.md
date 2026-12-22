# The VT-x ROM analyser — milestone 1 implemented

**Status:** milestone 1 (the analyser and the read-only reader) is
**implemented and host-tested**; milestone 2 (the gated CMOS write, read-back
and cold reset) is implemented in the boot menu's `[V]` flow and
**emulation-proven** (`docs/VTX_ENABLE_FLOW.md`), but **no board has been
written**.  The analyser itself never writes: its contract is §9, and the
write path is the caller's.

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
| Award/Phoenix: is the item derivable from the ROM alone? | **Yes, on two layouts.** The analyser decodes `_EN_CODE.BIN` (type `0x4029`) with its own LH5 decoder and turns the VT title into an `(index, group)` selector. It then finds the 25-byte records either in `_ITEM.BIN` (type `0x40B5`, the Dell layout) **or** in the F-segment half of the `0x5000` System BIOS member (the Gigabyte layout), following that image's own page table: the pointer is at member offset `0x1F85D` (F000:F85D). Both Dell images answer `cmosIndex 0x44`/mask `0x0010`/bit 4; the Gigabyte builds answer `0x1B`/`0x0004`/bit 2 from an embedded record whose covering loop is the logical `0x10–0x2D` window. An F-segment dump is still preferred when supplied (§5). |
| Why is Award cheap and AMI expensive? | **Verified.** The 25-byte records are not in the raw ROM *as plain bytes* — they are inside the LH5 `_ITEM.BIN` member, whose label references are `(index, group)` selectors into the LH5 `_EN_CODE.BIN` pool — so Award needs the same C decoder AMI does, applied twice. §2 and §5. |
| Can the reader be tested? | **The protocols can, the silicon cannot.** Rung 0-3 logic, the marker validation, every refusal and the read-only property are proven against a mock platform; all three SPI rungs have also been executed in Bochs (patch 0009 for ICH7, patch 0010 for AMD SB and nVidia MCP) and the unmodified reader's 1 MiB dump hashes equal the backing flash.  The first execution on real hardware is still on the board (§6). |
| What does CI cover? | The analyser's whole path on **generated fixtures**, every refusal, the C-vs-Python LH5 differential, and the read ladder against the mock. It cannot cover the real ROMs (not redistributable) or silicon (§7). |
| Does it handle AMD-V (SVM) too? | **Yes, since version 4.** The second target is **`VM_CR`, MSR `0xC0010114`** (bit 4 `SVMDIS`, bit 3 `LOCK`), its setup gate and that item's CMOS byte/bit. Real K8/K10 images answer: M2A-VM 5001/2302 extended `0x18`/0, M3A32-MVP Deluxe `0x4D`/1, Crosshair 1207 `0x43`/0. A BIOS that never writes `VM_CR` is the positive **`NO_GATE`** answer, not a refusal. See [`AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md). |
| Does it handle Phoenix/TrustedCore? | **Yes, since version 5 — and it refuses rather than answering.** The `.WPH` image, the BCP module chain, LZINT and the `TEMPLAT`/`STRINGS` item decode; on the three HP `sp48125` images the item's token `0x0120` is consumed by code that writes MSR **`0xC0011000`** bit 12, and no `VM_CR` write exists, so the result is `REFUSED_TC_GATE_NOT_VM_CR`. The token→CMOS map is not decoded, so a `VM_CR`-writing TrustedCore image would stop at `REFUSED_TC_TOKEN_UNRESOLVED` — the named open gap. See [`TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md) and §14. |

---

## 1. The API

`hw/bios/vtx_rom_analyse.h` — two entry points, one result per analysis, no
allocation:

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

UINT32
VtxRomScan (
  IN  CONST UINT8       *File,         /* a file that may hold >1 core    */
  IN  UINT32            FileSize,
  OUT VTX_ROM_REGION    *Regions,      /* offset/size/core/route          */
  IN  UINT32            Capacity       /* VTX_MAX_CORES = 8               */
  );
```

`VtxRomAnalyse` is the one-image call; `VtxRomScan` bounds the firmware cores
inside a file and the caller analyses each slice.  Version 3 of the result adds
the setup-item bit map, the hidden/absent label and the labelled revision
transfer (round 9, §12); version 2 added the route, the defaults-outside-options
flag and the per-core scan.

The result carries the requested fields and the provenance that makes each one
checkable:

| field group | contents |
|---|---|
| identity | `Target` (`NONE`/`AMI_CMOS`/`AWARD_CMOS`), `Core` (`AMI95`/`Phoenix-Award 6.00PG`/unknown), `Vendor`, `BiosVersion` |
| the answer | `Bank`, `CmosIndex`, `CmosMask`, `CmosBit`, `FieldWidth`, `SetupToken` |
| AMD SVM | `SvmWriterCount`, `SvmWriterSites[]`, `SvmWrmsrSites[]`, `SvmReadSites`, `SvmCrValueExpected`, `SvmCrValueOther`, `SvmCrValueHasOther`, `SvmCpuidCheck`, `SvmCpuidSite`, `SvmCpuidOther*`, `SvmGateSource`, `SvmGateSite`, `SvmGateValue`, `SvmNoGate`; target `VTX_TARGET_AMD_SVM` |
| AMI container | `AmiAbcRomOffset`, `AmiPartCount`, `AmiSlabPartRomOffset`, `AmiSlabSize`, `AmiPostCsegDecoded`, `AmiRunCsegDecoded` |
| writers | `WriterCount`, `WriterSites[]`, `TokenSites[]`, `SetupReaderAddress`, `CrossCheckToken`, `CrossCheckSite` |
| checksums | up to two `VTX_CHECKSUM` records (kind, logical storage bytes, start/end, `LastSummed`, `BytesSummed`, `CoversTarget`, 0–128 exclusions, site), plus the selected `ChecksumKind`, `CoverageStart/End`, `ChecksumSites[2]`; the Award loop's raw immediates are in evidence |
| Award item | `AwardStatus`, `AwardBiosDefault`, `AwardSetupDefault`, `AwardRecordFsegOffset`, `AwardLabelFsegOffset`, `AwardItemSource` (1 F-segment, 2 `_ITEM.BIN`, 3 embedded), `AwardDefaultsOutsideOptions` |
| bit map | `MapClaims[]` (token, bank-absolute `StartBit`, `Width`, source, site), `MapClaimCount` (stored) / `MapClaimsSeen` (examined), `MapCallSites`, `MapComplete`, `MapTruncated`, `MapVerdict` (unknown/free/collides), `MapCollision*` (token, bank, index, mask, site), `Presence` (unknown/visible/hidden/absent) |
| provenance | `Provenance` (`derived`/`inferred_from_revision`) and, for an inference only, `Inferred*` (bank, index, mask, bit, width, source version, source SHA-256, agrees-with-own-token) — an inferred result keeps `Refused=TRUE` and `Target=NONE` |
| verdict | `Refused`, `Refusal` (named enum), `Reason` (static string), `ReasonDetail` (dynamic detail) |
| evidence | `Evidence[64]`, each a fact name plus three separate offsets: `RomOffset`, `PartRomOffset`, `DecodedOffset` |

Refusal codes are named per failure, so a test asserts on a code and a log shows
a sentence: `REFUSED_AMI_NO_ABC`, `REFUSED_AMI_BAD_CHAIN`,
`REFUSED_AMI_LH5_FAILED`, `REFUSED_AMI_NO_SLAB`, `REFUSED_AMI_NO_POST_CSEG`,
`REFUSED_AMI_NO_WRITER`, `REFUSED_AMI_AMBIGUOUS_WRITER`,
`REFUSED_AMI_WRITER_SHAPE`, `REFUSED_AMI_NO_CROSS_CHECK`,
`REFUSED_AMI_NO_DECODER`, `REFUSED_AMI_NO_BANK_ROUTE`,
`REFUSED_AMI_NO_CHECKSUM`, `REFUSED_AMI_CHECKSUM_NOT_COVER`,
`REFUSED_AMI_NO_ITEM_STRING`, `REFUSED_AWARD_NOT_AWARD`,
`REFUSED_AWARD_NO_SYSTEM_BIOS`, `REFUSED_AWARD_NO_CHECKSUM` (no loop at all),
`REFUSED_AWARD_CHECKSUM_SHAPE` (loop start, shape not recognised),
`REFUSED_AWARD_NEEDS_FSEG`, `REFUSED_AWARD_NO_ITEM`,
`REFUSED_AWARD_AMBIGUOUS_ITEM`, `REFUSED_AWARD_ITEM_OUTSIDE`,
`REFUSED_AMI_MAP_COLLIDES` (another setup item claims the derived bit — §12),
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

### 2.1 Award: the records are in the ROM, inside an LH5 member

* **The raw ROM has no plain 25-byte record array.** `_ITEM.BIN` is an `-lh5-`
  member (3,117 / 3,126 bytes stored), so a scan of the ROM's bytes cannot see a
  record. The earlier `award_item.py --item` measurement that reported "longest
  valid run 0" was run on the **decoded** module — entropy 4.01, and no 25-byte
  alignment yields three consecutive records whose
  `pointerToHeader`/`pointerToHelp` resolve *as offsets* — but the resolution
  test was the wrong one for this core: the fields are `(index, group)`
  selectors into the `_EN_CODE.BIN` string pool, so no offset test can pass.
  **[proved — §6.2 of the Award document; the table is 25 bytes and resolves
  308/308]**
* **So the analyser decodes the member, then reads the records.** `_ITEM.BIN`
  (module id `0x40B5`) decodes to 7,840 / 7,872 bytes; the setup engine's own
  page-boundary table (`F000:0AB3` in the decoded `0x5000` component) gives the
  14 page ranges, and every range is a multiple of 25. That is the ROM route
  implemented in `AwardFindItemInRom` and proved on both images. **[proved]**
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

## 5. Award/Phoenix: what the analyser answers, from the ROM or from a dump

Both images are identified from the **decoded** `0x5000` component, never from a
file name:

```
713D1P53.rom  2 097 152 B  SHA-256 C92151B7…52DE77
713D1S50.rom  2 097 152 B  SHA-256 093426DC…655C05
  core        Phoenix-Award 6.00PG   (banner "Phoenix - AwardBIOS v6.00PG",
                                      decoded from the -lh5- member type 0x5000)
  members     18 / 16               (LHA table walk, header sums validated)
  checksum    Award CMOS loop, plain 16-bit sum over logical 0x10–0x2D,
              stored big-endian at 0x2E/0x2F; derived from the E000:EF40
              loop's own immediates (raw start 0x90, raw stop 0xAE, raw
              storage 0xAE/0xAF; the raw index carries the NMI-disable bit,
              so logical 0x90 & 0x7F = 0x10)
```

**Three routes, and the dump is preferred when the caller has one.**

| route | when | what it parses | `award_item_source` |
|---|---|---|---|
| F-segment dump | `--fseg` supplied | the 25-byte records in the caller's expanded image; label found by scanning the dump | `1` |
| **ROM alone, `_ITEM.BIN`** | no dump, `0x40B5` present | decodes `_ITEM.BIN` (type `0x40B5`) and `_EN_CODE.BIN` (type `0x4029`) with the analyser's own LH5 decoder, then matches the record's `(index, group)` selector against the title in the string pool | `2` |
| **ROM alone, embedded** | no dump; tried after `_ITEM.BIN` misses, whether or not a `0x40B5` member exists | decodes every eligible LH5 member (System BIOS first), follows each one's `u16` at `+0x1F85D` to its F-segment page table, and matches the same selectors on the records at `F000:start+25·k` | `3` |

The ROM routes are not heuristics: the setup engine in the decoded `0x5000`
component walks the records with `add bx,0x19` and reads `[bx+8]`/`[bx+9]`
exactly as `awdbedit`'s struct says, and `_EN_CODE.BIN` starts with a group
directory (`u16` group count at `+0x10`, the tables at `+0x12`).
`AWARD_PHOENIX_VTX_TRACE.md` §6.2/§6.3 have the derivations and the evidence.
Both Dell builds answer:

```
713D1P53.rom  award_item_source=2  record _ITEM.BIN+0x14BF  status=0x0000
              cmosIndex=0x44 (68)  cmosMask=0x0010  bit 4  defaults 0/0
713D1S50.rom  award_item_source=2  record _ITEM.BIN+0x14DF  status=0x0000
              cmosIndex=0x44 (68)  cmosMask=0x0010  bit 4  defaults 0/0
coverage      0x10–0x2D does NOT cover 0x44, so coverage_covers_target=0:
              a flip needs no checksum rewrite
```

The Gigabyte layout answers the same fields with a different source:

```
giga_g31s3l.rom  award_item_source=3  record 0x5000+0x106C1 (F000:06C1)
                 status=0x0000  cmosIndex=0x1B  cmosMask=0x0004  bit 2  defaults 0/0
                 page table F000:1883 (pointer 0x1883)
coverage         0x10–0x2D covers 0x1B -> Award CMOS loop must be rewritten
```

The four 1 MiB-class Gigabyte builds answer this way, with the item byte
`0x1B` inside the `0x10–0x2D` loop.  The two 945-era boards
(`giga_8i945gmbx`, `giga_945ps3`) were round-6 `REFUSED_AWARD_NO_CHECKSUM`;
round 7 found that their loop reads CMOS through a `mov sp; jmp helper` thunk
(helper at `0x6A144` contains `E6 70 … E4 71 … C3`), so the same derivation
applies and both answer from their embedded record.  §6.3 of the Award
trace has the six rows; the round-7 corpus report §12.2.1 has the current
reading.

There can be **two** Award loops, and the item picks the one that covers its
byte.  Many boards carry a second 0x40–0x7C window (raw 0xC0…0xFB, stored at
raw 0xFD/0xFE): when the item is at `0x44` or `0x62`, that loop is selected;
when it is `0x1B`, the first 0x10–0x2D loop is selected.  The old code stopped
at the first loop, which is why 14 existing answers used to say “no checksum”.

The record's address is the same `0x14BF` the MSR `0x3A` gate loads into `SI`
(`E000:4437`), which is the strongest cross-check available without hardware.

**Uncovered bytes answer, they do not refuse.** The old Award code refused with
`REFUSED_AWARD_ITEM_OUTSIDE` when the item's byte fell outside `0x10–0x2D`.
That was over-conservative: a byte no located sum covers needs no repair, so
the answer is *better*, not unknown. The analyser returns success with
`coverage_covers_target=0` and `checksum_kind=none`; a covered byte names
`Award CMOS loop` and sets the flag.  The enum/name are now logical coverage,
not the old 0x2E/0x2F constant.

**The F-segment parser is still tested and still the runtime truth.** The
synthetic 64 KiB dumps exercise it: a valid item (status `0x8000`,
`cmosIndex 0x1A`, bit 2, mask `0x0004`, covered by the `0x10–0x2D` loop), two
records pointing at the same label (`REFUSED_AWARD_AMBIGUOUS_ITEM`), and the
help-only/translated negatives.  A real dump, if supplied, reports
`award_item_source=1` and is preferred over both ROM routes.

**Fixtures.** `award_item_table.rom` carries a synthetic `_ITEM.BIN` +
`_EN_CODE.BIN` as ordinary LH5 members (never a vendor byte): two decoy records
(wrong help selector, empty `cmosMask`) must be rejected and the third must
answer `cmosIndex 0x44`/mask `0x0010` at `_ITEM.BIN+0x42` with
`coverage_covers_target=0`. `award_item_no_en.rom` / `award_item_no_item.rom`
drop one member and must fall back to `REFUSED_AWARD_NEEDS_FSEG` instead of
inventing an item.  `award_embedded_item.rom` is the Gigabyte shape: no
`_ITEM.BIN`, a 0x5000 member whose F-segment half carries the page table at
`F000:1883` and the records at `F000:0335`; a decoy with the wrong help
selector precedes the answer, which must be `award_item_source=3`,
`cmosIndex 0x1B`/mask `0x0004`, `coverage_covers_target=1`.  The decompressed
table itself is also parsed by `award_item.py --item … --strings …` in the same
test.

Round-7 fixtures pin the new tolerances: `award_ext_checksum.rom` and
`award_two_loop_select.rom` carry the `jbe`/two-window spelling and prove the
selected window/storage; `award_thunk_checksum.rom` puts the CMOS pair behind a
`mov sp; jmp` helper and `award_thunk_bad_target.rom` points that helper at
zeros (must stay `REFUSED_AWARD_CHECKSUM_SHAPE`); `award_no_checksum.rom` is the
distinct `REFUSED_AWARD_NO_CHECKSUM` true-negative; `award_item_defaults16.rom`
accepts a record whose defaults are outside its option range and labels it;
`award_both_routes.rom` / `award_both_routes_empty.rom` prove the
always-try-both route and its negative; `container_two_cores.rom` yields two
regions/verdicts and `ami_4mib_container.rom` one 4 MiB core.

---

## 6. `VtxReadRom()`: the ladder, and exactly what is not testable

`hw/bios/vtx_rom_read.c` (built only with `VTX_ROM_READ_ENABLE`; without the flag
it is an empty translation unit, so it is on no default build path).

```
rung 0  memory alias at 4 GiB - size:  probe 1/2/4/8 MiB at size-0x20,
        accept only if the AMIBIOSC marker sits at size-0x16 (or the Award
        reset vector at size-16), then copy.  NO register writes.
rung 1  ICH7 legacy SPI at RCBA + 0x3020 (SPIS/SPIC/SPIA/SPID), READ taken
        from the OPMENU slot that holds 0x03, SPIA address, DS set,
        <= 64 bytes per cycle, status polling with a bounded timeout.
rung 2  AMD SB SPI at PCI 0:14.3, BAR from config 0xA0 masked 0xFFFFFFE0,
        legacy 8-byte FIFO (opcode 0x03 at BAR+0, counts at +1, execute at +2,
        data/address at +0x0C, pointer at +0x0D).
rung 3  nVidia MCP SPI: SMBus device of class 0x0c05, BAR from config 0x74
        masked 0xFFFF0000, five GPIO bits at BAR+0x530, mode-0 bit-bang.
never   the SMI path AFUDOS uses.
```

Rung 0 runs first.  If no alias candidate validates, the PCI IDs select
**exactly one** SPI backend; an unrecognised ID returns
`REFUSED_NO_KNOWN_SPI_CHIPSET` with `1F.0=` and `14.3=` in `Result.Detail` and
issues no MMIO write.  The full register sequences, citations and safety
analysis are in [`SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md).

The only writes in the SPI rungs are cycle registers: ICH7 `SPIS` (write-1-to-
clear our own status), `SPIC` (cycle command) and `SPIA` (address); AMD the
opcode byte at `BAR+0x00` (literal `0x03`), the count byte at `BAR+0x01`, the
execute/FIFO-reset byte at `BAR+0x02`, and the address bytes at `BAR+0x0C`;
nVidia only the GPIO byte at `BAR+0x530` bits 0-3.  They never write
`BIOS_CNTL` (0:1F.0 offset `0xDC`), `BBAR`, `PBR0-2`, `OPMENU`, the AMD
`SpiAccessMacRomEn`/`SpiHostAccessRomEn` bits or the AMD restricted-command
registers, and never emit a program/erase/write-status opcode.  A failure is a
timeout or a refusal, not a modified flash.

Every failure returns a named status, for example `REFUSED_BUFFER`,
`REFUSED_RUNG0_NO_ALIAS`, `REFUSED_NO_KNOWN_SPI_CHIPSET`,
`REFUSED_SPI_BAR_INVALID`, `REFUSED_SPI_CONTROLLER_DISABLED`,
`REFUSED_RUNG2_AMD_NO_SMBUS`, `REFUSED_UNSUPPORTED_SPI_GENERATION`,
`REFUSED_SPI_TIMEOUT`, `REFUSED_SPI_ERROR`, `REFUSED_RUNG3_NV_NO_SMBUS`,
`REFUSED_RUNG3_NV_LPC_BOOT`, `REFUSED_RUNG3_NV_NO_BUS_GRANT`,
`REFUSED_RUNG1_NO_IMAGE`, `REFUSED_RUNG2_NO_IMAGE`, `REFUSED_RUNG3_NO_IMAGE`.

**What is proved off-board** (`tools/bios/vtx_rom_read_mock_test.c`, run by the
test and by CI; 115 checks):

| check | result |
|---|---|
| rung 0 reads a mock 1 MiB image at `0xFFF00000` | 1 048 576 bytes byte-identical, **0 register writes** |
| rung 1 reads the same image through a mock ICH7 SPI port | 16 385 cycles, byte-identical, opcode from `OPMENU` slot 2 |
| rung 1 still works when `0x03` is moved to `OPMENU` slot 5 | succeeds and reports `opmenu#5` |
| rung 2 reads a mock 1 MiB AMD image after rejecting 512 KiB | 131 080 bus cycles, byte-identical, no 32-bit `SPI_Cntrl0` write |
| rung 3 reads a mock 2 MiB MCP image after rejecting 512 KiB and 1 MiB | 515 transactions, byte-identical, first byte `0x03` only |
| every register write is inside the selected controller window | **0 outside**, **0 forbidden** (OPMENU/BBAR/PBR, AMD protection, GPIO neighbours) |
| FCERR / timeout / bad BAR / disabled controller / missing SMBus / LPC strap / no grant / no marker / small buffer | each returns its own named status, and every pre-write refusal writes nothing |

**What is NOT testable here, stated plainly:**

* **the real silicon**: the three controllers are modelled in Bochs (patch
  `0009` for ICH7, patch `0010` for AMD SB and nVidia MCP), and the
  unmodified reader reads a synthetic 1 MiB flash byte-identically through
  each (`spi_probe.py --mode reader`, `reader-amd`, `reader-nv`).  A model
  is not a board: real SB700/MCP register corners, ROM Armor, GPIO routing and
  read timing are still unproven.  The first board run remains the experiment;
* **the real alias**: rung 0 *appears* to work under Bochs because the ROM image
  is mapped as memory, which proves the parser, not the reader;
* **the real register values** (`RCBA`/BAR masks, `SPIS`/`SPIC`/`SPI_Cntrl0`
  bit positions, the OPMENU slot, the GPIO bit assignment): taken from flashrom
  and coreboot, **[unverified]** on any particular board.  That is why every
  backend validates its BAR and access bits before a write, why every poll has a
  timeout, and why a wrong sequence can only hang, error, or produce bytes that
  fail the marker;
* **the flash size**: none of the three controllers exposes a size this code
  trusts, so 512 KiB/1/2/4 MiB (AMD, nVidia) or 1/2/4/8 MiB (ICH7) is tried and
  validated by the marker (a wrong guess costs one probe).  The Bochs arms run
  the 1 MiB case; the 512 KiB and 2/4 MiB paths are exercised by the mock.

The mock implements the *documentation*, and the Bochs models implement the
same sources, so a green run means "the code does what those sources say".  The
first board run is the experiment that turns that into "the controller does
what the documents say".  The models were added by `hw/bochs/patches/0010`; see
[`SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5 for the arm table and for what
the emulator still cannot cover.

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
     **504 checks**, up from 455 in round 6 (the `award_embedded_item` image and
     the embedded-route assertions: source 3, `cmosIndex 0x1B`/bit 2, and
     `coverage_covers_target=1`); the round-7 additions are below;
   * the round-7 shape and container tolerances: `award_ext_checksum` /
     `award_two_loop_select` (jbe, two logical windows, second-loop selection),
     `award_thunk_checksum` / `award_thunk_bad_target` (thunked CMOS helper and
     its negative), `award_no_checksum` / `award_checksum_shape` (the two
     distinct refusals), `award_item_defaults16` (defaults outside the option
     range), `award_both_routes` / `award_both_routes_empty` (both item routes
     always tried, and the negative), `container_two_cores` / `ami_4mib_container`
     (two cores in one file; one 4 MiB core);
   * the AMD SVM matrix (version 4): the AMI token shape and the M3A32 inline
     shape, the Award direct call gate, `NO_GATE` on both cores, the no-CPUID,
     read-only and gate-shape refusals, the AMD map collision/free controls and
     the `AMD Virtualization` / `Secure Virtual Machine Mode` / `SVM Mode`
     titles.  The gap-fix controls: `NO_GATE` identity from the decoded `0x21`
     title (`ami_amd_no_gate_title`) with its three negatives (title without the
     CPUID test, CPUID test without the title, title inside a help sentence),
     the Award writer inside the decoded `0x5000` member
     (`award_amd_member_writer`) with its generic-title corroboration, and the
     negatives that only the System BIOS member is scanned
     (`award_amd_other_member`, writer in `_EN_CODE.BIN`) and that a generic
     title with no writer refuses (`award_amd_generic_no_writer`).  The fixture
     matrix is now **928 checks, 0 failures** (885 before the TrustedCore
     core, 856 before that), and the LH5 differential is
     **123 parts** byte-identical (from 75) because every new AMI fixture is
     decoded by both implementations;
   * every refusal: bad LH5 (Kraft), writer shape, disagreeing writers, missing
     cross-check, missing exclusion table, a bit inside the exclusion table,
     missing item string, unknown core;   * the Award container (banner from the `0x5000` member, the CMOS checksum
     loop's derived coverage), the `REFUSED_AWARD_NEEDS_FSEG` fallback when the
     table members are absent, the **ROM route** (`award_item_table.rom`: two
     decoys rejected, `cmosIndex 0x44`/mask `0x0010` at `_ITEM.BIN+0x42`,
     `coverage_covers_target=0`), the **embedded ROM route**
     (`award_embedded_item.rom`: no `_ITEM.BIN`, `award_item_source=3`,
     `cmosIndex 0x1B`/bit 2, `coverage_covers_target=1`), and the F-segment
     parser on the synthetic dumps (answer / an uncovered byte answers /
     ambiguous / help-only / translated title);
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
./vtx scan <rom> [--fseg <fseg.bin>]  # one block per firmware core in the file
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

Award answers from the ROM alone now (§5): the write path for the Dell boards is
**CMOS byte `0x44`, bit 4**, with **no checksum to rewrite** (`0x44` is outside
the `0x10–0x2D` window).  That is not universal: boards that carry the second
0x40–0x7C loop and put the item at `0x44` or `0x62` do have a sum to rewrite,
and the analyser now names it.  The narrowest edit is still a single CMOS bit;
the analyser says whether a sum must be recomputed.  The one-line summary of
milestone 2: *the analyser now knows which bit and which checksum (or that
there is none); milestone 2 is the gated CMOS write and the observation that
proves it.*

---

## 10. Artefacts

| file | role |
|---|---|
| `hw/bios/vtx_rom_analyse.h` / `.c` | the analyser and the LH5 decoder in C |
| `hw/bios/vtx_rom_read.h` / `.c` | `VtxReadRom()`: rungs 0-3 (alias, ICH7, AMD SB, nVidia MCP), read-only, behind `VTX_ROM_READ_ENABLE` |
| `hw/bios/vtx_types.h` | the EDK II / host type shim shared by both |
| `tools/bios/vtx_rom_analyse_cli.c` | host harness (`analyse`, `scan`, `dump-parts`) |
| `tools/bios/corpus_vtx_analyse.py` | generic corpus driver: one row per ROM, JSON + Markdown, hashes before/after |
| `docs/VTX_ROM_CORPUS_VALIDATION.md` | the multi-vendor corpus run: 26 real ROMs from five vendors, the verdicts, the refusal analysis, what generalises |
| `tools/bios/vtx_rom_read_mock_test.c` | the read ladder against a mock platform |
| `tools/bios/mk_vtx_fixture.py` | generates every CI fixture from constants |
| `tools/bios/test_vtx_analyser.py` | the test, the differential and the report |
| `.github/workflows/verify.yml` job `bios-vtx-analyser` | CI |
| `hw/bios/known-boards.json` | **test-only** confirmation table (never read by the analyser) |

Nothing in this feature commits a ROM, a decoded module or an F-segment dump.

---

## 11. The ceiling: what “all BIOS ROMs” can and cannot mean

The user's question was whether the parser can work on **all** BIOS ROMs.  The
honest answer has three cases, and only the first is this module's target.

### 11.1 Legacy BIOS with a CMOS setup item — achievable, and the target

Award/Phoenix 6.00PG, AMIBIOS8 (AMI95) and the Award-derived OEM builds keep
the setup item in the image: an `ItemAward` record and a string pool, or an AMI
setup token and the MSR-0x3A writer.  The item selects a CMOS byte/bit, and the
image's own checksum loop covers it or it does not.  Every fact is in the bytes,
so a refusal can be *proved* (no item record; no checksum loop) rather than
guessed.  The whole-archive run ends at **1287 in-scope images, 1228 answers and
59 refusals — 13 evidenced true negatives, 2 defective ORIG images and 44
named gaps**; the target is
**0 wrong answers**, not 100% answers (`docs/VTX_ROM_CORPUS_VALIDATION.md` §13).

### 11.2 UEFI firmware (Aptio, InsydeH2O, Phoenix UEFI) — not a parser gap

On UEFI machines the setup variables live in **UEFI variables** (NVRAM,
`Setup`/`AmdSetup`/vendor GUIDs), not in CMOS.  There is no CMOS byte for this
module to find and no `0x2E/0x2F`-style sum to recompute.  Such machines boot
UEFI natively and do not need DUET, so the reason to flip a CMOS bit does not
exist there.  Supporting them would mean a different mechanism (UEFI variable
read/write through runtime services), not a wider ROM parser.  Out of scope by
architecture, not by difficulty.

### 11.3 32-bit-only CPUs (Yonah and contemporaries) — impossible here

The hypervisor needs VMX and a 64-bit-capable environment; a 32-bit-only CPU
cannot run it.  No ROM analysis changes that.  The correct outcome is the
capability gate's refusal, not a CMOS answer.

### 11.4 What is left after that

Within the legacy-BIOS target, the remaining unknowns are:

* an item title in a language/spelling the fixed English grammar does not
  match (the MSI refusals are the opposite: the title is absent everywhere);
* a checksum loop whose shape is not the one this module recognises
  (`REFUSED_AWARD_CHECKSUM_SHAPE` is exactly that bucket, and it is kept
  distinct from `REFUSED_AWARD_NO_CHECKSUM` so the two are not confused);
* a vendor layout that stores the item outside the three routes implemented
  here (`_ITEM.BIN`, an embedded F-segment page table, a live F-segment dump);
* an AMI build whose second-token width witness conflicts instead of agreeing
  (28 corpus images refuse `REFUSED_AMI_NO_CROSS_CHECK` with a fully derived
  bit, rather than pick a width the image does not corroborate);
* an AMI build whose checksum bound is loaded inside the routine and whose
  exclusion table sits outside the SLAB (10 Biostar images);
* an Award string pool carrying two VT titles where only one has a record
  (6 ECS/MSI images; the record table is the discriminator the current
  selector rule does not consult).

Those are parser gaps and are named as such.  A refusal whose reason is true is
a successful outcome; a guessed answer is not.

**The ceiling, in one sentence:** *all* is achievable only for legacy BIOS with
a CMOS setup item; UEFI firmware and 32-bit-only CPUs are outside the mechanism,
not behind a harder parsing problem.

---

## 12. Round 9: the setup-item bit map, hidden vs absent, labelled transfer

Result version 3 adds three things to the module and two commands to the
harness.  The corpus measurement is `docs/VTX_ROM_CORPUS_VALIDATION.md` §14; this
section is what the code does.

### 12.1 `MapClaims[]`: every item the image declares

**AMI.**  The writer's own setup-reader entry (`SetupReaderAddress`) is the one
function whose argument is proved to be a setup question: the writer calls it
with `mov ax,<token>` and consumes the byte that comes back.  Every other
`mov ax,<imm16>; lcall <that same entry>` in the decoded SLAB is therefore an
item read with the same convention, and the image's own token→CMOS arithmetic
(the one `AmiCheckDecoder` locates) turns the token into a field.  The map keeps
the item's token, its **bank-absolute** start bit (`CmosIndex + 0x80` for the
extended bank, times 8, plus the bit), the field width, and the call site.

**Award.**  The 25-byte records of whichever module carries the table: the
decoded `_ITEM.BIN` at the anchor record's phase, the page ranges the image's own
F-segment page table names, or the contiguous run around the anchor for a
caller-supplied F-segment.  `cmosIndex` (+8) and `cmosMask` (+9) are the claim.

Two bounds are reported separately because they mean different things:
`MapTruncated` means the *enumeration* may be incomplete (and forbids FREE), while
`MapClaimCount` (stored, ≤ 256) versus `MapClaimsSeen` (examined, unbounded)
reports that a big Award table lost print detail but was fully tested.

### 12.2 The fifth check

`MapVerdict` is `free` when no examined item other than the derived one overlaps
the derived bit, `collides` when one does, `unknown` when the map could not be
built or may be incomplete.  It is resolved *before* the cross-check and checksum
gates (so a refused image still reports it) and **applied as a veto last**: an
image that would otherwise answer refuses `REFUSED_AMI_MAP_COLLIDES` naming both
claimants.  The four existing gates are untouched — an image that refuses earlier
keeps its own reason, which is how the 28 width-gate images keep refusing while
their records show `map_verdict=free`.

### 12.3 `Presence`: hidden versus absent

`hidden` = the code reads a token for the MSR-0x3A gate and no other item claims
its bit, but the image carries no VT title.  `visible` = the title is there.
`absent` = the code never reads such a token (or, on Award, the string pool has a
title no record uses).  This is what reclassifies the 11 MSI `NO_ITEM_STRING`
images: the verdict stays the same, the finding does not.

### 12.4 `inferred_from_revision`, and why it cannot be mistaken for an answer

```c
BOOLEAN
VtxResultMarkInferred (
  IN OUT VTX_ROM_ANALYSIS  *Result,
  IN CONST CHAR8           *SourceVersion,
  IN CONST UINT8           *SourceSha256,   /* 32 raw bytes */
  IN VTX_CMOS_BANK         Bank,
  IN UINT8                 Index,
  IN UINT16                Mask
  );
```

It returns FALSE — writing nothing — unless the result **already refused** and
has **no target**, and it refuses to stack a second inference.  So an inferred
bit cannot displace a derived one, and an inferred result is structurally not an
answer: `Refused=TRUE`, `Target=NONE`, bit in `Inferred*`.  The one sentence
that may describe it is `VtxProvenanceWording()`, which starts with
`INFERRED, NOT DERIVED FROM THIS IMAGE:`.

`tools/bios/vtx_revision_transfer.py` is the caller: it applies the three corpus
conditions (newer derived and gated, same bit unclaimed in the older map, older
has no VT item) and invokes the harness's `transfer` command, so the record's
label is produced by the module, never hand-written.

### 12.5 The harness commands

```
vtx_analyse analyse  <rom> [--fseg <fseg.bin>]   # the whole result, key=value
vtx_analyse scan     <rom> [--fseg <fseg.bin>]   # one block per firmware core
vtx_analyse bitmap   <rom>                       # every claim, item by item
vtx_analyse transfer <rom> --source-sha <64 hex> --bank standard|extended \
                     --index <n> --mask <hex> [--source-version <text>]
vtx_analyse dump-parts <rom> <dir>               # the LH5 differential's input
```

`bitmap` prints `claim_<n>_{token,source,index,bit,width,site}` so a map can be
inspected without a debugger; `transfer` exits 0 when the inference was applied,
1 when the result answered (nothing written) and 2 on bad arguments.

### 12.6 What round 9 did not change

The derivation.  Every field the four gates produce is byte-identical to round 8
on all 1288 cores; round 9 only adds a veto, a label and a map.  The 28
width-gate refusals are still refusals, for the same reason and with the same
argument (`docs/VTX_ROM_CORPUS_VALIDATION.md` §14.3), and the 11 MSI images are
still refused for want of a title — they are now *called* hidden rather than
absent, which is what MSI's own statement says.

---

## 13. AMD-V (SVM): `VM_CR`, not `IA32_FEATURE_CONTROL`

Version 4 adds the second target.  The gate is **`VM_CR`, MSR `0xC0010114`**
(bit 4 `SVMDIS`, bit 3 `LOCK`); `EFER.SVME` is set later by software, so the
BIOS's job is only not to lock `SVMDIS`.  The full report, the real K8/K10
images and the vendor/forum corroboration are in
[`AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md); the short form:

* **Shapes accepted.**  Four, each named by `svm_gate_source`:
  * `token` - the AMI setup token (`mov ax,<token>; lcall <reader>`),
    reusing the same arithmetic and the same four gates as Intel;
  * `cmos-imm` - Award's direct call gate
    (`mov ax,(mask << 8) | index; call <CMOS helper>`);
  * `cmos-inline` - an inline read
    (`mov al,index; out 0x70; in 0x71; bt ax,bit`);
  * `award-record` - an Award **item-record selector**: `mov si,<imm16>`
    followed by a call to the setup engine's item getter.  The operand is
    not a token but the offset of a 25-byte `sysbiosMenuStruct` inside the
    image's own page-table-named item table, and the getter (found by its
    arithmetic, in whichever decoded member carries it) returns
    `(CMOS[rec[+8]] & rec[+9]) >> lowest_set_bit`, or `rec[+0x13]` when
    `STATUS_ITEMDISABLE` is set.  The AMI converter is never applied to this
    shape: it would decode e.g. `0x1246` into a plausible wrong bit.
  The bit operations may be `bts`/`btr` or `or`/`and` immediates; the rule
  is the LOCK/SVMDIS bit positions, not one encoding.
* **The answers.**  M2A-VM 5001/2302: extended `0x18`/0; M3A32-MVP Deluxe:
  standard `0x4D`/1 (covered by `0x3E/0x3F`); Crosshair 1207: standard
  `0x43`/0.  The predicted `VM_CR` value is `0x18` on the disabled path; M3A32
  writes `0x08` on the enabled path.
* **`NO_GATE` is a positive answer**, not a refusal: a BIOS that tests
  `CPUID.80000001H:ECX[2]` and never writes `VM_CR` leaves software free to
  enable SVM with no CMOS change.  AMD identity is either the literal
  `AuthenticAMD` or the image's own decoded AMD item title - on AMI the `0x21`
  Multilanguage part, the same evidence the AMD target path reads.  All three
  facts are required (title/vendor string, CPUID test, no writer); a title
  without the test and a test without the title both refuse.
* **Which module is scanned.**  The AMI scanner reads the raw image and then
  the decoded SLAB; the Award scanner reads the raw image and then the decoded
  `0x5000` System BIOS member - exactly the one the banner and embedded item
  table come from, not every member.  AMD evidence carries the offset space it
  came from, so a member hit is `PartRomOffset + DecodedOffset`, never a raw
  offset.
* **The item title.**  `AmdApplyAward` prefers an AMD spelling and otherwise
  accepts the unprefixed `Virtualization Technology` / `Virtualization Tech`
  and the single word `Virtualization` the Gigabyte K8/K10 pools use, but
  only because that function is reached after a `VM_CR` writer and its
  setup gate are proved.  The writer is the evidence; the title corroborates
  `Presence=visible`.  A generic title alone cannot answer, and the
  `NO_GATE`/entry grammar is unchanged.  On the `award-record` shape the
  label is not searched for at all: the record carries its own
  `(index, group)` selector at +2/+3, which is resolved through
  `_EN_CODE.BIN`'s group directory - the same index space the Intel item
  route uses.  That matters because some pools prefix the label with a
  one-byte marker (`... 0x01 "Virtualization" 0x00`), which a
  NUL-boundary scan misses and the selector does not.
* **The Intel side is untouched.**  The 1229 round-9 answers were re-run and
  compared field by field, before and after the gap fixes: identical, including
  evidence offsets and wording; only the result `version` moved 3 → 4.  The
  gap-fix re-run against the pre-fix version-4 result has **0** summary-field,
  **0** common-value and **0** new-key differences on all 1288 cores.
* **What it does not prove.**  No bit was flipped on hardware.  The HP
  Phoenix/TrustedCore WPH; version 5 decodes it, and the bytes **falsify** the
  "HP sets `SVMDIS|LOCK`" claim: the image never
  writes `VM_CR`, and its virtualization item writes MSR `0xC0011000` bit 12, so
  the answer is `REFUSED_TC_GATE_NOT_VM_CR` (§14).  On the `cmos-imm`/`cmos-inline`
  Award shapes the item-table map is `UNKNOWN`, so the collision check is
  blinder there than on Intel (the `award-record` shape is different: it
  walks the image's own page table, so it does run a collision check and
  refuses with `REFUSED_AMD_MAP_COLLIDES`).  Which option value (0 or 1)
  means "enabled" is read from the branch, never from the option strings.

---

## 14. Phoenix/TrustedCore: the fourth core (version 5)

Version 5 adds `VTX_CORE_PHOENIX_TRUSTEDCORE`, the firmware family the first
three cores did not cover: HP's dv6000/dv9000-era **PhoenixBIOS 4.0 / TrustedCore**
laptops.  The full report is
[`TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md); the shape, in one
paragraph:

* the `.WPH` file is **a 1 MiB Phoenix flash image followed by the WinPhlash
  flasher's PE payload**, so the image is the file's largest power-of-two
  prefix;
* inside the image, `BCPSEGMENT` names a `BCPSYS` block; `BCPSYS+0x77` is the
  first BCP module and each 27-byte header's `Prev` links backwards to the
  previous one.  A packed module (`isPacked=5`) is **LZINT**, LHA `-lh5-` with
  an 8 KiB dictionary pre-filled with spaces (the one difference from the AMI
  decoder, now a `FillByte` parameter);
* the setup item is a **Phoenix TEMPLAT code chain**, not an AMI token and not
  an Award record: `[mode][len][title call][description call][jump table]
  [token][option calls]`, with the title resolved through the `STRINGS` module's
  `0x1C` header and 2-byte pointer table;
* **the measured HP images do not write `VM_CR`.**  Their
  `Virtualization Technology` item (token `0x0120`) is consumed by code that
  writes **MSR `0xC0011000` bit 12**, so the analyser returns the named refusal
  **`REFUSED_TC_GATE_NOT_VM_CR`** with the structure and the MSR it found,
  rather than `UNKNOWN_CORE` or a guessed bit.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 58e24b2 | feat(bios): Phoenix/TrustedCore core, LZINT and the TEMPLAT gate |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | 22419b6 | fix(bios): decode the fourth AMD gate shape (Award item record) |
| 2026-12-09 | d03e50b | feat(bios): AMD SB and nVidia MCP SPI read backends, and Bochs models |
| 2026-12-09 | c8df692 | fix(bios): close the two AMD gaps the K8/K10 batch named |
| 2026-12-09 | 2988469 | docs: drop the trailing blank line at EOF |
| 2026-12-09 | 4f62ecc | feat(bios): AMD SVM target (VM_CR) with token, direct and inline gates |
| 2026-12-09 | aa486a0 | feat(bios): item-CMOS bit map, collision check, hidden items, labelled transfer |
| 2026-12-09 | 3bb117a | feat(bios): 1287-image run - 1228 answer, taxonomy, two fixes |
| 2026-12-09 | 3c68c98 | fix(bios): derive Award checksum/items by shape and scan containers |
| 2026-12-08 | d51659f | feat(bios): find the Award item table in Gigabyte's System BIOS |
| 2026-12-08 | 75299ec | feat(bios): answer the Award VT-x item from _ITEM.BIN, no F-segment needed |
| 2026-12-08 | eadc920 | fix(bios): widen the AMI cross-check by its measured structure |
| 2026-12-08 | 374d092 | fix(bios): close the five VT-x ROM analyser gaps the corpus exposed |
| 2026-12-08 | f2599be | feat(bios): validate the VT-x ROM analyser on 26 real LGA775 ROMs |
| 2026-12-08 | ef22a6d | feat(bios): derive the VT-x CMOS bit from the ROM itself, no database |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
