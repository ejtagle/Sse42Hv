# hw/bios - known-board BIOS tables and the runtime ROM analyser

Two things live here:

* `known-boards.json` — the machine-readable result of the ten-version VT-x
  analysis for the ASUS P5G41T-M LX.  **It is a confirmation table only**: the
  feature's analyser (`vtx_rom_analyse.c`) never reads it, and a ROM that is not
  in the table still gets a full answer, labelled as derived rather than
  confirmed.  The human-readable version and the evidence are in
  [`docs/ASUS_AMI_MSR3A_VTX_TRACE.md`](../../docs/ASUS_AMI_MSR3A_VTX_TRACE.md)
  section 17.
* `vtx_rom_analyse.c/.h`, `vtx_rom_read.c/.h`, `vtx_types.h` — the VT-x
  auto-enable milestone 1: a host-testable ROM analyser that derives the CMOS
  byte/bit and the checksum that covers it from the image itself, and a
  read-only flash reader.  The reader's ladder is rung 0 (4 GiB alias), rung 1
  (Intel ICH7 SPI), rung 2 (AMD SB600/SB700/710/750/SB800/810/850) and rung 3
  (nVidia MCP55/61/65/67/68/MCP78/MCP79/MCP89), selected by PCI ID.  See
  [`docs/VTX_ROM_ANALYSER.md`](../../docs/VTX_ROM_ANALYSER.md) for the reader
  and analyser as a whole, and
  [`docs/SPI_ROM_BACKENDS.md`](../../docs/SPI_ROM_BACKENDS.md) for the three
  register sequences, their flashrom/coreboot citations, the safety
  constraints, and what Bochs can and cannot test.  No CMOS or flash write
  exists in this milestone.

No ROM is committed here.  The file stores only SHA-256 hashes, offsets and
derived fields.  The ROMs are third-party firmware; reproduce them from the
ASUS packages and verify the hash before using a row.

The section below documents `known-boards.json`; the analyser and its tests are
documented in `docs/VTX_ROM_ANALYSER.md`.

## Schema

`schema` is `sse42hv.bios.known-boards/1` (increment it only for a breaking
shape change).

```
{
  "schema": "sse42hv.bios.known-boards/1",
  "generated_by": "tools/bios/derive_vtx_bit.py",
  "summary": { ... },
  "boards": {
    "<board name>": {
      "vendor": "<SMBIOS vendor string>",
      "board": "<SMBIOS board name>",
      "versions": {
        "<BIOS version>": {
          "rom":   { file, size, sha256, sha256_after, stable },
          "smbios":{ vendor_string, board_name, bios_version,
                     bios_version_string, bios_id,
                     bios_date, build_timestamp, source },
          "decode":{ format, abc_offset, abc_version, parts_total,
                     lh5_ok, stored, rejected[], ok, error },
          "vtx":   { ... },
          "evidence": { slab_size, slab_blocks, sites[], identity_note }
        }
      }
    }
  }
}
```

`boards` is keyed by the board name, `versions` by the four-digit ASUS BIOS
version.  A lookup must match **both**; do not assume that the same offset or
token applies to another board just because the vendor prefix matches.

### `vtx`

| field | meaning |
|---|---|
| `setup_question_token` | the AMI setup-question number the MSR-0x3A gate loads (`mov ax,<token>`). |
| `token_decode.token` | the same token as a hex string. |
| `token_decode.byte` / `logic_byte` | the logical setup byte, `(T & 0xFFF) >> 3`. |
| `token_decode.bit` | the bit inside that byte, `(T & 0xFFF) & 7`. |
| `token_decode.width` | the field width in bits, `T >> 12`, or 16 when that is zero. |
| `token_decode.mask` | `((1 << width) - 1) << bit`. |
| `token_decode.bank` | `standard` (ports `0x70`/`0x71`) or `extended` (ports `0x72`/`0x73`). |
| `token_decode.cmos_index` | the index in the selected bank: `byte` for standard, `byte - 0x80` for extended. |
| `language` | whether the exact string `Intel(R) Virtualization Tech` is present in the decoded Multilanguage part, its offset, and the help text. |
| `writers` | the two MSR-0x3A writers (primary and SMX variant).  Each has the decoded SLAB offset of the `mov ecx,0x3A`, the `wrmsr` offset, the token, and the LOCK evidence. |
| `reads` | the read-only sites: the SENTER test (bit 3) and the setup-server cross-check that compares MSR bits 1/2 with the same setup question. |
| `cross_check` | the second token (`0x8300`) and the byte-wide `cmp al,r8; je/jne` in its basic block that proves its width is 8, not 1.  Any r8 is accepted; the analyser's rule is structural, not ASUS-specific. |
| `decoder` | the `and`/`shr`/`div` sites in the decoded `RUN_CSEG` that implement the formula above.  Addresses are `F000:` offsets. |
| `bank_rule` | the `cmp al,0x80` wrappers and `out 0x72`/`out 0x73` primitives that select standard vs extended CMOS. |
| `token_consistent_across_writers` | false means the primary and SMX writers loaded different tokens; the script fails the run in that case. |

