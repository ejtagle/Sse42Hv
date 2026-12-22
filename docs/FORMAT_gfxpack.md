# The GfxPack compressed bitmap format

Status: **implemented and round-trip verified**.  The encoder is
`hw/fonts/gfxpack` (the author's `bmp_import`, renamed because it imports,
compresses and packs); the decoder is `hw/fonts/gfxdecode/gfxdecode.c`, which
the boot manager and the host reference decoder `hw/fonts/gfxunpack-demo` both
link.  Everything below is derived from the encoder sources, and every
statement was checked by re-packing the supplied faces and decoding them back
(`make -C hw/fonts roundtrip`, `tools/fonts/gfxpack.py verify`).

The encoder also reads Adobe **BDF** bitmap fonts directly (a plain-text
parser, `ImportBDF.cpp` - no FreeType); the container it writes is byte-for-byte
the same format, so nothing in this document changed for it.  §10 records how a
BDF's fields map onto the container.  The two Helvetica BDF faces the boot menu
draws with are third-party data: see `docs/fonts/README.md` §9 and `NOTICE` §5.

This document is the authority for the on-disk format.  Renaming the tool did
**not** change a byte of it: the committed blobs are exactly what the packer
writes.

---

## 1. Scope: three containers

GfxPack has one run-coding scheme and three containers that use it:

| container | encoder | reader | used by |
|---|---|---|---|
| **monochrome font** | `CompressFont.cpp` → `ImportFNT.cpp` / `ImportU8GFNT.cpp` / `ImportBDF.cpp` → `CompressMonoImage.cpp` | `gfxdecode.c` (firmware + host) | the boot menu's proportional text |
| **monochrome image** | `CompressMonoBitmap.cpp` | same run coding | not used by the firmware |
| **colour image** | `CompressColorImage.cpp` (RLGR) | not implemented here | not used by the firmware |
| **alpha image** | `CompressAlphaImage.cpp` (RLGR) | not implemented here | not used by the firmware |

The firmware only ever sees **monochrome font** blobs.  The colour and alpha
containers are documented in §8 so the format is complete, but they are **not
exercised** by the firmware or by the decoder in this tree; see the "not
exercised" note there and in `docs/fonts/README.md`.

Throughout: multi-byte fields are **little endian**, structures are **not
aligned** (the encoder writes bytes into a `ByteStream`), and there is **no
magic number and no version field**.  The first byte's flags are the only
format tag; a decoder validates by structure, not by a signature.  That is why
`gfxdecode.c` bounds-checks every read.

---

## 2. Monochrome font container

```
offset  size            field
------  --------------  ---------------------------------------------------
0       1               flags:  b7  antialiased (RLGR container, §8)
                               b6  proportional face
                               b5..b0  fixed cell width (0 when proportional)
1       1               height   - glyph cell height in pixels
2       1               ascent   - baseline, from the top of the cell
3       1               first    - first character code in the glyph stream
4       1               last     - last character code, inclusive
5       2*G             group offsets (G = (last-first) >> 4), little endian
5+2*G   ...             glyph records, one per character, first..last
```

* `flags` bit 7 = 1 selects the *antialiased* container, which is a different
  format entirely (RLGR-coded pixel planes, per-row predictors).  A decoder
  for the monochrome container must **reject** it rather than misparse it;
  `gfxdecode.c` does.
* `flags` bit 6 is the proportional marker.  Note the two encoders disagree on
  how a proportional face is tagged: `ImportFNT.cpp` writes `0x40 | 0` for a
  proportional face, `ImportU8GFNT.cpp` writes `0x00`.  A decoder therefore
  treats a face as proportional when **bit 6 is set or the fixed width is 0**.
* `height`/`ascent` come from the source font (`dfPixHeight`/`dfAscent` of a
  Windows `.FON`, or bytes 2 and 13 of a u8glib font header).

### 2.1 Group offsets

`G = (last - first) >> 4`.  `G` little-endian 16-bit values follow the 5-byte
header; entry *g* (g = 0..G-1) is the offset **relative to the first glyph
record** of the record for character `first + 16*(g+1)`.  There is no entry
for group 0 (its offset is 0).  The table exists so a decoder can jump to a
16-character group and then walk at most 15 records; with the per-glyph length
byte (§2.2) a lookup is O(16) reads, not a re-parse of the whole stream.

