#!/usr/bin/env python3
"""Unpack an "Award/Phoenix self-extracting BIOS update utility" (PE .EXE).

    python award_se.py FILE.EXE [--json OUT] [-v]

What the container actually is (recovered, not assumed -- see
``docs/AWARD_PHOENIX_VTX_TRACE.md``):

  * The .EXE is a normal Win32 PE whose ``.rsrc`` section carries one more
    blob after the real resources.  That blob starts with the 12-byte ASCII
    marker ``$_BIN_FILE_$``.
  * The next 4 bytes are a **little-endian u32 = the length of the zlib
    stream that follows** (measured, ``hdr32 == bytes actually consumed``
    on both samples).
  * From ``marker+16`` the data is an ordinary **zlib** stream.  Its first
    two bytes are ``28 91`` -- which *is* a legal zlib header: CM=8 (deflate),
    CINFO=2 (1 KiB window), FLEVEL=2, FDICT=0, FCHECK=0x11,
    (0x2891 % 31) == 0.  It is only unusual because CINFO is 2 rather than
    the customary 7 (``78 01/9C/DA``).  Skipping those two bytes and
    inflating raw deflate (``-15``) therefore also works, and is what the
    original hand extraction did.
  * The inflated blob is **0x130 bytes of update-package header followed by
    exactly one ROM image**; the package header holds the payload file name
    (``713D1P53.BIN`` / ``713D1S50.BIN``) and a u32 image size at ``+0x28``.

The tool never writes to its input; it writes the ROM, if asked, next to the
output JSON.
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import zlib

MARKER = b"$_BIN_FILE_$"
MARKER_LEN = len(MARKER)
PKG_HDR_SIZE = 0x130
PKG_SIZE_OFF = 0x28
PKG_NAME_OFF = 0x2C
PKG_NAME_MAX = 0x30


def sha256(data):
    return hashlib.sha256(data).hexdigest().upper()


def find_marker(data, start=0):
    """Return the offset of the last ``$_BIN_FILE_$`` whose header is sane.

    The marker can also occur as a plain string inside the extractor's own
    resource/string data, so a candidate is only accepted when the following
    4 bytes look like a length that fits in the file and the next two bytes
    form a valid zlib header.
    """
    hits = []
    pos = start
    while True:
        pos = data.find(MARKER, pos)
        if pos < 0:
            break
        if pos + 16 <= len(data):
            ln = struct.unpack_from("<I", data, pos + 12)[0]
            cmf, flg = data[pos + 16], data[pos + 17]
            zlib_ok = (cmf & 0x0F) == 8 and ((cmf << 8) | flg) % 31 == 0
            fits = 16 + ln <= len(data)
            if zlib_ok and fits:
                hits.append((pos, ln, zlib_ok, fits))
        pos += 1
    return hits


def inflate(data, pos, prefer="zlib"):
    """Inflate the stream at ``pos``; return (out, consumed, codec)."""
    notes = []
    if prefer in ("zlib", "auto"):
        try:
            d = zlib.decompressobj()
            out = d.decompress(data[pos:], 256 << 20)
            if d.eof:
                return out, len(data) - pos - len(d.unused_data), "zlib"
            notes.append("zlib: stream did not terminate")
        except zlib.error as e:
            notes.append("zlib: %s" % e)
    try:
        d = zlib.decompressobj(-15)
        out = d.decompress(data[pos + 2:], 256 << 20)
        if d.eof:
            return out, 2 + len(data) - pos - 2 - len(d.unused_data), "raw-deflate(-15, +2)"
        notes.append("raw-deflate: stream did not terminate")
    except zlib.error as e:
        notes.append("raw-deflate: %s" % e)
    raise SystemExit("cannot inflate payload at 0x%X: %s" % (pos, "; ".join(notes)))


def check_rom(rom):
    """Structural checks that do not depend on the core version."""
    c = {}
    c["size"] = len(rom)
    c["size_is_pow2"] = (len(rom) & (len(rom) - 1)) == 0
    c["reset_vector_offset"] = len(rom) - 16
    c["reset_vector"] = rom[-16:-11].hex(" ").upper()
    #  EA 5B E0 00 F0 -> jmp far F000:E05B is the classic Award reset vector
    c["reset_vector_is_award"] = rom[-16:-11] == b"\xEA\x5B\xE0\x00\xF0"
    c["mrb_signature"] = rom[-11:-6].hex(" ").upper() if len(rom) > 16 else ""
    c["award_marker_count"] = rom.count(b"Award")
    c["phoenix_marker_count"] = rom.count(b"Phoenix")
    c["mrb_count"] = rom.count(b"*MRB*")
    return c


def unpack_package(blob):
    """Split the inflated 0x130-header + image package."""
    if len(blob) < PKG_HDR_SIZE:
        raise SystemExit("inflated blob shorter than the 0x130 package header")
    size = struct.unpack_from("<I", blob, PKG_SIZE_OFF)[0]
    raw_name = blob[PKG_NAME_OFF:PKG_NAME_OFF + PKG_NAME_MAX].split(b"\x00")[0]
    name = raw_name.decode("latin-1", "replace")
    ok = (PKG_HDR_SIZE + size == len(blob))
    return {
        "header_size": PKG_HDR_SIZE,
        "declared_image_size": size,
        "payload_name": name,
        "exact_fit": ok,
        "header_hex": blob[:PKG_HDR_SIZE].hex().upper(),
        "rom": blob[PKG_HDR_SIZE:] if ok else None,
    }


def analyse(path, verbose=False):
    data = open(path, "rb").read()
    rec = {
        "file": os.path.basename(path),
        "size": len(data),
        "sha256": sha256(data),
    }
    hits = find_marker(data)
    if not hits:
        rec["ok"] = False
        rec["error"] = "no $_BIN_FILE_$ candidate with a valid zlib header"
        return rec, None
    pos, ln, _, _ = hits[-1]
    rec["marker_offset"] = pos
    rec["marker_count"] = len(hits)
    rec["marker_candidates"] = [h[0] for h in hits]
    rec["declared_stream_len"] = ln
    blob, consumed, codec = inflate(data, pos + 16)
    rec["codec"] = codec
    rec["zlib_header"] = data[pos + 16:pos + 18].hex(" ").upper()
    rec["zlib_header_decode"] = {
        "CM": data[pos + 16] & 0x0F,
        "CINFO": data[pos + 16] >> 4,
        "FLEVEL": data[pos + 17] >> 6,
        "FDICT": (data[pos + 17] >> 5) & 1,
        "FCHECK_ok": ((data[pos + 16] << 8) | data[pos + 17]) % 31 == 0,
    }
    rec["stream_consumed"] = consumed
    rec["declared_stream_len_matches"] = (consumed == ln)
    rec["inflated_size"] = len(blob)
    rec["inflated_sha256"] = sha256(blob)
    pkg = unpack_package(blob)
    rec["package"] = {k: v for k, v in pkg.items() if k != "rom"}
    rom = pkg["rom"]
    rec["rom"] = None
    if rom is not None:
        rec["rom"] = check_rom(rom)
        rec["rom"]["sha256"] = sha256(rom)
        rom = rom
    rec["ok"] = rom is not None
    if verbose:
        print(json.dumps(rec, indent=2))
    return rec, rom


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("files", nargs="+")
    ap.add_argument("--json", help="write the record(s) here")
    ap.add_argument("--rom-dir", help="write the extracted ROM(s) here")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args(argv)

    recs, roms = [], []
    for f in a.files:
        rec, rom = analyse(f, a.verbose)
        recs.append(rec)
        roms.append((rec, rom))
        print("%-16s size=%-8d marker=%s stream=%s inflated=%s rom=%s"
              % (rec["file"], rec["size"],
                 "0x%X" % rec["marker_offset"] if "marker_offset" in rec else "-",
                 rec.get("codec", "-"), rec.get("inflated_size", "-"),
                 rec.get("rom", {}).get("size") if rec.get("rom") else "-"))
        if rec.get("rom"):
            print("                 rom sha256=%s  reset=%s  award_markers=%d"
                  % (rec["rom"]["sha256"], rec["rom"]["reset_vector"],
                     rec["rom"]["award_marker_count"]))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as fh:
            json.dump({"records": recs}, fh, indent=2)
            fh.write("\n")
    if a.rom_dir:
        os.makedirs(a.rom_dir, exist_ok=True)
        for rec, rom in roms:
            if rom is None:
                continue
            base = os.path.splitext(rec["package"]["payload_name"] or rec["file"])[0]
            out = os.path.join(a.rom_dir, base + ".rom")
            with open(out, "wb") as fh:
                fh.write(rom)
            print("wrote %s (%d bytes, sha256=%s)" % (out, len(rom), sha256(rom)))
    if not all(r["ok"] for r in recs):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
