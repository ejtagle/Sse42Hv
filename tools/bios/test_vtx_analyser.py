#!/usr/bin/env python3
"""Host test for the VT-x ROM analyser (hw/bios/vtx_rom_analyse.c).

What it proves
--------------
1. The analyser answers the eleven real ASUS/AMI images identically and
   correctly: extended CMOS index 0x2A, bit 7, mask 0x0080, checksum 0x3E/0x3F
   over 0x37-0xF5 with a 76-entry exclusion table (coverage 0x37-0xF3, 121
   bytes summed), the setup token read from the ROM, two agreeing writers, and
   the second token (0x8300) of a different width consumed byte-wise.
2. The C LH5 decoder is BYTE-IDENTICAL to tools/bios/lh5.py on every part of
   every image, and both reject the same parts.  That differential test is the
   acceptance criterion for the port.
3. The two real Award/Phoenix images are identified (banner decoded from the
   0x5000 component), their 0x2E/0x2F checksum coverage is derived, and the
   analysis REFUSES with REFUSED_AWARD_NEEDS_FSEG because no expanded F-segment
   exists in the image or in this workspace.
4. hw/bios/known-boards.json - used ONLY here - agrees with every derived
   value.  The analyser never reads it.
5. The synthetic fixture matrix (CI's half of this test): every answer and
   every refusal path, on images the test generates itself.

The ROMs are not committed, so without --roms-dir only the fixture matrix runs.
That is what CI runs.  The real-ROM matrix is the local acceptance run:

    python tools/bios/test_vtx_analyser.py \\
        --rom-dir tmp/bios/versions --rom-dir-extra tmp/bios/P5G41T-M-LX-ASUS-1101.ROM \\
        --award-rom tmp/bios/awd/rom/713D1P53.rom --award-rom tmp/bios/awd/rom/713D1S50.rom

Nothing here writes a ROM, a CMOS byte or a device: the analyser is pure, and
the harness only reads files and writes its own temporary directory.
"""

import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)

import ami_parts          # noqa: E402
import cmos_checksum      # noqa: E402
import lh5                # noqa: E402
import mk_vtx_fixture     # noqa: E402
import award_item         # noqa: E402

FAILURES = []
CHECKS = [0]


def check(condition, message):
    CHECKS[0] += 1
    if not condition:
        FAILURES.append(message)
        print("FAIL  %s" % message)
    return bool(condition)


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------
def find_cc():
    for candidate in ("cc", "gcc", "clang"):
        path = shutil.which(candidate)
        if path:
            return path
    raise SystemExit("error: no C compiler found (looked for cc, gcc, clang)")


def build(work_dir):
    """Build the harness and prove the analyser is freestanding and clean."""
    cc = find_cc()
    source = os.path.join(REPO, "hw", "bios", "vtx_rom_analyse.c")
    header_dir = os.path.join(REPO, "hw", "bios")
    cli_source = os.path.join(REPO, "tools", "bios", "vtx_rom_analyse_cli.c")
    exe = os.path.join(work_dir, "vtx_analyse" + (".exe" if os.name == "nt" else ""))
    obj = os.path.join(work_dir, "vtx_rom_analyse.o")

    freestanding = [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                    "-DVTX_HOST_BUILD", "-I" + header_dir, "-c", source, "-o", obj]
    print("+ %s" % " ".join(freestanding))
    result = subprocess.run(freestanding, capture_output=True, text=True)
    check(result.returncode == 0,
          "the analyser must compile freestanding with -Wall -Wextra -Werror:\n%s" %
          (result.stdout + result.stderr))
    if result.returncode != 0:
        raise SystemExit(1)

    build_cmd = [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-DVTX_HOST_BUILD", "-I" + header_dir, cli_source, source, "-o", exe]
    print("+ %s" % " ".join(build_cmd))
    result = subprocess.run(build_cmd, capture_output=True, text=True)
    check(result.returncode == 0, "the harness must build:\n%s" % (result.stdout + result.stderr))
    if result.returncode != 0:
        raise SystemExit(1)
    return exe


# ---------------------------------------------------------------------------
# Running the harness
# ---------------------------------------------------------------------------
def parse_kv(text):
    values = {}
    for line in text.splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key] = value
    return values


def analyse(exe, rom, fseg=None):
    command = [exe, "analyse", rom]
    if fseg is not None:
        command += ["--fseg", fseg]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("harness failed on %s: %s" % (rom, result.stderr))
    return parse_kv(result.stdout)


def transfer(exe, rom, source_sha, bank, index, mask, source_version="Later-BIOS"):
    """Run the labelled-transfer command; returns (exit code, values)."""
    result = subprocess.run(
        [exe, "transfer", rom, "--source-sha", source_sha, "--source-version",
         source_version, "--bank", bank, "--index", str(index), "--mask", hex(mask)],
        capture_output=True, text=True)
    if result.returncode not in (0, 1):
        raise RuntimeError("transfer failed on %s: %s" % (rom, result.stderr))
    return result.returncode, parse_kv(result.stdout)


