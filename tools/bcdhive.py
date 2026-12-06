#!/usr/bin/env python3
"""Read (and, later, edit) a Windows registry hive (`regf`) such as a BCD store.

Only what a BCD needs: the header, hbin walking, nk/vk/sk cells and the
lf/lh/li/ri subkey lists.  No value-type interpretation beyond raw bytes.

Usage:  python tools/bcdhive.py <hive> [--tree] [--values <path>]
"""
import struct
import sys

BASE = 0x1000          # first hbin, immediately after the 4 KiB header
REG_NONE, REG_SZ, REG_EXPAND_SZ, REG_BINARY, REG_DWORD = 0, 1, 2, 3, 4
REG_MULTI_SZ, REG_QWORD = 7, 11


class Cell:
    __slots__ = ("h", "off", "size")

    def __init__(self, h, off, size):
        self.h, self.off, self.size = h, off, size

    @property
    def allocated(self):
        return self.size < 0

    def payload(self):
        assert self.allocated
        return self.h.d[self.off + 4:self.off - self.size]


class Hive:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.d = bytearray(f.read())
        if self.d[:4] != b"regf":
            raise SystemExit("%s is not a regf hive" % path)
        self.root = struct.unpack_from("<I", self.d, 0x24)[0]
        self.bins = []
        off = BASE
        while off + 0x20 <= len(self.d) and self.d[off:off + 4] == b"hbin":
            size = struct.unpack_from("<I", self.d, off + 8)[0]
            if not size:
                break
            self.bins.append((off, size))
            off += size
        self.slack = off                     # first byte not covered by an hbin

    # ---- cells ---------------------------------------------------------
    def cell(self, rel):
        off = BASE + rel
        size = struct.unpack_from("<i", self.d, off)[0]
        return Cell(self, off, size)

    def payload(self, rel):
        return self.cell(rel).payload()

    def free_cells(self):
        """[(offset, size)] of free cells, in address order."""
        out = []
        for base, blen in self.bins:
            p = base + 0x20
            end = base + blen
            while p + 4 <= end:
                size = struct.unpack_from("<i", self.d, p)[0]
                if size == 0:
                    break
                if size > 0:
                    out.append((p - BASE, size))
                p += abs(size)
        return out

    # ---- keys ----------------------------------------------------------
    def key(self, rel):
        b = self.payload(rel)
        if b[:2] != b"nk":
            raise ValueError("cell 0x%x is %r, not nk" % (rel, b[:2]))
        (flags,) = struct.unpack_from("<H", b, 2)
        nsub, nvol = struct.unpack_from("<II", b, 0x14)
        sub, volsub = struct.unpack_from("<II", b, 0x1C)
        nval, vallist = struct.unpack_from("<II", b, 0x24)
        sk, klass = struct.unpack_from("<II", b, 0x2C)
        namelen, classlen = struct.unpack_from("<HH", b, 0x48)
        name = bytes(b[0x4C:0x4C + namelen]).decode("latin-1")
        return {
            "off": rel, "flags": flags, "nsub": nsub, "nvol": nvol,
            "sublist": sub, "volsublist": volsub, "nval": nval,
            "vallist": vallist, "sk": sk, "class": klass,
            "namelen": namelen, "classlen": classlen, "name": name,
            "raw": b,
        }

    def subkeys(self, rel):
        k = self.key(rel)
        return self._sub_from_list(k["sublist"])

    def _sub_from_list(self, rel):
        if not rel or rel == 0xFFFFFFFF:
            return []
        b = self.payload(rel)
        sig = b[:2]
        if sig in (b"lf", b"lh"):
            n = struct.unpack_from("<H", b, 2)[0]
            return [struct.unpack_from("<I", b, 4 + 8 * i)[0] for i in range(n)]
        if sig == b"li":
            n = struct.unpack_from("<H", b, 2)[0]
            return [struct.unpack_from("<I", b, 4 + 4 * i)[0] for i in range(n)]
        if sig == b"ri":
            n = struct.unpack_from("<H", b, 2)[0]
            out = []
            for i in range(n):
                out.extend(self._sub_from_list(
                    struct.unpack_from("<I", b, 4 + 4 * i)[0]))
            return out
        raise ValueError("bad subkey list %r at 0x%x" % (sig, rel))

    def values(self, rel):
        k = self.key(rel)
        out = []
        if not k["nval"]:
            return out
        b = self.payload(k["vallist"])
        for i in range(k["nval"]):
            out.append(self.value(struct.unpack_from("<I", b, 4 * i)[0]))
        return out

    def value(self, rel):
        b = self.payload(rel)
        if b[:2] != b"vk":
            raise ValueError("cell 0x%x is %r, not vk" % (rel, b[:2]))
        namelen, = struct.unpack_from("<H", b, 2)
        datasize, = struct.unpack_from("<I", b, 4)
        dataoff, = struct.unpack_from("<I", b, 8)
        typ, = struct.unpack_from("<I", b, 0xC)
        flags, = struct.unpack_from("<H", b, 0x10)
        name = bytes(b[0x14:0x14 + namelen]).decode("latin-1")
        if datasize & 0x80000000:
            raw = bytes(b[8:12])[:datasize & 0x7FFFFFFF]
            inline = True
        else:
            raw = bytes(self.payload(dataoff)) if datasize else b""
            inline = False
        return {"off": rel, "name": name, "type": typ, "size": datasize & 0x7FFFFFFF,
                "data": raw, "inline": inline, "flags": flags}

    # ---- path helpers --------------------------------------------------
    def root_key(self):
        return self.key(self.root)

    def find(self, path):
        """path like 'Objects\\{guid}\\Elements' (case-insensitive)."""
        rel = self.root
        if not path:
            return rel
        for comp in path.replace("/", "\\").split("\\"):
            want = comp.lower()
            nxt = None
            for sub in self.subkeys(rel):
                if self.key(sub)["name"].lower() == want:
                    nxt = sub
                    break
            if nxt is None:
                return None
            rel = nxt
        return rel

    def fullname(self, rel):
        parts = []
        while rel != self.root:
            k = self.key(rel)
            parts.append(k["name"])
            rel = struct.unpack_from("<I", k["raw"], 0x10)[0]
        parts.append(self.key(self.root)["name"])
        return "\\".join(reversed(parts))

    # ---- validation ----------------------------------------------------
    def check(self, verbose=False):
        """Walk every allocated cell we can reach and verify the hive."""
        errs = []
        seen = set()

        def walk(rel):
            if rel in seen:
                errs.append("cycle at 0x%x" % rel)
                return
            seen.add(rel)
            try:
                k = self.key(rel)
            except Exception as e:
                errs.append("bad key 0x%x: %s" % (rel, e))
                return
            c = self.cell(rel)
            if c.size > 0:
                errs.append("key 0x%x is in a free cell" % rel)
            if k["nsub"] != len(self.subkeys(rel)):
                errs.append("key %r nsub=%d but list has %d" % (
                    k["name"], k["nsub"], len(self.subkeys(rel))))
            for v in self.values(rel):
                if v["size"] and not v["inline"]:
                    voff = struct.unpack_from("<I", self.cell(v["off"]).payload(), 8)[0]
                    vc = self.cell(voff)
                    if vc.size > 0:
                        errs.append("value %r data in free cell" % v["name"])
            for sub in self.subkeys(rel):
                p = struct.unpack_from("<I", self.key(sub)["raw"], 0x10)[0]
                if p != rel:
                    errs.append("key 0x%x parent=0x%x, reached from 0x%x"
                                % (sub, p, rel))
                walk(sub)

        walk(self.root)
        # every allocated nk must be reachable
        nbins = 0
        for base, blen in self.bins:
            p = base + 0x20
            while p + 4 < base + blen:
                size = struct.unpack_from("<i", self.d, p)[0]
                if size == 0:
                    break
                if size < 0 and self.d[p + 4:p + 6] == b"nk":
                    nbins += 1
                    if (p - BASE) not in seen:
                        errs.append("unreachable nk at 0x%x" % (p - BASE))
                p += abs(size)
        return errs, len(seen), nbins

    def checksum(self):
        s = 0
        for i in range(0, 0x1FC, 4):
            s ^= struct.unpack_from("<I", self.d, i)[0]
        return s & 0xFFFFFFFF

    def fix_checksum(self):
        struct.pack_into("<I", self.d, 0x1FC, self.checksum())

    def save(self, path):
        self.fix_checksum()
        with open(path, "wb") as f:
            f.write(self.d)


