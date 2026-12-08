#!/usr/bin/env python3
"""AMI/Award CMOS checksums: locate them in a decoded SLAB, verify a CMOS dump.

    python cmos_checksum.py analyze <1B_SLAB.bin> [--json]
    python cmos_checksum.py verify --core ami|award --cmos <256-byte image>
                                  [--flip 0xAA:0x80] [--json]
    python cmos_checksum.py selftest

`analyze` is the read-only ROM side: it reproduces the derivation of the two
AMIBIOS8 sums from a decoded SLAB (the file decode_parts.py writes as
out/decoded/1B_SLAB.bin):

  0x2E/0x2F : plain 16-bit sum of logical CMOS 0x10..0x2D, stored big-endian
  0x3E/0x3F : plain 16-bit sum of logical CMOS 0x37..0xF5 minus an exclusion
              table (0x3E 0x3F 0x54 0x58 0x59 0x60 0x6E 0x70 0x79 0xA3 0xA9
              0xB7..0xEF 0xF4 0xF5), stored big-endian

`verify` is the runtime side used by the toggle feature: it takes a 256-byte
CMOS image (logical index = byte index; >= 0x80 is the extended bank), and
reports whether the stored checksums already agree with the algorithm.  That
comparison is the hard precondition: a write is only allowed when the
unmodified image verifies.

Nothing in this tool writes CMOS, a ROM, or any device: it only reads bytes
given to it, and with --flip it prints the resulting checksum bytes.
"""
import argparse
import json
import struct
import sys

# --------------------------------------------------------------------------
# The algorithm, shared by every one of the ten AMI P5G41T-M LX builds and by
# 1101.  Logical index, not port index: >= 0x80 goes to extended ports 0x72/0x73
# as index-0x80.
AMI_EXCLUDED = set(
    [0x2E, 0x2F, 0x33, 0x34, 0x35, 0x36, 0x3E, 0x3F,
     0x54, 0x58, 0x59, 0x60, 0x6E, 0x70, 0x79, 0xA3, 0xA9]
    + list(range(0xB7, 0xF0))          # 0xB7..0xEF
    + [0xF4, 0xF5]
)


def ami_sum1(cmos):
    """0x2E/0x2F: sum of logical 0x10..0x2D."""
    return sum(cmos[0x10:0x2E]) & 0xFFFF


def ami_sum2(cmos):
    """0x3E/0x3F: sum of logical 0x37..0xF5 minus the exclusion list."""
    return sum(cmos[i] for i in range(0x37, 0xF6) if i not in AMI_EXCLUDED) & 0xFFFF


def award_sum1(cmos):
    """Award 6.00PG: sum of logical 0x10..0x2D."""
    return sum(cmos[0x10:0x2E]) & 0xFFFF


def be16(value):
    return (value >> 8) & 0xFF, value & 0xFF


def check_ami(cmos):
    s1, s2 = ami_sum1(cmos), ami_sum2(cmos)
    a, b = be16(s1)
    c, d = be16(s2)
    return {
        "sum1": s1,
        "sum1_stored": (cmos[0x2E] << 8) | cmos[0x2F],
        "sum1_ok": cmos[0x2E] == a and cmos[0x2F] == b,
        "sum2": s2,
        "sum2_stored": (cmos[0x3E] << 8) | cmos[0x3F],
        "sum2_ok": cmos[0x3E] == c and cmos[0x3F] == d,
        "covers_0xAA": 0xAA not in AMI_EXCLUDED,
    }


def check_award(cmos):
    s = award_sum1(cmos)
    a, b = be16(s)
    return {
        "sum1": s,
        "sum1_stored": (cmos[0x2E] << 8) | cmos[0x2F],
        "sum1_ok": cmos[0x2E] == a and cmos[0x2F] == b,
    }


# --------------------------------------------------------------------------
# Read-only analysis of a decoded AMIBIOS8 SLAB.
def parse_slab(data):
    entries, headersize = struct.unpack_from("<HH", data, 0)
    blocks, names, spans = [], [], []
    for i in range(entries):
        dest, fl = struct.unpack_from("<II", data, 4 + 8 * i)
        blocks.append((dest, fl & 0x7FFFFFFF, bool(fl & 0x80000000)))
    p = 8 * entries + 37
    while p + 4 < headersize:
        segtype = data[p]
        dtor = struct.unpack_from("<H", data, p + 1)[0]
        end = data.find(b"\x00", p + 3)
        if end < 0 or end == p + 3:
            break
        names.append((data[p + 3:end].decode("latin-1"), segtype, dtor))
        p = end + 1
    off = headersize
    for i, (dest, length, has_data) in enumerate(blocks):
        if has_data:
            nm = names[i][0] if i < len(names) else "block%02d" % i
            spans.append((off, off + length, dest, i, length, nm))
            off += length
    return spans


