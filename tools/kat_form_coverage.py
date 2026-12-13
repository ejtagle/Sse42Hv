#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
"""Structural form-coverage check for the instruction emulator.

The boot KAT can only test the vectors it contains.  Three defects found by
the v61 audit were of exactly that shape: MOVBE's 16/64-bit forms, RDRAND/
RDSEED's 16/64-bit destinations and the AES/PCLMULQDQ m128 forms were
implemented, reachable and untested.  EmulatorKATForms.h now lists every
(instruction, operand form) with the KAT label that must execute it, and
EmulatorKAT.c's KatFormCoverage() fails the boot battery if any of those
labels did not pass.

This checker is the build-time half.  It enforces:

  1. Every parser target exists and is unambiguous; the tool refuses instead
     of guessing (a silent skip is how the gaps survived).

  2. Every handler EmulateOne() dispatches is a known emulated-instruction
     family, and every opcode literal each handler matches is the expected
     one.  A new instruction - or a new opcode in an existing handler - fails
     here until it is added to EXPECTED_FORMS (and therefore needs a vector).

  3. Every form in EXPECTED_FORMS decodes from the manifest's instruction
     bytes exactly once, and every manifest row decodes to one of them.  That
     is the audit's form list: MOVBE 16/32/64 load+store, RDRAND/RDSEED
     16/32/64, CRC32 8/16/32/64 register+memory with the REX.W destination,
     AES-NI register+m128 plus the alignment fault, PCLMULQDQ register+m128,
     the six SSE4.x opcodes implemented outside the table with both operand
     classes, PCMPxSTRx memory forms, and the XSAVE family.

  4. Every manifest KAT label is a KAT_PASS site inside a function the
     EmulatorKAT() runner actually calls.  A vector that is defined but not
     registered is a silent green (the registration audit's own defect class).

  5. The generated SSE4.1 table covers every opcode in mSse41Table[] with the
     operand classes the opcode has, and no opcode it does not implement.
     The POPCNT encoding table covers the 16/32/64 register and memory forms.

What it does NOT prove: that a vector's expected values are right (the KATs
pin those to hardware/FIPS-197/Bochs oracles), or that every future *width
branch* inside an existing handler gets a vector.  For the latter, HANDLERS
below records the width selectors each handler must contain; adding a form
still requires editing EXPECTED_FORMS, which this tool makes the single list
of record.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(name):
    # The emulator sources live in hw/emu/ since the 2026-12-12 reorganisation;
    # the root fallback keeps this checker usable on an older checkout.
    for base in (ROOT / "hw" / "emu", ROOT):
        path = base / name
        if path.exists():
            return path.read_text(encoding="utf-8", errors="replace")
    print("FAIL: cannot read %s" % name)
    sys.exit(1)


KAT_C = read("EmulatorKAT.c")
KAT_DECL = read("EmulatorKAT.h")
KAT_H = read("EmulatorKATForms.h")
EMULATOR_C = read("Emulator.c")
EMULATOR_CRYPTO = read("EmulatorCrypto.c")
XSAVE_C = read("Xsave.c")
SSE41_KAT_H = read("EmulatorKATSse41.h")
POPCNT_KAT_H = read("EmulatorKATPopcnt.h")

problems = []


def problem(msg):
    problems.append(msg)


# ---------------------------------------------------------------------------
# Instruction encoding decoder (the subset the emulator's decoder documents).
# ---------------------------------------------------------------------------
LEGACY = {0x66, 0xF2, 0xF3, 0x67, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65}


def decode(insn):
    b = list(insn)
    i = 0
    rex = 0
    has66 = False
    has67 = False
    while i < len(b) and b[i] in LEGACY:
        if b[i] == 0x66:
            has66 = True
        if b[i] == 0x67:
            has67 = True
        i += 1
    if i < len(b) and 0x40 <= b[i] <= 0x4F:
        rex = b[i]
        i += 1
    if i + 1 >= len(b) or b[i] != 0x0F:
        return None
    i += 1
    if b[i] == 0x38:
        mp = 3
        i += 1
    elif b[i] == 0x3A:
        mp = 4
        i += 1
    else:
        mp = 2
    if i >= len(b):
        return None
    opcode = b[i]
    i += 1
    if i >= len(b):
        return None
    modrm = b[i]
    mod = (modrm >> 6) & 3
    reg = ((modrm >> 3) & 7) | (8 if rex & 0x04 else 0)
    rm = (modrm & 7) | (8 if rex & 0x01 else 0)
    return {
        "map": mp,
        "opcode": opcode,
        "mod": "reg" if mod == 3 else "mem",
        "raw_mod": mod,
        "reg": reg,
        "rm": rm,
        "rexw": 1 if rex & 0x08 else 0,
        "rexr": 1 if rex & 0x04 else 0,
        "rexb": 1 if rex & 0x01 else 0,
        "has66": 1 if has66 else 0,
        "has67": 1 if has67 else 0,
        "modrm": modrm,
        "bytes": b,
    }


def require(cond, msg):
    if not cond:
        problem(msg)
    return cond


# ---------------------------------------------------------------------------
# 1) The manifest.
# ---------------------------------------------------------------------------
form_block = re.search(r"mKatForms\[\]\s*=\s*\{(.*?)\n\};", KAT_H, re.S)
if not form_block:
    print("FAIL: mKatForms[] not found in EmulatorKATForms.h")
    sys.exit(1)

rows = []
for m in re.finditer(
        r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\}',
        form_block.group(1)):
    rows.append({
        "instruction": m.group(1),
        "form": m.group(2),
        "kat": m.group(3),
        "array": m.group(4),
    })

declared = re.search(r"#define\s+EMULATOR_KAT_FORM_COUNT", KAT_H)
require(declared is not None, "EmulatorKATForms.h: EMULATOR_KAT_FORM_COUNT is gone")
if len(rows) < 20:
    print("FAIL: parsed only %d manifest rows - the row format changed" % len(rows))
    sys.exit(1)

# The arrays the rows reference (declared in both EmulatorKAT.h and .c).
arrays = {}
for m in re.finditer(
        r"mKatInsn_(\w+)\[\]\s*=\s*\{([^}]*)\}\s*;", KAT_C + "\n" + KAT_DECL):
    arrays[m.group(1)] = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]+)", m.group(2))]

missing_arrays = sorted({r["array"] for r in rows} - set(arrays))
if missing_arrays:
    problem("manifest references missing instruction arrays: %s"
            % ", ".join("mKatInsn_" + a for a in missing_arrays))

# ---------------------------------------------------------------------------
# 2) KAT definition / registration / label audit (mirrors kat_registration.py).
# ---------------------------------------------------------------------------
DEF = re.compile(r"^STATIC\s+VOID\s+(Kat\w+)\s*\(", re.M)
CALL = re.compile(r"^\s+(Kat\w+)\s*\(\s*\)\s*;", re.M)
PASS = re.compile(r"\bKAT_(?:PASS|FAIL)\s*\(\s*(\w+)")


def body_of(text, start):
    i = text.index("{", start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    raise ValueError("unbalanced braces")


defs = [(m.group(1), m.end()) for m in DEF.finditer(KAT_C)]
entry = re.search(r"EFI_STATUS\s+EmulatorKAT\s*\(", KAT_C)
if not entry:
    print("FAIL: EmulatorKAT() not found")
    sys.exit(1)
summary = KAT_C.index("[KAT] === Summary")
runner = KAT_C[entry.start():summary]
registered = set(CALL.findall(runner))

pass_owner = {}
labels_by_func = {}
for name, pos in defs:
    body = body_of(KAT_C, pos)
    labels = set(PASS.findall(body)) - {"name"}
    labels_by_func[name] = labels
    for label in labels:
        pass_owner.setdefault(label, set()).add(name)

# Manifest KAT labels must be PASS sites inside registered functions.
composite = set(re.findall(r'"([^"]+)"', re.search(
    r"#define\s+KAT_FORM_COMPOSITE_LABELS\s+(.+)", KAT_H).group(1)))
seen = {}
for row in rows:
    label = row["kat"]
    require(label in pass_owner,
            "manifest row %s %s: KAT label %s has no KAT_PASS site"
            % (row["instruction"], row["form"], label))
    if label in pass_owner:
        owners = pass_owner[label]
        require(any(o in registered for o in owners),
                "manifest row %s %s: KAT function for %s is never called by EmulatorKAT()"
                % (row["instruction"], row["form"], label))
    seen.setdefault(label, set()).add(row["instruction"])

for label, instrs in seen.items():
    if len(instrs) > 1 and label not in composite:
        problem("KAT label %s covers forms of %s but is not a declared composite label"
                % (label, ", ".join(sorted(instrs))))

# ---------------------------------------------------------------------------
# 3) The audited form list, decoded from the manifest's own instruction bytes.
# ---------------------------------------------------------------------------
# (instruction, map, opcode, mod class, rexw, has66, reg-or-None)
EXPECTED_FORMS = []
for op, direction in ((0xF0, "load"), (0xF1, "store")):
    for width, rexw, has66 in (("16", 0, 1), ("32", 0, 0), ("64", 1, 0)):
        EXPECTED_FORMS.append(("MOVBE", 3, op, "mem", rexw, has66, None))
for reg, mnemonic in ((6, "RDRAND"), (7, "RDSEED")):
    for rexw, has66 in ((0, 0), (0, 1), (1, 0)):
        EXPECTED_FORMS.append((mnemonic, 2, 0xC7, "reg", rexw, has66, reg))
    # Mod!=3 is unassigned: #UD (Haswell fault probe + SDM Vol. 2B).
    EXPECTED_FORMS.append((mnemonic, 2, 0xC7, "mem", 0, 0, reg))
# CRC32: r/m8 (F0) and r/m16|32|64 (F1), register and memory, REX.W destination.
EXPECTED_FORMS += [
    ("CRC32", 3, 0xF0, "reg", 0, 0, None),
    ("CRC32", 3, 0xF0, "mem", 0, 0, None),
    ("CRC32", 3, 0xF0, "reg", 1, 0, None),
    ("CRC32", 3, 0xF0, "mem", 1, 0, None),
    ("CRC32", 3, 0xF1, "reg", 0, 0, None),
    ("CRC32", 3, 0xF1, "mem", 0, 0, None),
    ("CRC32", 3, 0xF1, "reg", 0, 1, None),
    ("CRC32", 3, 0xF1, "mem", 0, 1, None),
    ("CRC32", 3, 0xF1, "reg", 1, 0, None),
    ("CRC32", 3, 0xF1, "mem", 1, 0, None),
]
for mnemonic, mp, op in (("AESENC", 3, 0xDC), ("AESENCLAST", 3, 0xDD),
                         ("AESDEC", 3, 0xDE), ("AESDECLAST", 3, 0xDF),
                         ("AESIMC", 3, 0xDB), ("AESKEYGENASSIST", 4, 0xDF),
                         ("PCLMULQDQ", 4, 0x44)):
    EXPECTED_FORMS.append((mnemonic, mp, op, "reg", 0, 1, None))
    EXPECTED_FORMS.append((mnemonic, mp, op, "mem", 0, 1, None))
for mnemonic, mp, op in (("PCMPEQQ", 3, 0x29), ("PCMPGTQ", 3, 0x37),
                         ("PTEST", 3, 0x17), ("PMULLD", 3, 0x40)):
    EXPECTED_FORMS.append((mnemonic, mp, op, "reg", 0, 1, None))
    EXPECTED_FORMS.append((mnemonic, mp, op, "mem", 0, 1, None))
EXPECTED_FORMS.append(("PBLENDW", 4, 0x0E, "reg", 0, 1, None))
EXPECTED_FORMS.append(("PBLENDW", 4, 0x0E, "mem", 0, 1, None))
for op, m32, m64 in ((0x22, "PINSRD", "PINSRQ"), (0x16, "PEXTRD", "PEXTRQ")):
    for mod in ("reg", "mem"):
        EXPECTED_FORMS.append((m32, 4, op, mod, 0, 1, None))
        EXPECTED_FORMS.append((m64, 4, op, mod, 1, 1, None))
EXPECTED_FORMS += [
    ("PCMPISTRI", 4, 0x63, "reg", 0, 1, None),
    ("PCMPISTRI", 4, 0x63, "mem", 0, 1, None),
    ("PCMPISTRM", 4, 0x62, "mem", 0, 1, None),
    ("PCMPESTRI", 4, 0x61, "mem", 0, 1, None),
    ("PCMPESTRM", 4, 0x60, "mem", 0, 1, None),
    ("XSAVE", 2, 0xAE, "mem", 0, 0, 4),
    ("XSAVE", 2, 0xAE, "mem", 1, 0, 4),
    ("XSAVEOPT", 2, 0xAE, "mem", 0, 0, 6),
    ("XSAVEOPT", 2, 0xAE, "mem", 1, 0, 6),
    ("XRSTOR", 2, 0xAE, "mem", 0, 0, 5),
    ("XRSTOR", 2, 0xAE, "mem", 1, 0, 5),
    ("XGETBV", 2, 0x01, "reg", 0, 0, 2),
    ("XSETBV", 2, 0x01, "reg", 0, 0, 2),
    # Mod=3 encodings: 0F AE E0 is an unassigned #UD; E8/F0 are LFENCE/MFENCE.
    ("XSAVE", 2, 0xAE, "reg", 0, 0, 4),
    ("XRSTOR", 2, 0xAE, "reg", 0, 0, 5),
    ("XSAVEOPT", 2, 0xAE, "reg", 0, 0, 6),
    # The same three with REX.W: REX.W does not assign the unassigned encoding
    # and does not turn the fences into XRSTOR/XSAVEOPT (Haswell fault probe).
    ("XSAVE", 2, 0xAE, "reg", 1, 0, 4),
    ("XRSTOR", 2, 0xAE, "reg", 1, 0, 5),
    ("XSAVEOPT", 2, 0xAE, "reg", 1, 0, 6),
]
EXPECTED_SET = set(EXPECTED_FORMS)

#
# V62 adds three encoding dimensions the v61 key does not model.  Each is
# audited by its own expected set or coverage rule so the v61 key stays
# stable:
#
#   * 16-bit CS:  no REX, operand size 16 by default and 32 with 66.
#   * 67 address-size:  the byte must really carry 0x67.
#   * REX.R / REX.B:  the byte must really carry that REX bit and extend the
#     named ModR/M field to a register >= 8.
#
CS16_FORMS = {
    ("MOVBE", 3, 0xF0, "mem", 16), ("MOVBE", 3, 0xF1, "mem", 16),
    ("MOVBE", 3, 0xF0, "mem", 32), ("MOVBE", 3, 0xF1, "mem", 32),
}
ADDR67_FORMS = {
    ("MOVBE", 3, 0xF0, "mem", 0, 1), ("MOVBE", 3, 0xF0, "mem", 1, 0),
    ("MOVBE", 3, 0xF1, "mem", 0, 1), ("MOVBE", 3, 0xF1, "mem", 1, 0),
    ("CRC32", 3, 0xF0, "mem", 1, 0), ("CRC32", 3, 0xF1, "mem", 1, 0),
    ("AESENC", 3, 0xDC, "mem", 0, 1), ("PCLMULQDQ", 4, 0x44, "mem", 0, 1),
    ("PCMPGTQ", 3, 0x37, "mem", 0, 1),
    ("PINSRQ", 4, 0x22, "mem", 1, 1), ("PEXTRQ", 4, 0x16, "mem", 1, 1),
    ("PCMPISTRI", 4, 0x63, "mem", 0, 1),
}
HIGH_REG_INSTRUCTIONS = {
    "MOVBE", "CRC32", "RDRAND", "RDSEED",
    "AESENC", "AESENCLAST", "AESDEC", "AESDECLAST", "AESIMC",
    "AESKEYGENASSIST", "PCLMULQDQ",
    "PCMPEQQ", "PCMPGTQ", "PTEST", "PMULLD", "PBLENDW",
    "PINSRD", "PINSRQ", "PEXTRD", "PEXTRQ",
    "PCMPISTRI", "PCMPISTRM", "PCMPESTRI", "PCMPESTRM",
    "XSAVE", "XSAVEOPT", "XRSTOR",
}

# Decode the manifest rows.  "unaligned" rows are the #GP checks: they are
# memory forms with a disp8 ([rbx+1]) and are checked separately.
actual = {}
align_rows = []
cs16_seen = set()
addr67_seen = set()
high_seen = set()
for row in rows:
    if "unaligned" in row["form"]:
        align_rows.append(row)
        continue
    if row["array"] not in arrays:
        continue
    d = decode(arrays[row["array"]])
    if d is None:
        problem("manifest row %s %s: %s does not decode as an x86 instruction"
                % (row["instruction"], row["form"], row["array"]))
        continue

    if "16-bit CS" in row["form"]:
        if d["rexw"]:
            problem("manifest row %s %s: REX.W cannot appear in a 16-bit CS"
                    % (row["instruction"], row["form"]))
        # 16-bit default operand size; 66 toggles it up to 32.
        opsize = 32 if d["has66"] else 16
        key = (row["instruction"], d["map"], d["opcode"], d["mod"], opsize)
        if key not in CS16_FORMS:
            problem("manifest row %s %s decodes to an unaudited 16-bit-CS "
                    "form %s" % (row["instruction"], row["form"], key))
        cs16_seen.add(key)
        continue

    if "67 address-size" in row["form"]:
        if not d["has67"]:
            problem("manifest row %s %s declares a 67 address but its bytes "
                    "do not carry 0x67" % (row["instruction"], row["form"]))
        addr67_seen.add((row["instruction"], d["map"], d["opcode"], d["mod"],
                         d["rexw"], d["has66"]))
        continue

    if "(REX.R" in row["form"] or "(REX.B" in row["form"]:
        want_r = "(REX.R" in row["form"]
        if want_r and not d["rexr"]:
            problem("manifest row %s %s declares REX.R but the byte has it clear"
                    % (row["instruction"], row["form"]))
        if not want_r and not d["rexb"]:
            problem("manifest row %s %s declares REX.B but the byte has it clear"
                    % (row["instruction"], row["form"]))
        idx = d["reg"] if want_r else d["rm"]
        if idx < 8:
            problem("manifest row %s %s declares a high register but its "
                    "ModR/M index is %d" % (row["instruction"], row["form"], idx))
        high_seen.add(row["instruction"])
        continue

    key = (row["instruction"], d["map"], d["opcode"], d["mod"],
           d["rexw"], d["has66"],
           d["reg"] if row["instruction"] in ("XSAVE", "XSAVEOPT", "XRSTOR",
                                              "RDRAND", "RDSEED", "XGETBV",
                                              "XSETBV") else None)
    if key in actual:
        problem("manifest rows for %s %s and %s decode to the same form"
                % (row["instruction"], row["form"], actual[key]))
    actual[key] = row["form"]
    if key not in EXPECTED_SET:
        problem("manifest row %s %s decodes to an unaudited form %s"
                % (row["instruction"], row["form"], key))

for key in sorted(EXPECTED_SET, key=str):
    if key not in actual:
        problem("audited form has no manifest row / vector: %s" % (key,))

for key in sorted(CS16_FORMS, key=str):
    if key not in cs16_seen:
        problem("16-bit-CS audited form has no manifest row: %s" % (key,))
missing67 = sorted(ADDR67_FORMS - addr67_seen, key=str)
if missing67:
    problem("67 address-size forms have no manifest row: %s" % (missing67,))
missing_high = sorted(HIGH_REG_INSTRUCTIONS - high_seen)
if missing_high:
    problem("instructions with no per-opcode REX.R/REX.B manifest row: %s"
            % (", ".join(missing_high)))

# Two alignment faults (AESENC and PCLMULQDQ Type-4, [rbx+1]).
require(len(align_rows) == 2,
        "expected exactly 2 unaligned-m128 (#GP) manifest rows, found %d"
        % len(align_rows))
for row in align_rows:
    if row["array"] in arrays:
        d = decode(arrays[row["array"]])
        if d is None or d["mod"] != "mem" or d["raw_mod"] != 1:
            problem("alignment row %s %s is not a disp8 memory operand"
                    % (row["instruction"], row["form"]))

# ---------------------------------------------------------------------------
# 4) Emulator dispatch scan: handlers and opcodes.
# ---------------------------------------------------------------------------
ONE = re.search(r"EFI_STATUS\s+EmulateOne\s*\((.*?)\n\}", EMULATOR_C, re.S)
require(ONE is not None, "EmulateOne() not found in Emulator.c")

called = re.findall(r"Status\s*=\s*(\w+)\s*\(In\)", ONE.group(1)) if ONE else []
EXPECTED_HANDLERS = [
    "EmuPopcnt", "EmuCrc32", "EmuPcmpeqq", "EmuPcmpgtq", "EmuPtest",
    "EmuPmulld", "EmuPblendw", "EmuSse41", "EmuPinsrd", "EmuPextrd",
    "EmuPcmpxstr", "EmuCryptoEmulate", "XsaveEmulate",
    "EmulatorCheckXmmGuards",
]
if sorted(called) != sorted(EXPECTED_HANDLERS):
    problem("EmulateOne() dispatches %s; expected %s"
            % (sorted(called), sorted(EXPECTED_HANDLERS)))


def func_body(text, name):
    m = re.search(r"\b" + re.escape(name) + r"\s*\(", text)
    if not m:
        return None
    return body_of(text, m.end() - 1)


def opcodes_of(text, name):
    body = func_body(text, name)
    if body is None:
        return None
    found = set()
    for m in re.finditer(r"Opcode\s*[!=]=\s*0x([0-9A-Fa-f]+)", body):
        found.add(int(m.group(1), 16))
    for m in re.finditer(r"case\s+0x([0-9A-Fa-f]+)\s*:", body):
        found.add(int(m.group(1), 16))
    return found


OPCODE_EXPECTATIONS = {
    "EmuPopcnt": (EMULATOR_C, {0xB8}),
    "EmuCrc32": (EMULATOR_C, {0xF0, 0xF1}),
    "EmuPcmpeqq": (EMULATOR_C, {0x29}),
    "EmuPcmpgtq": (EMULATOR_C, {0x37}),
    "EmuPtest": (EMULATOR_C, {0x17}),
    "EmuPmulld": (EMULATOR_C, {0x40}),
    "EmuPblendw": (EMULATOR_C, {0x0E}),
    "EmuPinsrd": (EMULATOR_C, {0x22}),
    "EmuPextrd": (EMULATOR_C, {0x16}),
    "EmuPcmpxstr": (EMULATOR_C, {0x60, 0x61, 0x62, 0x63}),
    "EmuAes": (EMULATOR_CRYPTO, {0xDB, 0xDC, 0xDD, 0xDE, 0xDF}),
    "EmuPclmulqdq": (EMULATOR_CRYPTO, {0x44}),
    "EmuRdrandRdseed": (EMULATOR_CRYPTO, {0xC7}),
    "EmuMovbe": (EMULATOR_CRYPTO, {0xF0, 0xF1}),
}
for name, (text, expected) in OPCODE_EXPECTATIONS.items():
    found = opcodes_of(text, name)
    if found is None:
        problem("handler %s not found in its source file" % name)
    elif found != expected:
        problem("%s matches opcodes %s; the coverage audit expects %s (a new "
                "opcode needs a vector and an EXPECTED_FORMS entry)"
                % (name, sorted(hex(x) for x in found),
                   sorted(hex(x) for x in expected)))

# Width selectors: a handler that implements 16/32/64-bit forms must actually
# branch on the effective operand size and REX.W.  Removing one of those
# branches makes the manifest's width rows untestable and is a finding.
for name, need66 in (("EmuPopcnt", True), ("EmuCrc32", True),
                     ("EmuMovbe", True), ("EmuRdrandRdseed", True)):
    text = EMULATOR_CRYPTO if name in ("EmuMovbe", "EmuRdrandRdseed") else EMULATOR_C
    body = func_body(text, name) or ""
    if "REX_W" not in body:
        problem("%s has 64-bit forms in the manifest but no REX_W branch" % name)
    if need66 and "OpSize16" not in body:
        problem("%s has 16-bit forms in the manifest but no OpSize16 branch" % name)

# XsaveEmulate must still route the six instructions the manifest names.
xs_body = func_body(XSAVE_C, "XsaveEmulate") or ""
for needle in ("XsaveXgetbv", "XsaveXsetbv", "XsaveSave (In, 4)",
               "XsaveSave (In, 6)", "XsaveRestore"):
    if needle not in xs_body:
        problem("XsaveEmulate() no longer calls %s" % needle)

# ---------------------------------------------------------------------------
# 5) The generated SSE4.1 table vs the emulator's opcode table.
# ---------------------------------------------------------------------------
table_block = re.search(r"mSse41Table\[\]\s*=\s*\{(.*?)\n\};", EMULATOR_C, re.S)
require(table_block is not None, "mSse41Table[] not found in Emulator.c")
table = []
if table_block:
    for m in re.finditer(
            r"\{\s*(\d),\s*0x([0-9A-Fa-f]+),\s*Sse41Id(\w+),", table_block.group(1)):
        table.append((int(m.group(1)), int(m.group(2), 16), m.group(3)))

kat_rows = []
for line in SSE41_KAT_H.splitlines():
    s = line.strip()
    if not s.startswith("{ {"):
        continue
    m = re.match(r"\{\s*\{([^}]*)\},\s*(\d+),\s*(\d+),", s)
    if not m:
        continue
    b = [int(x, 16) for x in m.group(1).split(",") if x.strip()]
    d = decode(b)
    if d:
        kat_rows.append((d["map"], d["opcode"], int(m.group(3))))

kat_by_op = {}
for mp, op, form in kat_rows:
    kat_by_op.setdefault((mp, op), set()).add(form)

emulated_ops = {(mp, op) for mp, op, _ in table}
require(len(table) == 43,
        "mSse41Table[] has %d opcodes; the audit expects 43" % len(table))
require(set(kat_by_op) == emulated_ops,
        "the generated SSE4.1 table covers %d opcodes but the emulator "
        "implements %d (missing vectors: %s; stale vectors: %s)"
        % (len(kat_by_op), len(emulated_ops),
           sorted(emulated_ops - set(kat_by_op)),
           sorted(set(kat_by_op) - emulated_ops)))

EXTRACT_SHAPE = {"Pextrb", "Pextrw3A", "PextrwC5", "Extractps"}
PINSR_SHAPE = {"Pinsrb", "Pinsrw"}

for mp, op, ident in table:
    forms = kat_by_op.get((mp, op), set())
    if not forms:
        continue
    if ident == "Movntdqa":
        expected = {1}
    elif ident == "PextrwC5":
        expected = {4}
    elif ident in EXTRACT_SHAPE:
        expected = {2, 4}
    elif ident in PINSR_SHAPE:
        expected = {1, 3}
    else:
        expected = {0, 1}
    if forms != expected:
        problem("SSE4.1 opcode %02X map %d (%s) has KAT Forms %s; its operand "
                "classes require %s" % (op, mp, ident, sorted(forms),
                                        sorted(expected)))

# ---------------------------------------------------------------------------
# 5b) The generated per-opcode high-register table.  Every opcode the
# emulator implements must have a REX.R and a REX.B register-form row, and
# each row's declared Rex/Reg/Rm must match its bytes.  MOVNTDQA has no
# register form.
# ---------------------------------------------------------------------------
high_block = re.search(r"mSse41HighKat\[\w+\]\s*=\s*\{(.*?)\n\};", SSE41_KAT_H, re.S)
require(high_block is not None, "EmulatorKATSse41.h: mSse41HighKat[] is gone")
high_rows = []
if high_block:
    row_pat = re.compile(
        r"\{\s*\{([^}]*)\},\s*(\d+),\s*(\d+),\s*0x([0-9a-fA-F]+),\s*0x([0-9a-fA-F]+),\s*"
        r"\{[^}]*\},\s*\{[^}]*\},\s*\{[^}]*\},\s*0x[0-9a-fA-F]+ull,\s*"
        r"\{[^}]*\},\s*0x[0-9a-fA-F]+ull,\s*0x([0-9a-fA-F]+),\s*(\d+),\s*"
        r"0x([0-9a-fA-F]+),\s*(\d+),\s*(\d+)\s*\}", re.S)
    for m in row_pat.finditer(high_block.group(1)):
        high_rows.append({
            "bytes": [int(x, 16) for x in m.group(1).split(",") if x.strip()],
            "len": int(m.group(2)),
            "form": int(m.group(3)),
            "imm": int(m.group(4), 16),
            "flags": int(m.group(6), 16),
            "membytes": int(m.group(7)),
            "rex": int(m.group(8), 16),
            "reg": int(m.group(9)),
            "rm": int(m.group(10)),
        })

declared_high = int(re.search(r"#define\s+SSE41_HIGH_KAT_COUNT\s+(\d+)",
                              SSE41_KAT_H).group(1))
if len(high_rows) != declared_high:
    problem("SSE41_HIGH_KAT_COUNT says %d but mSse41HighKat initialises %d rows"
            % (declared_high, len(high_rows)))

high_rexr = set()
high_rexb = set()
for h in high_rows:
    d = decode(h["bytes"])
    if d is None:
        problem("high-register row does not decode: %s" % (h["bytes"],))
        continue
    if d["rexr"] != (1 if h["rex"] & 0x04 else 0):
        problem("high-register row declares Rex=0x%02x but REX.R is %d"
                % (h["rex"], d["rexr"]))
    if d["rexb"] != (1 if h["rex"] & 0x01 else 0):
        problem("high-register row declares Rex=0x%02x but REX.B is %d"
                % (h["rex"], d["rexb"]))
    if d["reg"] != h["reg"] or d["rm"] != h["rm"]:
        problem("high-register row declares reg/rm %d/%d but its bytes decode "
                "to %d/%d" % (h["reg"], h["rm"], d["reg"], d["rm"]))
    if d["rexr"]:
        high_rexr.add((d["map"], d["opcode"]))
    if d["rexb"]:
        high_rexb.add((d["map"], d["opcode"]))

high_expected = {(mp, op) for mp, op, ident in table if ident != "Movntdqa"}
for key in sorted(high_expected):
    if key not in high_rexr:
        problem("SSE4.1 opcode %02X map %d has no REX.R high-register row"
                % (key[1], key[0]))
    if key not in high_rexb:
        problem("SSE4.1 opcode %02X map %d has no REX.B high-register row"
                % (key[1], key[0]))
if len(high_rows) != 2 * len(high_expected):
    problem("mSse41HighKat has %d rows; %d opcodes (all but MOVNTDQA) need "
            "exactly two each" % (len(high_rows), len(high_expected)))

# ---------------------------------------------------------------------------
# 6) The POPCNT encoding table covers all three widths, register and memory.
# ---------------------------------------------------------------------------
popcnt_rows = []
for m in re.finditer(
        r'\{\s*"([^"]+)",\s*\{([^}]*)\},\s*(\d+),\s*(\w+),',
        POPCNT_KAT_H):
    n = int(m.group(3))
    b = [int(x, 16) for x in m.group(2).split(",") if x.strip()][:n]
    if len(b) != n:
        continue
    popcnt_rows.append((m.group(1), b, m.group(4)))
if len(popcnt_rows) != int(re.search(r"#define\s+POPCNT_KAT_COUNT\s+(\d+)",
                                    POPCNT_KAT_H).group(1)):
    problem("POPCNT_KAT_COUNT disagrees with the rows parsed (%d)" % len(popcnt_rows))
else:
    pop = set()
    for name, b, addr in popcnt_rows:
        if "FAULT_UD" in addr:
            continue
        d = decode(b)
        if d is None:
            continue
        width = 64 if d["rexw"] else (16 if d["has66"] else 32)
        pop.add((width, d["mod"]))
    for width in (16, 32, 64):
        for mod in ("reg", "mem"):
            if (width, mod) not in pop:
                problem("POPCNT encoding table has no %d-bit %s row"
                        % (width, mod))

# ---------------------------------------------------------------------------
# 7) Manifest instruction set vs the emulator's dispatch surface.
# ---------------------------------------------------------------------------
# The 43-opcode SSE4.1 table is verified by the table check above; every other
# instruction must be named by a manifest row (POPCNT is table-verified).
implemented = {
    "POPCNT",
    "CRC32", "PCMPEQQ", "PCMPGTQ", "PTEST", "PMULLD", "PBLENDW",
    "PINSRD", "PINSRQ", "PEXTRD", "PEXTRQ", "PCMPISTRI", "PCMPISTRM",
    "PCMPESTRI", "PCMPESTRM",
    "AESENC", "AESENCLAST", "AESDEC", "AESDECLAST", "AESIMC",
    "AESKEYGENASSIST", "PCLMULQDQ", "RDRAND", "RDSEED", "MOVBE",
    "XSAVE", "XSAVEOPT", "XRSTOR", "XGETBV", "XSETBV",
}
manifest_instr = {r["instruction"] for r in rows} | {"POPCNT"}
if implemented != manifest_instr:
    problem("coverage manifest does not describe the emulator: missing %s, "
            "extra %s" % (sorted(implemented - manifest_instr),
                          sorted(manifest_instr - implemented)))

# ---------------------------------------------------------------------------
# Report.
# ---------------------------------------------------------------------------
by_instr = {}
for row in rows:
    by_instr.setdefault(row["instruction"], []).append(row)
print("%-20s %-5s %s" % ("instruction", "forms", "KATs"))
for instr in sorted(by_instr):
    kats = sorted({r["kat"] for r in by_instr[instr]})
    print("%-20s %-5d %s" % (instr, len(by_instr[instr]), ", ".join(kats)))
print()
print("manifest rows             : %d" % len(rows))
print("audited forms             : %d" % len(EXPECTED_SET))
print("16-bit-CS forms audited   : %d" % len(CS16_FORMS))
print("67 address-size forms     : %d" % len(addr67_seen))
print("high-register instructions: %d" % len(high_seen))
print("SSE4.1 opcodes verified   : %d (KAT rows %d)" % (len(table), len(kat_rows)))
print("SSE4.1 high-register rows : %d" % len(high_rows))
print("POPCNT encodings verified : %d" % len(popcnt_rows))

if problems:
    print()
    for p in problems:
        print("FAIL: " + p)
    print("\nEmulated-form coverage is incomplete; add the vector and the "
          "manifest row together.")
    sys.exit(1)
print("\nEmulated-form coverage: every audited form has a registered vector.")