`last - first` in the supplied faces is 223 (0x20..0xFF), so G = 13 and the
glyph stream starts at byte `5 + 26 = 31`.

### 2.2 Glyph record

```
size  field
----  ------------------------------------------------------------------
1     advance  - pen advance for this glyph, in font pixels
1     length   - length of the packed bitmap that follows
                 (0xFF means "long form": two more bytes follow, and the
                  real length is 255 + little-endian16(those two bytes))
n     bitmap   - the packed bitmap, exactly `length` bytes
```

`length` counts **only the bitmap**, not the advance or the length field.
The long form exists because the encoder writes `0xFF` plus the excess
(`cfntlen - 255`) when a bitmap exceeds 254 bytes; the largest glyph in the
supplied faces is 9 bytes, so it never occurs there.

Two facts about `advance` that a renderer must know:

* the packer stores the source's own advance (`dfCharTable` width for a `.FON`
  glyph, the BBX width for a u8glib glyph, the **DWIDTH** for a BDF glyph),
  **not** the cropped bitmap width;
* a *fixed-pitch* face stores per-glyph advances too, and they can differ
  (the Marlin face stores 1..6).  The face, not the glyph, decides: a
  fixed-pitch face advances by `flags & 0x3F`, a proportional face by the
  per-glyph `advance`.  `gfxdecode.c` reports the stored value verbatim and
  `GfxFontAdvancePixels()` applies that rule, so a format regression cannot
  hide in the layout code.

**"Proportional" is a flag, not a promise that the advances differ.**  A
proportional face packed from a *fixed-pitch* source still carries one advance
per glyph, but every one of them is the cell width: `ISO10646-1.fon` is a
fixed-pitch Windows font whose character table stores 6 px for all 224 glyphs,
so `Sse42HvFontIso6x10Prop` reports `distinct advances = [6]`.  A renderer that
advances by those bytes literally paints uniform spacing - that was the reported
defect.  The decoder marks such a face **`NominalAdvance`** (proportional, but
all stored advances equal) and the pitch rule uses the glyph's own bitmap width
+ 1 instead: 2 px for `i`, 6 px for `W`, i.e. the source's ink plus the cell
gap.  A face with real advances (the u8glib Marlin: 3 px `i`, 5 px `W`) is used
as-is; the boot menu draws with the two Helvetica BDF imports (its title and
body), not with either legacy face, so the rule stays covered by the host
layout test rather than by the menu.
`tools/fonts/test_layout.py` measures this from the committed blobs: `"iiii"`
8 px vs `"WWWW"` 24 px at 1.0x, and it fails if they are equal.

### 2.3 Packed bitmap

```
size  field
----  ------------------------------------------------------------------
1     box      - b7..b4 = (width-1) & 0xF, b3..b0 = (height-1) & 0xF
                 0xF in the high nibble means "width >= 16": one more byte
                 follows, added to 16; if that byte is 0xFF, a second byte
                 follows as well (max 271).  The low nibble is the same for
                 height, with one extra byte (max 271).
1     origin   - b7..b4 = offset X (from the pen) & 0xF, b3..b0 = offset Y
                 (from the top of the cell).  0xF means ">= 15": one more
                 byte follows, added to 15; if it becomes 270, one more byte.
n     columns  - the pixel data, one *column* at a time
```

`columns` is `ceil(width/8)` independently compressed byte runs, each
`height` rows long.  A column byte holds **eight vertical pixels**, bit 7
being the topmost row; the runs are emitted for column 0 (x = 0..7), then
column 1 (x = 8..15), and so on.

A column's byte sequence is a command stream, decoded until `height` rows
have been produced:

| command byte | meaning |
|---|---|
| `0vvvvvvv` | **VERB**: `v+1` literal bytes follow |
| `10vvvvvv` | **RLEn**: the next byte repeats `v+1` times |
| `110vvvvv` | **RLE0**: `v+1` zero bytes |
| `111vvvvv` | **RLE1**: `v+1` 0xFF bytes |