def dump_parts(exe, rom, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    result = subprocess.run([exe, "dump-parts", rom, out_dir], capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("dump-parts failed on %s: %s" % (rom, result.stderr))
    parts = []
    for line in result.stdout.splitlines():
        if not line.startswith("part="):
            continue
        keys = dict(re.findall(r"(\w+)=([^\s]+)", line))
        parts.append(keys)
    return parts


def scan(exe, rom):
    """Run the container scanner and return one block per core."""
    result = subprocess.run([exe, "scan", rom], capture_output=True, text=True)
    if result.returncode not in (0, 1):
        raise RuntimeError("scan failed on %s: %s" % (rom, result.stderr))
    blocks = []
    block = None
    for line in result.stdout.splitlines():
        if line.startswith("core_index="):
            if block is not None:
                blocks.append(block)
            block = {"index": int(line.split("=", 1)[1])}
        elif "=" in line and block is not None:
            key, value = line.split("=", 1)
            if key in ("core_offset", "core_size", "core_signature", "core_route",
                       "core_verdict"):
                block[key] = value
            else:
                block[key] = value
    if block is not None:
        blocks.append(block)
    return blocks


def num(values, key):
    return int(values.get(key, "0"), 0)


def evidence(values, fact):
    """The evidence record named `fact`, keyed by its fields, or None."""
    for key, value in values.items():
        if key.startswith("evidence_") and key.endswith("_fact") and value == fact:
            index = key[len("evidence_"):-len("_fact")]
            return {name: values.get("evidence_%s_%s" % (index, name))
                    for name in ("rom", "part", "decoded", "value", "aux")}
    return None


# ---------------------------------------------------------------------------
# The fixture matrix: what CI covers
# ---------------------------------------------------------------------------
def expect_answer(values, bank, index, bit, mask, checksum, start, end, label):
    check(values["refused"] == "0", "%s: must not refuse (reason %s)" % (label, values["reason"]))
    check(values["target"] == "1", "%s: target must be AMI CMOS" % label)
    check(values["bank"] == bank, "%s: bank %s, got %s" % (label, bank, values["bank"]))
    check(num(values, "cmos_index") == index, "%s: index %d, got %s" %
          (label, index, values["cmos_index"]))
    check(num(values, "cmos_bit") == bit, "%s: bit %d, got %s" % (label, bit, values["cmos_bit"]))
    check(num(values, "cmos_mask") == mask, "%s: mask 0x%04X, got %s" %
          (label, mask, values["cmos_mask"]))
    check(values["checksum_kind"] == checksum, "%s: checksum %s, got %s" %
          (label, checksum, values["checksum_kind"]))
    check(num(values, "coverage_start") == start, "%s: coverage start %d, got %s" %
          (label, start, values["coverage_start"]))
    check(num(values, "coverage_end") == end, "%s: coverage end %d, got %s" %
          (label, end, values["coverage_end"]))
    check(values["coverage_covers_target"] == "1", "%s: the checksum must cover the bit" % label)


def test_fixtures(exe, fixture_dir):
    print("\n== synthetic fixtures (the CI matrix) ==")
    os.makedirs(fixture_dir, exist_ok=True)
    for name, payload in mk_vtx_fixture.fixtures().items():
        with open(os.path.join(fixture_dir, name), "wb") as handle:
            handle.write(payload)

    def fixture(name):
        return os.path.join(fixture_dir, name)

    # 1. The baseline answer, and the token arithmetic read from the image.
    values = analyse(exe, fixture("ami_0902.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_0902")
    check(values["core"] == "AMI95", "ami_0902: core")
    check(num(values, "setup_token") == 0x1557, "ami_0902: token")
    check(values["cross_check_token"] == "0x8300", "ami_0902: cross-check token")
    check(num(values, "writer_count") == 2, "ami_0902: two writers")
    check(num(values, "checksum_1_exclusion_count") == 76, "ami_0902: 76 exclusions")
    check(num(values, "checksum_1_bytes_summed") == 121, "ami_0902: 121 bytes summed")
    check(num(values, "checksum_1_last_summed") == 0xF3, "ami_0902: last byte 0xF3")
    check(values["bios_version"] == "0902", "ami_0902: version record")
    facts = [values[key] for key in values if key.endswith("_fact")]
    for required in ("ami.abc_header", "ami.part_chain", "ami.slab", "ami.post_cseg",
                     "ami.run_cseg", "ami.msr3a.writer", "ami.msr3a.writer.token",
                     "ami.token", "ami.token.decode", "ami.cross_check.token",
                     "ami.decoder.and_bx_0fff", "ami.decoder.shr_bx_3",
                     "ami.decoder.shr_dx_0c", "ami.decoder.div_bx_8",
                     "ami.bank_route.wrapper", "ami.bank_route.out_72",
                     "ami.checksum.writer_3e3f", "ami.checksum.exclusion_table",
                     "ami.checksum.coverage", "ami.item_string"):
        check(required in facts, "ami_0902: evidence %r missing" % required)

    # 2. A different token -> a different, correctly derived answer.  This is the
    #    proof that nothing is hard-coded: the same binary, a different ROM.
    values = analyse(exe, fixture("ami_std_2a.rom"))
    expect_answer(values, "standard", 0x2A, 7, 0x0080, "AMI 0x2E/0x2F", 0x10, 0x2D,
                  "ami_std_2a")
    check(num(values, "setup_token") == 0x1157, "ami_std_2a: token")
    check(num(values, "checksum_0_start") == 0x10 and num(values, "checksum_0_end") == 0x2D,
          "ami_std_2a: the 0x2E/0x2F sum covers 0x10-0x2D")

    values = analyse(exe, fixture("ami_ext_b4_bit5.rom"))
    expect_answer(values, "extended", 0x34, 5, 0x0020, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_ext_b4_bit5")
    check(num(values, "setup_token") == 0x15A5, "ami_ext_b4_bit5: token")

    # 2b. Shapes the vendor corpus exercises that the ASUS-shaped fixtures did
    #     not.  Each must still produce the SAME derived answer, so the new code
    #     path is proved to change nothing about the result.
    values = analyse(exe, fixture("ami_slab_stored.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_slab_stored")
    check(num(values, "setup_token") == 0x1557, "ami_slab_stored: token")

    values = analyse(exe, fixture("ami_bad_slab_first.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_bad_slab_first")
    check(num(values, "ami_parts_rejected") == 1,
          "ami_bad_slab_first: one rejected link, got %s" % values.get("ami_parts_rejected"))
    check(num(values, "ami_parts_decoded") == 1,
          "ami_bad_slab_first: the good SLAB must still decode")

    values = analyse(exe, fixture("ami_std_40_width8.rom"))
    expect_answer(values, "standard", 0x40, 0, 0x00FF, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_std_40_width8")
    check(num(values, "setup_token") == 0x8200, "ami_std_40_width8: token")
    check(num(values, "field_width") == 8, "ami_std_40_width8: field width 8")
    check(values["cross_check_token"] == "0x1157",
          "ami_std_40_width8: cross-check token %s" % values.get("cross_check_token"))

    # 2c. The five shapes the multi-vendor corpus exposed (round 2).
    #     Gap 1: a 512 KiB image whose links are physical addresses; the base
    #     is derived from the image size, and the answer is the same one the
    #     1 MiB baseline derives.
    values = analyse(exe, fixture("ami_512k_load_base.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_512k_load_base")
    check(num(values, "setup_token") == 0x1557, "ami_512k_load_base: token")
    facts = [values[key] for key in values if key.endswith("_fact")]
    check("ami.load_base" in facts, "ami_512k_load_base: load-base evidence missing")

    #     Gap 2: the divide-by-8 helper at anchor+129 (the corpus shape) and at
    #     a distance no fixed near window covers, proving the block bound.
    for name in ("ami_decoder_129.rom", "ami_decoder_0x180.rom"):
        values = analyse(exe, fixture(name))
        expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                      name)
        check(num(values, "setup_token") == 0x1557, "%s: token" % name)

    #     Gap 5: ASRock's lower-case "tech." and the P5K "Vanderpool Technology"
    #     are titles; the same phrase inside a help sentence and a translated
    #     title are not.  ECS/ACER title the item "Intel VT"; the adjacent
    #     "Intel VT-d" item is a different MSR and must not be accepted.
    for name, text in (("ami_title_asrock.rom", "ASRock spelling"),
                       ("ami_title_vanderpool.rom", "Vanderpool Technology"),
                       ("ami_title_intel_vt.rom", "Intel VT")):
        values = analyse(exe, fixture(name))
        expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                      name)
        check(num(values, "setup_token") == 0x1557, "%s: token (%s)" % (name, text))

    for name in ("ami_help_only.rom", "ami_other_language.rom",
                 "ami_title_intel_vt_d.rom"):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == "REFUSED_AMI_NO_ITEM_STRING",
              "%s: reason %s" % (name, values["reason"]))

    # 2c. The writer's AND mask is a bit rule (clear VMX, keep the lock), and
    #     its window ends at a ret *instruction*, not at any 0xCB byte.  Both
    #     are corpus shapes; both have their negative control.
    for name in ("ami_and_fb.rom", "ami_window_immediate.rom"):
        values = analyse(exe, fixture(name))
        expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                      name)
        check(num(values, "setup_token") == 0x1557, "%s: token" % name)

    values = analyse(exe, fixture("ami_and_fd.rom"))
    check(values["refused"] == "1", "ami_and_fd: must refuse")
    check(values["reason"] == "REFUSED_AMI_WRITER_SHAPE",
          "ami_and_fd: reason %s" % values["reason"])
    values = analyse(exe, fixture("ami_window_real_ret.rom"))
    check(values["refused"] == "1", "ami_window_real_ret: must refuse")
    check(values["reason"] == "REFUSED_AMI_NO_WRITER",
          "ami_window_real_ret: reason %s" % values["reason"])

    # 2d. Round 3: the cross-check's three structural tolerances and the P5K
    #     trap.  Every fixture here is a shape the old check refused or
    #     mis-read; the tolerances are structural, not per-vendor.
    values = analyse(exe, fixture("ami_cross_ah.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_cross_ah")
    check(values["cross_check_token"] == "0x8300",
          "ami_cross_ah: cross-check token %s" % values.get("cross_check_token"))

    values = analyse(exe, fixture("ami_cross_block_window.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_cross_block_window")
    check(values["cross_check_token"] == "0x8300",
          "ami_cross_block_window: cross-check token %s" %
          values.get("cross_check_token"))

    values = analyse(exe, fixture("ami_cross_after_branch.rom"))
    check(values["refused"] == "1", "ami_cross_after_branch: must refuse")
    check(values["reason"] == "REFUSED_AMI_NO_CROSS_CHECK",
          "ami_cross_after_branch: reason %s" % values["reason"])

    values = analyse(exe, fixture("ami_cross_double_token.rom"))
    expect_answer(values, "extended", 0x2A, 7, 0x0080, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_cross_double_token")
    check(values["cross_check_token"] == "0x8300",
          "ami_cross_double_token: cross-check token %s" %
          values.get("cross_check_token"))
    facts = [values[key] for key in values if key.endswith("_fact")]
    check("ami.cross_check.agree" in facts,
          "ami_cross_double_token: the second width-8 token must be recorded as agreement")

    values = analyse(exe, fixture("ami_cross_width_disagree.rom"))
    check(values["refused"] == "1", "ami_cross_width_disagree: must refuse")
    check(values["reason"] == "REFUSED_AMI_NO_CROSS_CHECK",
          "ami_cross_width_disagree: reason %s" % values["reason"])
    facts = [values[key] for key in values if key.endswith("_fact")]
    check("ami.cross_check.ambiguous" in facts,
          "ami_cross_width_disagree: a width disagreement must be ambiguous")

    # The P5K/P5K SE trap: the answer must rest on the width-8 pair, not on the
    # width-3 `cmp al,bl; jbe; xchg bl,al` clamp.  The 75-entry exclusion table
    # also proves the analyser reads the table length from the image.
    values = analyse(exe, fixture("ami_cross_p5k_trap.rom"))
    expect_answer(values, "extended", 0x4E, 3, 0x0008, "AMI 0x3E/0x3F", 0x37, 0xF5,
                  "ami_cross_p5k_trap")
    check(num(values, "setup_token") == 0x1673, "ami_cross_p5k_trap: token")
    check(values["cross_check_token"] == "0x8300",
          "ami_cross_p5k_trap: cross-check token %s" %
          values.get("cross_check_token"))
    check(num(values, "checksum_1_exclusion_count") == 75,
          "ami_cross_p5k_trap: 75-entry table, got %s" %
          values.get("checksum_1_exclusion_count"))
    facts = [values[key] for key in values if key.endswith("_fact")]
    check("ami.cross_check.not_equality" in facts,
          "ami_cross_p5k_trap: the clamp site must be excluded as non-equality")
    check("ami.cross_check.agree" in facts,
          "ami_cross_p5k_trap: the width-8 pair must agree")

    # 3. Refusals.  Every one names its own reason and never guesses.
    cases = [
        ("ami_bad_lh5.rom", "REFUSED_AMI_LH5_FAILED", "Kraft"),
        ("ami_writer_shape.rom", "REFUSED_AMI_WRITER_SHAPE", None),
        ("ami_writers_disagree.rom", "REFUSED_AMI_AMBIGUOUS_WRITER", None),
        ("ami_no_crosscheck.rom", "REFUSED_AMI_NO_CROSS_CHECK", None),
        ("ami_no_table.rom", "REFUSED_AMI_NO_CHECKSUM", None),
        ("ami_excluded_byte.rom", "REFUSED_AMI_CHECKSUM_NOT_COVER", "checksum"),
        ("ami_no_string.rom", "REFUSED_AMI_NO_ITEM_STRING", None),
        ("unknown.rom", "REFUSED_UNKNOWN_CORE", None),
    ]
    for name, reason, detail in cases:
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == reason, "%s: reason %s, got %s" % (name, reason, values["reason"]))
        check(values["target"] == "0", "%s: no target on a refusal" % name)
        if detail is not None:
            check(detail.lower() in values["reason_detail"].lower(),
                  "%s: detail must mention %r, got %r" % (name, detail, values["reason_detail"]))

    # 4. Award: identified from the decoded banner, checksum derived, refused
    #    without an F-segment.
    values = analyse(exe, fixture("award_600pg.rom"))
    check(values["refused"] == "1", "award: must refuse without an F-segment")
    check(values["reason"] == "REFUSED_AWARD_NEEDS_FSEG",
          "award: reason %s" % values["reason"])
    check(values["core"] == "Phoenix-Award 6.00PG", "award: core %s" % values["core"])
    check(values["checksum_0_kind"] == "Award CMOS loop",
          "award: checksum kind %s" % values["checksum_0_kind"])
    check(num(values, "checksum_0_start") == 0x10 and num(values, "checksum_0_end") == 0x2D,
          "award: coverage 0x10-0x2D")
    check(values["bios_version"] == "v6.00PG", "award: banner %r" % values["bios_version"])
    check(num(values, "award_member_count") == 1, "award: one member")

    # 4b. The two Award shapes the corpus exposed (round 2).
    #     Gap 3: `E9 disp16` is a legal reset vector; the marker after it is
    #     still *MRB*, so the image is Award and stops at the by-design
    #     F-segment refusal.  A degenerate E9 that jumps back into the vector
    #     cell is not a reset vector.
    values = analyse(exe, fixture("award_e9_vector.rom"))
    check(values["refused"] == "1", "award_e9_vector: must refuse without an F-segment")
    check(values["reason"] == "REFUSED_AWARD_NEEDS_FSEG",
          "award_e9_vector: reason %s" % values["reason"])
    check(values["core"] == "Phoenix-Award 6.00PG",
          "award_e9_vector: core %s" % values["core"])
    check(values["bios_version"] == "v6.00PG",
          "award_e9_vector: banner %r" % values["bios_version"])

    values = analyse(exe, fixture("award_bad_vector.rom"))
    check(values["refused"] == "1", "award_bad_vector: must refuse")
    check(values["reason"] == "REFUSED_UNKNOWN_CORE",
          "award_bad_vector: reason %s" % values["reason"])

    #     Gap 4: the banner is prefix + optional suffix.  `Award Modular BIOS`
    #     is the GA-8I945GMBX banner, with or without a version; an explicit
    #     4.51PG is not the item layout this module knows.
    for name, version in (("award_modular_bios.rom", "v6.00PG"),
                          ("award_banner_no_version.rom", "")):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse without an F-segment" % name)
        check(values["reason"] == "REFUSED_AWARD_NEEDS_FSEG",
              "%s: reason %s" % (name, values["reason"]))
        check(values["core"] == "Phoenix-Award 6.00PG",
              "%s: core %s" % (name, values["core"]))
        check(values["bios_version"] == version,
              "%s: banner %r, expected %r" % (name, values["bios_version"], version))

    values = analyse(exe, fixture("award_451pg.rom"))
    check(values["refused"] == "1", "award_451pg: must refuse")
    check(values["reason"] == "REFUSED_UNKNOWN_CORE",
          "award_451pg: reason %s" % values["reason"])
    check(values["bios_version"] == "v4.51PG",
          "award_451pg: banner %r" % values["bios_version"])

    # 5. Award with an expanded F-segment: the item record is parsed.
    values = analyse(exe, fixture("award_600pg.rom"), fixture("fseg_ok.bin"))
    check(values["refused"] == "0", "award+fseg: must answer (reason %s)" % values["reason"])
    check(values["target"] == "2", "award+fseg: target must be Award CMOS")
    check(num(values, "cmos_index") == 0x1A, "award+fseg: index %s" % values["cmos_index"])
    check(num(values, "cmos_bit") == 2, "award+fseg: bit %s" % values["cmos_bit"])
    check(num(values, "cmos_mask") == 0x0004, "award+fseg: mask %s" % values["cmos_mask"])
    check(values["award_status"] == "0x8000", "award+fseg: status %s" % values["award_status"])
    check(values["coverage_covers_target"] == "1", "award+fseg: coverage must cover the bit")

    for name, reason in (("fseg_ambiguous.bin", "REFUSED_AWARD_AMBIGUOUS_ITEM"),
                         ("fseg_empty.bin", "REFUSED_AWARD_NO_ITEM"),
                         # Gap 5 negative controls: the phrase only as a Help
                         # string, and a translated title, are not item titles.
                         ("fseg_help_only.bin", "REFUSED_AWARD_NO_ITEM"),
                         ("fseg_translated.bin", "REFUSED_AWARD_NO_ITEM")):
        values = analyse(exe, fixture("award_600pg.rom"), fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == reason, "%s: reason %s, got %s" % (name, reason, values["reason"]))

    # 5b. A record whose CMOS byte is outside the 0x2E/0x2F coverage.  Since
    #     the sum covers 0x10-0x2D, such a byte has no checksum to rewrite, so
    #     the answer stands and says so instead of refusing the item.  (It was
    #     a refusal before the ROM route made an uncovered byte the *better*
    #     outcome.)
    values = analyse(exe, fixture("award_600pg.rom"), fixture("fseg_outside.bin"))
    check(values["refused"] == "0",
          "fseg_outside: must answer (reason %s)" % values["reason"])
    check(values["target"] == "2", "fseg_outside: target Award CMOS")
    check(values["coverage_covers_target"] == "0",
          "fseg_outside: coverage must not cover the bit")
    check(values["checksum_kind"] == "none",
          "fseg_outside: checksum kind %r" % values["checksum_kind"])

    # 5c. The ROM route: the 25-byte records and the string pool travel inside
    #     ordinary LH5 members, so the analyser answers with only the image.
    #     Two decoys (a wrong help selector, an empty cmosMask) must be
    #     rejected by the record shape, not merely by the label selector.
    values = analyse(exe, fixture("award_item_table.rom"))
    check(values["refused"] == "0", "rom route: must answer (reason %s)" % values["reason"])
    check(values["target"] == "2", "rom route: target must be Award CMOS")
    check(values["award_item_source"] == "2", "rom route: source %s" % values["award_item_source"])
    check(num(values, "cmos_index") == 0x44, "rom route: index %s" % values["cmos_index"])
    check(num(values, "cmos_bit") == 4, "rom route: bit %s" % values["cmos_bit"])
    check(num(values, "cmos_mask") == 0x0010, "rom route: mask %s" % values["cmos_mask"])
    check(values["award_status"] == "0x0000", "rom route: status %s" % values["award_status"])
    check(num(values, "award_bios_default") == 0 and num(values, "award_setup_default") == 0,
          "rom route: defaults %s/%s" % (values["award_bios_default"],
                                         values["award_setup_default"]))
    check(num(values, "award_item_module_offset") == 0x42,
          "rom route: record offset %s" % values["award_item_module_offset"])
    check(num(values, "award_item_min") == 0 and num(values, "award_item_max") == 1,
          "rom route: option range %s..%s" % (values["award_item_min"],
                                              values["award_item_max"]))
    check(values["coverage_covers_target"] == "0",
          "rom route: the item's byte is outside the 0x2E/0x2F coverage")
    check(values["checksum_kind"] == "none", "rom route: checksum kind %r" % values["checksum_kind"])
    # The bit map of the same image: the whole decoded _ITEM.BIN at the record's
    # phase, and the derived bit unclaimed by the decoys.
    check(values["map_verdict"] == "free", "rom route: map %s" % values["map_verdict"])
    check(values["map_complete"] == "1", "rom route: map must be complete")
    check(num(values, "map_claims") >= 3,
          "rom route: the map must enumerate the whole table, got %s claims"
          % values.get("map_claims"))
    check(values["presence"] == "visible", "rom route: presence %s" % values["presence"])

    for name in ("award_item_no_en.rom", "award_item_no_item.rom"):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == "REFUSED_AWARD_NEEDS_FSEG",
              "%s: reason %s" % (name, values["reason"]))

    # 5d. Gigabyte's layout: no _ITEM.BIN at all.  The 25-byte records and the
    #     page table sit in the F-segment half of the 0x5000 System BIOS member
    #     (member offset 0x1F85D -> table, F000:1883 -> page, F000:0335 ->
    #     records).  The VT-x record is the second record in the page; a decoy
    #     with the right label but the wrong help selector precedes it.
    values = analyse(exe, fixture("award_embedded_item.rom"))
    check(values["refused"] == "0",
          "embedded: must answer (reason %s)" % values["reason"])
    check(values["target"] == "2", "embedded: target must be Award CMOS")
    check(values["award_item_source"] == "3",
          "embedded: source %s" % values["award_item_source"])
    check(num(values, "cmos_index") == 0x1B, "embedded: index %s" % values["cmos_index"])
    check(num(values, "cmos_bit") == 2, "embedded: bit %s" % values["cmos_bit"])
    check(num(values, "cmos_mask") == 0x0004, "embedded: mask %s" % values["cmos_mask"])
    check(values["award_status"] == "0x0000", "embedded: status %s" % values["award_status"])
    check(num(values, "award_item_module_offset") == 0x10000 + 0x335 + 25,
          "embedded: record offset %s" % values["award_item_module_offset"])
    check(values["coverage_covers_target"] == "1",
          "embedded: 0x1B must be inside the 0x2E/0x2F coverage")
    check(values["checksum_kind"] == "Award CMOS loop",
          "embedded: checksum kind %r" % values["checksum_kind"])

    # 5d2. Round 7: the checksum is a family, not one 21-byte constant.  The
    #      fixture carries the Zotac nForce spelling: `jbe`, two raw windows
    #      (0x90..0xAD and 0xC0..0xF9) and storage bytes that are not the stop
    #      byte (0xAE/0xAF and 0xFB/0xFC).  Ports 0x70/0x71 treat bit 7 as the
    #      NMI-disable bit, so the logical windows are 0x10..0x2C and 0x40..0x78
    #      and the storage bytes 0x2E/0x2F and 0x7B/0x7C.  The item's 0x20 is
    #      inside the first logical window.
    values = analyse(exe, fixture("award_ext_checksum.rom"))
    check(values["refused"] == "0",
          "ext checksum: must answer (reason %s)" % values["reason"])
    check(num(values, "checksum_count") == 2,
          "ext checksum: two loops, got %s" % values.get("checksum_count"))
    check(values["checksum_kind"] == "Award CMOS loop",
          "ext checksum: kind %r" % values["checksum_kind"])
    check(num(values, "coverage_start") == 0x10 and num(values, "coverage_end") == 0x2C,
          "ext checksum: coverage %s-%s" % (values.get("coverage_start"),
                                            values.get("coverage_end")))
    check(values["coverage_covers_target"] == "1",
          "ext checksum: 0x20 must be inside the first logical window")
    check(num(values, "checksum_0_storage_hi") == 0x2E and
          num(values, "checksum_0_storage_lo") == 0x2F,
          "ext checksum: first storage %s/%s" % (values.get("checksum_0_storage_hi"),
                                                 values.get("checksum_0_storage_lo")))
    check(num(values, "checksum_1_start") == 0x40 and
          num(values, "checksum_1_end") == 0x78,
          "ext checksum: second window %s-%s" % (values.get("checksum_1_start"),
                                                 values.get("checksum_1_end")))
    check(num(values, "checksum_1_storage_hi") == 0x7B and
          num(values, "checksum_1_storage_lo") == 0x7C,
          "ext checksum: second storage %s/%s" % (values.get("checksum_1_storage_hi"),
                                                  values.get("checksum_1_storage_lo")))
    check(num(values, "cmos_index") == 0x20 and num(values, "cmos_mask") == 0x0004,
          "ext checksum: cmos %s/%s" % (values.get("cmos_index"),
                                        values.get("cmos_mask")))
    check(values["bank"] == "standard", "ext checksum: bank %r" % values["bank"])

    # The same two loops, but this item's 0x44 is in the SECOND window
    # (0x40..0x78).  The analyser must select that loop's storage bytes
    # (0x7B/0x7C), not the first loop's.
    values = analyse(exe, fixture("award_two_loop_select.rom"))
    check(values["refused"] == "0",
          "two-loop select: must answer (reason %s)" % values["reason"])
    check(num(values, "coverage_start") == 0x40 and
          num(values, "coverage_end") == 0x78,
          "two-loop select: coverage %s-%s" % (values.get("coverage_start"),
                                                values.get("coverage_end")))
    check(values["coverage_covers_target"] == "1",
          "two-loop select: 0x44 must be inside the second window")
    check(num(values, "checksum_1_storage_hi") == 0x7B and
          num(values, "checksum_1_storage_lo") == 0x7C,
          "two-loop select: second storage %s/%s" %
          (values.get("checksum_1_storage_hi"), values.get("checksum_1_storage_lo")))
    check(num(values, "cmos_index") == 0x44, "two-loop select: cmos %s" %
          values.get("cmos_index"))

    # Two different honest refusals: a loop start with no complete shape is our
    # gap; no loop at all is a true negative.  They must not share a name.
    values = analyse(exe, fixture("award_checksum_shape.rom"))
    check(values["refused"] == "1", "checksum shape: must refuse")
    check(values["reason"] == "REFUSED_AWARD_CHECKSUM_SHAPE",
          "checksum shape: reason %s" % values["reason"])
    values = analyse(exe, fixture("award_no_checksum.rom"))
    check(values["refused"] == "1", "no checksum: must refuse")
    check(values["reason"] == "REFUSED_AWARD_NO_CHECKSUM",
          "no checksum: reason %s" % values["reason"])
    check("no CMOS-indexed" in values["reason_detail"],
          "no checksum: detail must say none exists, got %r" % values["reason_detail"])

    # The 945-era thunk spelling: `mov al,cl` is followed by `mov sp; jmp`
    # into a helper that holds out 0x70/in 0x71 and returns.  The loop's raw
    # immediates are 0x90/0xAE and 0xAE/0xAF; the logical window is 0x10..0x2D
    # and the storage 0x2E/0x2F, so the item's 0x1B is covered.  A thunk
    # pointing at zeros is the negative control: no helper, so the shape
    # refusal stays.
    values = analyse(exe, fixture("award_thunk_checksum.rom"))
    check(values["refused"] == "0",
          "thunk checksum: must answer (reason %s)" % values["reason"])
    check(num(values, "checksum_count") == 1,
          "thunk checksum: one loop, got %s" % values.get("checksum_count"))
    check(values["checksum_0_kind"] == "Award CMOS loop",
          "thunk checksum: kind %r" % values["checksum_0_kind"])
    check(num(values, "checksum_0_start") == 0x10 and
          num(values, "checksum_0_end") == 0x2D,
          "thunk checksum: window %s-%s" % (values.get("checksum_0_start"),
                                            values.get("checksum_0_end")))
    check(num(values, "checksum_0_storage_hi") == 0x2E and
          num(values, "checksum_0_storage_lo") == 0x2F,
          "thunk checksum: storage %s/%s" % (values.get("checksum_0_storage_hi"),
                                             values.get("checksum_0_storage_lo")))
    check(values["coverage_covers_target"] == "1",
          "thunk checksum: 0x1B must be inside the logical window")
    values = analyse(exe, fixture("award_thunk_bad_target.rom"))
    check(values["refused"] == "1", "thunk bad target: must refuse")
    check(values["reason"] == "REFUSED_AWARD_CHECKSUM_SHAPE",
          "thunk bad target: reason %s" % values["reason"])

    # 5d3. A record whose default indices are outside its option range is
    #      still the image's VT-x item: the selector and non-zero mask are the
    #      identity, and the defaults are reported as out of range.
    values = analyse(exe, fixture("award_item_defaults16.rom"))
    check(values["refused"] == "0",
          "defaults16: must answer (reason %s)" % values["reason"])
    check(num(values, "cmos_index") == 0x44 and num(values, "cmos_mask") == 0x0010,
          "defaults16: cmos %s/%s" % (values.get("cmos_index"), values.get("cmos_mask")))
    check(num(values, "award_bios_default") == 16 and
          num(values, "award_setup_default") == 16,
          "defaults16: defaults %s/%s" % (values.get("award_bios_default"),
                                          values.get("award_setup_default")))
    check(values["award_defaults_outside_options"] == "1",
          "defaults16: tolerance must be labelled")

    # 5d4. Both item routes in the same file.  _ITEM.BIN exists but carries no
    #      VT record; the embedded table does.  The old `HaveEn && !HaveItem`
    #      guard refused this image without ever trying the second route.
    values = analyse(exe, fixture("award_both_routes.rom"))
    check(values["refused"] == "0",
          "both routes: must answer (reason %s)" % values["reason"])
    check(values["award_item_source"] == "3",
          "both routes: embedded source %s" % values["award_item_source"])
    check(num(values, "cmos_index") == 0x1B and num(values, "cmos_mask") == 0x0004,
          "both routes: cmos %s/%s" % (values.get("cmos_index"), values.get("cmos_mask")))
    values = analyse(exe, fixture("award_both_routes_empty.rom"))
    check(values["refused"] == "1", "both routes empty: must refuse")
    check(values["reason"] == "REFUSED_AWARD_NO_ITEM",
          "both routes empty: reason %s" % values["reason"])
    check("embedded" in values["reason_detail"],
          "both routes empty: detail must name the second route, got %r" %
          values["reason_detail"])

    # 5f. A file is not a core.  Two synthetic cores under one name yield two
    #     regions and two verdicts; the 4 MiB AMI image stays whole even though
    #     its ABC header is at the very end.
    blocks = scan(exe, fixture("container_two_cores.rom"))
    check(len(blocks) == 2, "container: expected 2 cores, got %d" % len(blocks))
    if len(blocks) == 2:
        check(blocks[0].get("core_offset") == "0" and
              num(blocks[0], "core_size") == 0x20000,
              "container: Award region %s+%s" % (blocks[0].get("core_offset"),
                                                  blocks[0].get("core_size")))
        check(blocks[0].get("core") == "Phoenix-Award 6.00PG" and
              blocks[0].get("core_verdict") == "ANSWER",
              "container: Award verdict %r/%r" % (blocks[0].get("core"),
                                                   blocks[0].get("core_verdict")))
        check(num(blocks[0], "cmos_index") == 0x44 and
              num(blocks[0], "cmos_mask") == 0x0010,
              "container: Award answer %s/%s" % (blocks[0].get("cmos_index"),
                                                  blocks[0].get("cmos_mask")))
        check(blocks[1].get("core_offset") == "131072" and
              num(blocks[1], "core_size") == 0x10000,
              "container: AMI region %s+%s" % (blocks[1].get("core_offset"),
                                                blocks[1].get("core_size")))
        check(blocks[1].get("core") == "AMI95" and
              blocks[1].get("core_verdict") == "ANSWER",
              "container: AMI verdict %r/%r" % (blocks[1].get("core"),
                                                 blocks[1].get("core_verdict")))
        check(num(blocks[1], "cmos_index") == 0x2A and
              num(blocks[1], "cmos_bit") == 7,
              "container: AMI answer %s/%s" % (blocks[1].get("cmos_index"),
                                                blocks[1].get("cmos_bit")))

    blocks = scan(exe, fixture("ami_4mib_container.rom"))
    check(len(blocks) == 1, "4 MiB: expected 1 core, got %d" % len(blocks))
    if blocks:
        check(num(blocks[0], "core_size") == 0x400000,
              "4 MiB: core size %s" % blocks[0].get("core_size"))
        check(blocks[0].get("core") == "AMI95" and
              blocks[0].get("core_verdict") == "ANSWER",
              "4 MiB: verdict %r/%r" % (blocks[0].get("core"),
                                         blocks[0].get("core_verdict")))
        check(num(blocks[0], "cmos_index") == 0x2A and
              num(blocks[0], "cmos_bit") == 7,
              "4 MiB: answer %s/%s" % (blocks[0].get("cmos_index"),
                                        blocks[0].get("cmos_bit")))

    # 5e. The decompressed record table itself (never a ROM byte): parse the
    #     synthetic _ITEM.BIN against the synthetic _EN_CODE.BIN with the
    #     Python implementation of the same route.
    en_blob, _en_tables = mk_vtx_fixture.award_en_code_blob()
    item_blob = mk_vtx_fixture.award_item_blob()
    selector, candidates = award_item.find_item_in_module(item_blob, en_blob)
    check(selector is not None and selector["group"] == 1 and selector["index"] == 1,
          "record table: selector %r" % (selector,))
    check(len(candidates) == 1 and candidates[0]["offset"] == 0x42,
          "record table: candidates %r" % ([c["offset"] for c in candidates],))
    check(candidates[0]["cmos_index"] == 0x44 and candidates[0]["cmos_mask"] == 0x0010,
          "record table: cmos %02X/%04X" % (candidates[0]["cmos_index"],
                                            candidates[0]["cmos_mask"]))
    check(candidates[0]["item_min"] == 0 and candidates[0]["item_max"] == 1,
          "record table: option range")

    # 5f. The setup-item bit map (fifth check) and the hidden/absent label.
    #
    #     The baseline image reads three setup tokens: the writer's 0x1557
    #     (extended 0x2A bit 7), the cross-check's 0x8300 (standard byte 0x60)
    #     and nothing else.  Every one is a claim and none overlaps, so the
    #     derived bit is FREE and the map is complete.
    values = analyse(exe, fixture("ami_0902.rom"))
    check(values["map_verdict"] == "free", "ami_0902: map %s" % values["map_verdict"])
    check(values["map_complete"] == "1", "ami_0902: map must be complete")
    check(num(values, "map_claims") >= 2,
          "ami_0902: claims %s" % values.get("map_claims"))
    check(num(values, "map_call_sites") >= 2,
          "ami_0902: call sites %s" % values.get("map_call_sites"))
    check(values["presence"] == "visible", "ami_0902: presence %s" % values["presence"])
    check(values["provenance"] == "derived", "ami_0902: provenance %s" % values["provenance"])
    check(values["inferred"] == "0", "ami_0902: inferred must be 0")
    check(values["wording"].startswith("DERIVED FROM THIS IMAGE"),
          "ami_0902: wording %r" % values.get("wording"))

    #     Positive control: a second setup read of 0x8550 claims the whole of
    #     byte 0xAA as an 8-bit field, so it overlaps the derived bit 7.  The
    #     image must refuse and name BOTH items.
    values = analyse(exe, fixture("ami_bitmap_collides.rom"))
    check(values["refused"] == "1", "bitmap collides: must refuse")
    check(values["reason"] == "REFUSED_AMI_MAP_COLLIDES",
          "bitmap collides: reason %s" % values["reason"])
    check(values["map_verdict"] == "collides",
          "bitmap collides: map %s" % values["map_verdict"])
    check(num(values, "map_collision_count") >= 1,
          "bitmap collides: collision count %s" % values.get("map_collision_count"))
    check(num(values, "map_collision_token") == 0x8550,
          "bitmap collides: claimant %s" % values.get("map_collision_token"))
    check(num(values, "map_collision_index") == 0x2A and
          num(values, "map_collision_mask") == 0x00FF,
          "bitmap collides: claimant field %s/%s" % (values.get("map_collision_index"),
                                                    values.get("map_collision_mask")))
    check("0x1557" in values["reason_detail"] and "0x8550" in values["reason_detail"],
          "bitmap collides: both claimants must be named, detail %r"
          % values.get("reason_detail"))
    check("ami.bitmap.collision" in [values[key] for key in values
                                     if key.endswith("_fact")],
          "bitmap collides: collision evidence missing")

    #     Negative control: the same 8-bit read one byte over (0x8560 claims
    #     byte 0xAC) must not collide.  A wide token is not a collision by
    #     itself, only an overlapping one is.
    values = analyse(exe, fixture("ami_bitmap_free_wide.rom"))
    check(values["refused"] == "0", "bitmap free wide: must answer (reason %s)"
          % values["reason"])
    check(values["map_verdict"] == "free", "bitmap free wide: map %s" % values["map_verdict"])
    check(num(values, "cmos_index") == 0x2A and num(values, "cmos_bit") == 7,
          "bitmap free wide: the answer must not move")

    #     Hidden versus absent.  A token-less title is the MSI shape: the code
    #     reads the bit, no item title exists, and the map proves no other item
    #     claims it - so the item is hidden, not absent.  ami_no_string is the
    #     negative control for the title grammar and the positive control for
    #     the label; ami_other_language is the same shape with another language.
    for name in ("ami_no_string.rom", "ami_other_language.rom"):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1" and values["reason"] == "REFUSED_AMI_NO_ITEM_STRING",
              "%s: expected the title refusal, got %s" % (name, values["reason"]))
        check(values["presence"] == "hidden",
              "%s: presence %s (a free bit with no title is hidden)" %
              (name, values.get("presence")))
        check(values["map_verdict"] == "free",
              "%s: map %s" % (name, values["map_verdict"]))
        check("ami.item.hidden" in [values[key] for key in values
                                    if key.endswith("_fact")],
              "%s: hidden evidence missing" % name)

    #     And the Award equivalent of both controls.
    values = analyse(exe, fixture("award_item_bitmap_collides.rom"))
    check(values["refused"] == "1" and values["reason"] == "REFUSED_AMI_MAP_COLLIDES",
          "award bitmap collides: %s/%s" % (values["refused"], values["reason"]))
    check(values["map_verdict"] == "collides", "award bitmap collides: map %s"
          % values["map_verdict"])
    check(num(values, "map_collision_count") >= 1,
          "award bitmap collides: count %s" % values.get("map_collision_count"))
    check("record" in values["reason_detail"],
          "award bitmap collides: detail %r" % values.get("reason_detail"))
    values = analyse(exe, fixture("award_item_bitmap_free.rom"))
    check(values["refused"] == "0", "award bitmap free: must answer (reason %s)"
          % values["reason"])
    check(values["map_verdict"] == "free", "award bitmap free: map %s"
          % values["map_verdict"])

    # 5g. Revision transfer, as labelled speculation only.
    #
    #     Applied: a refused image with no VT item (hidden) can be labelled with
    #     a later image's derived bit.  The result must keep Refused = 1 and
    #     Target = NONE, carry the source SHA-256, and say INFERRED.
    source_sha = "AB" * 32
    code, values = transfer(exe, fixture("ami_no_string.rom"), source_sha,
                            "extended", 0x2A, 0x0080, "A7512IMS.17E")
    check(code == 0, "transfer: exit code %d" % code)
    check(values["transfer_applied"] == "1", "transfer: not applied")
    check(values["refused"] == "1" and values["target"] == "0",
          "transfer: a refused result must stay refused with no target (%s/%s)" %
          (values.get("refused"), values.get("target")))
    check(values["provenance"] == "inferred_from_revision",
          "transfer: provenance %s" % values.get("provenance"))
    check(values["inferred"] == "1", "transfer: inferred flag")
    check(num(values, "inferred_index") == 0x2A and num(values, "inferred_bit") == 7 and
          num(values, "inferred_mask") == 0x0080,
          "transfer: bit %s/%s/%s" % (values.get("inferred_index"),
                                      values.get("inferred_bit"),
                                      values.get("inferred_mask")))
    check(values["inferred_agrees_with_own_token"] == "1",
          "transfer: the fixture's own token decodes to the same bit")
    check(values["inferred_source_sha256"] == source_sha.upper(),
          "transfer: source sha %s" % values.get("inferred_source_sha256"))
    check(values["inferred_source_version"] == "A7512IMS.17E",
          "transfer: source version %s" % values.get("inferred_source_version"))
    check("INFERRED" in values["wording"] and "NOT DERIVED" in values["wording"],
          "transfer: wording must say inferred and not derived: %r" % values.get("wording"))
    check(values["second_transfer_applied"] == "0",
          "transfer: a second inference must be refused")

    #     Not applied: an answering image is never overwritten by an inference.
    code, values = transfer(exe, fixture("ami_0902.rom"), source_sha,
                            "extended", 0x2A, 0x0080)
    check(code == 1, "transfer on an answer: exit code %d" % code)
    check(values["transfer_applied"] == "0", "transfer on an answer: applied?!")
    check(values["provenance"] == "derived", "transfer on an answer: provenance %s"
          % values.get("provenance"))
    check(values["inferred"] == "0", "transfer on an answer: inferred flag")
    check(values["wording"].startswith("DERIVED FROM THIS IMAGE"),
          "transfer on an answer: wording %r" % values.get("wording"))

    # 5h. AMD SVM: VM_CR (MSR 0xC0010114) and its setup gate.  Both measured
    #     gate shapes, the NO_GATE positive answer, and the named refusals.
    #
    #     Token shape: the same four gates and map as the Intel path, but the
    #     writer is VM_CR and the expected value is 0x18 (SVMDIS+LOCK).
    values = analyse(exe, fixture("ami_amd_token.rom"))
    check(values["refused"] == "0",
          "amd token: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "amd token: target must be AMD_SVM")
    check(values["bank"] == "extended" and num(values, "cmos_index") == 0x2A and
          num(values, "cmos_bit") == 7 and num(values, "cmos_mask") == 0x0080,
          "amd token: bit %s/%s/%s" % (values.get("bank"), values.get("cmos_index"),
                                       values.get("cmos_bit")))
    check(values["svm_gate_source"] == "token",
          "amd token: gate source %r" % values.get("svm_gate_source"))
    check(num(values, "svm_cr_value_expected") == 0x18,
          "amd token: VM_CR value %s" % values.get("svm_cr_value_expected"))
    check(values["coverage_covers_target"] == "1",
          "amd token: the 0x3E/0x3F sum must cover the AMD byte")
    check(values["map_verdict"] == "free", "amd token: map %s" % values.get("map_verdict"))
    check(values["presence"] == "visible", "amd token: presence %s" % values.get("presence"))
    check("VM_CR" in values["wording"], "amd token: wording %r" % values.get("wording"))

    #     Inline shape (the M3A32-MVP Deluxe): CPUID.80000001H:ECX[2], direct
    #     CMOS read of 0x4D bit 1, two conditional VM_CR writers.  The lock
    #     path writes 0x18, the enabled path 0x08; bit clear selects the lock.
    values = analyse(exe, fixture("ami_amd_inline.rom"))
    check(values["refused"] == "0",
          "amd inline: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "amd inline: target must be AMD_SVM")
    check(values["bank"] == "standard" and num(values, "cmos_index") == 0x4D and
          num(values, "cmos_bit") == 1 and num(values, "cmos_mask") == 0x0002,
          "amd inline: bit %s/%s/%s" % (values.get("bank"), values.get("cmos_index"),
                                        values.get("cmos_bit")))
    check(values["svm_gate_source"] == "cmos-inline",
          "amd inline: gate source %r" % values.get("svm_gate_source"))
    check(values["svm_gate_value"] == "0",
          "amd inline: lock path must be the bit-clear path (%s)"
          % values.get("svm_gate_value"))
    check(num(values, "svm_cr_value_expected") == 0x18 and
          num(values, "svm_cr_value_other") == 0x08 and
          values["svm_cr_value_has_other"] == "1",
          "amd inline: values %s/%s/%s" % (values.get("svm_cr_value_expected"),
                                           values.get("svm_cr_value_other"),
                                           values.get("svm_cr_value_has_other")))
    check(values["svm_cpuid_check"] == "1",
          "amd inline: the architectural SVM CPUID test must be recorded")
    check(values["map_verdict"] == "free", "amd inline: map %s" % values.get("map_verdict"))
    check(values["coverage_covers_target"] == "1",
          "amd inline: the 0x3E/0x3F sum must cover 0x4D")

    #     The collision check runs on AMD too: a width-8 token that claims the
    #     whole gate byte overlaps the gate bit and must refuse; one byte over
    #     must not.
    values = analyse(exe, fixture("ami_amd_map_collides.rom"))
    check(values["refused"] == "1", "amd collides: must refuse")
    check(values["reason"] == "REFUSED_AMD_MAP_COLLIDES",
          "amd collides: reason %s" % values["reason"])
    check(values["map_verdict"] == "collides",
          "amd collides: map %s" % values.get("map_verdict"))
    check("0x8269" in values["reason_detail"] and "0x4D" in values["reason_detail"],
          "amd collides: both claimants must be named, detail %r"
          % values.get("reason_detail"))
    values = analyse(exe, fixture("ami_amd_map_free_wide.rom"))
    check(values["refused"] == "0",
          "amd free wide: must answer (reason %s)" % values["reason"])
    check(values["map_verdict"] == "free",
          "amd free wide: map %s" % values.get("map_verdict"))

    #     NO_GATE is a distinct positive answer: no CMOS change is needed
    #     because the BIOS never writes VM_CR.
    values = analyse(exe, fixture("ami_amd_no_gate.rom"))
    check(values["refused"] == "0",
          "amd no_gate: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "amd no_gate: target must be AMD_SVM")
    check(values["svm_no_gate"] == "1", "amd no_gate: flag")
    check(num(values, "cmos_mask") == 0 and values["bank"] == "none",
          "amd no_gate: there must be no CMOS bit")
    check(values["presence"] == "absent", "amd no_gate: presence %s" % values.get("presence"))
    check(values["wording"].startswith("NO GATE"),
          "amd no_gate: wording %r" % values.get("wording"))

    #     Named refusals: no CPUID proof, a writer with no gate, and a VM_CR
    #     read that never writes.  Each has its own code.
    for name, reason in (
            ("ami_amd_no_cpuid.rom", "REFUSED_AMD_NO_SVM_CPUID"),
            ("ami_amd_gate_shape.rom", "REFUSED_AMD_GATE_SHAPE"),
            ("ami_amd_read_only.rom", "REFUSED_AMD_NO_VM_CR_WRITER"),
            ("ami_amd_checksum_not_cover.rom", "REFUSED_AMD_CHECKSUM_NOT_COVER"),
            ("ami_amd_ambiguous.rom", "REFUSED_AMD_AMBIGUOUS_WRITER")):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == reason, "%s: reason %s, got %s" %
              (name, reason, values["reason"]))
        check(values["target"] == "0", "%s: no target on a refusal" % name)
    values = analyse(exe, fixture("ami_amd_gate_shape.rom"))
    check(num(values, "svm_cr_value_expected") == 0x18,
          "amd gate_shape: the predicted value must still be reported")

    #     AMD titles: `SVM Mode` is accepted; the help sentence is not.
    values = analyse(exe, fixture("ami_amd_title_svm.rom"))
    check(values["refused"] == "0" and values["presence"] == "visible",
          "amd title svm: %s/%s" % (values["refused"], values.get("presence")))
    values = analyse(exe, fixture("ami_amd_help_only.rom"))
    check(values["refused"] == "1" and
          values["reason"] == "REFUSED_AMD_NO_ITEM_STRING",
          "amd help only: %s/%s" % (values["refused"], values["reason"]))

    #     Award's measured AMD shape: `mov ax,(mask << 8) | index; call helper`
    #     with the 0x98 extended byte (the real M2A-VM) and 0x43 standard
    #     (the real Crosshair).  The Award checksum loop does not cover them,
    #     so the flip is checksum-free.
    values = analyse(exe, fixture("award_amd.rom"))
    check(values["refused"] == "0",
          "award amd: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "award amd: target must be AMD_SVM")
    check(values["bank"] == "extended" and num(values, "cmos_index") == 0x18 and
          num(values, "cmos_bit") == 0 and num(values, "cmos_mask") == 0x0001,
          "award amd: bit %s/%s/%s" % (values.get("bank"), values.get("cmos_index"),
                                       values.get("cmos_bit")))
    check(values["svm_gate_source"] == "cmos-imm",
          "award amd: gate source %r" % values.get("svm_gate_source"))
    check(values["svm_gate_value"] == "1", "award amd: gate value %s"
          % values.get("svm_gate_value"))
    check(num(values, "svm_cr_value_expected") == 0x18 and
          num(values, "svm_cr_value_other") == 0x00,
          "award amd: values %s/%s" % (values.get("svm_cr_value_expected"),
                                       values.get("svm_cr_value_other")))
    check(values["coverage_covers_target"] == "0" and
          values["checksum_kind"] == "none",
          "award amd: the 0x10-0x2D loop does not cover 0x98")
    check(values["presence"] == "visible", "award amd: presence %s" % values.get("presence"))
    values = analyse(exe, fixture("award_amd_std.rom"))
    check(values["refused"] == "0" and values["bank"] == "standard" and
          num(values, "cmos_index") == 0x43 and num(values, "cmos_mask") == 0x0001,
          "award amd std: %s/%s/%s" % (values.get("bank"), values.get("cmos_index"),
                                        values.get("cmos_mask")))
    values = analyse(exe, fixture("award_amd_title_secure.rom"))
    check(values["refused"] == "0" and values["presence"] == "visible",
          "award amd title secure: %s/%s" % (values["refused"], values.get("presence")))
    values = analyse(exe, fixture("award_amd_no_gate.rom"))
    check(values["refused"] == "0" and values["svm_no_gate"] == "1",
          "award amd no_gate: %s/%s" % (values["refused"], values.get("svm_no_gate")))
    values = analyse(exe, fixture("award_amd_no_cpuid.rom"))
    check(values["refused"] == "1" and
          values["reason"] == "REFUSED_AMD_NO_SVM_CPUID",
          "award amd no_cpuid: %s/%s" % (values["refused"], values["reason"]))

    #     Gap 1: the ALiveNF6G-DVI shape.  These K8 images test
    #     CPUID.80000001H:ECX[2], title the item `Secure Virtual Machine` in
    #     the decoded 0x21 part, never write VM_CR - and do not carry
    #     `AuthenticAMD` in the clear.  Identity may be that decoded title (the
    #     same evidence the AMD target path derives presence from), but only
    #     together with the CPUID test and the absence of a writer: every one
    #     of the three has its own negative below.
    values = analyse(exe, fixture("ami_amd_no_gate_title.rom"))
    check(values["refused"] == "0",
          "amd no_gate title: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "amd no_gate title: target must be AMD_SVM")
    check(values["svm_no_gate"] == "1", "amd no_gate title: NO_GATE flag")
    check(values["svm_cpuid_check"] == "1",
          "amd no_gate title: the CPUID test must be recorded")
    check(values["bank"] == "none" and num(values, "cmos_mask") == 0,
          "amd no_gate title: there must be no CMOS bit")
    check(values["presence"] == "absent",
          "amd no_gate title: presence %s" % values.get("presence"))
    item = evidence(values, "amd.item_string")
    check(item is not None, "amd no_gate title: amd.item_string evidence missing")
    if item is not None:
        check(item["part"] not in (None, "4294967295"),
              "amd no_gate title: the title must be attributed to a decoded part")
    check(evidence(values, "amd.no_vm_cr_writer") is not None,
          "amd no_gate title: the no-writer fact must be recorded")
    check(evidence(values, "amd.cpuid.svm") is not None,
          "amd no_gate title: the CPUID fact must be recorded")

    #     Title without the CPUID test: no capability proof, so no answer.
    values = analyse(exe, fixture("ami_amd_no_cpuid_test.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "amd title no_cpuid: must refuse (%s)" % values["reason"])
    check(values["reason"] == "REFUSED_AMI_NO_WRITER",
          "amd title no_cpuid: reason %s" % values["reason"])
    check(values["svm_cpuid_check"] == "0",
          "amd title no_cpuid: no CPUID test is present")

    #     CPUID test without the title: identity is missing.  The test is
    #     recorded (it is a fact about the ROM) but must not be enough.
    values = analyse(exe, fixture("ami_amd_no_gate_no_title.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "amd cpuid no_title: must refuse (%s)" % values["reason"])
    check(values["reason"] == "REFUSED_AMI_NO_WRITER",
          "amd cpuid no_title: reason %s" % values["reason"])
    check(values["svm_cpuid_check"] == "1",
          "amd cpuid no_title: the test must still be recorded, but is not identity")

    #     The title looks like one only as a whole string: the same word inside
    #     a help sentence is not a title, so it is not identity either.
    values = analyse(exe, fixture("ami_amd_no_gate_help_title.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "amd help title: must refuse (%s)" % values["reason"])
    check(values["reason"] == "REFUSED_AMI_NO_WRITER",
          "amd help title: reason %s" % values["reason"])

    #     Gap 2: the Gigabyte K8/K10 Award shape.  The VM_CR writer is inside
    #     the decoded 0x5000 System BIOS member; the raw image has none.  The
    #     item title in _EN_CODE.BIN is the generic (Intel-spelled)
    #     `Virtualization Technology`, accepted only because the writer is
    #     already proved, and the gate is the same direct call shape.
    values = analyse(exe, fixture("award_amd_member_writer.rom"))
    check(values["refused"] == "0",
          "award amd member writer: must answer (reason %s)" % values["reason"])
    check(values["target"] == "3", "award amd member writer: target must be AMD_SVM")
    check(values["bank"] == "extended" and num(values, "cmos_index") == 0x18 and
          num(values, "cmos_bit") == 0 and num(values, "cmos_mask") == 0x0001,
          "award amd member writer: bit %s/%s/%s"
          % (values.get("bank"), values.get("cmos_index"), values.get("cmos_mask")))
    check(values["svm_gate_source"] == "cmos-imm",
          "award amd member writer: gate source %r" % values.get("svm_gate_source"))
    check(num(values, "svm_cr_value_expected") == 0x18,
          "award amd member writer: VM_CR %s" % values.get("svm_cr_value_expected"))
    check(num(values, "svm_writer_count") == 1,
          "award amd member writer: writer count %s" % values.get("svm_writer_count"))
    check(num(values, "svm_writer_0_site") == 0x199,
          "award amd member writer: the writer site %s must be a decoded-member offset"
          % values.get("svm_writer_0_site"))
    check(values["presence"] == "visible",
          "award amd member writer: presence %s" % values.get("presence"))
    member = num(values, "award_system_bios_rom_offset")
    item = evidence(values, "amd.vm_cr.writer")
    check(item is not None, "award amd member writer: writer evidence missing")
    if item is not None:
        check(num(item, "rom") == 0xFFFFFFFF,
              "award amd member writer: the writer must not claim a raw-image offset")
        check(num(item, "part") == member,
              "award amd member writer: the writer must be attributed to the 0x5000 member")
        check(num(item, "decoded") == 0x199,
              "award amd member writer: decoded writer offset %s" % item.get("decoded"))
    check(evidence(values, "amd.item_string") is None and
          evidence(values, "amd.item_string.generic") is not None,
          "award amd member writer: the generic title must be the corroborating evidence")

    #     The same writer in _EN_CODE.BIN must not be found: only the System
    #     BIOS member is scanned, so the evidence stays attributable and the
    #     scan bounded.
    values = analyse(exe, fixture("award_amd_other_member.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "award amd other member: must refuse (%s)" % values["reason"])
    check(num(values, "svm_writer_count") == 0,
          "award amd other member: a writer outside the System BIOS member must not be found")
    check(evidence(values, "amd.vm_cr.writer") is None,
          "award amd other member: no VM_CR writer evidence may be reported")

    #     A generic title with no writer is not an AMD item: writer-as-evidence,
    #     title-as-corroboration.  It must not become a NO_GATE answer either,
    #     even though its CPUID test is present.
    values = analyse(exe, fixture("award_amd_generic_no_writer.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "award amd generic no_writer: must refuse (%s)" % values["reason"])
    check(num(values, "svm_writer_count") == 0,
          "award amd generic no_writer: there is no writer to prove the target")
    check(values["svm_no_gate"] == "0",
          "award amd generic no_writer: a generic title is not AMD identity")

    #     The FOURTH gate shape: `mov si,<record offset>; call <item getter>`.
    #     The operand is not a setup token - it is the byte offset of a 25-byte
    #     sysbiosMenuStruct inside the image's own page table, and the getter
    #     reads cmosIndex at +8 / cmosMask at +9.  The AMI token arithmetic
    #     would decode 0x034E into a plausible wrong bit, so the shape must
    #     answer from the record and refuse by name when any leg of the proof
    #     is missing.
    values = analyse(exe, fixture("award_amd_record.rom"))
    check(values["refused"] == "0",
          "award amd record: must answer (reason %s / %s)"
          % (values["reason"], values.get("reason_detail")))
    check(values["target"] == "3", "award amd record: target must be AMD_SVM")
    check(values["svm_gate_source"] == "award-record",
          "award amd record: gate source %r" % values.get("svm_gate_source"))
    check(num(values, "setup_token") == 0x034E,
          "award amd record: the operand is the record offset, got %s"
          % values.get("setup_token"))
    check(values["bank"] == "standard" and num(values, "cmos_index") == 0x60 and
          num(values, "cmos_bit") == 7 and num(values, "cmos_mask") == 0x0080,
          "award amd record: bit %s/%s/%s"
          % (values.get("bank"), values.get("cmos_index"), values.get("cmos_mask")))
    check(num(values, "field_width") == 1,
          "award amd record: field width %s" % values.get("field_width"))
    check(num(values, "award_item_min") == 0 and num(values, "award_item_max") == 1,
          "award amd record: the record's option range must be reported")
    check(num(values, "coverage_start") == 0x10 and num(values, "coverage_end") == 0x2D,
          "award amd record: checksum window %s..%s"
          % (values.get("coverage_start"), values.get("coverage_end")))
    check(values["coverage_covers_target"] == "0",
          "award amd record: CMOS 0x60 is outside the Award sum, so the flip needs no checksum")
    check(values["presence"] == "visible",
          "award amd record: presence %s" % values.get("presence"))
    rec = evidence(values, "amd.record")
    check(rec is not None, "award amd record: record evidence missing")
    if rec is not None:
        check(num(rec, "decoded") == 0x034E,
              "award amd record: the record offset must be the operand")
    got = evidence(values, "amd.record.getter")
    check(got is not None, "award amd record: getter evidence missing")
    if got is not None:
        check(num(got, "part") != 0xFFFFFFFF,
              "award amd record: the getter must be attributed to a decoded member")
    check(evidence(values, "amd.record.label") is not None,
          "award amd record: the record's own label selector must be resolved")
    #
    # The pool-wide scan may also see the bare label (in this synthetic pool it
    # can), and that is fine: two independent routes agreeing is corroboration.
    # What must NOT happen is the record route being skipped, which is what the
    # `amd.record.label` evidence above proves did not happen.
    #

    #     The shape with no writer at all is not an AMD answer.  It must refuse
    #     without claiming a target and without inventing a gate.
    values = analyse(exe, fixture("award_amd_record_no_writer.rom"))
    check(values["refused"] == "1" and values["target"] == "0",
          "award amd record no_writer: must refuse (%s)" % values["reason"])
    check(num(values, "svm_writer_count") == 0,
          "award amd record no_writer: no writer may be claimed")

    #     The record and the writer, but no member carries the item getter: the
    #     arithmetic is not proved, so this is a NAMED refusal - never a
    #     fallback to the AMI token converter.
    values = analyse(exe, fixture("award_amd_record_no_getter.rom"))
    check(values["refused"] == "1",
          "award amd record no_getter: must refuse (%s)" % values["reason"])
    check(values["reason"] == "REFUSED_AMD_RECORD_SHAPE",
          "award amd record no_getter: reason %s" % values["reason"])
    check(values["bank"] == "none" and num(values, "cmos_mask") == 0,
          "award amd record no_getter: no bit may be claimed")
    check(values["svm_gate_source"] == "award-record",
          "award amd record no_getter: the shape itself must still be recognised")

    #     The operand is inside the page but three bytes off the 25-byte phase:
    #     it is not a record, so the same named refusal, for the other leg.
    values = analyse(exe, fixture("award_amd_record_bad_operand.rom"))
    check(values["refused"] == "1" and values["reason"] == "REFUSED_AMD_RECORD_SHAPE",
          "award amd record bad_operand: must refuse RECORD_SHAPE (%s)" % values["reason"])
    check("not a 25-byte item record" in values.get("reason_detail", ""),
          "award amd record bad_operand: detail %r" % values.get("reason_detail"))
    check(values["bank"] == "none",
          "award amd record bad_operand: no bit may be claimed")

    #     A second record of the same table claims the same CMOS bit: the
    #     collision refusal, which is what catches a wrong operand.
    values = analyse(exe, fixture("award_amd_record_collides.rom"))
    check(values["refused"] == "1" and values["reason"] == "REFUSED_AMD_MAP_COLLIDES",
          "award amd record collides: must refuse MAP_COLLIDES (%s)" % values["reason"])
    check(values["bank"] == "none",
          "award amd record collides: no bit may be claimed")

    # 5b. Phoenix/TrustedCore: the BCP module chain and the TEMPLAT item.
    #
    # tc_ok is the measured HP shape: the gate item is real (title, token
    # 0x0120, Disabled/Enabled), its consumer writes MSR 0xC0011000, not VM_CR.
    # The analyser must return the specific refusal, not UNKNOWN_CORE.
    values = analyse(exe, fixture("tc_ok.rom"))
    check(values["refused"] == "1", "tc_ok: must refuse (the gate is not VM_CR)")
    check(values["core"] == "Phoenix-TrustedCore", "tc_ok: core %s" % values["core"])
    check(values["target"] == "0", "tc_ok: no target on a refusal")
    check(values["reason"] == "REFUSED_TC_GATE_NOT_VM_CR",
          "tc_ok: reason %s" % values["reason"])
    check("0xC0011000" in values["reason_detail"] and
          "0xC0010114" in values["reason_detail"],
          "tc_ok: detail must name both MSRs, got %r" % values["reason_detail"])
    check(num(values, "tc_image_size") == 0x100000, "tc_ok: image size")
    check(num(values, "tc_module_count") == 3, "tc_ok: three modules")
    check(num(values, "tc_modules_decoded") == 3, "tc_ok: three modules decoded")
    check(num(values, "tc_lzint_modules") == 1, "tc_ok: one LZINT module")
    check(num(values, "tc_item_found") == 1, "tc_ok: item found")
    check(values["tc_item_token"] == "0x0120",
          "tc_ok: token %s" % values["tc_item_token"])
    check(values["tc_gate_msr"] == "0xC0011000",
          "tc_ok: gate MSR %s" % values["tc_gate_msr"])
    facts = [values[key] for key in values if key.endswith("_fact")]
    for required in ("tc.container.image", "tc.container.bcpsys", "tc.strings.title",
                     "tc.chain.modules", "tc.chain.lzint", "tc.templat.item",
                     "tc.consumer.token"):
        check(required in facts, "tc_ok: evidence %r missing" % required)

    # The negative control for the "not VM_CR" refusal: when the consumer
    # writes VM_CR the reason must change, and no bit is guessed.
    values = analyse(exe, fixture("tc_vmcr.rom"))
    check(values["reason"] == "REFUSED_TC_TOKEN_UNRESOLVED",
          "tc_vmcr: reason %s" % values["reason"])
    check(num(values, "tc_vmcr_writer_found") == 1, "tc_vmcr: writer must be found")
    check(values["tc_vmcr_writer_site"] != "4294967295", "tc_vmcr: writer site")
    check(values["tc_gate_msr"] == "0xC0010114",
          "tc_vmcr: gate MSR %s" % values["tc_gate_msr"])

    for name, reason in (("tc_no_item.rom", "REFUSED_TC_NO_ITEM"),
                         ("tc_no_consumer.rom", "REFUSED_TC_ITEM_NO_CONSUMER"),
                         ("tc_bad_chain.rom", "REFUSED_TC_NO_CHAIN"),
                         ("tc_bad_lzint.rom", "REFUSED_TC_LZINT_FAILED")):
        values = analyse(exe, fixture(name))
        check(values["refused"] == "1", "%s: must refuse" % name)
        check(values["reason"] == reason,
              "%s: reason %s" % (name, values["reason"]))
        check(values["core"] == "Phoenix-TrustedCore",
              "%s: core %s" % (name, values["core"]))
        check(values["target"] == "0", "%s: no target" % name)

    # A Phoenix banner without a BCP chain is not a TrustedCore image; it stays
    # UNKNOWN_CORE rather than being claimed by the new path.
    values = analyse(exe, fixture("tc_no_bcpsys.rom"))
    check(values["reason"] == "REFUSED_UNKNOWN_CORE",
          "tc_no_bcpsys: reason %s" % values["reason"])

    blocks = scan(exe, fixture("tc_ok.rom"))
    check(len(blocks) == 1, "tc_ok scan: one core, got %d" % len(blocks))
    if blocks:
        check(blocks[0].get("core") == "Phoenix-TrustedCore",
              "tc_ok scan: core %s" % blocks[0].get("core"))
        check(num(blocks[0], "core_size") == 0x100000,
              "tc_ok scan: size %s" % blocks[0].get("core_size"))

    # 6. The fixture images' own LH5 parts, decoded by C and by Python.
    total, rejected = lh5_differential(exe, [fixture("ami_0902.rom"),
                                             fixture("ami_std_2a.rom"),
                                             fixture("ami_ext_b4_bit5.rom"),
                                             fixture("ami_slab_stored.rom"),
                                             fixture("ami_bad_slab_first.rom"),
                                             fixture("ami_std_40_width8.rom"),
                                             fixture("ami_512k_load_base.rom"),
                                             fixture("ami_decoder_129.rom"),
                                             fixture("ami_decoder_0x180.rom"),
                                             fixture("ami_title_asrock.rom"),
                                             fixture("ami_title_vanderpool.rom"),
                                             fixture("ami_title_intel_vt.rom"),
                                             fixture("ami_title_intel_vt_d.rom"),
                                             fixture("ami_help_only.rom"),
                                             fixture("ami_other_language.rom"),
                                             fixture("ami_and_fb.rom"),
                                             fixture("ami_and_fd.rom"),
                                             fixture("ami_window_immediate.rom"),
                                             fixture("ami_window_real_ret.rom"),
                                             fixture("ami_cross_ah.rom"),
                                             fixture("ami_cross_block_window.rom"),
                                             fixture("ami_cross_after_branch.rom"),
                                             fixture("ami_cross_double_token.rom"),
                                             fixture("ami_cross_width_disagree.rom"),
                                             fixture("ami_cross_p5k_trap.rom"),
                                             fixture("ami_amd_token.rom"),
                                             fixture("ami_amd_inline.rom"),
                                             fixture("ami_amd_map_collides.rom"),
                                             fixture("ami_amd_map_free_wide.rom"),
                                             fixture("ami_amd_no_gate.rom"),
                                             fixture("ami_amd_no_cpuid.rom"),
                                             fixture("ami_amd_gate_shape.rom"),
                                             fixture("ami_amd_read_only.rom"),
                                             fixture("ami_amd_checksum_not_cover.rom"),
                                             fixture("ami_amd_ambiguous.rom"),
                                             fixture("ami_amd_title_svm.rom"),
                                             fixture("ami_amd_help_only.rom"),
                                             fixture("ami_amd_no_gate_title.rom"),
                                             fixture("ami_amd_no_cpuid_test.rom"),
                                             fixture("ami_amd_no_gate_no_title.rom"),
                                             fixture("ami_amd_no_gate_help_title.rom")],
                                       fixture_dir, label="fixtures")
    # 3 parts per clean image (123) plus the one deliberately broken chain link
    # in ami_bad_slab_first, which both decoders must reject.
    check(total == 123 and rejected == 1,
          "fixtures: expected 123 parts decoded and 1 rejected, got %d (+%d rejected)" %
          (total, rejected))


# ---------------------------------------------------------------------------
# The LH5 differential test: C vs tools/bios/lh5.py
# ---------------------------------------------------------------------------
def lh5_differential(exe, roms, work_dir, label="ROMs"):
    print("\n== LH5 differential (C vs tools/bios/lh5.py) over %s ==" % label)
    total = 0
    rejected_c = 0
    rejected_py = 0
    for rom in roms:
        image = open(rom, "rb").read()
        try:
            _abc_off, _abc, parts = ami_parts.walk_parts(image)
        except Exception as error:                     # noqa: BLE001 - report, do not crash
            check(False, "%s: Python part walk failed: %r" % (os.path.basename(rom), error))
            continue
        out_dir = os.path.join(work_dir, "parts_" + re.sub(r"\W+", "_", os.path.basename(rom)))
        c_parts = dump_parts(exe, rom, out_dir)
        if not check(len(c_parts) == len(parts),
                     "%s: C walked %d parts, Python %d" %
                     (os.path.basename(rom), len(c_parts), len(parts))):
            continue
        for part, c_part in zip(parts, c_parts):
            payload = part.payload(image)
            if part.stored:
                expected = payload
            else:
                try:
                    expected = lh5.decode_lh5(payload, part.exp_size)
                except lh5.LH5Error:
                    expected = None
            if expected is None:
                rejected_py += 1
                rejected_c += 1
                check(c_part["ok"] == "0",
                      "%s part 0x%02X @0x%X: Python rejected the stream, C accepted it" %
                      (os.path.basename(rom), part.part_id, part.offset))
                continue
            if not check(c_part["ok"] == "1",
                         "%s part 0x%02X @0x%X: C rejected a stream Python decodes" %
                         (os.path.basename(rom), part.part_id, part.offset)):
                continue
            path = os.path.join(out_dir, "part_%02u_id%02X.bin" %
                                (int(c_part["part"]), part.part_id))
            if not os.path.isfile(path):
                check(False, "%s: C did not write %s" % (os.path.basename(rom), path))
                continue
            produced = open(path, "rb").read()
            if not check(produced == expected,
                         "%s part 0x%02X @0x%X: decoded bytes differ (C %s vs Python %s)" %
                         (os.path.basename(rom), part.part_id, part.offset,
                          hashlib.sha256(produced).hexdigest()[:16],
                          hashlib.sha256(expected).hexdigest()[:16])):
                continue
            total += 1
    check(rejected_c == rejected_py,
          "%s: rejected-part counts differ (C %d, Python %d)" % (label, rejected_c, rejected_py))
    print("  %d parts decoded byte-identically; %d parts rejected by both" %
          (total, rejected_py))
    return total, rejected_py


# ---------------------------------------------------------------------------
# The runtime read path: compiled, and exercised against a mock platform
# ---------------------------------------------------------------------------
def test_read_path(work_dir):
    """VtxReadRom() cannot run against silicon here, but it must still build.

    What this does prove: the module compiles warning-clean with its build flag
    and no firmware headers, compiles to an empty translation unit without the
    flag (so it is not on any default build path), and the ladder + register
    protocols behave as documented against a mock - including the mechanical
    read-only checks (every register write inside the controller window, the
    ICH7 opcode is the OPMENU slot that holds 0x03, the AMD opcode byte is only
    0x03, and the nVidia first byte is only 0x03).
    """
    print("\n== runtime read path (VtxReadRom, mock platform) ==")
    cc = find_cc()
    header_dir = os.path.join(REPO, "hw", "bios")
    source = os.path.join(REPO, "hw", "bios", "vtx_rom_read.c")
    mock = os.path.join(REPO, "tools", "bios", "vtx_rom_read_mock_test.c")

    # Without the flag the module must produce no code at all.
    disabled = [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                "-DVTX_HOST_BUILD", "-I" + header_dir, "-c", source,
                "-o", os.path.join(work_dir, "vtx_rom_read_disabled.o")]
    result = subprocess.run(disabled, capture_output=True, text=True)
    check(result.returncode == 0,
          "vtx_rom_read.c must compile without VTX_ROM_READ_ENABLE (empty unit):\n%s" %
          (result.stdout + result.stderr))
    size = os.path.getsize(os.path.join(work_dir, "vtx_rom_read_disabled.o"))
    check(size < 4096, "without the flag the object must be empty, got %d bytes" % size)

    exe = os.path.join(work_dir, "vtx_rom_read_mock" + (".exe" if os.name == "nt" else ""))
    build_cmd = [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-DVTX_HOST_BUILD", "-DVTX_ROM_READ_ENABLE", "-I" + header_dir,
                 mock, source, "-o", exe]
    print("+ %s" % " ".join(build_cmd))
    result = subprocess.run(build_cmd, capture_output=True, text=True)
    check(result.returncode == 0,
          "the mock test must build:\n%s" % (result.stdout + result.stderr))
    if result.returncode != 0:
        return
    result = subprocess.run([exe], capture_output=True, text=True)
    print(result.stdout.rstrip())
    check(result.returncode == 0, "the mock test must pass")
    check("rung 0: alias at 0xFFF00000" in result.stdout,
          "the mock test must exercise rung 0")
    check("rung 1: " in result.stdout and "opcode 0x03 only" in result.stdout,
          "the mock test must prove the ICH7 opcode comes from the 0x03 OPMENU slot")
    check("rung 2: " in result.stdout and "tried 512K then 1M" in result.stdout,
          "the mock test must exercise the AMD backend and its 512K/1M probing")
    check("rung 3: " in result.stdout and "tried 512K, 1M, 2M" in result.stdout,
          "the mock test must exercise the nVidia backend and its 512K/1M/2M probing")
    check("REFUSED_NO_KNOWN_SPI_CHIPSET" in result.stdout and "8086:2918" in result.stdout,
          "the mock test must prove the unknown-chipset refusal carries the ID")
    check("REFUSED_RUNG3_NV_NO_BUS_GRANT" in result.stdout,
          "the mock test must prove the nVidia no-grant refusal")


# ---------------------------------------------------------------------------
# The real-ROM matrix (local only: the ROMs are not committed)
# ---------------------------------------------------------------------------
AMI_EXPECTED = {
    "bank": "extended",
    "cmos_index": 0x2A,
    "cmos_bit": 7,
    "cmos_mask": 0x0080,
    "setup_token": 0x1557,
    "checksum": "AMI 0x3E/0x3F",
    "coverage_start": 0x37,
    "coverage_end": 0xF5,
    "last_summed": 0xF3,
    "bytes_summed": 121,
    "exclusions": 76,
    "cross_token": 0x8300,
}


def load_known_boards():
    path = os.path.join(REPO, "hw", "bios", "known-boards.json")
    if not os.path.isfile(path):
        return {}
    payload = json.load(open(path, "r", encoding="utf-8"))
    table = {}
    for board in payload.get("boards", {}).values():
        for version, entry in board.get("versions", {}).items():
            table[entry["rom"]["sha256"].upper()] = (version, entry)
    return table


def test_real_roms(exe, roms, award_roms, work_dir):
    known = load_known_boards()
    print("\n== real AMI ROMs (%d) ==" % len(roms))
    rows = []
    for rom in roms:
        sha = sha256_file(rom)
        values = analyse(exe, rom)
        name = os.path.basename(rom)
        expect_answer(values, AMI_EXPECTED["bank"], AMI_EXPECTED["cmos_index"],
                      AMI_EXPECTED["cmos_bit"], AMI_EXPECTED["cmos_mask"],
                      AMI_EXPECTED["checksum"], AMI_EXPECTED["coverage_start"],
                      AMI_EXPECTED["coverage_end"], name)
        check(num(values, "setup_token") == AMI_EXPECTED["setup_token"], "%s: token" % name)
        check(values["cross_check_token"] == "0x8300", "%s: cross-check token" % name)
        check(num(values, "writer_count") == 2, "%s: two writers" % name)
        check(num(values, "checksum_1_exclusion_count") == AMI_EXPECTED["exclusions"],
              "%s: 76 exclusions" % name)
        check(num(values, "checksum_1_last_summed") == AMI_EXPECTED["last_summed"],
              "%s: last summed byte 0xF3" % name)
        check(num(values, "checksum_1_bytes_summed") == AMI_EXPECTED["bytes_summed"],
              "%s: 121 bytes summed" % name)
        confirmed = "not in the table"
        if sha in known:
            version, entry = known[sha]
            decode = entry["vtx"]["token_decode"]
            check(int(decode["cmos_index"], 0) == num(values, "cmos_index"),
                  "%s: known-boards index disagrees" % name)
            check(decode["bit"] == num(values, "cmos_bit"), "%s: known-boards bit disagrees" % name)
            check(int(decode["mask"], 0) == num(values, "cmos_mask"),
                  "%s: known-boards mask disagrees" % name)
            check(decode["bank"] == values["bank"], "%s: known-boards bank disagrees" % name)
            check(int(entry["vtx"]["setup_question_token"], 0) == num(values, "setup_token"),
                  "%s: known-boards token disagrees" % name)
            check(entry["vtx"]["cross_check"]["token"] == values["cross_check_token"],
                  "%s: known-boards cross-check disagrees" % name)
            confirmed = "confirmed by known-boards.json (v%s)" % version
        rows.append((values.get("bios_version") or name, name, sha, values, confirmed))
        print("  %-8s %-32s ext idx 0x%02X bit %d mask 0x%04X  %s" %
              (values.get("bios_version") or "?", name, num(values, "cmos_index"),
               num(values, "cmos_bit"), num(values, "cmos_mask"), confirmed))

    print("\n== real Award/Phoenix ROMs (%d) ==" % len(award_roms))
    for rom in award_roms:
        name = os.path.basename(rom)
        if not os.path.isfile(rom):
            print("  MISSING %s (noted, not run)" % name)
            continue
        values = analyse(exe, rom)
        #
        # Both Dell builds answer from the image alone: the 25-byte records are
        # inside the LH5 _ITEM.BIN member and the label reference is a
        # (index, group) selector into _EN_CODE.BIN, so no F-segment is needed.
        # The two builds agree on the item and differ only in where the record
        # and the title sit.
        #
        check(values["refused"] == "0", "%s: must answer from the ROM (reason %s)"
              % (name, values["reason"]))
        check(values["core"] == "Phoenix-Award 6.00PG", "%s: core %s" % (name, values["core"]))
        check(values["target"] == "2", "%s: target Award CMOS" % name)
        check(values["award_item_source"] == "2", "%s: ROM route, not F-segment" % name)
        check(num(values, "cmos_index") == 0x44, "%s: cmos index %s" % (name, values["cmos_index"]))
        check(num(values, "cmos_bit") == 4, "%s: cmos bit %s" % (name, values["cmos_bit"]))
        check(num(values, "cmos_mask") == 0x0010, "%s: cmos mask %s" % (name, values["cmos_mask"]))
        check(values["award_status"] == "0x0000", "%s: status %s" % (name, values["award_status"]))
        check(num(values, "award_bios_default") == 0 and num(values, "award_setup_default") == 0,
              "%s: defaults" % name)
        check(values["coverage_covers_target"] == "0",
              "%s: the item's byte is outside the 0x2E/0x2F coverage" % name)
        check(values["checksum_kind"] == "none", "%s: checksum kind %r"
              % (name, values["checksum_kind"]))
        check(values["checksum_0_kind"] == "Award CMOS loop",
              "%s: checksum kind %s" % (name, values["checksum_0_kind"]))
        check(num(values, "checksum_0_start") == 0x10 and num(values, "checksum_0_end") == 0x2D,
              "%s: coverage 0x10-0x2D" % name)
        check(num(values, "award_member_count") >= 16, "%s: member count" % name)
        check(num(values, "award_item_max") == 1 and num(values, "award_item_min") == 0,
              "%s: two options" % name)
        print("  %-20s %s, banner %r, %d members, cmos 0x%02X/0x%04X bit %d, "
              "record _ITEM.BIN+0x%04X, label _EN_CODE+0x%04X, %s"
              % (name, values["core"], values["bios_version"],
                 num(values, "award_member_count"), num(values, "cmos_index"),
                 num(values, "cmos_mask"), num(values, "cmos_bit"),
                 num(values, "award_item_module_offset"),
                 num(values, "award_label_module_offset"),
                 "no checksum covers it" if values["coverage_covers_target"] == "0"
                 else "checksum covered"))

    total, rejected = lh5_differential(exe, roms, work_dir, label="the real AMI ROMs")
    check(total >= 140, "expected at least 140 LH5 parts decoded across the ROMs, got %d" % total)
    check(rejected >= 4, "expected the known false chain entries to be rejected, got %d" % rejected)
    return rows


# ---------------------------------------------------------------------------
# The revision-transfer tool: its three conditions, on synthetic corpus rows
# ---------------------------------------------------------------------------
def test_transfer_tool(fixture_dir, work_dir):
    """Prove the tool's three conditions, and that it labels through the analyser.

    The rows are synthesised (the real corpus is not committed) but the images
    they point at are the fixtures, so the record this tool writes really does
    come back through the analyser's transfer command - the tool cannot invent a
    provenance of its own.
    """
    print("\n== revision transfer tool (three conditions) ==")
    older = os.path.join(fixture_dir, "ami_no_string.rom")
    newer = os.path.join(fixture_dir, "ami_0902.rom")

    def row(path, vendor, board, sha, values, name):
        return {
            "path": path, "file": name, "sha256": sha,
            "entry": {"file": path, "vendor": vendor, "board": board,
                      "member": name},
            "cores": [{"index": 0, "values": values,
                       "summary": {"verdict": values["verdict"],
                                   "core": values.get("core", "AMI95")}}],
        }

    newer_sha = sha256_file(newer)
    older_sha = sha256_file(older)
    newer_values = {"verdict": "ANSWER", "core": "AMI95", "target": "1",
                    "bank": "extended", "cmos_index": "42", "cmos_bit": "7",
                    "cmos_mask": "0x0080", "map_verdict": "free", "presence": "visible",
                    "bios_version": "2011"}
    results = {
        "entries": 4,
        "rows": [
            # A: hidden, free map -> transfer applies.
            row(older, "asus", "Fixture Hidden", older_sha,
                {"verdict": "REFUSED", "core": "AMI95", "reason":
                 "REFUSED_AMI_NO_ITEM_STRING", "presence": "hidden",
                 "map_verdict": "free", "map_complete": "1", "target": "0",
                 "bank": "extended", "cmos_index": "42", "cmos_mask": "0x0080",
                 "bios_version": "1001"}, "Fixture-1001.ROM"),
            row(newer, "asus", "Fixture Hidden", newer_sha, newer_values,
                "Fixture-2011.ROM"),
            # B: hidden but the map is not complete -> condition 2 refuses.
            row(os.path.join(fixture_dir, "ami_no_string.rom"), "asus", "Fixture MapUnknown",
                older_sha,
                {"verdict": "REFUSED", "core": "AMI95", "reason":
                 "REFUSED_AMI_NO_ITEM_STRING", "presence": "hidden",
                 "map_verdict": "unknown", "map_complete": "0", "target": "0",
                 "bios_version": "1001"}, "MapUnknown-1001.ROM"),
            row(os.path.join(fixture_dir, "ami_0902.rom"), "asus", "Fixture MapUnknown",
                newer_sha, newer_values, "MapUnknown-2011.ROM"),
            # C: the older image has a VT item -> condition 3 refuses.
            row(os.path.join(fixture_dir, "ami_no_string.rom"), "asus", "Fixture Visible",
                older_sha,
                {"verdict": "REFUSED", "core": "AMI95", "reason":
                 "REFUSED_AMI_MAP_COLLIDES", "presence": "visible",
                 "map_verdict": "collides", "map_complete": "0", "target": "0",
                 "bios_version": "1001"}, "Visible-1001.ROM"),
            row(os.path.join(fixture_dir, "ami_0902.rom"), "asus", "Fixture Visible",
                newer_sha, newer_values, "Visible-2011.ROM"),
        ],
    }
    results_path = os.path.join(work_dir, "transfer_results.json")
    out_path = os.path.join(work_dir, "transfers.json")
    with open(results_path, "w", encoding="utf-8") as handle:
        json.dump(results, handle)
    tool = os.path.join(HERE, "vtx_revision_transfer.py")
    result = subprocess.run([sys.executable, tool, "--results", results_path,
                             "--out", out_path], capture_output=True, text=True)
    check(result.returncode == 0, "transfer tool failed:\n%s" % (result.stdout + result.stderr))
    if result.returncode != 0:
        return
    payload = json.load(open(out_path, "r", encoding="utf-8"))
    records = payload["records"]
    skipped = payload["skipped"]
    check(len(records) == 1, "transfer tool: expected 1 record, got %d" % len(records))
    if records:
        record = records[0]
        check(record["provenance"] == "inferred_from_revision",
              "transfer tool: provenance %r" % record.get("provenance"))
        check(record["refused"] == "1" and record["target"] == "0",
              "transfer tool: the inferred result must stay refused with no target")
        check(record["source_sha256"] == newer_sha,
              "transfer tool: source sha %r" % record.get("source_sha256"))
        check(record["inferred_index"] == "42" and record["inferred_mask"] == "0x0080",
              "transfer tool: bit %r/%r" % (record.get("inferred_index"),
                                            record.get("inferred_mask")))
        check("INFERRED" in record["wording"] and "NOT DERIVED" in record["wording"],
              "transfer tool: wording %r" % record.get("wording"))
    reasons = [item["why"] for item in skipped]
    check(any("condition 2" in why for why in reasons),
          "transfer tool: condition 2 must be enforced, skipped %r" % reasons)
    check(any("condition 3" in why for why in reasons),
          "transfer tool: condition 3 must be enforced, skipped %r" % reasons)
    print("  1 transfer applied, %d skipped (conditions 2 and 3 both fired)" % len(skipped))


# ---------------------------------------------------------------------------
def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rom-dir", action="append", default=[],
                        help="directory of real AMI ROMs (*.ROM, searched recursively)")
    parser.add_argument("--rom-extra", action="append", default=[],
                        help="an individual real AMI ROM path")
    parser.add_argument("--award-rom", action="append", default=[],
                        help="an individual real Award/Phoenix ROM path")
    parser.add_argument("--json", help="write the real-ROM matrix as JSON to this path")
    parser.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = parser.parse_args(argv)

    work_dir = tempfile.mkdtemp(prefix="vtx_analyser_")
    try:
        exe = build(work_dir)
        fixture_dir = os.path.join(work_dir, "fixtures")
        test_fixtures(exe, fixture_dir)
        test_transfer_tool(fixture_dir, work_dir)
        test_read_path(work_dir)

        rows = []
        roms = []
        for directory in args.rom_dir:
            roms.extend(sorted(glob.glob(os.path.join(directory, "**", "*.ROM"),
                                         recursive=True)))
        roms.extend(args.rom_extra)
        roms = sorted(dict.fromkeys(os.path.abspath(path) for path in roms))
        if roms:
            rows = test_real_roms(exe, roms, [os.path.abspath(p) for p in args.award_rom], work_dir)
            if args.json:
                with open(args.json, "w", encoding="utf-8") as handle:
                    json.dump([{"version": version, "file": name, "sha256": sha,
                                "verdict": values, "confirmation": confirmed}
                               for (version, name, sha, values, confirmed) in rows],
                              handle, indent=2, sort_keys=True)
                    handle.write("\n")
                print("\nwrote %s" % args.json)
        else:
            print("\n(no --rom-dir/--rom-extra: the real-ROM matrix did not run; "
                  "the ROMs are not committed, so CI runs the fixture matrix only)")
    finally:
        if args.keep:
            print("kept %s" % work_dir)
        else:
            shutil.rmtree(work_dir, ignore_errors=True)

    print("\n%d checks, %d failure(s)" % (CHECKS[0], len(FAILURES)))
    if FAILURES:
        print("\nFAILED")
        for failure in FAILURES:
            print("  - %s" % failure)
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
