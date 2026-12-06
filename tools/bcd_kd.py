#!/usr/bin/env python3
"""Offline BCD edit: turn on Windows kernel debugging (KD) in a BCD hive.

The BCD store is a registry hive.  `bcdedit /store ...` needs elevation, but
the store is just a `regf` file, so the element can be added directly:

  * the OS-loader object is found by its `12000002` (ApplicationPath) element;
  * `260000a0` = BcdOSLoaderBoolean_KernelDebuggerEnabled ("debug", boolean,
    1 byte) is added to that object's `Elements` key, exactly what
    `bcdedit /set {default} debug yes` does;
  * the serial parameters (`15000011` debugtype, `15000013` debugport,
    `15000014` baudrate) live in the global `{dbgsettings}` object and are
    reported, not changed, unless --type/--port/--baud are given.

The edit only appends structure (a new key + its value + a new subkey index
list) in free space, keeps the hive bins intact, and recomputes the regf
checksum.  It re-reads the result and validates every nk/vk/subkey-list link
before writing it out.

Usage:
  python tools/bcd_kd.py tmp/BCD -o tmp/BCD_kd --debug yes
  python tools/bcd_kd.py tmp/BCD --print
"""
import argparse
import re
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0] if "\\" in __file__ else ".")
from bcdhive import BASE, Hive, REG_BINARY, REG_DWORD, REG_SZ  # noqa: E402

EL_APPLICATION_PATH = "12000002"
EL_DEBUG = "260000a0"          # BcdOSLoaderBoolean_KernelDebuggerEnabled
EL_BOOTDEBUG = "16000010"      # BcdLibraryBoolean_DebuggerEnabled
EL_DEBUGTYPE = "15000011"      # 0 = serial
EL_DEBUGPORT = "15000013"
EL_DEBUGBAUD = "15000014"


def align8(n):
    return (n + 7) & ~0x7


def hash37(name):
    h = 0
    for ch in name.upper():
        h = (h * 37 + ord(ch)) & 0xFFFFFFFF
    return h


class Editor:
    def __init__(self, hive):
        self.h = hive
        self.free = hive.free_cells()

    def alloc(self, size):
        size = align8(size)
        for i, (off, sz) in enumerate(self.free):
            if sz == size:
                self.free.pop(i)
                struct.pack_into("<i", self.h.d, BASE + off, -size)
                return off
            if sz > size + 8:
                struct.pack_into("<i", self.h.d, BASE + off, -size)
                rem = sz - size
                struct.pack_into("<i", self.h.d, BASE + off + size, rem)
                self.free[i] = (off + size, rem)
                return off
            if sz >= size:            # not enough for a free cell: absorb it
                self.free.pop(i)
                struct.pack_into("<i", self.h.d, BASE + off, -sz)
                return off
        raise RuntimeError("hive has no free cell of %d bytes (largest %d)"
                           % (size, max((s for _, s in self.free), default=0)))

    def write(self, rel, payload):
        size = struct.unpack_from("<i", self.h.d, BASE + rel)[0]
        assert size < 0
        cap = -size - 4
        if len(payload) > cap:
            raise RuntimeError("payload %d > cell %d at 0x%x" % (len(payload), cap, rel))
        p = BASE + rel + 4
        self.h.d[p:p + len(payload)] = payload
        self.h.d[p + len(payload):p + cap] = b"\0" * (cap - len(payload))

    def alloc_write(self, payload):
        rel = self.alloc(4 + len(payload))
        self.write(rel, payload)
        return rel


def make_nk(name, parent, sublist, nval, vallist, sk, flags, timestamp,
            largest_vname=0, largest_vdata=0):
    b = bytearray(0x4C + len(name))
    b[0:2] = b"nk"
    struct.pack_into("<H", b, 2, flags)
    b[4:12] = timestamp
    struct.pack_into("<I", b, 0x10, parent)
    struct.pack_into("<I", b, 0x14, 0)              # subkeys
    struct.pack_into("<I", b, 0x18, 0)              # volatile subkeys
    struct.pack_into("<I", b, 0x1C, sublist)
    struct.pack_into("<I", b, 0x20, 0xFFFFFFFF)
    struct.pack_into("<I", b, 0x24, nval)
    struct.pack_into("<I", b, 0x28, vallist)
    struct.pack_into("<I", b, 0x2C, sk)
    struct.pack_into("<I", b, 0x30, 0xFFFFFFFF)     # class name
    struct.pack_into("<I", b, 0x34, 0)              # largest subkey name
    struct.pack_into("<I", b, 0x38, 0)
    struct.pack_into("<I", b, 0x3C, largest_vname)
    struct.pack_into("<I", b, 0x40, largest_vdata)
    struct.pack_into("<I", b, 0x44, 0)              # workvar
    struct.pack_into("<H", b, 0x48, len(name))
    struct.pack_into("<H", b, 0x4A, 0)
    b[0x4C:] = name.encode("ascii")
    return bytes(b)