That is the whole format: four commands, no entropy coder.  The encoder picks
between these forms greedily (`CompressMonoImage.cpp`, `CompressTemplate`), so
a decoder must accept any legal sequence, not just the ones the current
encoder happens to emit.

**Padding rule.**  In the last column of a glyph whose width is not a multiple
of 8, the encoder shifts the pixel bits up to the MSB and fills the unused low
bits with **1s** (not 0s) when the column byte is non-zero — that makes the
byte `0xFF` and lets RLE1 compress blank space.  A decoder must mask them off
and never draw them: a glyph's visible width is the `width` field, full stop.

**Crop rule.**  The bitmap is the *bounding box of the set pixels* of the
source glyph: blank top/bottom/left/right rows and columns are removed and
their count becomes the `origin` offset (plus the source's own bearing).  A
glyph with no set pixels (space) becomes a 1x1 box of zeros.

---

## 3. Worked example, decoded by hand

Take the committed ISO 6x10 **proportional** face,
`hw/fonts/data/Sse42HvFontIso6x10Prop.h` (2,255 bytes, SHA-256
`A8150C50...`).  Its first bytes are:

```
40 0A 08 20 FF | 93 00 42 01 EA 01 83 02 24 03 BC 03 0C 04
5C 04 F3 04 96 05 5F 06 1F 07 E8 07 | 06 00 00 C0 ...
```

* `40` = flags: bit 6 set (proportional), fixed width 0.
* `0A` = height 10, `08` = ascent 8.
* `20` = first 0x20, `FF` = last 0xFF → 224 glyphs, `G = 13`.
* The 26 bytes `93 00 42 01 ... E8 07` are the 13 group offsets relative to
  byte 31: 0x0093, 0x0142, ... 0x07E8 — increasing, which validates them.
* The glyph stream starts at byte 31 with character 0x20 (space):
  `06 00 00 C0` → advance 6, length 3, bitmap `00 00 C0`:
  * `00` box: width 0+1 = 1, height 0+1 = 1;
  * `00` origin: (0, 0);
  * `C0` RLE0 with count 1 → one zero row.  Space: a 1x1 blank box.
* Character 0x41 (`A`) lives at byte 365:
  `06 09 | 46 01 03 77 8F 8F FF 82 8F`
  * `06` advance = 6, `09` length = 9;
  * `46` box: width (4)+1 = 5, height (6)+1 = 7;
  * `01` origin: x = 0, y = 1 (it sits one row below the cell top);
  * `03` VERB count 4 → `77 8F 8F FF`;
  * `82` RLEn count 3, byte `8F` → `8F 8F 8F`; total 7 rows ✔.
  * The rows are `77 8F 8F FF 8F 8F 8F`; masking to 5 bits each:
    `70 88 88 F8 88 88 88` — an `A`: two legs at columns 0/4, a bar at
    row 3.  That is exactly what `gfxunpack-demo dump-font` prints for
    `0x41` and what the source `.FON` contains.

---

## 4. Decoder semantics (normative)

A conforming decoder must:

1. **Validate before decoding.**  `last >= first`;
   `5 + 2*((last-first)>>4) <= size`; `height > 0`; `ascent <= height`;
   the glyph stream start < size; every field read must be inside the blob;
   the box width/height must be inside the caller's buffer.
2. **Find a glyph** by `rel = ch - first`; jump to
   `5 + 2*G + (rel>>4 ? table[rel>>4 - 1] : 0)`; walk `rel & 15` records by
   reading `advance` and `length` only; then decode the target record.
3. **Reject bit 7** (antialiased container) and any glyph whose box exceeds
   the implementation's buffer, rather than truncating it.
4. **Report** `advance`, `box` (`width`,`height`), `origin` (`x`,`y`) and the
   1-bit bitmap.  `GfxFontGlyph()` must **not** clamp the advance or synthesise
   one: it reports the stored byte verbatim, and `GfxFontHash()` covers that
   byte.  The pitch rule (fixed face: header cell width; proportional face:
   per-glyph advance; nominal-cell proportional face: glyph bitmap width + 1
   for visible glyphs and the stored cell for blanks; blank glyph with no
   stored advance: half the cell height) is the separate
   `GfxFontAdvancePixels()` function, shared by the firmware renderer and the
   host layout test.
5. **Mask the padding bits** of the last column.
6. Treat an empty glyph (1x1, all zero) as a valid blank, not as an error.

`gfxdecode.c` implements exactly this, with no allocation, no libc, no
floating point and no 64-bit division.

---

## 5. Glyph index mapping

The container is indexed by **character code directly**: glyph *n* of the
stream is character `first + n`.  There is no Unicode mapping, no glyph id, no
cmap.  For the four supplied `.FON`/u8glib faces the range is 0x20..0xFF (224
glyphs), so ASCII and Latin-1 are present and everything the boot menu prints
is one of them.  The two BDF faces are packed over the **printable ASCII**
range only (0x20..0x7E, 95 glyphs), because that is the range the menu prints;
a code outside the range is simply not in the face.

The six faces in `hw/fonts/data` are the supplied fonts, re-packed:

| blob | source | cell | proportional | historical name in the author's package |
|---|---|---|---|---|
| `Sse42HvFontHelvB14` | `helvB14.bdf` (third-party, §10) | 21 (ascent 16, descent 5) | **yes, real DWIDTH** | none |
| `Sse42HvFontHelvB24` | `helvB24.bdf` (third-party, §10) | 35 (ascent 28, descent 7) | **yes, real DWIDTH** | none |
| `Sse42HvFontIso6x10` | `ISO10646-1.fon` | 6x10 | no | `isofontinc.h` / `marlin_iso_font` |
| `Sse42HvFontIso6x10Prop` | `ISO10646-1.fon` | 6x10 | yes | `isofontpropinc.h` / `marlin_iso_font_prop` |
| `Sse42HvFontMarlin6x9` | `marlinfont.h` (u8glib v1) | 6x9 | no | `marlinfontinc.h` / `marlin_font` |
| `Sse42HvFontMarlin6x9Prop` | `marlinfont.h` (u8glib v1) | 6x9 | yes | `marlinfontpropinc.h` / `marlin_font_prop` |

**What "proportional" changes.**  For the u8glib Marlin pair the glyph records
are byte-identical and only the header flag differs: the fixed face advances by
the cell width, the proportional face by the stored per-glyph advance (real
advances: 3 px `i`, 5 px `W`).  For the `.FON` ISO pair the flag also changes
the glyph placement (the proportional variant left-crops the glyph), but the
per-glyph advances remain the 6-px cell width of a fixed-pitch source, so it is
marked `NominalAdvance` and laid out by the glyph's own width + 1.  **The boot
menu now draws its title with `Sse42HvFontHelvB24` and its body with
`Sse42HvFontHelvB14`**: a BDF's DWIDTH is a genuine per-glyph advance (5 px `i`,
17 px `W` in the body face at 1.0x), so `NominalAdvance` does not engage for
either and the pen follows the stored byte.  The four ISO/Marlin faces remain
committed and are the **host** round trip's regression set; they are not
linked into the boot menu executable (§7).

