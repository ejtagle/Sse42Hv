#!/usr/bin/env python3
"""Locate the Award setup-item table by following the ROM's own page table.

This is the reference implementation of the route the C analyser uses for
Gigabyte 6.00PG images.  It does not assume a member name: the 0x5000 System
BIOS member is decoded, its F-segment half is inspected, and the page-table
pointer at member offset 0x1F85D (F000:F85D) is followed to the 6-byte page
entries.  A record is accepted only when its 25-byte layout is consistent:

  +0x00 u16 status           +0x02 u8 index, +0x03 u8 group  (label selector)
  +0x08 u8  cmosIndex        +0x09 u16 cmosMask
  +0x0D u16 itemMin          +0x0F u16 itemMax
  +0x13 u16 biosDefault      +0x15 u16 setupDefault
  +0x17 u16 help selector

and the label selector resolves through the `_EN_CODE.BIN` group directory to
the VT-x title.  The help selector must be the next string in that group.

The same code finds the Dell layout, where the records are a separate
`_ITEM.BIN` (0x40B5) member: the page table still lives in the 0x5000 F-segment
half and its offsets are offsets in that member.  That is why the search tries
every member at both base 0 and base 0x10000 and keeps the one whose page
records resolve.

Usage::

    python tools/bios/award_embedded_item.py ROM [ROM ...] [--json OUT]
    python tools/bios/award_embedded_item.py --self-test

No input is ever written.  `--self-test` builds its ROMs in a temporary
directory from `mk_vtx_fixture.py`; no vendor byte is needed or committed.
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import award_item
import award_parts
import lh5

FSEG = 0x10000
RECORD = award_item.RECORD_SIZE
PAGE_POINTER = 0x1F85D


def u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


# ---------------------------------------------------------------------------
# Container
# ---------------------------------------------------------------------------
def load_members(path):
    """Decode every LHA member; return (image, table_offset, members, order)."""
    image = open(path, "rb").read()
    table, _layout, entries = award_parts.walk(image)
    members = {}
    order = []
    for entry in entries:
        if entry.terminator:
            continue
        entry.packed_bytes = image[entry.payload_offset:entry.payload_offset +
                                  entry.compressed_size]
        if entry.method == "-lh5-":
            entry.data = lh5.decode_lh5(entry.packed_bytes, entry.original_size)
            if lh5.crc16(entry.data) != entry.crc:
                entry.error = "CRC mismatch"
        elif entry.method == "-lh0-":
            entry.data = entry.packed_bytes[:entry.original_size]
        else:
            entry.data = None
            entry.error = "method %s" % entry.method
        members[entry.name] = entry
        order.append(entry)
    return image, table, members, order


# ---------------------------------------------------------------------------
# Page table and records
# ---------------------------------------------------------------------------
def page_table(system_bios):
    """Return {'pointer', 'rows'} for the F-segment page table, or None."""
    data = system_bios
    if len(data) < PAGE_POINTER + 2:
        return None
    pointer = u16(data, PAGE_POINTER)
    if pointer == 0 or pointer >= 0xFFF0:
        return None
    at = FSEG + pointer
    rows = []
    for _ in range(64):
        if at + 6 > len(data):
            return None
        start, end, aux = struct.unpack_from("<HHH", data, at)
        if start == 0xFFFF:
            return {"pointer": pointer, "rows": rows}
        if end < start or (end - start) % RECORD != 0 or end > 0x10000:
            return None
        rows.append((start, end))
        at += 6
    return None


def record_sane(rec):
    if rec["cmos_mask"] == 0:
        return False
    if rec["item_max"] != 0xFFFF:
        if rec["item_min"] > rec["item_max"]:
            return False
        # Defaults are reported, not identity: a record can be the image's
        # VT-x item and still carry default indices outside its option range
        # (the Zotac G31MAT/G43 _ITEM.BIN records do).  The selector match is
        # the identity; the C analyser applies the same rule.
    return True


def records_in(member, base, rows, want, want_help):
    """Return VT-x record candidates in one member at one base."""
    out = []
    if member.data is None:
        return out
    data = member.data
    for start, end in rows:
        if end == start:
            continue
        first = base + start
        last = base + end
        if last > len(data):
            continue
        for off in range(first, last, RECORD):
            rec = award_item.parse_record(data, off)
            if rec is None or not record_sane(rec):
                continue
            if rec["name"] != want:
                continue
            if want_help is not None and rec["help"] != want_help:
                continue
            out.append(rec)
    return out


def find_item(members, table_rows, vt):
    """Try every member/base and return the candidate set that resolves best."""
    want = (vt["group"] << 8) | vt["index"]
    want_help = None
    if vt["help"] is not None:
        want_help = (vt["help"]["group"] << 8) | vt["help"]["index"]

    trials = []
    for name, member in members.items():
        if member.data is None:
            continue
        bases = [0]
        if member.type_id == 0x5000 and len(member.data) >= 0x20000:
            bases.append(FSEG)
        for base in bases:
            hits = records_in(member, base, table_rows, want, want_help)
            if hits:
                trials.append((len(hits), name, base, hits))
    trials.sort(reverse=True)
    return trials


# ---------------------------------------------------------------------------
# Checksum
# ---------------------------------------------------------------------------
def find_checksum(data):
    """Find the 0x2E/0x2F loop; return coverage or None."""
    prefix = b"\x33\xdb\x32\xe4\xb1"
    at = 0
    while True:
        at = data.find(prefix, at)
        if at < 0:
            return None
        if at + 20 > len(data):
            return None
        pattern = bytearray(b"\x33\xdb\x32\xe4\xb1\x00\x8a\xc1\xe6\x70\xe4\x71"
                            b"\x03\xd8\xfe\xc1\x80\xf9\x00\x75\xf1")
        pattern[5] = data[at + 5]
        pattern[18] = data[at + 18]
        if data[at:at + len(pattern)] == bytes(pattern):
            start = data[at + 5] & 0x7F
            stop = data[at + 18] & 0x7F
            if stop > start:
                return {"site": at, "start": start, "end": stop - 1,
                        "storage_hi": None, "storage_lo": None}
        at += 1


# ---------------------------------------------------------------------------
# One ROM
# ---------------------------------------------------------------------------
def analyse(path):
    image, table, members, order = load_members(path)
    if "_EN_CODE.BIN" not in members or members["_EN_CODE.BIN"].data is None:
        return {"rom": os.path.basename(path), "error": "no decoded _EN_CODE.BIN"}
    en = members["_EN_CODE.BIN"].data
    vt = award_item.find_vt_selector(en)
    if vt is None:
        return {"rom": os.path.basename(path), "error": "no unique VT-x title"}
    system = None
    for entry in order:
        if entry.type_id == 0x5000 and entry.data is not None:
            system = entry
            break
    if system is None:
        return {"rom": os.path.basename(path), "error": "no decoded 0x5000 member"}
    pt = page_table(system.data)
    if pt is None:
        return {"rom": os.path.basename(path),
                "error": "no page table at member 0x1F85D (F000:F85D)"}
    trials = find_item(members, pt["rows"], vt)
    if not trials:
        return {"rom": os.path.basename(path), "error": "no record carries the selector",
                "page_table": {"pointer": "0x%04X" % pt["pointer"],
                               "rows": [("0x%04X" % a, "0x%04X" % b)
                                        for a, b in pt["rows"]]}}
    count, name, base, hits = trials[0]
    checksum = find_checksum(image)
    covers = None
    if checksum is not None:
        covers = checksum["start"] <= hits[0]["cmos_index"] <= checksum["end"]
    return {
        "rom": os.path.basename(path),
        "sha256": hashlib.sha256(image).hexdigest().upper(),
        "members": [{"name": e.name, "type": "0x%04X" % e.type_id,
                     "decoded": None if e.data is None else len(e.data)}
                    for e in order],
        "vt": vt,
        "page_table": {"pointer": "0x%04X" % pt["pointer"],
                       "rows": [("0x%04X" % a, "0x%04X" % b) for a, b in pt["rows"]]},
        "record_member": name,
        "record_base": "0x%05X" % base,
        "record": {
            "offset": "0x%05X" % hits[0]["offset"],
            "status": "0x%04X" % hits[0]["status"],
            "cmos_index": "0x%02X" % hits[0]["cmos_index"],
            "cmos_mask": "0x%04X" % hits[0]["cmos_mask"],
            "cmos_bit": hits[0]["cmos_mask"].bit_length() - 1,
            "item_min": hits[0]["item_min"],
            "item_max": hits[0]["item_max"],
            "bios_default": hits[0]["bios_default"],
            "setup_default": hits[0]["setup_default"],
        },
        "candidates": count,
        "checksum": None if checksum is None else {
            "site": "0x%X" % checksum["site"],
            "start": "0x%02X" % checksum["start"],
            "end": "0x%02X" % checksum["end"],
        },
        "coverage_covers_target": covers,
    }


# ---------------------------------------------------------------------------
# Self-test: synthetic Dell (_ITEM.BIN) and Gigabyte (embedded) layouts
# ---------------------------------------------------------------------------
def _self_test_roms(directory):
    import mk_vtx_fixture

    # Gigabyte shape: records in the 0x5000 F-segment half.
    gigabyte = os.path.join(directory, "gigabyte.rom")
    with open(gigabyte, "wb") as handle:
        handle.write(mk_vtx_fixture.make_award_embedded_item_rom())

    # Dell shape: the same page table in 0x5000, but the records in _ITEM.BIN.
    en, _tables = mk_vtx_fixture.award_en_code_blob()
    item = bytearray(0x1EA0)
    rec = struct.pack("<HBBHHBHHHHBBHHH", 0, 1, 1, 0xFFFF, 0x0010,
                      0x44, 0x0010, 0, 0, 1, 0, 0, 0, 0, (1 << 8) | 2)
    item[0x14BF:0x14BF + RECORD] = rec
    system = bytearray(0x20000)
    banner = b"Phoenix - AwardBIOS v6.00PG\x00"
    system[0x100:0x100 + len(banner)] = banner
    struct.pack_into("<H", system, PAGE_POINTER, 0x0AB3)
    struct.pack_into("<HHH", system, FSEG + 0x0AB3, 0x1410, 0x1523, 0)
    struct.pack_into("<H", system, FSEG + 0x0AB3 + 6, 0xFFFF)
    members = mk_vtx_fixture._lha_member(b"SYSTEM.BIN", 0x5000, len(system),
                                         mk_vtx_fixture.lh5_encode_literals(system))
    members += mk_vtx_fixture._lha_member(b"_EN_CODE.BIN", 0x4029, len(en),
                                          mk_vtx_fixture.lh5_encode_literals(en))
    members += mk_vtx_fixture._lha_member(b"_ITEM.BIN", 0x40B5, len(item),
                                          mk_vtx_fixture.lh5_encode_literals(item))
    dell = os.path.join(directory, "dell.rom")
    with open(dell, "wb") as handle:
        handle.write(mk_vtx_fixture._award_image(members, size=0x80000,
                                                  checksum=mk_vtx_fixture._award_checksum_loop(0x10, 0x2E)))
    return dell, gigabyte


def self_test():
    with tempfile.TemporaryDirectory(prefix="award_embedded_") as directory:
        dell, gigabyte = _self_test_roms(directory)
        d = analyse(dell)
        assert d["record_member"] == "_ITEM.BIN", d
        assert d["record"]["offset"] == "0x014BF", d
        assert d["record"]["cmos_index"] == "0x44", d
        assert d["record"]["cmos_mask"] == "0x0010", d
        assert d["record"]["status"] == "0x0000", d
        assert d["coverage_covers_target"] is False, d
        g = analyse(gigabyte)
        assert g["record_member"] == "SYSTEM.BIN", g
        assert g["record"]["offset"] == "0x1034E", g
        assert g["record"]["cmos_index"] == "0x1B", g
        assert g["record"]["cmos_mask"] == "0x0004", g
        assert g["record"]["cmos_bit"] == 2, g
        assert g["record"]["status"] == "0x0000", g
        assert g["record"]["bios_default"] == 0 and g["record"]["setup_default"] == 0, g
        assert g["coverage_covers_target"] is True, g
    print("self-test: ok (Dell _ITEM.BIN+0x14BF 0x44/0x0010; "
          "embedded F000:034E+0x19 0x1B/0x0004)")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("rom", nargs="*", help="Award ROM image(s) to analyse")
    parser.add_argument("--json", help="write the result list as JSON here")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        self_test()
        return 0
    if not args.rom:
        parser.error("give at least one ROM or --self-test")

    results = [analyse(path) for path in args.rom]
    for result in results:
        print(json.dumps(result, indent=2, sort_keys=True))
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(results, handle, indent=2, sort_keys=True)
            handle.write("\n")
        print("wrote %s" % args.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