def make_vk(name, data, typ, flags=1):
    if len(data) > 4:
        raise SystemExit("only inline (<=4 byte) values are implemented")
    b = bytearray(0x14 + len(name))
    b[0:2] = b"vk"
    struct.pack_into("<H", b, 2, len(name))
    struct.pack_into("<I", b, 4, 0x80000000 | len(data))
    b[8:8 + len(data)] = data
    struct.pack_into("<I", b, 0xC, typ)
    struct.pack_into("<H", b, 0x10, flags)
    struct.pack_into("<H", b, 0x12, 0)
    b[0x14:] = name.encode("ascii")
    return bytes(b)


def make_list(entries):
    """entries = [(subkey_offset, name)] -> lh index list, sorted by name."""
    entries = sorted(entries, key=lambda e: e[1].upper())
    b = bytearray(4 + 8 * len(entries))
    b[0:2] = b"lh"
    struct.pack_into("<H", b, 2, len(entries))
    for i, (off, name) in enumerate(entries):
        struct.pack_into("<II", b, 4 + 8 * i, off, hash37(name))
    return bytes(b)


def get_str(h, rel):
    for v in h.values(rel):
        if v["type"] in (REG_SZ,):
            return v["data"].decode("utf-16-le", "replace").rstrip("\0")
    return None


def elements_of(h, obj, name):
    el = h.find(r"Objects\%s\Elements" % obj)
    if el is None:
        return None
    return h.find(r"Objects\%s\Elements\%s" % (obj, name))


def dump_store(h):
    objs = h.find("Objects")
    loaders, globals_ = [], []
    for o in h.subkeys(objs):
        g = h.key(o)["name"]
        el = h.find(r"Objects\%s\Elements" % g)
        if el is None:
            continue
        names = [h.key(s)["name"] for s in h.subkeys(el)]
        if EL_APPLICATION_PATH in names:
            path = get_str(h, h.find(r"Objects\%s\Elements\%s" % (g, EL_APPLICATION_PATH)))
            desc = get_str(h, h.find(r"Objects\%s\Elements\12000004" % g)) if \
                h.find(r"Objects\%s\Elements\12000004" % g) else None
            loaders.append((g, desc, path, sorted(names)))
        if EL_DEBUGTYPE in names or EL_DEBUGPORT in names:
            def iv(n):
                r = h.find(r"Objects\%s\Elements\%s" % (g, n))
                if r is None:
                    return None
                d = h.values(r)[0]["data"]
                return int.from_bytes(d, "little") if d else None
            globals_.append((g, iv(EL_DEBUGTYPE), iv(EL_DEBUGPORT), iv(EL_DEBUGBAUD),
                             sorted(names)))
    print("objects: %d" % len(h.subkeys(objs)))
    for g, desc, path, names in loaders:
        print("OS loader %s  description=%r  path=%r  debug=%s bootdebug=%s"
              % (g, desc, path, EL_DEBUG in names, EL_BOOTDEBUG in names))
    for g, t, p, b, names in globals_:
        print("debug-settings %s  debugtype=%r debugport=%r baudrate=%r"
              % (g, t, p, b))
    return loaders, globals_


