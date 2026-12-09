#!/usr/bin/env python3
"""Parse Award ``ItemAward`` records (the Award 4.51PG/6.x setup-item table).

The record layout is taken from the *source* of `awdbedit` (a GPL-2.0-or-later
project; only its text was read, no code is copied here):

  ``awdbe_builtins/sysbios_menu.h``  -- ``sysbiosMenuStruct``, 25 bytes, packed
  ``awdbe_builtins/modbin.h``        -- ``STATUS_HIDDEN`` / ``STATUS_ITEMDISABLE``
  ``awdbe_builtins/sysbios_menu.cpp``-- string resolution, CMOS read/write, defaults

The 25-byte record (all little-endian)::

  0x00 u16 status            0x02 u16 pointerToHeader   0x04 u16 chipRegIndex
  0x06 u16 chipRegMask       0x08 u8  cmosIndex         0x09 u16 cmosMask
  0x0B u16 pointerToItemTable  0x0D u16 itemMinIndex    0x0F u16 itemMaxIndex
  0x11 u8  xPosition         0x12 u8  yPosition         0x13 u16 biosDefaultIdx
  0x15 u16 setupDefaultIdx   0x17 u16 pointerToHelp     = 0x19 (25) bytes

6.00PG reads the two "pointer" fields differently
--------------------------------------------------
On these 6.00PG builds the record is still 25 bytes and the setup code walks it
with ``add bx,0x19`` (``0x5000`` component, ``F000:0C3D``-``F000:0CE3``: it
tests ``[bx]`` against 0x8040, reads ``[bx+8]`` as the CMOS index and
``[bx+9]`` as the mask with the 0xFF00 two-byte rule).  What changes is the
*reference*: ``pointerToHeader`` is a byte pair, ``index`` at +2 and ``group``
at +3, into the `_EN_CODE.BIN` string pool - not a relocated offset.  The same
holds for ``pointerToHelp`` at +0x17.  `_EN_CODE.BIN` starts with a group
directory: ``u16 group count`` at +0x10 and ``count`` group-table offsets at
+0x12; each group table is ``u16 string count`` plus that many string offsets.

That is why the earlier "no 25-byte records in ``_ITEM.BIN``" scan failed: it
tested whether the pointer fields resolved as *file offsets into
_EN_CODE.BIN*, which a byte-pair selector never can.  The scan itself ran on
the decompressed module (the extractor decodes LH5 and verifies the LHA
CRC-16); the module was not the problem, the resolution test was.

What this script is for
-----------------------
* ``--item`` with ``--strings``: resolve a record in a decompressed
  ``_ITEM.BIN`` through the ``_EN_CODE.BIN`` group pool - the ROM-only route.
* ``--fseg``: parse an **unpacked F-segment image** (for example a POST
  memory dump) and search for a menu label; the label is found by scanning the
  dump, exactly as before.

Nothing here writes to an input file.  The ROMs themselves are never opened in
write mode.

Examples::

  python award_item.py --item 40B5__ITEM.BIN --strings 4029__EN_CODE.BIN
  python award_item.py --fseg fseg.bin --find "Virtualization Technology"
  python award_item.py --self-test
"""
import argparse
import json
import struct
import sys

RECORD_SIZE = 25
STATUS = {
    0x0001: "CT_RVS",
    0x0002: "CT_RIS",
    0x0004: "SHOWONLY",
    0x0008: "ITEMDISABLE",
    0x0010: "GAP_ITEM",
    0x0020: "PMITEM",
    0x0040: "NODEFAULT",
    0x0080: "USERONLY / NOMODBIN",
    0x0100: "KEYIN",
    0x0200: "SHOWNUM",
    0x0400: "SHOWHEX",
    0x0800: "DIGIT3",
    0x1000: "DIGIT4",
    0x1800: "DIGIT5",
    0x2000: "EARLYPROG",
    0x4000: "AUTOPROG",
    0x8000: "HIDDEN (awdbedit) / APPEND (rom.by)",
}
STATUS_NAMES = {v.split(" ")[0]: k for k, v in STATUS.items()}
HIDDEN = 0x8000          # sysbios_menu.cpp tests this as STATUS_HIDDEN
ITEMDISABLE = 0x0008     # sysbios_menu.cpp tests this too
SHOWONLY = 0x0004


