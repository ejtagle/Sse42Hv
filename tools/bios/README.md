# tools/bios — static analysis of the ASUS P5G41T-M LX BIOS

Scripts that produced [`docs/ASUS_AMI_MSR3A_VTX_TRACE.md`](../../docs/ASUS_AMI_MSR3A_VTX_TRACE.md):
the MSR 0x3A / VT-x trace over BIOS 1101 (ROM `P5G41T-M-LX-ASUS-1101.ROM`) and the
ten-version table of §17 (0304–1001).

## The ROM is not here

`P5G41T-M-LX-ASUS-1101.ROM` is third-party firmware and is **not redistributed** in
this repository.  Its origin is `P5G41T-M-LX-ASUS-1101.zip` (ASUS, P5G41T-M LX,
BIOS 1101, 1 MiB, dated 06/08/2012).  Expected image:

```
size    1 048 576 B
SHA-256 371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403
```

Every script reads the ROM through `rompath.py`, which resolves `$BIOS_ROM`, then
`./P5G41T-M-LX-ASUS-1101.ROM`, then `../../tmp/bios/P5G41T-M-LX-ASUS-1101.ROM`.
So either

```
set BIOS_ROM=C:\path\to\P5G41T-M-LX-ASUS-1101.ROM
python tools\bios\recon.py
```

or copy the ROM into `tools/bios/` (git-ignored) and run the scripts from there.

Requirements: Python 3.9+; `capstone` for `cpu_module.py` / `pe_module*.py`;
`ndisasm` (NASM 3.02) for `ndis.py`, via `$NDISASM` or `tools/nasm-3.02/`.
Writes (`modules/*.bin`, `*.pkl`, `*.asm`, `*.txt`) are git-ignored; delete or
regenerate them freely.

## What each script does

Structural map / first pass
* `rompath.py` — resolves the ROM (`$BIOS_ROM`, then `./P5G41T-M-LX-ASUS-1101.ROM`, then the original `tmp/bios/`), verifies the SHA-256, and is imported by every other script.
* `recon.py` — size + SHA-256, per-64 KiB entropy, 4 KiB page class map, opcode census, string hunt.
* `dump2.py` — hexdumps of the region boundaries + 0x200-byte entropy around the transitions.
* `scan_headers.py` — region hexdumps and 8-character AMI module-name candidates.
* `codec_test.py` — exact entropy per region, byte-identity of the duplicated PE module, zlib/lzma/bz2 probes at the four high-entropy offsets (all negative; see doc §4).
* `extract_modules.py` — carves the 11 recoverable regions into `modules/` and writes `modules/manifest.json`.

Boot block and CPU module
* `layout.py` — reset chain, `E9 C3 00` / `EA .. .. 00 F0` trampolines, region-similarity tests.
* `jumptable.py` — decodes the 49-entry `E9 rel16` service table at `F000:0070`.
* `bb_offsets.py` — `mov r32,imm32` immediates in the boot block that look like file offsets; blob boundaries.
* `flataddr.py` — every dword in the `0xFFF00000`-based ROM window and every segment-base-like immediate.
* `cpu_module.py` — **capstone recursive descent of the `0x0B0000` CPU module and the complete `rdmsr`/`wrmsr` inventory** (doc §5.2); caches `bmod_funcs.pkl`.

MSR-0x3A audit and the warm-boot question
* `find_msr3a.py` — all `0F 32`/`0F 30` with 40 bytes of context, plus every `ECX=0x3A` encoding.
* `msr_numbers.py` — heuristic per-site MSR-number inference (which constant was loaded into ECX).
* `find3a.py` — literal `0x3A` search in the uncompressed regions and the unresolved-ECX MSR sites.
* `cmos_scan.py` — complete CMOS index census, BDA `0040:0072` instruction-form census, warm-reset port search.
* `warmboot.py` — the `0x1234` / `0040:0072` / CMOS `0x0F` hunt of doc §7.
* `mzscan.py` — `MZ` header scan and validation (the AMI `AMIEBBLK` module at `0x0E0000`).