def hexdump(b, n=64):
    return " ".join("%02X" % x for x in b[:n])


def fmt(v):
    if v["type"] == REG_SZ:
        return repr(v["data"].decode("utf-16-le", "replace").rstrip("\0"))
    if v["type"] in (REG_DWORD, REG_BINARY) or v["size"] <= 8:
        return v["data"].hex()
    return "%d bytes: %s" % (v["size"], hexdump(v["data"], 32))


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    h = Hive(sys.argv[1])
    print("file=%s size=%d bins=%d slack=0x%x root=0x%x seq=%d/%d checksum=0x%08X"
          % (sys.argv[1], len(h.d), len(h.bins), h.slack, h.root,
             struct.unpack_from("<I", h.d, 4)[0], struct.unpack_from("<I", h.d, 8)[0],
             h.checksum()))
    print("free cells: %d, %d bytes" % (len(h.free_cells()),
                                        sum(s - 4 for _, s in h.free_cells())))
    tree = "--tree" in sys.argv
    want = None
    if "--values" in sys.argv:
        want = sys.argv[sys.argv.index("--values") + 1]
        rel = h.find(want)
        if rel is None:
            raise SystemExit("no such key: " + want)
        print("key %s (0x%x)" % (h.fullname(rel), rel))
        for v in h.values(rel):
            print("  %-20r type=%d size=%d %s" % (v["name"], v["type"], v["size"],
                                                  fmt(v)))
        for sub in h.subkeys(rel):
            k = h.key(sub)
            print("  [%s]" % k["name"])
            for v in h.values(sub):
                print("    %-16r type=%d size=%d %s"
                      % (v["name"], v["type"], v["size"], fmt(v)))
        return
    if tree:
        def walk(rel, depth):
            k = h.key(rel)
            vals = h.values(rel)
            print("%s[%s]  (0x%x, %d subs, %d vals)"
                  % ("  " * depth, k["name"], rel, k["nsub"], k["nval"]))
            for v in vals:
                print("%s  %s=%s" % ("  " * depth, v["name"], fmt(v)))
            for sub in h.subkeys(rel):
                walk(sub, depth + 1)
        walk(h.root, 0)
        return
    errs, seen, nbins = h.check()
    print("check: %d nk reachable of %d present, %d error(s)"
          % (seen, nbins, len(errs)))
    for e in errs[:20]:
        print("  !", e)


if __name__ == "__main__":
    main()