def u16(data, off, endian="<"):
    return struct.unpack_from(endian + "H", data, off)[0]


def parse_record(data, off, endian="<"):
    """Return the 25-byte ItemAward at *off*, or None if it does not fit."""
    if off < 0 or off + RECORD_SIZE > len(data):
        return None
    return {
        "offset": off,
        "status": u16(data, off + 0x00, endian),
        "name": u16(data, off + 0x02, endian),
        "chip_reg": u16(data, off + 0x04, endian),
        "chip_mask": u16(data, off + 0x06, endian),
        "cmos_index": data[off + 0x08],
        "cmos_mask": u16(data, off + 0x09, endian),
        "item_table": u16(data, off + 0x0B, endian),
        "item_min": u16(data, off + 0x0D, endian),
        "item_max": u16(data, off + 0x0F, endian),
        "x": data[off + 0x11],
        "y": data[off + 0x12],
        "bios_default": u16(data, off + 0x13, endian),
        "setup_default": u16(data, off + 0x15, endian),
        "help": u16(data, off + 0x17, endian),
    }


def status_names(value):
    return [name for bit, name in STATUS.items() if value & bit and bit != 0x1800]


def is_string_offset(data, off, allow_sentinel=True):
    """A string pointer is valid if it lies in *data* at a NUL-terminated start.

    Offset 0 is *not* accepted: it is the module name header, not a menu label.
    ``0xFFFF`` is accepted only when *allow_sentinel* is true.
    """
    if off == 0xFFFF:
        return allow_sentinel
    if not (0 < off < len(data)):
        return False
    return data[off - 1] == 0 and 0x20 <= data[off] < 0x7F


def string_at(data, off, limit=80):
    if not (0 <= off < len(data)):
        return b""
    return data[off:off + limit].split(b"\0")[0]


def is_item(data, off, endian="<"):
    r = parse_record(data, off, endian)
    if r is None:
        return False
    # A menu record must have a real label; help is optional (0xFFFF = none).
    if not is_string_offset(data, r["name"], allow_sentinel=False):
        return False
    if r["help"] != 0xFFFF and not is_string_offset(data, r["help"], allow_sentinel=False):
        return False
    if r["x"] >= 80 or r["y"] >= 25:
        return False
    if r["bios_default"] > 0x100 or r["setup_default"] > 0x100:
        return False
    if r["item_max"] != 0xFFFF and r["item_min"] > r["item_max"]:
        return False
    if r["name"] in (0xFFFF, 0):
        return False
    return True


def longest_run(data, endian="<"):
    """Longest run of consecutive 25-byte records that pass ``is_item``."""
    best = (0, 0, 0)  # length, start, phase
    for phase in range(RECORD_SIZE):
        run = 0
        start = 0
        for off in range(phase, len(data) - RECORD_SIZE + 1, RECORD_SIZE):
            if is_item(data, off, endian):
                if run == 0:
                    start = off
                run += 1
                if run > best[0]:
                    best = (run, start, phase)
            else:
                run = 0
    return best


def scan_phases(data, strings=None, endian="<"):
    """Score every 25-byte phase, optionally validating pointers against *strings*."""
    rows = []
    for phase in range(RECORD_SIZE):
        total = 0
        good = 0
        for off in range(phase, len(data) - RECORD_SIZE + 1, RECORD_SIZE):
            total += 1
            r = parse_record(data, off, endian)
            score = 0
            if strings is not None:
                if is_string_offset(strings, r["name"], allow_sentinel=False):
                    score += 2
                if is_string_offset(strings, r["help"]):
                    score += 1
            if r["x"] < 80 and r["y"] < 25:
                score += 2
            if r["cmos_index"] < 0x80:
                score += 1
            if r["cmos_mask"] == 0 or bin(r["cmos_mask"]).count("1") <= 2:
                score += 1
            if r["bios_default"] < 16 and r["setup_default"] < 16:
                score += 1
            if r["item_max"] == 0xFFFF or r["item_min"] <= r["item_max"]:
                score += 1
            good += score
        rows.append({"phase": phase, "records": total,
                     "score_per_record": round(good / total, 3) if total else 0.0})
    rows.sort(key=lambda row: row["score_per_record"], reverse=True)
    return rows


