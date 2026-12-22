# coreboot/bios_extract — the fork that bounds the AMI95 part chain

This directory carries a **fork of `coreboot/bios_extract`** at a pinned
upstream commit, with a three-patch series that fixes the way the AMI95
extractor trusts the sizes in the image.  The fix exists because of one
measured crash-shaped defect in the ASUS P5G41T-M LX 1101 ROM analysis
(`docs/ASUS_AMI_MSR3A_VTX_TRACE.md` section 14.3): a part header claimed an
expanded size of **51,753,006 bytes** and the tool mapped and filled it out of a
**1 MiB** image.

The extracted modules and the ROM itself are **not** committed; the analysis is
a one-off, and this tool is not needed to build or boot the driver (section 7).

---

## 1. Upstream baseline and what is in this directory

| item | value |
|---|---|
| repository | <https://github.com/coreboot/bios_extract> |
| pinned commit | **the upstream commit `dell_inspiron_1100_unpacker: Add module type 0x52`** (full hash in History notes) |
| upstream branch | `main` (the commit is also `HEAD` of the repository as published) |
| licence | **GNU GPL-2.0-or-later** (`COPYING`; every `src/*.c` header) |
| vendored tree | 38 files, the complete upstream source tree at that commit |
| our delta | the three patches in `patches/`, already applied + `msvc/`, `tests/`, this README |

**The committed tree is the fork**: the pinned upstream commit + `patches/0001`..`0003`.
It is committed so that the tree builds without network access and so that a
`git clone` of Sse42Hv gets a working, fixed tool.  The patches are the
authoritative delta; `verify.yml` proves the fork is exactly upstream + series
by fetching the pinned commit, applying the patches and diffing the result
against this directory.

Upstream stores three `xfv/` files with CRLF line endings in the repository
itself (`xfv/Decompress.c`, `xfv/efidecomp.c`, `xfv/efihack.h`); they are kept
byte-identical, CRLF included.  Everything else is LF.  Always apply the
patches with `-c core.autocrlf=false`, as `hw/bochs/README.md` section 4
explains: this host has `core.autocrlf=true` system-wide.

### Reproducing the fork from upstream

```sh
git clone https://github.com/coreboot/bios_extract.git bios_extract-src
# the full hash of the pinned commit is recorded under History notes
git -C bios_extract-src checkout <pinned-commit>
for p in hw/bios_extract/patches/0*.patch; do
    git -C bios_extract-src -c core.autocrlf=false apply -p1 "$p"
done
diff -r -x .git -x patches -x msvc -x tests -x README.md bios_extract-src hw/bios_extract
```

The `diff -r` must be empty.  `patches/series` lists the order,
`patches/SHA256SUMS` pins the patch bytes, and `verify.yml` checks both.

---

## 2. The defect, measured

The target image is `P5G41T-M-LX-ASUS-1101.ROM` (1,048,576 bytes, SHA256
`371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403`; verified
unchanged before and after every run).  The stock tool prints, between the two
PCI option-ROM parts:

```
0xB931C ( 26912 bytes) -> amipci_1969_1083.rom (51753006 bytes)  "PCI AddOn ROM"
Error: make_table(): Bad table (case b)
```

and writes a 51,753,006-byte file of zeros.  Two faults combine:

1. **`LH5Decode()`'s return value is ignored** (`src/ami.c`).  A failed decode
   leaves whatever the partially filled buffer holds - here zeros - and the
   file is written as if the part had decoded.
2. **No size or header validation.**  `ExpSize` at `+0x10` of the part header
   sizes the output mapping and `MMapOutputFile()` grows the file to it
   without consulting the image size.  Nothing checks that the packed data,
   the expanded data or the part address lie inside the mapping.