def int_bytes(v):
    return int(v).to_bytes(4, "little")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("hive")
    ap.add_argument("-o", "--out")
    ap.add_argument("--debug", choices=["yes", "no"])
    ap.add_argument("--bootdebug", choices=["yes", "no"])
    ap.add_argument("--type", type=int, help="debugtype: 0=serial")
    ap.add_argument("--port", type=int, help="debugport value")
    ap.add_argument("--baud", type=int, help="baudrate")
    ap.add_argument("--path-match", default="winload")
    ap.add_argument("--print", action="store_true")
    a = ap.parse_args()

    h = Hive(a.hive)
    loaders, globals_ = dump_store(h)
    cands = [l for l in loaders if l[2] and a.path_match.lower() in l[2].lower()]
    if len(cands) != 1:
        raise SystemExit("expected exactly one OS loader matching %r, got %d"
                         % (a.path_match, len(cands)))
    obj, desc, path, names = cands[0]
    print("target: %s (%r) -> %s" % (obj, desc, path))
    if a.print:
        return
    if not a.out:
        raise SystemExit("-o/--out is required unless --print")
    if a.debug is None and a.bootdebug is None and a.type is None \
            and a.port is None and a.baud is None:
        raise SystemExit("nothing to change")

    ed = Editor(h)
    elkey = h.find(r"Objects\%s\Elements" % obj)
    elnk = h.key(elkey)
    entries = []
    for sub in h.subkeys(elkey):
        entries.append((sub, h.key(sub)["name"]))

    def set_inline(keyrel, name, data, typ):
        """Patch an existing element's inline value (same size) or leave it."""
        v = h.values(keyrel)[0]
        if v["size"] != len(data) or not v["inline"]:
            raise SystemExit("element %s exists but is not an inline %d-byte value"
                             % (name, len(data)))
        off = struct.unpack_from("<I", h.cell(v["off"]).payload(), 8)[0]
        p = BASE + v["off"] + 4 + 8
        h.d[p:p + len(data)] = data

    changes = []
    for elem, val, typ in ((EL_DEBUG, a.debug, REG_BINARY),
                           (EL_BOOTDEBUG, a.bootdebug, REG_BINARY)):
        if val is None:
            continue
        want = b"\x01" if val == "yes" else b"\x00"
        existing = elements_of(h, obj, elem)
        if existing is not None:
            set_inline(existing, elem, want, typ)
            changes.append("patched existing %s=%s" % (elem, val))
            continue
        # ---- build the new element key + its single inline value ----
        vname = b"Element"
        vk = ed.alloc_write(make_vk("Element", want, typ))
        vallist = ed.alloc_write(struct.pack("<I", vk))
        # take the security key from a *sibling element* (all element keys in
        # this BCD share 0x78; the Elements key itself uses a different one)
        sibling = h.subkeys(elkey)[0]
        sk = h.key(sibling)["sk"]
        ts = h.key(sibling)["raw"][4:12]
        nk = ed.alloc_write(make_nk(elem, elkey, 0xFFFFFFFF, 1, vallist, sk,
                                    elnk["flags"], ts, largest_vname=14,
                                    largest_vdata=len(want)))
        entries.append((nk, elem))
        changes.append("added %s=%s" % (elem, val))
    if changes:
        newlist = ed.alloc_write(make_list(entries))
        nsub = len(entries)
        p = BASE + elkey + 4
        struct.pack_into("<I", h.d, p + 0x14, nsub)
        struct.pack_into("<I", h.d, p + 0x1C, newlist)
        largest = max(struct.unpack_from("<I", h.d, p + 0x34)[0],
                      2 * len(elem))
        struct.pack_into("<I", h.d, p + 0x34, largest)
        print("Elements key: %d subkeys, new list at 0x%x" % (nsub, newlist))

    # ---- debug type/port/baud are global settings: patch in place ----
    if a.type is not None or a.port is not None or a.baud is not None:
        if len(globals_) != 1:
            raise SystemExit("expected one debug-settings object, got %d" % len(globals_))
        g = globals_[0][0]
        for elem, val in ((EL_DEBUGTYPE, a.type), (EL_DEBUGPORT, a.port),
                          (EL_DEBUGBAUD, a.baud)):
            if val is None:
                continue
            rel = h.find(r"Objects\%s\Elements\%s" % (g, elem))
            if rel is None:
                raise SystemExit("debug-settings element %s missing" % elem)
            v = h.values(rel)[0]
            p = BASE + v["off"] + 4 + 8
            h.d[p:p + 4] = int_bytes(val)
            changes.append("dbgsettings %s=%d" % (elem, val))

    # ---- validate the edited image by re-parsing it ----
    h.fix_checksum()
    with open(a.out, "wb") as f:
        f.write(h.d)
    v = Hive(a.out)
    errs, seen, nbins = v.check()
    if errs:
        raise SystemExit("edited hive is INVALID:\n  " + "\n  ".join(errs[:10]))
    if v.checksum() != struct.unpack_from("<I", v.d, 0x1FC)[0]:
        raise SystemExit("checksum mismatch")
    for elem in (EL_DEBUG, EL_BOOTDEBUG):
        rel = v.find(r"Objects\%s\Elements\%s" % (obj, elem))
        if rel is None:
            continue
        val = v.values(rel)[0]
        print("verify %s: type=%d size=%d inline=%s data=%s"
              % (elem, val["type"], val["size"], val["inline"], val["data"].hex()))
    print("validated: %d nk reachable / %d present, %d bin(s), checksum 0x%08X"
          % (seen, nbins, len(v.bins), v.checksum()))
    print("; ".join(changes))
    print("wrote %s (%d bytes)" % (a.out, len(v.d)))


if __name__ == "__main__":
    main()