PE32 modules
* `pe_module.py` — PE32 header parse of the module at `0x0C1000` / its twin at `0x0E002C`, recursive descent, decompressor-candidate scoring.
* `pe_module2.py` — the same module, seeded from `.text` start plus every harvested `E8 rel32` target; emits `pe_text.asm` and `pe_funcs.pkl`.
* `ndis.py` — `python ndis.py START LEN [bits] [origin]`: ndisasm listing of a ROM slice.

MMTool 3.26 attempt (doc §13) — `mm/`
* `mm/mmtool_cli.py` — runs `MMTOOL326.exe` (`$MMTOOL326`) with a timeout, scripted stdin, full capture and a `logs/<tag>.meta.json` per run.
* `mm/mmtool_res.py` — parses the PE resource tree (menu bar, dialog captions, string table) to recover the click-path.
* `mm/audit3a.py` — the independent three-method 0x3A audit over the whole image, with every hit attributed to a region from `modules/manifest.json`.

Container decode (doc §14) — the part that actually cracked it
* `lh5.py` — **pure-Python LH5 / `-lh5-` decoder** (LHA: 8 KiB LZSS + static Huffman). The codec AMIBIOS8 uses for compressed parts.
* `ami_parts.py` — `AMIBIOSC` ABC header, the backwards `seg:off` part chain and the 20-byte part header.
* `decode_parts.py` — walks the chain, LH5-decodes every part into `out/decoded/<id>_<name>.bin`, writes `manifest.json`, and checks every decoded length against the header's `ExpSize`.
* `blockmap.py` — **the real structure map** (doc §14.1–§14.3): the 28 Intel microcode updates, the 22 parts, and what every 4 KiB window of the old "block" model is; writes `blockmap.csv` (committed).
* `audit_decoded.py` — **the 0x3A / `CPUID.1:ECX[5]` audit over the decoded modules**: every site, its aligned disassembly, its SLAB block and load address, and the `0x1557` setup-question references.

Quick start for the decode:

```
set BIOS_ROM=C:\path\to\P5G41T-M-LX-ASUS-1101.ROM
python blockmap.py          # what the container really is
python decode_parts.py      # 14 LH5 modules + 7 stored, byte-verified
python audit_decoded.py     # 4 MSR 0x3A sites, 2 of them writes
```

Multi-version derivation (doc §17)

* `derive_vtx_bit.py` — the one-command ten-version table.  It scans a directory
  of `*.ROM` files, verifies each SHA-256 before/after, decodes the AMI95 chain,
  extracts the MSR-0x3A writers and their setup token, decodes the token to
  CMOS, checks the second (`0x8300`) token and the LOCK path, and writes the
  machine-readable `hw/bios/known-boards.json`.  It has no per-version token or
  offset table and fails the run if the token or CMOS field differs across the
  ROMs:

```
python tools/bios/derive_vtx_bit.py C:\path\to\roms --json hw/bios/known-boards.json
python tools/bios/derive_vtx_bit.py C:\path\to\roms --markdown   # doc §17 tables
```

  The table and schema notes live in `hw/bios/known-boards.json` and
  `hw/bios/README.md`; the human-readable evidence is doc §17.

CMOS checksums and the toggle gate (doc `CMOS_TOGGLE_DESIGN.md`)

* `cmos_checksum.py` — locates the two AMIBIOS8 checksums in a decoded SLAB
  (`analyze`), and implements the **verify-before-write** check on a 256-byte
  CMOS image (`verify`).  `--flip 0xAA:0x80` only *prints* the `0x3E/0x3F` bytes
  that would be written; the tool never touches CMOS or a ROM.  `selftest`
  proves the arithmetic on a synthetic image:

