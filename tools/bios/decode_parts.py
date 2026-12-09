#!/usr/bin/env python3
"""Decode every AMIBIOS8 part in the ROM with the Python LH5 decoder.

    python decode_parts.py [outdir]

Walks the "AMIBIOSC" part chain (ami_parts.py), decompresses each LH5 part
(lh5.py) and writes `<id>_<name>.bin` plus `manifest.json` into `out/decoded/`
by default.  This replaces the bios_extract/Mmtool detour of doc §4/§13: the
container was never a 4 KiB block format, it is Intel microcode plus these parts.

Every decoded module is verified three ways:
  * the LH5 decoder must consume the packed length without running past it;
  * the decoded length must equal the header's ExpSize exactly;
  * STORED parts must be byte-identical to their payload.
"""
import hashlib
import json
import os
import sys

import ami_parts
import lh5
import rompath

OUT_DEFAULT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "decoded")


def main(argv):
    outdir = argv[1] if len(argv) > 1 else OUT_DEFAULT
    rom, rom_sha = rompath.verify()
    image = open(rom, "rb").read()
    print("rom    : %s" % rom)
    print("sha256 : %s" % rom_sha)
    os.makedirs(outdir, exist_ok=True)

    abc_off, abc, parts = ami_parts.walk_parts(image)
    print("ABC    : @%06X version=%r crc_len=%d crc32=%08X begin=%04X:%04X"
          % (abc_off, abc["version"], abc["crc_len"], abc["crc32"],
             abc["begin_hi"], abc["begin_lo"]))
    print("parts  : %d" % len(parts))
    print()

    hdr = "%-3s %-6s %-22s %-8s %8s %8s  %-10s %s"
    print(hdr % ("#", "rom", "name", "id", "packed", "expanded", "result", "sha256[:16]"))
    print("-" * 118)

    manifest = {"rom": os.path.basename(rom), "rom_sha256": rom_sha,
                "abc_offset": "0x%06X" % abc_off, "abc": abc, "modules": []}
    ok = fail = stored = 0
    for part in parts:
        payload = part.payload(image)
        entry = {"index": part.index, "part_id": "0x%02X" % part.part_id,
                 "name": part.name(), "rom_offset": "0x%06X" % part.offset,
                 "data_offset": "0x%06X" % part.data_offset,
                 "stored": part.stored, "packed_size": len(payload),
                 "expanded_size": part.exp_size}
        if part.stored:
            data = payload
            result = "stored"
            stored += 1
        else:
            try:
                data = lh5.decode_lh5(payload, part.exp_size)
                result = "LH5 ok"
                ok += 1
            except lh5.LH5Error as exc:
                data = b""
                result = "LH5 FAIL"
                entry["error"] = str(exc)
                fail += 1
        if data:
            entry["sha256"] = hashlib.sha256(data).hexdigest().upper()
            entry["written"] = "%02X_%s.bin" % (part.part_id,
                                                "".join(ch if ch.isalnum() else "_"
                                                        for ch in part.name()))
            with open(os.path.join(outdir, entry["written"]), "wb") as fh:
                fh.write(data)
        else:
            entry["sha256"] = None
        manifest["modules"].append(entry)
        print("%-3d %-6X %-22s %-8s %8d %8d  %-10s %s"
              % (part.index, part.offset, part.name(), "0x%02X" % part.part_id,
                 len(payload), part.exp_size, result,
                 (entry["sha256"] or "-")[:16]))

    with open(os.path.join(outdir, "manifest.json"), "w") as fh:
        json.dump(manifest, fh, indent=2)
    print()
    print("decoded %d, stored %d, failed %d -> %s" % (ok, stored, fail, outdir))
    return 0 if fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