The part at **`0x0B9308`** is not a part at all: its "payload" at `0x0B931C` is
the **header of its neighbour** at `0x0B931C` (the real third PCI ROM).  Its
`ExpSize` is therefore compressed-stream bytes read as a length.  The part
chain has **22 entries: 14 LH5-decoded, 7 stored, 1 false**.  This is
independently reproduced by `tools/bios/decode_parts.py` and `tools/bios/lh5.py`
(see `docs/ASUS_AMI_MSR3A_VTX_TRACE.md` section 14.3 and 14.4), which report the
same "Kraft sum" failure the C decoder reports as `Bad table (case b)`.

On Linux the oversized mapping is not the whole story - the tool would also
follow the false entry's `PrePart` into whatever follows - which is why the fix
bounds the chain as well as the expansion.  On Windows the analysis
survived only because the MSVC shim's heap mapping returned zeros
(`msvc/shim/winposix.c`); that is a property of the harness, not of the tool.

---

## 3. The patch series (`patches/`)

Apply in `patches/series` order.  Each patch is an ordinary `git diff` against
the pinned upstream commit, so it can be offered upstream unchanged.

| # | patch | files | what it fixes |
|---|---|---|---|
| 1 | `0001-lh5-bound-the-output-and-report-decode-failures.patch` | `src/lh5_extract.c`, `src/ami.c`, `src/award.c`, `src/phoenix.c` | the decoder's failure paths and **every caller's use of the return value** |
| 2 | `0002-ami95-validate-the-part-chain-and-bound-the-expansion.patch` | `src/ami.c` | AMI95 part-header plausibility, packed/expanded size bounds, chain consistency, named diagnostics |
| 3 | `0003-ami95-fail-the-run-when-a-part-did-not-extract.patch` | `src/ami.c` | failure accounting and a non-zero process exit |

### 0001 - the decoder returns, and the callers listen

* `make_table()` case c returns `-1` from inside the decoder instead of calling
  `exit(1)`; `read_pt_len()` / `read_c_len()` already propagate it to
  `LH5Decode()`.
* The match-copy loop in `LH5Decode()` is bounded: a match that would write
  past `OutputBufferSize` fails instead of overflowing the output mapping.
* The bit reader counts the zero bytes it has to fake once the packed stream is
  exhausted.  A valid last block needs at most the 16 bits of lookahead already
  in `bitbuf`; more than two faked bytes means the "decode" is inventing output,
  and `LH5Decode()` returns `-1`.  (Measured: all 14 LH5 parts of the target
  image need **0** faked bytes; the false entry needs thousands.)
* `AMI95Extract()`, `AwardExtract()` and the Phoenix LH5 case check the return
  value and **remove the output file** on failure, so a partially written or
  zero-filled file can never be mistaken for a decoded module.

### 0002 - validate the part header, bound the sizes, keep the chain

The AMI95 loop validates before it maps or copies anything:

* the part address (an absolute ROM address, `PrePart`/`Begin`) must lie inside
  the mapping `BIOSOffset..BIOSOffset+BIOSLength`, with room for a part header;
* `PartID` must be plausible: `0xFF` (erased flash) and `0xFE` are rejected.
  This is deliberately a reserved-value check, not a whitelist - OEMs use module
  IDs outside AMI's table and a whitelist would reject real images;
* the packed payload (`ROMSize` for compressed parts, `CSize`/big-part length
  for stored parts) must fit between the header and the end of the mapping -
  this is the `memcpy()` bound for stored parts and the input bound for LH5;
* **`ExpSize` must fit in the mapping**.  This is the check that stops the
  51,753,006-byte expansion: the output mapping is exactly as large as the
  field says, so it is validated before `MMapOutputFile()` sees it;
* the chain partitions the ROM: a part whose payload overlaps an
  already-decoded part's header or payload is a mis-parse.  On the target
  image this fires as well (`data at 0x0B931C (26912 bytes) overlaps part at
  0x0B931C`), independently of `ExpSize`.

Every rejection is a named diagnostic that quotes the **part offset and both
sizes**, for example:

```
Error: part at 0xB9308: expanded size 51753006 does not fit in the 1048576-byte image (packed 26912 bytes)
Error: part at 0xB9308: data at 0xB931C (26912 bytes) overlaps part at 0xB931C
```