def find_strings(data, needle):
    """All offsets of *needle* in *data* that follow a NUL (i.e. string starts)."""
    out = []
    start = 0
    while True:
        at = data.find(needle, start)
        if at < 0:
            return out
        if at == 0 or data[at - 1] == 0:
            out.append(at)
        start = at + 1


VTX_TITLES = (
    "virtualization technology",
    "virtualization tech",
    "vanderpool technology",
    "vanderpool",
)

# AMD's vocabulary, measured on the ASUS K8/K10 boards: Award writes
# "AMD Virtualization", AMI writes "Secure Virtual Machine Mode" (and the
# short "SVM Mode"/"SVM").  Whole-string only, so the help sentences that
# contain those words are not titles.
AMD_TITLES = (
    "virtualization",
    "virtualization technology",
    "svm mode",
    "svm",
)
AMD_BARE_TITLES = (
    "secure virtual machine mode",
    "secure virtual machine",
    "svm mode",
    "svm",
)


def title_is_amd(text):
    body = text.strip().rstrip(" .,:;")
    low = body.lower()
    if low.startswith("amd "):
        return low[4:] in AMD_TITLES
    return low in AMD_BARE_TITLES


def title_is_vtx(text):
    """The title grammar, minus the localisation variants the C analyser lacks."""
    if title_is_amd(text):
        return True
    body = text.strip().rstrip(" .,:;")
    low = body.lower()
    for prefix in ("intel(r) ", "intel "):
        if low.startswith(prefix):
            low = low[len(prefix):]
    return low in VTX_TITLES


def en_group_tables(en):
    """Offsets of the `_EN_CODE.BIN` group tables, or None if the header is absent."""
    if len(en) < 0x12:
        return None
    count = u16(en, 0x10)
    if not (1 <= count <= 64):
        return None
    if 0x12 + 2 * count > len(en):
        return None
    tables = [u16(en, 0x12 + 2 * i) for i in range(count)]
    if any(tab + 2 > len(en) for tab in tables):
        return None
    return tables


def en_group_string(en, table, index):
    """Return (bytes, offset) for one string of one group, or (None, None)."""
    if table + 2 > len(en):
        return None, None
    count = u16(en, table)
    if index >= count or table + 2 + 2 * index + 2 > len(en):
        return None, None
    off = u16(en, table + 2 + 2 * index)
    if off >= len(en):
        return None, None
    end = en.find(b"\0", off)
    if end < 0:
        return None, None
    return en[off:end], off


def find_vt_selector(en):
    """Locate the VT-x title in the pool: (group, index, offset, help tuple).

    The help string is the next string in the same group, when it exists - the
    record's +0x17 field carries that selector, which makes a selector match a
    two-field match.
    """
    tables = en_group_tables(en)
    if tables is None:
        return None
    found = []
    for group, table in enumerate(tables):
        count = u16(en, table)
        for index in range(count):
            text, off = en_group_string(en, table, index)
            if text is not None and title_is_vtx(text.decode("latin-1")):
                found.append((group, index, off))
    if len(found) != 1:
        return None
    group, index, off = found[0]
    help_text, help_off = en_group_string(en, tables[group], index + 1)
    return {
        "group": group,
        "index": index,
        "offset": off,
        "title": en[off:en.find(b"\0", off)].decode("latin-1"),
        "help": None if help_text is None else {
            "group": group,
            "index": index + 1,
            "offset": help_off,
            "text": help_text.decode("latin-1"),
        },
    }


def find_item_in_module(item, en):
    """Resolve the VT-x record in a *decompressed* ``_ITEM.BIN``.

    Returns (selector, candidates) where each candidate is the parsed record
    plus the sanity fields the selector match alone does not cover.
    """
    selector = find_vt_selector(en)
    if selector is None:
        return None, []
    want = (selector["group"] << 8) | selector["index"]
    want_help = None
    if selector["help"] is not None:
        want_help = (selector["help"]["group"] << 8) | selector["help"]["index"]
    candidates = []
    for phase in range(RECORD_SIZE):
        for off in range(phase, len(item) - RECORD_SIZE + 1, RECORD_SIZE):
            r = parse_record(item, off)
            if u16(item, off + 2) != want:
                continue
            if r["cmos_mask"] == 0:
                continue
            if r["item_max"] != 0xFFFF and r["item_min"] > r["item_max"]:
                continue
            # Defaults are reported, not identity.  A real record can carry
            # default indices outside its 0..1 option range (Zotac G31MAT/G43
            # writes 16/16); the label and help selectors are the identity.
            if want_help is not None and u16(item, off + 0x17) != want_help:
                continue
            candidates.append(r)
    return selector, candidates


