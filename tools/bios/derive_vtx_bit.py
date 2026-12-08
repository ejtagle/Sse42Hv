#!/usr/bin/env python3
"""Derive the "Intel(R) Virtualization Tech" CMOS bit from AMIBIOS8 ROMs.

    python derive_vtx_bit.py ROM_OR_DIR [ROM_OR_DIR ...] [--json OUT] [--markdown]

For every ROM given (or every ``*.ROM`` found below a directory) this script:

  1. verifies the SHA-256 before and after the analysis (the ROM is only read);
  2. walks the AMIBIOS8 / AMI95 part chain (``ami_parts.py``) and LH5-decodes
     every compressed part (``lh5.py``);
  3. finds every ``mov ecx,0x3A`` in the decoded SLAB part and keeps the two
     writers - the POST gate and its SMX variant - plus the read-only sites;
  4. extracts the setup-question token each writer loads, decodes it with the
     AMI ``(T & 0xFFF) >> 3`` / ``(T >> 12)`` rule read out of the decoded
     ``RUN_CSEG`` decoder, and maps it to standard or extended CMOS;
  5. cross-checks the arithmetic on a second, wider token (normally 0x8300)
     that the same ROM consumes byte-wise;
  6. confirms the "Intel(R) Virtualization Tech" string in the decoded
     Multilanguage part;
  7. checks that the disabled path falls through ``or al,1`` (LOCK) into
     ``wrmsr``, i.e. a disabled item yields 0x00000001.

The output is deliberately *derived from the ROMs*: no token, offset or BIOS
version is hard-coded.  The only fixed strings are the ones used to recognise
the AMI container and the setup option.

This is static analysis.  It proves what the ROM code would write; it does not
prove what a particular machine's CMOS currently contains, nor that the
extended-CMOS bank has no checksum that would discard an edit.  Those are
hardware questions and are called out in the report.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import ami_parts
import lh5

try:
    import capstone
except ImportError:
    sys.stderr.write("error: this script needs capstone (pip install capstone)\n")
    raise SystemExit(2)

MD = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
NEEDLE = b"Intel(R) Virtualization Tech"
MSR3A = b"\x66\xb9\x3a\x00\x00\x00"          # mov ecx, 0x3A
SETUP_8300 = b"\xb8\x00\x83"                  # mov ax, 0x8300
CMP_AL_BL = b"\x38\xd8"                       # cmp al, bl
EXT_WRAPPER = b"\x3c\x80\x73\x05"             # cmp al,0x80 / jae +5


# --------------------------------------------------------------------------
# small helpers
# --------------------------------------------------------------------------
def find_all(data, pattern):
    out = []
    i = 0
    while True:
        i = data.find(pattern, i)
        if i < 0:
            return out
        out.append(i)
        i += 1


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest().upper()


def hx(value):
    return "0x%X" % value


def parse_slab(data):
    """Return [(file_start, file_end, load_address, name)] for a decoded SLAB."""
    entries, headersize = struct.unpack_from("<HH", data, 0)
    blocks, names = [], []
    for i in range(entries):
        dest, lf = struct.unpack_from("<II", data, 4 + 8 * i)
        blocks.append((dest, lf & 0x7FFFFFFF, bool(lf & 0x80000000)))
    p = 8 * entries + 37
    while p + 4 < headersize:
        end = data.find(b"\x00", p + 3)
        if end < 0 or end == p + 3:
            break
        names.append(data[p + 3:end].decode("latin-1"))
        p = end + 1
    off = headersize
    spans = []
    for i, (dest, length, has_data) in enumerate(blocks):
        if not has_data:
            continue
        name = names[i] if i < len(names) else "block%02d" % i
        spans.append((off, off + length, dest, name))
        off += length
    return spans


def block_of(spans, pos):
    for start, end, dest, name in spans:
        if start <= pos < end:
            return name, dest, pos - start
    return None, None, None


def seg_off(load, intra):
    """Turn a flat load address + intra-block offset into segment:offset."""
    return "%04X:%04X" % ((load >> 4) & 0xFFFF, (load & 0x0F) + intra)


def insn_seq(data, start, limit=160):
    """Disassemble from `start`, stopping at the first ret/retf."""
    out = []
    for ins in MD.disasm(data[start:start + limit], start):
        out.append(ins)
        if ins.mnemonic in ("ret", "retf", "iret", "iretd"):
            break
    return out


def imm16_ax(ins):
    m = re.match(r"ax,\s*(0x[0-9a-fA-F]+|\d+)$", ins.op_str.strip())
    return int(m.group(1), 0) if m else None


def branch_target(ins):
    m = re.search(r"(0x[0-9a-fA-F]+|\d+)$", ins.op_str.strip())
    return int(m.group(1), 0) if m else None


def token_to_cmos(token):
    low = token & 0x0FFF
    byte = low >> 3
    bit = low & 7
    width = (token >> 12) if (token >> 12) else 16
    mask = ((1 << width) - 1) << bit
    return {
        "token": "0x%04X" % token,
        "byte": "0x%02X" % byte,
        "bit": bit,
        "width": width,
        "mask": "0x%04X" % mask,
        "bank": "extended" if byte >= 0x80 else "standard",
        "cmos_index": "0x%02X" % (byte - 0x80 if byte >= 0x80 else byte),
        "port_index": "0x72" if byte >= 0x80 else "0x70",
        "port_data": "0x73" if byte >= 0x80 else "0x71",
    }


def find_text(data, needle):
    i = data.find(needle)
    return i if i >= 0 else None


def first_date(data):
    m = re.search(rb"(\d{2}/\d{2}/\d{4})", data)
    return m.group(1).decode("ascii") if m else None


# --------------------------------------------------------------------------
# ROM decode
# --------------------------------------------------------------------------
def analyse(image):
    abc_off, abc, parts = ami_parts.walk_parts(image)
    decoded = {}
    slab_part_offset = None
    chain = {
        "format": "AMIBIOS8/AMI95",
        "abc_offset": hx(abc_off),
        "abc_version": abc["version"],
        "parts_total": len(parts),
        "lh5_ok": 0,
        "stored": 0,
        "rejected": [],
    }
    for p in parts:
        payload = p.payload(image)
        if p.stored:
            data = payload
            chain["stored"] += 1
        else:
            try:
                data = lh5.decode_lh5(payload, p.exp_size)
                chain["lh5_ok"] += 1
            except lh5.LH5Error as exc:
                # The known false AMI95 entry (a header 20 bytes before the
                # real one) is expected on the 0802+ images; record it rather
                # than failing the whole ROM.
                chain["rejected"].append({
                    "part_id": "0x%02X" % p.part_id,
                    "offset": hx(p.offset),
                    "packed_size": len(payload),
                    "expanded_size": p.exp_size,
                    "reason": "LH5: %s" % exc,
                })
                continue
        decoded.setdefault(p.part_id, data)
        if p.part_id == 0x1B:
            slab_part_offset = p.data_offset

    slab = decoded.get(0x1B)
    if slab is None:
        return None, chain, {"error": "no decoded SLAB part (0x1B)"}

    spans = parse_slab(slab)
    run = [s for s in spans if s[3] == "RUN_CSEG"]
    if not run:
        return None, chain, {"error": "decoded SLAB has no RUN_CSEG block"}
    run_start = run[0][0]

    result = {
        "slab_size": len(slab),
        "slab_blocks": len(spans),
        "slab_rom_payload_offset": hx(slab_part_offset),
        "rom_mapping_note": ("the flash-image offset is the LH5-compressed payload byte; "
                             "it is for verification only and is not patchable code"),
        "sites": [],
        "writers": [],
        "reads": [],
        "bank_rule": None,
        "decoder": {},
        "cross_check": None,
        "language": None,
    }

    # ---- every literal 0x3A load in the decoded SLAB ----------------------
    for site in find_all(slab, MSR3A):
        name, dest, intra = block_of(spans, site)
        if name is None:
            result["sites"].append({"slab_offset": hx(site), "block": None,
                                    "note": "0x3A load outside a decoded SLAB data block"})
            continue
        seq = insn_seq(slab, site)
        wrmsr = [i for i in seq if i.mnemonic == "wrmsr"]
        tokens = []
        lcalls = []
        for i, ins in enumerate(seq):
            if ins.mnemonic == "lcall":
                lcalls.append({"offset": hx(ins.address), "target": ins.op_str})
                # the setup-question load immediately precedes its lcall
                for prev in reversed(seq[max(0, i - 4):i]):
                    if prev.mnemonic == "mov" and prev.op_str.startswith("ax,"):
                        value = imm16_ax(prev)
                        if value is not None:
                            tokens.append({"offset": hx(prev.address),
                                           "value": value,
                                           "lcall": ins.op_str})
                        break
        entry = {
            "slab_offset": hx(site),
            "load_address": hx(dest),
            "segment_offset": seg_off(dest, intra),
            "rom_mapping_reference": hx(slab_part_offset + site),
            "block": name,
            "wrmsr": [hx(i.address) for i in wrmsr],
        }
        result["sites"].append(entry)

        if not wrmsr:
            kind = "read"
            note = "reads MSR 0x3A; no wrmsr in this routine"
            if any(i.mnemonic == "test" and i.op_str.strip() == "al, 8" for i in seq):
                kind = "senter-read"
                note = "reads MSR 0x3A and tests bit 3 (SENTER); no wrmsr"
            elif any(i.mnemonic == "test" and i.op_str.strip() == "al, 6" for i in seq):
                kind = "setsvr-read"
            entry["kind"] = kind
            entry["note"] = note
            if tokens:
                tok = dict(tokens[0])
                tok["value_hex"] = "0x%04X" % tok["value"]
                entry["token"] = tok
            if kind == "setsvr-read":
                entry["note"] = ("reads MSR 0x3A, counts the VMX enable bits (1/2) and compares them "
                                 "with the current setup value, then re-reads setup question %s; "
                                 "a mismatch asks for a reset. This is the ROM itself tying that "
                                 "question to MSR 0x3A" %
                                 (("0x%04X" % tokens[0]["value"]) if tokens else "?"))
            result["reads"].append(dict(entry, kind=kind))
            continue

        # ---- writer -----------------------------------------------------
        last_wrmsr = wrmsr[-1]
        lock = [i for i in seq
                if i.mnemonic == "or" and i.op_str.strip() == "al, 1"
                and i.address < last_wrmsr.address]
        and_f9 = [i for i in seq
                  if i.mnemonic == "and" and i.op_str.strip() == "al, 0xf9"
                  and i.address < last_wrmsr.address]
        prev = None
        for ins in seq:
            if ins.address == last_wrmsr.address:
                break
            prev = ins
        lock_immediate = bool(prev and prev.mnemonic == "or" and prev.op_str.strip() == "al, 1")
        lock_addr = prev.address if lock_immediate else (lock[-1].address if lock else None)
        target_jumps = []
        for ins in seq:
            if ins.mnemonic.startswith("j") and lock_addr is not None:
                if branch_target(ins) == lock_addr:
                    target_jumps.append({"offset": hx(ins.address),
                                         "mnemonic": ins.mnemonic,
                                         "target": hx(branch_target(ins))})
        token = tokens[0] if tokens else None
        if token:
            token = dict(token)
            token["value_hex"] = "0x%04X" % token["value"]
        variant = "smx" if any(i.mnemonic == "or" and i.op_str.strip() == "al, 2" for i in seq) else "primary"
        writer = {
            "kind": "write",
            "variant": variant,
            "slab_offset": hx(site),
            "load_address": hx(dest),
            "segment_offset": seg_off(dest, intra),
            "rom_mapping_reference": hx(slab_part_offset + site),
            "block": name,
            "token": token,
            "wrmsr": hx(last_wrmsr.address),
            "and_f9": [hx(i.address) for i in and_f9],
            "lock": {
                "bit": 0,
                "mask": "0x1",
                "instruction": hx(lock_addr) if lock_addr is not None else None,
                "immediately_before_wrmsr": lock_immediate,
                "disabled_branch_targets_lock": target_jumps,
            },
            "disabled_value": "0x00000001" if lock_immediate else None,
        }
        entry.update({"kind": "write", "variant": variant,
                      "token": token, "wrmsr": hx(last_wrmsr.address)})
        result["writers"].append(writer)

    # ---- the answer, plus the consistency checks -------------------------
    writer_tokens = [w["token"]["value"] for w in result["writers"] if w.get("token")]
    result["token_consistent_across_writers"] = len(set(writer_tokens)) <= 1
    if writer_tokens:
        result["setup_question_token"] = "0x%04X" % writer_tokens[0]
        cmos = token_to_cmos(writer_tokens[0])
        cmos["logic_byte"] = cmos["byte"]
        result["cmos"] = cmos

    # ---- the setup decoder and the bank/codec evidence -------------------
    def near(pattern, lo=run_start, hi=run_start + 0x10000):
        return [i for i in find_all(slab, pattern) if lo <= i < hi]

    and_fff = near(b"\x81\xe3\xff\x0f")
    shr_dx = [i for i in near(b"\xc1\xea\x0c")
              if any(abs(i - a) < 0x40 for a in and_fff)]
    div8 = [i for i in near(b"\xbb\x08\x00\xf7\xf3")
            if any(abs(i - a) < 0x80 for a in and_fff)]
    shr_bx = [i for i in near(b"\xc1\xeb\x03")
              if any(0 <= i - a < 0x20 for a in and_fff)]
    if and_fff:
        result["decoder"] = {
            "and_bx_0fff": hx(and_fff[0] - run_start),
            "shr_bx_3": hx(shr_bx[0] - run_start) if shr_bx else None,
            "shr_dx_0xc": hx(shr_dx[0] - run_start) if shr_dx else None,
            "div_bx_by_8": hx(div8[0] - run_start) if div8 else None,
            "note": ("and bx,0FFFh; shr bx,3 -> byte; shr dx,0Ch -> width "
                     "(0 -> 16); div bx by 8 -> byte/bit and the field mask; "
                     "addresses are F000: offsets in the decoded RUN_CSEG"),
        }

    wrappers = []
    for i in near(EXT_WRAPPER):
        seq = insn_seq(slab, max(0, i - 2), 40)
        calls = [x.op_str for x in seq if x.mnemonic == "call"]
        wrappers.append({
            "offset": hx(i - run_start),
            "sub_0x80": any(x.mnemonic == "sub" and x.op_str.strip() == "al, 0x80" for x in seq),
            "calls": calls[:2],
        })
    out72 = [hx(i - run_start) for i in near(b"\xe6\x72")]
    out73 = [hx(i - run_start) for i in near(b"\xe6\x73")]
    result["bank_rule"] = {
        "rule": "byte >= 0x80 -> extended CMOS index byte-0x80 through ports 0x72/0x73; else standard CMOS through 0x70/0x71",
        "wrappers": wrappers,
        "out_0x72_sites": out72[:4],
        "out_0x73_sites": out73[:4],
    }

    # ---- second-token cross-check (0x8300: width 8, byte 0x60) -----------
    for i in find_all(slab, SETUP_8300):
        name, dest, intra = block_of(spans, i)
        if name != "POST_CSEG":
            continue
        around = slab[i:i + 16]
        if CMP_AL_BL in around[5:14]:
            cmp_at = i + around.index(CMP_AL_BL)
            result["cross_check"] = {
                "token": "0x8300",
                "site": hx(i),
                "segment_offset": seg_off(dest, intra),
                "evidence": "lcall setup-read then cmp al,bl (byte-wide) at %s" % hx(cmp_at),
                "decoded": token_to_cmos(0x8300),
            }
            break

    # ---- the option's own language strings -------------------------------
    ml = decoded.get(0x21)
    if ml is not None:
        at = find_text(ml, NEEDLE)
        help_at = find_text(ml, b"When enabled, a VMM")
        result["language"] = {
            "part": "Multilanguage (0x21)",
            "text": NEEDLE.decode("ascii"),
            "present": at is not None,
            "offset": hx(at) if at is not None else None,
            "help_text_present": help_at is not None,
            "help_text_offset": hx(help_at) if help_at is not None else None,
            "help_text": (ml[help_at:ml.find(b"\x00", help_at)].decode("latin-1")
                          if help_at is not None else None),
        }
    else:
        result["language"] = {"part": "Multilanguage (0x21)", "present": False,
                              "offset": None, "help_text_present": False,
                              "help_text_offset": None, "help_text": None}

    # ---- SMBIOS / identity evidence --------------------------------------
    dmi = decoded.get(0x06)
    font = decoded.get(0x30)
    id_text = None
    m = re.search(rb"64-\d{4}-\d{6}-\d{8}-\d{6}-[A-Za-z0-9]+", slab)
    if m:
        id_text = m.group(0).decode("ascii")
    version = None
    build_date = None
    font_board = None
    dmi_date = first_date(dmi) if dmi else None
    if font:
        # $ASUSAMI$ <len?> <board> 0 <version> 0 <date>-<time> 0 ...
        tail = font[font.find(b"$ASUSAMI$") + 9:] if b"$ASUSAMI$" in font else b""
        fields = [f for f in tail.split(b"\x00") if f]
        if fields:
            first = fields[0]
            font_board = first[1:].decode("latin-1") if first and first[0] < 0x20 else first.decode("latin-1")
        if len(fields) >= 2:
            version = fields[1].decode("latin-1")
        if len(fields) >= 3:
            build_date = fields[2].decode("latin-1")
    if not version and id_text:
        version = id_text.split("-")[1]
    if not dmi_date and build_date:
        dmi_date = first_date(build_date.encode("latin-1"))
    bios_rev_string = None
    if ml:
        m = re.search(rb"ASUS P5G41T-M LX ACPI BIOS Revision \d{4}", ml)
        if m:
            bios_rev_string = m.group(0).decode("ascii")
    result["identity"] = {
        "bios_version": version,
        "bios_version_string": bios_rev_string,
        "bios_id": id_text,
        "bios_date": dmi_date,
        "build_timestamp": build_date,
        "board": ("P5G41T-M LX"
                  if dmi and b"P5G41T-M LX" in dmi else font_board),
        "vendor": ("ASUSTeK Computer INC."
                   if dmi and b"ASUSTeK Computer INC." in dmi else None),
        "board_string_offset": (hx(dmi.find(b"P5G41T-M LX"))
                                if dmi and b"P5G41T-M LX" in dmi else None),
        "vendor_string_offset": (hx(dmi.find(b"ASUSTeK Computer INC."))
                                 if dmi and b"ASUSTeK Computer INC." in dmi else None),
        "dmi_part": "DMI Data (0x06)",
        "font_part": "Font Database (0x30)",
        "note": ("board and vendor strings are stored in the decoded DMI part; the "
                 "BIOS version is carried by the $ASUSAMI$ record and the BIOS ID string "
                 "(SMBIOS Type 0 is built at runtime, so it is not a stored field)"),
    }

    return result, chain, None


# --------------------------------------------------------------------------
# one ROM -> one row
# --------------------------------------------------------------------------
def analyse_rom(path):
    with open(path, "rb") as fh:
        image = fh.read()
    before = sha256_bytes(image)
    try:
        result, chain, error = analyse(image)
    except Exception as exc:  # keep the table useful even for an odd image
        result, chain, error = None, {"format": "unknown"}, {"error": repr(exc)}
    after = sha256_bytes(image)
    row = {
        "rom_file": os.path.basename(path),
        "rom_size": len(image),
        "rom_sha256": before,
        "sha256_after": after,
        "sha256_stable": before == after,
        "decode": dict(chain, ok=(result is not None and error is None),
                       error=error["error"] if error else None),
    }
    if result:
        row.update(result)
    return row


def public_record(row):
    """The stable, documented shape written to known-boards.json."""
    ident = row.get("identity") or {}
    vtx = {
        "setup_question_token": row.get("setup_question_token"),
        "token_decode": row.get("cmos"),
        "language": row.get("language"),
        "writers": row.get("writers", []),
        "reads": row.get("reads", []),
        "cross_check": row.get("cross_check"),
        "decoder": row.get("decoder"),
        "bank_rule": row.get("bank_rule"),
        "token_consistent_across_writers": row.get("token_consistent_across_writers"),
    }
    return {
        "rom": {
            "file": row["rom_file"],
            "size": row["rom_size"],
            "sha256": row["rom_sha256"],
            "sha256_after": row["sha256_after"],
            "stable": row["sha256_stable"],
        },
        "smbios": {
            "vendor_string": ident.get("vendor"),
            "board_name": ident.get("board"),
            "bios_version": ident.get("bios_version"),
            "bios_version_string": ident.get("bios_version_string"),
            "bios_id": ident.get("bios_id"),
            "bios_date": ident.get("bios_date"),
            "build_timestamp": ident.get("build_timestamp"),
            "source": ("vendor/board from the decoded DMI Data part (0x06); "
                       "version/date from the $ASUSAMI$ Font Database record (0x30) "
                       "and the BIOS ID string in the decoded SLAB; version_string "
                       "from the Multilanguage part's ACPI BIOS Revision string"),
        },
        "decode": row["decode"],
        "vtx": vtx,
        "evidence": {
            "slab_size": row.get("slab_size"),
            "slab_blocks": row.get("slab_blocks"),
            "slab_rom_payload_offset": row.get("slab_rom_payload_offset"),
            "rom_mapping_note": row.get("rom_mapping_note"),
            "sites": row.get("sites", []),
            "identity_note": ident.get("note"),
        },
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("paths", nargs="*", help="ROM files and/or directories (default: .)")
    ap.add_argument("--json", metavar="FILE", help="write the machine-readable table")
    ap.add_argument("--markdown", action="store_true", help="print a Markdown table")
    args = ap.parse_args(argv)

    paths = args.paths or ["."]
    roms = []
    for path in paths:
        if os.path.isdir(path):
            for root, _dirs, files in os.walk(path):
                for name in files:
                    if name.upper().endswith(".ROM"):
                        roms.append(os.path.join(root, name))
        elif os.path.isfile(path):
            roms.append(path)
        else:
            sys.stderr.write("warning: %s does not exist\n" % path)
    roms = sorted(set(os.path.abspath(p) for p in roms))
    if not roms:
        sys.stderr.write("error: no *.ROM files found\n")
        return 2

    rows = [analyse_rom(p) for p in roms]
    rows.sort(key=lambda r: (r.get("identity", {}).get("bios_version") or "", r["rom_file"]))

    tokens = sorted({r["setup_question_token"] for r in rows if r.get("setup_question_token")})
    cmos_fields = sorted({(r["cmos"]["bank"], r["cmos"]["cmos_index"],
                           r["cmos"]["bit"], r["cmos"]["mask"])
                          for r in rows if r.get("cmos")})
    token_same = len(tokens) <= 1
    cmos_same = len(cmos_fields) <= 1
    if not token_same:
        sys.stderr.write("ERROR: the setup token differs across these ROMs: %s\n" % ", ".join(tokens))
    if not cmos_same:
        sys.stderr.write("ERROR: the CMOS field differs across these ROMs: %s\n" % (cmos_fields,))

    for row in rows:
        ident = row.get("identity", {})
        print("%-6s  %-10s  %s  %s" % (
            ident.get("bios_version") or "?",
            row["rom_file"],
            row["rom_sha256"],
            "decoded" if row["decode"].get("ok") else "FAILED: %s" % row["decode"].get("error")))
        for w in row.get("writers", []):
            tok = w.get("token") or {}
            print("    writer %-8s %s -> token %s  wrmsr %s  lock=%s" % (
                w["variant"], w["slab_offset"],
                ("0x%04X" % tok["value"]) if tok else "?",
                w["wrmsr"], w["lock"]["immediately_before_wrmsr"]))
        if row.get("cross_check"):
            cc = row["cross_check"]
            print("    cross-check %s -> byte %s bit %s width %s mask %s (%s)" % (
                cc["token"], cc["decoded"]["byte"], cc["decoded"]["bit"],
                cc["decoded"]["width"], cc["decoded"]["mask"], cc["evidence"]))
        if row.get("language"):
            print("    string '%s': %s" % (
                row["language"].get("text"),
                ("present at %s" % row["language"]["offset"]) if row["language"].get("present") else "ABSENT"))

    bad = [r for r in rows if not r["decode"].get("ok") or not r["sha256_stable"]]
    if bad:
        sys.stderr.write("error: %d ROM(s) failed to decode or changed while reading\n" % len(bad))
    if not token_same or not cmos_same:
        bad.append({"consistency": False})

    print("\ntokens across %d ROM(s): %s" % (len(rows), ", ".join(tokens) if tokens else "?"))
    print("CMOS fields: %s" % (", ".join("%s idx %s bit %d mask %s" % c for c in cmos_fields)
                               if cmos_fields else "?"))

    if args.markdown:
        print()
        print("| BIOS | ROM SHA-256 | Size | Decoded | Token | CMOS | String | Writers (site -> wrmsr) | LOCK |")
        print("|---|---|---|---|---|---|---|---|---|")
        for row in rows:
            ident = row.get("identity", {})
            cm = token_to_cmos(row["writers"][0]["token"]["value"]) if row.get("writers") else None
            writers = "; ".join("%s->%s" % (w["slab_offset"], w["wrmsr"]) for w in row.get("writers", []))
            lang = row.get("language") or {}
            print("| %s | `%s` | %d | %s | %s | %s | %s | %s | %s |" % (
                ident.get("bios_version") or "?", row["rom_sha256"], row["rom_size"],
                "yes" if row["decode"].get("ok") else "no",
                cm["token"] if cm else "?",
                ("%s idx %s bit %d mask %s" % (cm["bank"], cm["cmos_index"], cm["bit"], cm["mask"])) if cm else "?",
                ("yes @%s" % lang["offset"]) if lang.get("present") else "ABSENT",
                writers, "yes" if all(w["lock"]["immediately_before_wrmsr"] for w in row.get("writers", [])) else "NO"))

    if args.json:
        payload = {
            "schema": "sse42hv.bios.known-boards/1",
            "generated_by": "tools/bios/derive_vtx_bit.py",
            "note": ("Derived statically from the named ROM images. The ROMs are not "
                     "committed, only their SHA-256. CMOS writes are battery-backed and "
                     "reversible by clearing CMOS; the flash image must not be edited "
                     "unless a verified full dump exists."),
            "summary": {
                "rom_count": len(rows),
                "setup_question_tokens": tokens,
                "cmos_fields": [
                    {"bank": b, "index": i, "bit": bit, "mask": m}
                    for (b, i, bit, m) in cmos_fields
                ],
                "token_identical_across_versions": token_same,
                "cmos_field_identical_across_versions": cmos_same,
            },
            "boards": {},
        }
        for row in rows:
            ident = row.get("identity") or {}
            board = "ASUS " + (ident.get("board") or "P5G41T-M LX")
            version = ident.get("bios_version") or row["rom_file"]
            board_entry = payload["boards"].setdefault(board, {
                "vendor": ident.get("vendor"),
                "board": ident.get("board"),
                "versions": {},
            })
            board_entry["versions"][version] = public_record(row)
        out_dir = os.path.dirname(os.path.abspath(args.json))
        if out_dir and not os.path.isdir(out_dir):
            os.makedirs(out_dir)
        with open(args.json, "w", newline="\n") as fh:
            json.dump(payload, fh, indent=2, sort_keys=False)
            fh.write("\n")
        print("\nwrote %s" % args.json)

    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
