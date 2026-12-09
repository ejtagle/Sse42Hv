#!/usr/bin/env python3
"""Parse an Award 4.51PG / 6.00PG "LZH component table" BIOS image.

    python award_parts.py ROM [-o OUTDIR] [--json OUT] [--list] [--no-decode]

The layout is the one the Award BIOS Editor (``awdbedit``, ``awdbedit/bios.cpp``
``biosOpenFile()``) implements, re-derived here from the ROMs rather than copied:

  * the first LZH member starts at the first offset whose ``ptr+2`` begins with
    the three bytes ``-lh``;
  * a member header is ``headerSize:u8, headerSum:u8, method[5]`` then
    ``compressedSize:u32, originalSize:u32, reserved:u16, typeID:u16,
    0x20:u8, 0x01:u8, nameLen:u8, name[nameLen]`` and, after the name,
    ``crc:u16, 0x20:u8, extHeaderSize:u16``; ``headerSize`` counts from the
    byte after ``headerSum``, so the payload starts at ``2 + headerSize``;
  * members are separated by 1 or 2 filler bytes; which one is decided from
    the first two members (the ``LAYOUT_2_2_2`` / ``LAYOUT_2_1_1`` /
    ``LAYOUT_1_1_1`` scheme awdbedit uses);
  * the table ends at a member whose ``headerSize`` is 0x00 or 0xFF.

``headerSum`` is LHA's ``calc_sum`` (sum of bytes, mod 256) over the
``headerSize`` bytes starting at ``ptr+2`` -- used here only as a sanity check,
never as the primary signal, because a wrong ``headerSize`` must be visible.
"""
import argparse
import hashlib
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

try:
    import lh5
except ImportError:
    lh5 = None


def calc_sum(data):
    return sum(data) & 0xFF


class Entry(object):
    __slots__ = ("offset", "header_size", "header_sum", "header_sum_ok", "method",
                 "compressed_size", "original_size", "reserved", "type_id",
                 "name", "crc", "payload_offset", "terminator", "error", "data",
                 "packed_bytes")

    def as_dict(self):
        d = {k: getattr(self, k) for k in self.__slots__ if k != "data"}
        d["sha256"] = hashlib.sha256(self.data).hexdigest().upper() if self.data else None
        return d


def find_table(image, start=0):
    for i in range(start, len(image) - 5):
        if image[i + 2:i + 5] == b"-lh":
            return i
    return None


def parse_header(image, off):
    e = Entry()
    e.offset = off
    e.terminator = False
    e.error = None
    e.data = None
    if off + 2 > len(image):
        e.terminator = True
        return e
    e.header_size = image[off]
    e.header_sum = image[off + 1]
    if e.header_size in (0x00, 0xFF):
        e.terminator = True
        return e
    if off + 2 + e.header_size > len(image):
        e.error = "header runs past EOF"
        e.terminator = True
        return e
    e.header_sum_ok = (calc_sum(image[off + 2:off + 2 + e.header_size]) == e.header_sum)
    e.method = image[off + 2:off + 7].decode("latin-1")
    (e.compressed_size, e.original_size, e.reserved,
     e.type_id) = struct.unpack_from("<IIHH", image, off + 7)
    namelen = image[off + 21]
    e.name = image[off + 22:off + 22 + namelen].decode("latin-1")
    e.crc = struct.unpack_from("<H", image, off + 22 + namelen)[0]
    e.payload_offset = off + 2 + e.header_size
    return e


def valid_header_at(image, off):
    e = parse_header(image, off)
    if e.terminator or not getattr(e, "header_sum_ok", False):
        return None
    if not e.method.startswith("-lh"):
        return None
    if e.compressed_size == 0 or e.original_size == 0:
        return None
    if e.payload_offset + e.compressed_size > len(image):
        return None
    return e


def walk(image, verbose=False):
    """Return (table_offset, skips, entries).

    ``skips`` is the observed number of filler bytes after each member.  Real
    images mix 2 and 1 (awdbedit's ``LAYOUT_2_1_1``), so the filler is decided
    per gap instead of from one global constant.
    """
    table = find_table(image)
    if table is None:
        raise SystemExit("no Award LZH table found (no '-lh' at ptr+2)")
    entries = []
    skips = []
    ptr = table
    while True:
        e = parse_header(image, ptr)
        entries.append(e)
        if e.terminator:
            break
        nxt = e.payload_offset + e.compressed_size
        for skip in (2, 1, 0, 3):
            cand = valid_header_at(image, nxt + skip)
            if cand is not None:
                skips.append(skip)
                ptr = nxt + skip
                break
        else:
            # no further member: the terminator (or trailing bytes) follows
            entries.append(parse_header(image, nxt))
            break
    return table, skips, entries


def decode_all(entries):
    if lh5 is None:
        return
    for e in entries:
        if e.terminator:
            continue
        if e.method != "-lh5-":
            e.error = "unsupported method %r" % e.method
            continue
        packed = e.packed_bytes
        try:
            e.data = lh5.decode_lh5(packed, e.original_size)
        except Exception as exc:  # noqa: BLE001 - report, do not crash
            e.error = "LH5: %s" % exc
            continue
        got = lh5.crc16(e.data)
        if got != e.crc:
            e.error = "CRC mismatch: header 0x%04X != decoded 0x%04X" % (e.crc, got)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Parse an Award LZH component table")
    ap.add_argument("rom")
    ap.add_argument("-o", "--outdir", help="write decoded components here")
    ap.add_argument("--json")
    ap.add_argument("--list", action="store_true", help="print the table only")
    ap.add_argument("--no-decode", action="store_true")
    a = ap.parse_args(argv)

    image = open(a.rom, "rb").read()
    table, layout, entries = walk(image)
    for e in entries:
        if not e.terminator:
            e.packed_bytes = image[e.payload_offset:e.payload_offset + e.compressed_size]
    if not a.no_decode:
        decode_all(entries)

    print("image %s  %d bytes  sha256=%s" % (os.path.basename(a.rom), len(image),
                                             hashlib.sha256(image).hexdigest().upper()))
    print("table at 0x%X, filler layout=%s, %d members + terminator"
          % (table, layout, sum(1 for e in entries if not e.terminator)))
    print("%-8s %-6s %-11s %-8s %-6s %-9s %-9s %s"
          % ("offset", "type", "method", "packed", "orig", "crc", "sum", "name / error"))
    for e in entries:
        if e.terminator:
            print("%-8s %-6s terminator headerSize=0x%02X"
                  % ("0x%X" % e.offset, "-", e.header_size))
            continue
        print("0x%06X 0x%04X %-11s %-8d %-6d %-9s %-9s %s%s"
              % (e.offset, e.type_id, e.method, e.compressed_size, e.original_size,
                 "0x%04X" % e.crc, "ok" if e.header_sum_ok else "BAD", e.name,
                 "" if not e.error else "   <-- " + e.error))

    if a.outdir:
        os.makedirs(a.outdir, exist_ok=True)
        for e in entries:
            if e.terminator or e.data is None:
                continue
            safe = "".join(c if c.isalnum() or c in "._-" else "_" for c in e.name) or "noname"
            path = os.path.join(a.outdir, "%04X_%s" % (e.type_id, safe))
            with open(path, "wb") as fh:
                fh.write(e.data)
        print("wrote %d components to %s"
              % (sum(1 for e in entries if e.data is not None), a.outdir))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as fh:
            json.dump({"image": os.path.basename(a.rom), "size": len(image),
                       "table_offset": table, "filler": layout,
                       "entries": [e.as_dict() for e in entries]}, fh, indent=2)
            fh.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