def merged_image(data, strings=None, strings_base=0):
    """Return a view in which *strings* sits at *strings_base* over *data*."""
    if strings is None:
        return data
    end = strings_base + len(strings)
    out = bytearray(max(len(data), end))
    out[:len(data)] = data
    out[strings_base:end] = strings
    return bytes(out)


def find_item_by_string(data, needle, strings=None, strings_base=0, endian="<"):
    """Find ItemAward records whose name/help points at *needle*.

    *data* is the unpacked Fseg image; *strings* defaults to *data*.  A record
    pointer is relative to the start of the Fseg image, so the string offset
    written in the record is ``strings_base + offset_in_strings``.
    """
    canvas = data if strings is None else strings
    base = strings_base if strings is not None else 0
    targets = {base + off for off in find_strings(canvas, needle)}
    if not targets:
        return []
    hits = {}
    for phase in range(RECORD_SIZE):
        for off in range(phase, len(data) - RECORD_SIZE + 1, RECORD_SIZE):
            r = parse_record(data, off, endian)
            if r["name"] in targets or r["help"] in targets:
                hits[off] = r
    return [hits[off] for off in sorted(hits)]


def describe(r, data):
    return {
        "offset": "0x%04X" % r["offset"],
        "status": "0x%04X" % r["status"],
        "status_bits": status_names(r["status"]),
        "hidden": bool(r["status"] & HIDDEN),
        "itemdisable": bool(r["status"] & ITEMDISABLE),
        "showonly": bool(r["status"] & SHOWONLY),
        "name": "0x%04X %r" % (r["name"], string_at(data, r["name"])),
        "help": "0x%04X %r" % (r["help"], string_at(data, r["help"])),
        "cmos_index": "0x%02X" % r["cmos_index"],
        "cmos_mask": "0x%04X" % r["cmos_mask"],
        "cmos_bit": (r["cmos_mask"].bit_length() - 1) if r["cmos_mask"] else None,
        "item_min": r["item_min"],
        "item_max": r["item_max"],
        "x": r["x"],
        "y": r["y"],
        "bios_default": r["bios_default"],
        "setup_default": r["setup_default"],
        "chip_reg": "0x%04X" % r["chip_reg"],
        "chip_mask": "0x%04X" % r["chip_mask"],
    }