A payload-level rejection **skips that part and follows `PrePart`**, which is
validated in turn on arrival.  That is deliberate: on this image the ten parts
after the false entry are valid, and stopping the walk would lose them.  A
*header*-level failure (address outside the mapping, no header room,
implausible `PartID`, big-part length before the image start) prints its named
error and **stops the chain**, because that header's `PrePart` cannot be
trusted.

The `if (BIOSLength > 0x100000)` address decoding is untouched on purpose: this
ROM is exactly 1 MiB, so it must take the `(hi << 4) + lo` segment branch.
Changing that comparison to `>=` breaks the chain.

### 0003 - a partial extraction is a failure

`AMI95Extract()` counts parts that failed, prints

```
Error: N part(s) failed to extract; the output is incomplete.
```

and returns `FALSE`, which makes `main()` exit **1**.  A caller can therefore
never mistake a partial extraction (or a skipped 51 MiB part) for success.
Chain-level errors already return `FALSE` from patch 0002.

---

## 4. Building

### 4.1 POSIX (the native build CI uses)

The upstream `Makefile` is unchanged: `-fpack-struct` matters, because the
AMI95 structs are overlays on the image.

```sh
cd hw/bios_extract
make bios_extract        # or plain `make` for bios_extract, bcpvpd, ami_slab, xfv
./bios_extract /path/to/rom
```

Dependencies: a C compiler and GNU make.  No flex/bison needed.  Outputs
(`bios_extract`, `bcpvpd`, `ami_slab`, `xfv/efidecomp`, `src/*.o`) are covered
by upstream's `.gitignore`.

### 4.2 Windows / MSVC

Upstream is POSIX (`mmap`, `unistd.h`, `le16toh`, `memmem`); `msvc/shim/`
supplies only those calls and the upstream sources compile unmodified.
`/Zp1` reproduces `-fpack-struct` for the upstream sources only - packing the
Windows SDK headers breaks `winnt.h`, so the shim is compiled without it.

```bat
cd hw\bios_extract\msvc
build.bat
```

The binary lands in `msvc\bios_extract.exe` (ignored by git).  `build.bat`
locates `vcvars64.bat` through `vswhere` (VS2017+); set `VCVARS` to override.
`shim/runner.c` disables stdio buffering so a diagnostic is not lost if a run
is killed.

The shim's `mmap()` is a heap emulation with a 256 MiB cap, not a POSIX
emulation: it is the reason the original defect *survived* on Windows (the
heap supplied the bytes).  The fix does not depend on that difference - both
builds reject the part before the mapping exists.

### 4.3 Verifying a fresh upstream clone

```sh
git clone https://github.com/coreboot/bios_extract.git /tmp/bios_extract-src
# the full hash of the pinned commit is recorded under History notes
git -C /tmp/bios_extract-src checkout <pinned-commit>
for p in hw/bios_extract/patches/0*.patch; do
    git -C /tmp/bios_extract-src -c core.autocrlf=false apply -p1 "$p"
done
make -C /tmp/bios_extract-src bios_extract
python3 hw/bios_extract/tests/selftest.py --tool /tmp/bios_extract-src/bios_extract
```

---

## 5. Self-test without the ROM

The ROM is not redistributable, so the regression test uses synthetic AMI95
images generated by `tests/mk_fixture.py` and committed under
`tests/fixtures/`.  They use the same layout the real image has: a 64 KiB (or
16 KiB) image mapped at the top of the 1 MiB ROM space, an `AMIBIOSC` ABC
header, and a backwards part chain with `(hi << 4) + lo` addresses.