**Are they antialiased?**  No: all six are **1-bit monochrome** (the
container's bit 7 is clear).  The antialiasing in the boot menu is produced at
render time by area-coverage blending (`Sse42HvBootGfx.c`), not carried in the
font data.

---

## 6. Monochrome image container

`CompressBitmap()` (`CompressMonoBitmap.cpp`) wraps a single `Compress()`d
bitmap exactly like a glyph record without the advance/length prefix: the
`.h` carries the raw packed bitmap (box, origin, columns) and the comment line
"Image Dimensions: W x H".  There is no header at all; the caller knows the
image's placement.  Decoding it is §2.3.

---

## 7. Size accounting

| | uncompressed | GfxPack | ratio |
|---|---|---|---|
| HelvB14 (95 ASCII glyphs) | 1,961 B | 1,718 B | 87% |
| HelvB24 (95 ASCII glyphs) | 4,627 B | 3,288 B | 71% |
| ISO 6x10, fixed | 2,240 B | 2,255 B | 100% (tiny glyphs: the per-glyph advance+length costs more than the RLE saves) |
| ISO 6x10, proportional | 2,240 B | 2,255 B | 100% |
| Marlin 6x9, fixed | 2,283 B | 2,170 B | 95% |
| Marlin 6x9, proportional | 2,283 B | 2,170 B | 95% |

The format's value here is not the ratio: it is that a 224-glyph 6x10 face
costs 2.2 KB in the .efi instead of a 10x16 bitmap font's 4 KB, and that the
proportional advance is carried per glyph.  The two Helvetica faces are much
larger glyphs (up to 29x32 px) yet cost 1,718 B and 3,288 B because they cover
only the 95 printable ASCII glyphs the menu prints and the run coding handles
1-bit text well.  Together they are **5,006 B**, against 8,850 B for the four
legacy faces.

**Only the two Helvetica faces are linked into the boot menu executable.**  Its
font payload is 5,006 B and its runtime font KAT covers exactly those two faces
(2 x 95 = 190 glyphs).  The four legacy faces are
linked into nothing: they stay committed in `hw/fonts/data` and stay in the
host round trip, which is the format's regression matrix.  The split is
deliberate:

> **host round trip = format coverage (6 faces); runtime KAT = what ships
> (2 faces).**

Removing the four legacy faces from the executable took it from **104,384 B to
95,456 B**.  The reclaimed **8,928 B** is 8,850 B of blobs, plus 14 B of
per-blob 16-byte alignment padding, plus 64 B for the four 16-byte entries that
left the KAT table.  That is a packaging decision, not a format one: no byte of
the container changed, and both Helvetica blobs are untouched.

---

## 8. Colour and alpha containers (not used by the firmware)

Both are headerless pixel-plane containers built on **RLGR** (run-length +
Golomb/Rice adaptive coding, `RLGR.h`) rather than the four run commands above.
They are described here from the encoder so the format is complete; **this
tree contains no C decoder for them and they are not exercised by the
round-trip test** (see `docs/fonts/README.md`, "not exercised").

### 8.1 Colour image — `CompressColorBitmap()`

```
size  field
----  -------------------------------------------------------------------
2     width  (little endian)
2     height (little endian)
2     length of the R plane stream
2     length of the G plane stream
2     length of the B plane stream
Lr    R plane, RLGR-coded residuals
Lg    G plane
Lb    B plane
rest  A plane (the remaining bytes; no length is stored)
```

Each plane is a row-major list of residuals, one per pixel, plus one
**predictor-change** value at the start of every row: the predictor index is
delta-coded against the previous row (`best - last`, starting from 0), and the
decoder picks the predictor for that row from `ImagePredictor.h`
(0 sub, 1 up, 2 average, 3 Paeth, 4 endian-adaptive, 5 lin3,
6 median-adaptive-v2).  Reconstruct with `value = predictor(N, W, NW) -
residual`, where `N`, `W`, `NW` are the already-decoded north, west and
north-west samples (west falls back to north at x = 0, exactly as the encoder
does).

### 8.2 Alpha image — `Compress()` / `CompressAlphaBitmap()`

```
size  field
----  -------------------------------------------------------------------
var   bounding box      - same 4-bit-plus-escape encoding as §2.3
var   origin            - same encoding as §2.3
var   RLGR stream       - first value: best predictor - 3, then one residual
                          per pixel, row major
```

The predictor is chosen **once for the whole image** (not per row), which is
why the first value is a single predictor index and not a per-row delta.
`value = predictor(N, W, NW) - residual`, 8 bits per pixel, and the result is
an alpha (coverage) plane.

---

## 9. Where each piece lives

| piece | path |
|---|---|
| packer (encoder) | `hw/fonts/gfxpack/` (originally `bmp_import`) |
| packer CLI used by the tools/CI | `hw/fonts/gfxpack/gfxpack_cli.cpp` |
| BDF parser (encoder input) | `hw/fonts/gfxpack/ImportBDF.cpp` |
| supplied BDF sources | `hw/fonts/gfxpack/fonts/*.bdf` |
| decoder (one implementation) | `hw/fonts/gfxdecode/gfxdecode.c` |
| host reference decoder + BMP writer | `hw/fonts/gfxunpack-demo/` |
| committed blobs | `hw/fonts/data/` |
| regenerate / verify | `tools/fonts/gfxpack.py`, `make -C hw/fonts roundtrip` |

---

## 10. BDF import: how a BDF maps onto the container

`hw/fonts/gfxpack/ImportBDF.cpp` reads an Adobe **BDF 2.1** font - plain text,
no FreeType, no rasteriser - and emits the *unchanged* monochrome font
container.  Nothing in §2 was extended for it.  The CLI selects it by the
`.bdf` suffix or with `--bdf`; the `.FON` and u8glib paths are untouched.

Fields read (the rest of a BDF is ignored, including `SWIDTH`, `ATTRIBUTES`
and the `FONT`/`SIZE` metadata):

| BDF line | use |
|---|---|
| `STARTFONT 2.x` | format check; anything but 2.x is rejected |
| `FONTBOUNDINGBOX w h x y` | only the width, for the generated `.h` comment |
| `FONT_ASCENT n` | cell baseline; `ascent` in the blob header |
| `FONT_DESCENT n` | cell bottom; `height = ascent + descent` |
| `CHARS n` | checked against the parsed count, not trusted |
| `ENCODING c` | character code of the glyphs that follow (`-1` = unencoded, skipped) |
| `DWIDTH x y` | the glyph's **advance**; stored as the per-glyph byte |
| `BBX w h xoff yoff` | bitmap box and bearings (see the mapping below) |
| `BITMAP` + h rows | the 1-bit bitmap, left-aligned, MSB first, zero-padded to a byte |

Only the printable ASCII range is packed by default (`ENCODING` 32..126, 95
glyphs); `gfxpack`'s existing `startCode`/`endCode` arguments can narrow it, and
every code in the requested range must exist in the file - a hole would shift
every later character, because the container maps glyph *n* to `first + n`
(§5).  The emitted header always sets the proportional flag: a BDF's `DWIDTH`
is a real per-glyph advance.

### 10.1 Geometry mapping

`BBX w h xoff yoff` is a box relative to the pen and the **baseline**, with y
growing upward.  The container stores a cropped bitmap plus an origin relative
to the pen (`OffsetX`) and to the top of the cell (`OffsetY`).  With
`Ascent` = `FONT_ASCENT`:

```
OffsetX = cropX + xoff
OffsetY = cropY + Ascent - (yoff + h)
Advance = DWIDTH.x
```

which is the same formula the u8glib importer uses (`ImportU8GFNT.cpp`), so the
same decoder reads both.  The crop is §2.3's: the bounding box of the set
pixels, with the crop counts folded into the origin.

Two practical points:

* **The cell covers every packed glyph.**  `Ascent` and the descent are raised
  if a printable glyph's ink would otherwise sit outside the declared cell (a
  face whose accents exceed its `FONT_ASCENT`).  For the supplied faces the
  declared values are exact: 16/5 for helvB14 (cell 21) and 28/7 for helvB24
  (cell 35).