def analyze(path):
    data = open(path, "rb").read()
    run = [s for s in parse_slab(data) if s[5] == "RUN_CSEG"]
    if not run:
        raise SystemExit("no RUN_CSEG block in %s" % path)
    b = data[run[0][0]:run[0][1]]
    out = {"slab": path, "run_cseg_file": "0x%05X" % run[0][0]}

    # writer: pushal ; mov cx,0x1E ; mov si,0x10
    w = b.find(bytes.fromhex("6660b91e00be1000"))
    if w < 0:
        w = b.find(bytes.fromhex("60b91e00be1000"))
    if w < 0:
        raise SystemExit("checksum writer not found")
    pv = b.rfind(bytes.fromhex("2e8b0e"), max(0, w - 0x20), w)
    vw = struct.unpack_from("<H", b, pv + 3)[0]
    out.update(writer_ip="0x%04X" % w, writer_var="0x%04X" % vw,
               writer_var_value="0x%04X" % struct.unpack_from("<H", b, vw)[0])

    # verifier: [pushal] ; mov cx,0x1E ; mov si,0x10 ; push cs ; call
    v = b.find(bytes.fromhex("60b91e00be10000ee8"))
    if v < 0:
        v = b.find(bytes.fromhex("b91e00be10000ee8"))
    out["verifier_ip"] = "0x%04X" % v if v >= 0 else None

    # bound variable of the verifier: mov cx, cs:[vv] ; sub cx,0x36 ; mov si,0x37
    import re
    m = re.search(rb"\x2e\x8b\x0e(..)\x83\xe9\x36\xbe\x37\x00",
                  b[(v if v >= 0 else 0):])
    if m:
        vv = struct.unpack("<H", m.group(1))[0]
        out.update(verifier_var="0x%04X" % vv,
                   verifier_var_static="0x%04X" % struct.unpack_from("<H", b, vv)[0])

    # exclusion table
    t = b.find(bytes.fromhex("2e002f0033003400350036003e003f00"))
    excl = []
    while t >= 0:
        wv = struct.unpack_from("<H", b, t)[0]
        if wv == 0:
            break
        excl.append(wv)
        t += 2
    out["exclusions"] = ["0x%02X" % x for x in excl]
    out["exclusion_count"] = len(excl)
    out["covers_0xAA"] = 0xAA not in excl
    v = int(out["writer_var_value"], 16)
    out["writer_second_range"] = "0x37..0x%02X" % v
    out["effective_second_range"] = "0x37..0xF3 (0xF4 and 0xF5 are excluded)"
    return out


# --------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    a = sub.add_parser("analyze", help="locate the checksums in a decoded SLAB")
    a.add_argument("slab")
    a.add_argument("--json", action="store_true")

    v = sub.add_parser("verify", help="verify (and optionally pre-compute) a CMOS image")
    v.add_argument("--core", choices=("ami", "award"), required=True)
    v.add_argument("--cmos", required=True, help="256-byte logical CMOS image")
    v.add_argument("--flip", help="index:mask, e.g. 0xAA:0x80 (prints only)")
    v.add_argument("--json", action="store_true")

    s = sub.add_parser("selftest", help="synthetic image; never touches hardware")
    s.add_argument("--json", action="store_true")

    args = ap.parse_args(argv)

    if args.cmd == "analyze":
        out = analyze(args.slab)
        if args.json:
            print(json.dumps(out, indent=2))
        else:
            for k, val in out.items():
                if k == "exclusions":
                    print("%-24s %d entries: %s" % (k, len(val), " ".join(val)))
                else:
                    print("%-24s %s" % (k, val))
        return 0

    if args.cmd == "selftest":
        cmos = bytearray(256)
        for i in range(0x10, 0x2E):
            cmos[i] = (i * 7 + 3) & 0xFF
        for i in range(0x10, 0x40):
            if i not in (0x2E, 0x2F, 0x3E, 0x3F):
                cmos[i] = (i * 7 + 3) & 0xFF
        s1 = ami_sum1(cmos)
        s2 = ami_sum2(cmos)
        cmos[0x2E], cmos[0x2F] = be16(s1)
        cmos[0x3E], cmos[0x3F] = be16(s2)
        before = check_ami(cmos)
        # the toggle: flip bit 7 of 0xAA, update only 0x3E/0x3F
        cmos[0xAA] ^= 0x80
        s2b = ami_sum2(cmos)
        cmos[0x3E], cmos[0x3F] = be16(s2b)
        after = check_ami(cmos)
        ok = before["sum1_ok"] and before["sum2_ok"] and after["sum1_ok"] and after["sum2_ok"]
        out = {"before": before, "after_flip": after, "pass": ok}
        print(json.dumps(out, indent=2) if args.json else
              "selftest: %s (sum1/sum2 verified before and after the 0xAA flip)"
              % ("PASS" if ok else "FAIL"))
        return 0 if ok else 1

    img = open(args.cmos, "rb").read()
    if len(img) != 256:
        raise SystemExit("CMOS image must be exactly 256 bytes (got %d)" % len(img))
    cmos = bytearray(img)
    res = check_ami(cmos) if args.core == "ami" else check_award(cmos)
    res["core"] = args.core
    if args.flip:
        idx, mask = args.flip.split(":")
        idx, mask = int(idx, 0), int(mask, 0)
        cmos[idx] ^= mask
        res["flip"] = {"index": "0x%02X" % idx, "mask": "0x%02X" % mask}
        res["after_flip"] = check_ami(cmos) if args.core == "ami" else check_award(cmos)
        if args.core == "ami":
            res["after_flip"]["write_0x3E"] = "0x%02X" % ((ami_sum2(cmos) >> 8) & 0xFF)
            res["after_flip"]["write_0x3F"] = "0x%02X" % (ami_sum2(cmos) & 0xFF)
        else:
            s = award_sum1(cmos)
            res["after_flip"]["write_0x2E"] = "0x%02X" % ((s >> 8) & 0xFF)
            res["after_flip"]["write_0x2F"] = "0x%02X" % (s & 0xFF)
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        for k, val in res.items():
            print("%-14s %s" % (k, val))
    if args.core == "ami":
        return 0 if (res["sum1_ok"] and res["sum2_ok"]) else 1
    return 0 if res["sum1_ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