| fixture | size | sha256 | what it exercises |
|---|---|---|---|
| `fixture_bad_parts.rom` | 65,536 | `31DE05E242B313ECB343DBEE46C4A2A35EB1B83097AABFD7F1EF3B2E2C27A998` | two valid LH5 parts around the **measured defect**: a part at `0x0FF0` whose `ExpSize` is 51,753,006 and whose payload is the next header, plus a part whose stream is not LH5 at all |
| `fixture_bad_chain.rom` | 16,384 | `6C43F5614452E582A06B5DDBFCF80A7367B6757043D68E25FCF7B0C2408CA39B` | a valid part whose `PrePart` points into `0xFF` padding: implausible `PartID`, chain stopped |
| `fixture_out_of_image.rom` | 16,384 | `003F64A9DD7E5103D477B70229A3ED5A8BE45FEFB04EAA6596D8F01AC2B080AF` | a valid part whose `PrePart` leaves the mapped image: address check, chain stopped |

`tests/selftest.py` regenerates the images in memory (and fails if the
committed bytes differ), runs the built tool in a scratch directory and
asserts, per fixture:

* the process exits **non-zero**;
* every named diagnostic appears in stderr, including the part offset and both
  sizes;
* the valid parts' output files are **byte-for-byte** the encoded payloads;
* no output file is left behind for a rejected part;
* the boot-block carve (`amiboot.rom`) is still written.

```sh
make -C hw/bios_extract bios_extract
python3 hw/bios_extract/tests/selftest.py --tool hw/bios_extract/bios_extract

# Windows
python hw\bios_extract\tests\selftest.py --tool hw\bios_extract\msvc\bios_extract.exe
```

**LH5 encoder choice.**  A full LZHUFF5 encoder would be disproportionate, but a
*literal-only* one is 30 lines and decisive: every literal is an 8-bit canonical
code, so a block is 16 bits of symbol count, the "all lengths 8, no matches"
table headers, then 8 bits per byte.  The stream is produced by the committed
script and decodes identically under the unpatched upstream tool; the patched
tool must expand it exactly.  That is enough to
prove the decoder path, the length bound and the good-part regression.

**CI.**  `verify.yml` runs this on every push in two jobs:
`bios-extract` (ubuntu-latest: checks `series`/`SHA256SUMS`, fetches the pinned
commit, applies the series, diffs it against this tree, builds with `make` and
runs the self-test) and `bios-extract-msvc` (windows-latest: `msvc\build.bat`
and the same self-test, so the MSVC path is kept honest too).

---

## 6. Regression on the real ROM

Measured with the MSVC build on Windows (the Linux build is the same sources;
CI builds and self-tests it).  Working on a copy, original untouched:

| | unpatched upstream | patched fork |
|---|---|---|
| exit status | 0 | **1** |
| `amipci_1969_1083.rom` | 51,753,006-byte zero file | **not written** |
| diagnostics | `Error: make_table(): Bad table (case b)` | the two named part errors + `1 part(s) failed to extract` |
| other 22 outputs | - | **byte-identical, sha256 for sha256** |

The ten modules that follow the false entry in the chain - the ones a
stop-at-the-first-error fix would have lost - all decode identically:

| output | bytes | sha256 |
|---|---|---|
| `amibody_04.rom` | 35,891 | `47C9AC3D49EC7D71506CF6CDA507C7E8AFD3EFFF61C4968886D08DAFCFD4997B` |
| `amilang_US.rom` | 39,842 | `ADB70F4AB9F8BD575F02F38960455ED7F006B8FC22FF4C0A493157A5B0F4F002` |
| `amibody_0e.rom` | 308,216 | `7625DFB0A4B0ADDC0608F5C9C6FD6BD7B1D86CFB9050A5BC34FD143AF9F86425` |
| `amibody_18.rom` | 16,965 | `72132E7190714A8A0B860406BBAD46FF25F4B77A935A34C26692918830185820` |
| `amibody_f0.rom` | 13,576 | `BFB374B50F957D2212F870B58A78F3AE2EB816A307667D183DC0DD3E5B88D210` |
| `amibody_19.rom` | 4,868 | `2ADD726E9B0E27EC382187582F563CD33F619442FA14C13B59F3C749DDC6431D` |
| `amibody_1a.rom` | 9,890 | `1184E70457BEBB57824F0A002DB41F367F71E7487805745DD427BD83B0177B72` |
| `amibody_06.rom` | 3,072 | `68158A8E9B6A942F8DA2DE8C52CFE69F1036A5F4B9FD0B80D5E527B4CA2072F4` |
| `amibody_2b.rom` | 1,360 | `093E02FF1B0AB46E84157AA535450807E3E2EB565FF550BD863386ACE00B6E2C` |
| `amibody_80.rom` | 144 | `013DF9D5D4BF57FC3C21B16A824663F756E2EE7CEE5B61B6BA76DA943E5FF520` |