* **A negative left bearing is shifted, not cropped.**  The container's origin
  fields are unsigned, and helvB14's `j` has `xoff = -1`.  The importer shifts
  the whole face right by the most negative bearing (`min(xoff, 0)`), so every
  glyph keeps its position relative to every other glyph and only the face's
  left edge gains one blank pixel.  The alternative - cropping the offending
  column - would lose real ink.  `helvB14` is the only supplied face affected
  (`min xoff = -1`); `helvB24` has `min xoff = 0` and is not shifted.

### 10.2 What the import does not do

* It does not modify the glyphs: pixels, advances and bearings are the source's
  own; only the encoding changes.
* It does not rasterise, hint, antialias or re-scale.  The faces are 1-bit by
  construction, and the boot menu's antialiasing happens at render time.
* It does not invent a fixed-pitch variant of a BDF.  A BDF is proportional by
  definition; if a fixed cell is wanted, use a `.FON`.

The two faces imported this way are third-party Adobe/DEC data; their licence
and provenance are recorded in `docs/fonts/README.md` §9 and `NOTICE` §5.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-07 | 1db7019 | feat(bootmenu): unlink the four legacy font faces from the binary |
| 2026-12-07 | eed00aa | feat(bootmenu): Helvetica BDF faces, styled key hints, measured table columns |
| 2026-12-07 | f625d6f | fix(bootmenu): circular logo crop and a proportional body face |
| 2026-12-07 | 97a81fc | feat(bootmenu): proportional antialiased text, GfxPack fonts, JPEG logo |
