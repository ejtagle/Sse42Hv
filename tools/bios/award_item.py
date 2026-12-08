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

``pointerToHeader``/``pointerToHelp`` are *offsets added to the setup module's
load base*, not file offsets and not string indices.  A one-hot ``cmosMask``
selects a bit of ``cmosIndex`` (``0x0004`` = bit 2); a mask with a high byte
selects the 16-bit field at ``cmosIndex``/``cmosIndex+1``.

What this script is for
-----------------------
* ``--item`` scans a raw ``_ITEM.BIN`` module and reports whether it is a plain
  ItemAward array.  It is not: Award 6.00PG stores ``_ITEM.BIN`` as the
  packed/relocated image that the BIOS expands into Fseg, so the record
  table only exists after POST.  The scan is the evidence for that statement.
* ``--fseg`` parses an **unpacked Fseg image** (for example a POST memory dump,
  or the output of a working ``_ITEM.BIN`` expander) and searches for a menu
  label.  This is the mode that can actually recover ``status``, ``cmosIndex``,
  ``cmosMask`` and the defaults for an item such as
  ``Virtualization Technology``.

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
        run_len, run_start, run_phase = longest_run(data)
        phases = scan_phases(data, strings)
        result["item_module"] = {
            "path": args.item,
            "size": len(data),
            "entropy": round(entropy, 3),
            "record_size": RECORD_SIZE,
            "longest_valid_run": run_len,
            "longest_run_start": "0x%04X" % run_start,
            "longest_run_phase": run_phase,
            "best_phases": phases[:5],
            "plain_itemaward_array": run_len >= 3,
        }
        print("%s: %d bytes, entropy %.3f" % (args.item, len(data), entropy))
        print("longest run of valid 25-byte ItemAward records: %d (start 0x%04X, phase %d)"
              % (run_len, run_start, run_phase))
        print("best phases by generic field score: %s"
              % ", ".join("phase %d=%.2f" % (p["phase"], p["score_per_record"])
                          for p in phases[:3]))
        if run_len >= 3:
            print("=> the module contains a plain ItemAward array; scan it with --fseg")
        else:
            print("=> NOT a plain ItemAward array: no 25-byte alignment yields even three")
            print("   consecutive records whose name/help resolve in the string module.")
            print("   Award 6.00PG stores _ITEM.BIN as the packed/relocated image that the")
            print("   BIOS expands into Fseg; the 25-byte records exist only after POST.")
            print("   Use a POST/Fseg dump with --fseg.")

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