The first twelve outputs (including the decoded SLAB, `7EEB58AE6FC01826...`)
and the 262,144-byte `amiboot.rom` carve (`1B2D8BAD84A7E8FE...`) are identical
too: 22 of 22 comparable files, 0 differences.  The false entry is the only
part whose behaviour differs: it is *not* extracted.

---

## 7. What is deliberately not committed

* **The ROM** (`P5G41T-M-LX-ASUS-1101.ROM`).  It is a third-party ASUS/AMI
  image; only its SHA256 appears here and in
  `docs/ASUS_AMI_MSR3A_VTX_TRACE.md`.
* **The extracted modules** - the 22 valid outputs and the bogus 51 MiB file.
  They are one-off analysis artefacts; the document records their offsets,
  sizes and hashes (section 14.3), which is what a reader needs to re-derive
  them.
* **Build outputs** (`bios_extract`, `msvc/obj/`, `msvc/bios_extract.exe`).
* **The run log.**  The relevant lines are quoted above.

The ROM analysis is a **one-off**: it answered the MSR-0x3A question and is not
part of the build, the boot path or CI.  CI never fetches the ROM; it exercises
the tool on the synthetic fixtures.  Conversely, nothing in the driver build or
the boot image depends on `bios_extract` being present at run time - the tool
is analysis and regression material only.

---

## 8. Licence

`bios_extract` is **GPL-2.0-or-later** (`COPYING`; the `src/*.c` headers say
"either version 2, or (at your option) any later version").  This fork, the
patch series in `patches/`, the MSVC shim in `msvc/` and the fixtures/test in
`tests/` are distributed under the same terms; the patches are offered upstream
under them.  `NOTICE` section 5 records the component as third-party code in
this repository, and `CREDITS` records the upstream authors.  There is no
warranty: these programs are distributed "as is", without even the implied
warranty of merchantability or fitness for a particular purpose.

---

## 9. Caveats and honest scope

* **Only the AMI95 path has a regression test.**  The `award.c` and
  `phoenix.c` call-site fixes are compile-checked and reviewed, not exercised
  by a committed image.
* **The `PartID` check is a reserved-value check** (`0xFF`/`0xFE`), not a
  whitelist.  A chain that walks into data and lands on a documented ID is
  caught by the size/overlap checks, not by the ID.
* **The two-faked-bytes tolerance** is validated on this image's 14 LH5 parts
  (all needed 0).  A future encoder that pads a stream differently could need
  more; the message names the count.
* **Only the pinned upstream commit is verified.**  The patches are small and
  localised and will probably apply to nearby upstream revisions with fuzz, but
  only the pinned commit is tested.
* **The MSVC shim is not POSIX.**  Its `mmap()` is a heap emulation with a
  256 MiB cap; the Linux build is the reference for library behaviour.
* The 22-file byte-identity claim was measured with the Windows build; the CI
  job builds the same sources on Linux and runs the fixture self-test, but the
  ROM comparison itself is a one-off (section 7).

## History notes

* The pinned upstream commit of the fork is
  `0a7bc1d71735ef97b00dfec0fd54a02fcc5d1bb0`
  (`dell_inspiron_1100_unpacker: Add module type 0x52`).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-08 | f3451fd | feat(bios_extract): fork the AMI95 extractor and bound the part chain |
