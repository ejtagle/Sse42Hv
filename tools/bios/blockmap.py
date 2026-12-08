#!/usr/bin/env python3
"""Map the real structure of ``0x000C0``-``0x7E751`` (doc §13.7 / §14).

The region is *not* a 4 KiB block codec.  It is two overlapping structures:

  1. ``0x00030``-``0x20838``  the AMI95 part ``0x11`` "P6 Microcode", a run of
     Intel microcode updates.  Each update has the 48-byte Intel header
     (HeaderVersion, UpdateRevision, BCD Date, ProcessorSignature, Checksum,
     LoaderRevision, ProcessorFlags, DataSize, TotalSize) and its dword sum is
     zero.  Updates are packed back-to-back and zero-padded to the next 1 KiB.
     Because the first update is 0x2000 long, most headers land on
     ``0x30 + 0x1000*k`` — which is why their padding looks like
     "zero runs ending on 0xC0 + 0x1000*k" and why adjacent 4 KiB windows of
     identical payloads (same signature, flags 0x10 vs 0x01) share a prefix.

  2. ``0x20840``-``0x7E751``  the AMIBIOS8 part chain (see ami_parts.py): a
     backwards linked list of parts, each with a 20-byte header and an LH5
     compressed payload.  The 4 KiB zero runs at 0xC430 etc. are just zeros
     inside the decoded-microcode data or inside a stored part.

Outputs a table on stdout and ``blockmap.csv`` next to this script.
"""
import csv
import os
import struct
import sys

import ami_parts
import lh5
import rompath

HERE = os.path.dirname(os.path.abspath(__file__))
CONTAINER = (0x0C0, 0x7E751)


def dsum(image, off, n):
    s = 0
    for i in range(0, n, 4):
        s = (s + struct.unpack_from("<I", image, off + i)[0]) & 0xFFFFFFFF
    return s


def microcode_updates(image):
    out = []
    for o in range(0, len(image) - 0x30):
        if image[o:o + 4] != b"\x01\x00\x00\x00":
            continue
        ver, rev, date, sig, chk, lrev, flags, dsize, tsize = \
            struct.unpack_from("<9I", image, o)
        if lrev != 1 or not (0x00000600 <= sig <= 0x000206FF):
            continue
        if not (0x30 <= dsize <= 0x40000 and 0x30 <= tsize <= 0x40000) or tsize < dsize:
            continue
        if o + tsize > len(image) or dsum(image, o, tsize) != 0:
            continue
        out.append({"offset": o, "revision": rev, "date": date, "signature": sig,
                    "checksum": chk, "flags": flags, "data_size": dsize,
                    "total_size": tsize, "end": o + tsize})
    return out


def trailing_zeros(image, off, limit):
    n = 0
    while n < limit and off + limit - 1 - n >= 0 and image[off + limit - 1 - n] == 0:
        n += 1
    return n


def main(argv):
    rom, sha = rompath.verify()
    image = open(rom, "rb").read()
    rows = []

    print("rom    : %s" % rom)
    print("sha256 : %s" % sha)
    print("region : 0x%05X-0x%05X (the doc's 'container', %d bytes)"
          % (CONTAINER[0], CONTAINER[1], CONTAINER[1] - CONTAINER[0]))

    # ---------------------------------------------------------------- microcode
    updates = microcode_updates(image)
    print("\n=== Intel microcode updates (dword-sum validated) ===")
    print("%-8s %-10s %-10s %-10s %-6s %-8s %-8s %-6s %s"
          % ("file", "signature", "revision", "date", "flags", "total", "end", "gap", "gap zeros"))
    for i, u in enumerate(updates):
        nxt = updates[i + 1]["offset"] if i + 1 < len(updates) else u["end"]
        gap = nxt - u["end"]
        zeros = trailing_zeros(image, u["end"], gap) if gap > 0 else 0
        u["gap"] = gap
        print("%08X  %08X   %08X   %08X   0x%02X   0x%05X  0x%06X  %4d B  %d"
              % (u["offset"], u["signature"], u["revision"], u["date"], u["flags"],
                 u["total_size"], u["end"], gap, zeros))
    print("  %d updates, %d bytes of update in 0x%X-0x%X"
          % (len(updates), sum(u["total_size"] for u in updates),
             updates[0]["offset"], updates[-1]["end"]))
    phases = sorted({u["offset"] % 0x400 for u in updates})
    print("  header phase modulo 1 KiB: %s  (all headers are at 0x30 + 0x400*k)"
          % ["0x%X" % p for p in phases])

    # ---------------------------------------------------------------- parts
    abc_off, abc, parts = ami_parts.walk_parts(image)
    print("\n=== AMIBIOS8 parts (ABC header @0x%06X, version %r) ===" % (abc_off, abc["version"]))
    print("%-8s %-4s %-22s %-6s %-7s %8s %8s  %s"
          % ("header", "id", "name", "store", "data", "packed", "expanded", "decodes"))
    for p in parts:
        if p.stored:
            payload = p.payload(image)
            ok = "stored"
        else:
            payload = p.payload(image)
            try:
                lh5.decode_lh5(payload, p.exp_size)
                ok = "LH5 ok"
            except lh5.LH5Error as exc:
                ok = "LH5 fail (%s)" % exc
        print("%08X  0x%02X %-22s %-6s 0x%06X %8d %8d  %s"
              % (p.offset, p.part_id, p.name(), "yes" if p.stored else "no",
                 p.data_offset, len(payload), p.exp_size, ok))

    # ---------------------------------------------------------------- 4 KiB grid
    total = CONTAINER[1] - CONTAINER[0]
    print("\n=== 4 KiB grid over the container (what each 'block' really is) ===")

    def owner(off):
        for u in updates:
            if u["offset"] <= off < u["end"]:
                return "microcode %08X rev %X" % (u["signature"], u["revision"])
        for p in parts:
            n = p.payload_size(image)
            if p.offset <= off < p.data_offset + n:
                return "part 0x%02X %s" % (p.part_id, p.name())
        return "unassigned"

    print("%-4s %-8s %-6s %-16s %s" % ("blk", "offset", "used", "first 16 bytes", "owner of block start"))
    k = 0
    while k * 0x1000 < total:
        off = CONTAINER[0] + k * 0x1000
        n = min(0x1000, CONTAINER[1] - off)
        blk = image[off:off + n]
        used = max((i for i, b in enumerate(blk) if b), default=-1) + 1
        own = owner(off)
        print("%-4d %08X %-6d %-16s %s" % (k, off, used, blk[:16].hex(' '), own[:60]))
        rows.append({"block": k, "offset": "0x%06X" % off, "length": n, "used": used,
                     "first16": blk[:16].hex(' '), "owner": own})
        k += 1

    csv_path = os.path.join(HERE, "blockmap.csv")
    with open(csv_path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=["block", "offset", "length", "used", "first16", "owner"])
        w.writeheader()
        w.writerows(rows)
    print("\nwrote %s (%d rows)" % (csv_path, len(rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