### Offsets

Three offset fields appear in the file:

* `slab_offset`, `wrmsr`, `token.offset`, `sites[]`: offsets in the **decoded
  SLAB** part (the `amibody_1b.rom` the audit calls the decode).  These are the
  addresses used by the analysis and by the code excerpts in the document.
* `segment_offset`: the same site as a real-mode `segment:offset` from the
  decoded block's load address (for the gate: `4000:1D4F` on 0304-0403,
  `4000:1D5F` on 0503 and later).
* `rom_mapping_reference`: `SLAB payload file offset + slab_offset`, i.e. the
  byte in the flash image where the **LH5-compressed** stream lives.  It is
  useful for verification only.  The bytes there are not the code; do not patch
  them.  A real ROM patch requires recompressing the SLAB part (doc section 15,
  option 2).

### LOCK

`writers[].lock` records bit 0 (`LOCK`).  `immediately_before_wrmsr: true` means
the instruction immediately preceding `wrmsr` is `or al,1`, so every path that
reaches the write locks the MSR.  `disabled_branch_targets_lock` lists the
conditional branches that land on that `or` (the disabled-item path and the
variant-selection path).  With a reset-value MSR (`0x0`) and the item disabled,
the written value is `0x00000001`; with the item enabled it is `0x5`, or `0x3`
on the SMX path.  The evidence is static; one `rdmsr(0x3A)` on the real board is
still the only way to confirm what a particular machine did at POST.

### SMBIOS identity

`smbios.vendor_string` and `smbios.board_name` are the strings stored in the
decoded DMI Data part (`0x06`): `ASUSTeK Computer INC.` and `P5G41T-M LX`.
`smbios.bios_version` comes from the `$ASUSAMI$` record in the Font Database
part (`0x30`) and from the `64-<version>-...` BIOS ID string in the decoded
SLAB.  SMBIOS Type 0 is built at run time, so the BIOS version is not a stored
DMI field in these images; the two stored sources above are the reliable ones.
`bios_date` is the DMI release date, `build_timestamp` the Font Database build
stamp.

## Regenerating

```
python tools/bios/derive_vtx_bit.py <directory-with-ROMs> --json hw/bios/known-boards.json
```

The script scans recursively for `*.ROM`, verifies each SHA-256 before and
after, decodes the AMIBIOS8 part chain with `tools/bios/lh5.py`, and derives
every field above.  It needs Python 3.9+ and `capstone`.  It does not need the
1101 ROM specifically and has no per-version table hard-coded.

`--markdown` prints the two tables used in doc section 17.  The script exits
non-zero if a ROM fails to decode, a hash changes while reading, or the token /
CMOS field differs across the ROMs in the run.

## What this file does not establish

* It is static analysis.  It does not prove that a particular board's CMOS
  currently contains the bit, nor that a write is honoured (the high-bank CMOS
  checksum question in doc section 14.7 is still open).
* The link between question `0x1557` and the exact English title is inherited
  from the 1101 analysis.  For the other versions the ROM itself proves that
  `0x1557` is the setup item the MSR gate reads (the gate and the setup-server
  cross-check), and the exact title/help string is present in the same
  Multilanguage part; a per-version setup-record-to-string table was not
  recovered.  Treat the title association as strong inference, not a separate
  proof for each version.
* The disabled-value `0x1` assumes the MSR is at its reset value.  The gate
  masks bits 1/2, may set bit 3, and returns early if `LOCK` is already
  set; a prior agent that left other bits set would change the value.
* `0x1` is what the ROM would write; a CPU without VT-x, or a board that is not
  this model, need not reach the writer at all.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-09 | f4a740d | docs: the three SPI rungs are now exercised in Bochs, not board-only |
| 2026-12-09 | d03e50b | feat(bios): AMD SB and nVidia MCP SPI read backends, and Bochs models |
| 2026-12-08 | eadc920 | fix(bios): widen the AMI cross-check by its measured structure |
| 2026-12-08 | ef22a6d | feat(bios): derive the VT-x CMOS bit from the ROM itself, no database |
| 2026-12-08 | 6c76388 | docs(bios): correct two details in the ten-version section |
| 2026-12-08 | ced7ba3 | feat(bios): derive the VT-x CMOS bit for all ten P5G41T-M LX BIOS versions |