```
python tools/bios/cmos_checksum.py analyze tools/bios/out/decoded/1B_SLAB.bin
python tools/bios/cmos_checksum.py verify --core ami --cmos cmos_dump.bin
python tools/bios/cmos_checksum.py selftest
```

  The checksum itself: `0x2E/0x2F` = plain 16-bit sum of logical CMOS `0x10–0x2D`;
  `0x3E/0x3F` = plain 16-bit sum of `0x37–0xF5` minus the 76-entry exclusion
  table at `F000:1DD8` (effective `0x37–0xF3`), both stored big-endian.  `0xAA`
  is covered by the second sum, not the first.  The 76 entries are this board's
  table, not a rule: `vtx_rom_analyse.c` reads the count from the image (the
  26-image corpus ranges from 32 to 84 entries) and every derived byte is
  covered by its own image's table.

Not committed: the ROM, `modules/*.bin`, `out/` (decoded modules, audit dumps), the 72 MMTool
logs, `*.pkl`/`*.asm` listings and any `tmp/` scratch — all of it is either third-party or
regenerable. `modules/manifest.json`, `mm/manifest.json` and `blockmap.csv` *are* committed:
they are metadata, not payloads.

The VT-x analyser over a corpus, the bit map and labelled transfer (rounds 8–9)

* `corpus_vtx_analyse.py` — runs `vtx_analyse scan` over a manifest of ROMs,
  hashes every image before/after (and fails if one changes), and writes the
  JSON, the Markdown table and the committed per-core CSV.  `--csv` produces
  `docs/VTX_ROM_CORPUS_ROUND9.csv` (round 8's columns plus the bit-map and
  provenance columns):

```
python tools/bios/corpus_vtx_analyse.py --manifest tmp/fc/manifest_all.json \
    --out tmp/fc9/results_r9.json --csv docs/VTX_ROM_CORPUS_ROUND9.csv
```

* `vtx_revision_transfer.py` — the *only* producer of `inferred_from_revision`
  records.  It pairs revisions of the same board by vendor + board + BIOS model
  prefix, orders them by the vendor's own version token, and applies the three
  conditions (newer answers; same bit unclaimed in the older image's map; older
  image has no VT item).  The label itself is written by the analyser's
  `transfer` command, never by this script:

```
python tools/bios/vtx_revision_transfer.py --results tmp/fc9/results_r9.json \
    --out tmp/fc9/transfers_r9.json --csv docs/VTX_REVISION_TRANSFERS_ROUND9.csv
```

* `test_vtx_analyser.py` — the fixture matrix CI runs (bit-map collisions,
  hidden items, the transfer label and its three conditions, and the AMD SVM
  target: token/inline/Award gate shapes, `NO_GATE`, the AMD refusals and the
  AMD map collision controls), plus the local real-ROM differential.
* `vtx_rom_analyse_cli.c` — the host harness behind those scripts.  Besides
  `analyse`/`scan`/`dump-parts` it has `bitmap` (every claim, item by item) and
  `transfer` (apply a labelled inference to a refused image).  `analyse` prints
  the AMD fields (`svm_*`) beside the Intel ones.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-09 | 4f62ecc | feat(bios): AMD SVM target (VM_CR) with token, direct and inline gates |
| 2026-12-09 | aa486a0 | feat(bios): item-CMOS bit map, collision check, hidden items, labelled transfer |
| 2026-12-08 | eadc920 | fix(bios): widen the AMI cross-check by its measured structure |
| 2026-12-08 | 2d387f4 | docs(bios): resolve the CMOS checksums that cover the VT-x toggle |
| 2026-12-08 | ced7ba3 | feat(bios): derive the VT-x CMOS bit for all ten P5G41T-M LX BIOS versions |
| 2026-12-08 | c102ce3 | docs(bios): decode the container - Intel microcode + LH5 parts, and the real 0x3A gate |
| 2026-12-08 | fec0fca | docs(bios): land the MSR-0x3A trace and the scripts that produced it |