def self_test():
    blob = bytearray(b"\x55" * (RECORD_SIZE * 4))
    struct.pack_into("<HHHHBHHHHBBHHH", blob, RECORD_SIZE,
                     0x8000, 0x0020, 0, 0, 0x5A, 0x0004, 0x0040,
                     0, 1, 10, 5, 1, 1, 0x0030)
    blob[0x40:0x40 + 12] = b"Virtualizati"
    r = parse_record(blob, RECORD_SIZE)
    assert r["status"] == 0x8000 and r["cmos_index"] == 0x5A
    assert r["cmos_mask"] == 0x0004 and r["bios_default"] == 1
    assert status_names(r["status"]) == ["HIDDEN (awdbedit) / APPEND (rom.by)"]
    print("self-test: ok (25-byte record, status 0x8000, cmos 0x5A/0x0004)")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--item", help="raw _ITEM.BIN module to scan for ItemAward records")
    ap.add_argument("--strings", help="string module (_EN_CODE.BIN) for pointer validation")
    ap.add_argument("--fseg", help="unpacked Fseg image to parse as ItemAward records")
    ap.add_argument("--find", help="menu label to search for (e.g. Virtualization Technology)")
    ap.add_argument("--strings-base", type=lambda s: int(s, 0), default=0,
                    help="offset of the string module inside the Fseg image (default 0)")
    ap.add_argument("--record", type=lambda s: int(s, 0),
                    help="dump the single 25-byte record at this offset (with --item/--fseg)")
    ap.add_argument("--json", help="write the result as JSON to this path")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        self_test()
        return 0

    if not args.item and not args.fseg:
        ap.error("give --item, --fseg or --self-test")

    result = {}

    if args.item:
        data = open(args.item, "rb").read()
        strings = open(args.strings, "rb").read() if args.strings else None
        entropy = 0.0
        if data:
            from collections import Counter
            import math
            counts = Counter(data)
            entropy = -sum((n / len(data)) * math.log2(n / len(data))
                           for n in counts.values())
        result["item_module"] = {
            "path": args.item,
            "size": len(data),
            "entropy": round(entropy, 3),
            "record_size": RECORD_SIZE,
        }
        print("%s: %d bytes, entropy %.3f" % (args.item, len(data), entropy))

        if strings is not None:
            #
            # The 6.00PG route: the record's label reference is a (index, group)
            # byte pair into the _EN_CODE.BIN pool, not a relocated pointer.
            #
            selector, candidates = find_item_in_module(data, strings)
            result["item_module"]["selector"] = selector
            result["item_module"]["candidates"] = [
                {k: ("0x%04X" % v if k in ("status", "chip_reg", "chip_mask", "cmos_mask",
                                           "item_table", "item_max", "help", "name")
                     else v) for k, v in r.items()} for r in candidates]
            if selector is None:
                print("no unique VT-x title in the string pool: cannot resolve a selector")
            else:
                print("VT-x label: group %d index %d at _EN_CODE+0x%04X %r"
                      % (selector["group"], selector["index"], selector["offset"],
                         selector["title"]))
                if selector["help"] is not None:
                    print("VT-x help:  group %d index %d at _EN_CODE+0x%04X %r"
                          % (selector["help"]["group"], selector["help"]["index"],
                             selector["help"]["offset"], selector["help"]["text"][:60]))
            if len(candidates) == 1:
                r = candidates[0]
                print("VT-x record at _ITEM.BIN+0x%04X" % r["offset"])
                print("  status=0x%04X cmosIndex=0x%02X cmosMask=0x%04X bit=%d"
                      % (r["status"], r["cmos_index"], r["cmos_mask"],
                         r["cmos_mask"].bit_length() - 1))
                print("  itemMin=%d itemMax=%d biosDefault=%d setupDefault=%d"
                      % (r["item_min"], r["item_max"], r["bios_default"], r["setup_default"]))
                if r["help"] is not None:
                    print("  help selector=0x%04X" % r["help"])
            elif len(candidates) > 1:
                print("=> ambiguous: %d records carry the selector" % len(candidates))
            else:
                print("=> no record carries the selector in this module")
        else:
            run_len, run_start, run_phase = longest_run(data)
            result["item_module"]["longest_valid_run"] = run_len
            print("longest run of 25-byte records by the *generic* field test: %d" % run_len)
            print("(that test cannot resolve the label on 6.00PG: pass --strings for the")
            print(" real resolution, which uses the (index, group) byte pair at +2)")

    if args.fseg:
        data = open(args.fseg, "rb").read()
        strings = open(args.strings, "rb").read() if args.strings else None
        if not args.find:
            ap.error("--fseg needs --find TEXT")
        display = merged_image(data, strings, args.strings_base)
        hits = find_item_by_string(data, args.find.encode("latin-1"),
                                   strings=strings, strings_base=args.strings_base)
        result["fseg"] = {
            "path": args.fseg,
            "find": args.find,
            "hits": [describe(r, display) for r in hits],
        }
        if not hits:
            print("no ItemAward record points at %r in %s" % (args.find, args.fseg))
        for r in hits:
            d = describe(r, display)
            print(json.dumps(d, indent=2, sort_keys=True))

    if args.record is not None:
        if args.fseg:
            dump_blob = open(args.fseg, "rb").read()
        elif args.item:
            dump_blob = open(args.item, "rb").read()
        else:
            ap.error("--record needs --item or --fseg")
        if args.fseg:
            dump_strings = open(args.strings, "rb").read() if args.strings else None
            display = merged_image(dump_blob, dump_strings, args.strings_base)
        else:
            display = open(args.strings, "rb").read() if args.strings else dump_blob
        r = parse_record(dump_blob, args.record)
        if r is None:
            ap.error("record at 0x%X does not fit in the image" % args.record)
        d = describe(r, display)
        result["record"] = d
        print(json.dumps(d, indent=2, sort_keys=True))

    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(result, fh, indent=2, sort_keys=True)
            fh.write("\n")
        print("wrote %s" % args.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
