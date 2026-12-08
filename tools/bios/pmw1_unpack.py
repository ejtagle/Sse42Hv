#!/usr/bin/env python3
"""PMW1 (PMODE/W v1.3x) executable unpacker — read-only, static.

PMW1 is the compressed DOS-extender container produced by PMODE/W's PMWLITE and
used by a number of late-1990s DOS utilities built with Watcom C/C++ (the image
starts with an MZ stub, then a `PMW1` header at e_lfanew).  A vendor flash
utility analysed for `docs/ROM_SELF_ANALYSIS.md` is one of them.

This tool parses the header, decompresses every object and writes the objects
out for disassembly.  It never executes the input and never writes to it.

Format (PMODE/W `docs/pmw1fmt.txt`):

    +0x00 'PMW1'
    +0x04 u8  version_major, u8 version_minor   (minor 0x21 -> 1.33)
    +0x06 u16 flags                             bit0 = objects compressed
    +0x08 u32 entry_object (1-based), u32 entry_point
    +0x10 u32 stack_object,          u32 stack_pointer
    +0x18 u32 object_table_offset (=0x28), u32 object_table_entries
    +0x20 u32 relocation_table_offset,     u32 data_pages_offset
    object entry (24 bytes):
        virtual_size, stored_size, flags, reloc_pos, reloc_block_count,
        uncompressed_size
    relocation block:  u16 actual_size, u16 uncompressed_size, then the table
                       (compressed with the same codec when actual < uncompressed)
    relocation entry (10 bytes): u8 type, u32 source, u8 target_obj, u32 target

The decompressor is a byte-exact port of PMODE/W's DECODE.ASM.  Two details matter:
the bit reservoir is a 32-bit little-endian dword consumed MSB-first, and raw
bytes (the low offset byte) are taken straight from the stream *between* those
dwords — the encoder buffers bits ahead of bytes, which is what makes the
interleaving work.  The 16-bit `loop` counters in DECODE.ASM map to the
(count+1)*2 form below.

Usage:
    python tools/bios/pmw1_unpack.py AFUDOS.EXE --out tmp/afudos
    python tools/bios/pmw1_unpack.py AFUDOS.EXE --info
    python tools/bios/pmw1_unpack.py AFUDOS.EXE --relocs

Self-check: `--info` prints, for every object, the decoded size and how many of
the stored bytes the decoder consumed.  A correct decode consumes exactly the
stored bytes and produces exactly `uncompressed_size`.
"""
import argparse
import hashlib
import struct
import sys


class Pmw1Error(Exception):
    pass


class _BitReader:
    """32-bit LE dwords, consumed MSB-first, with raw bytes taken in between."""

    __slots__ = ("d", "pos", "word", "n")

    def __init__(self, data, pos=0):
        self.d = data
        self.pos = pos
        self.word = 0
        self.n = 0

    def bit(self):
        if self.n == 0:
            if self.pos + 4 > len(self.d):
                raise Pmw1Error("compressed stream ended inside a bit dword")
            self.word = struct.unpack_from("<I", self.d, self.pos)[0]
            self.pos += 4
            self.n = 32
        b = (self.word >> 31) & 1
        self.word = (self.word << 1) & 0xFFFFFFFF
        self.n -= 1
        return b

    def bits(self, k):
        v = 0
        for _ in range(k):
            v = (v << 1) | self.bit()
        return v

    def byte(self):
        if self.pos >= len(self.d):
            raise Pmw1Error("compressed stream ended inside a raw byte")
        b = self.d[self.pos]
        self.pos += 1
        return b


def decode(data, expected_size):
    """Decode one compressed PMW1 object. Returns (bytes, consumed)."""
    r = _BitReader(data)
    out = bytearray()
    out.append(r.byte())                 # first literal, then the reservoir resets
    while True:
        if r.bit() == 0:                 # literal
            out.append(r.byte())
            continue
        bl = r.byte()                    # low offset byte, raw, after the dword
        if r.bit() == 1:                 # '1 ...' -> length >= 3
            if r.bit() == 0:             # '1 0'   -> offset < 0x100
                ebx = bl
            else:                        # '1 1'   -> (count+1)*2 offset bits
                ebx = (r.bits(2 if r.bit() == 0 else 4) << 8) | bl
            dist = ebx + 1
        else:
            if r.bit() == 1:             # '0 1 ...' -> len 2, 11-bit offset
                dist = ((r.bits(3) << 8) | bl) + 1
                _copy(out, dist, 2)
                continue
            if bl == 0:                  # '0 0' with offset 0 = end of stream
                break
            _copy(out, bl, 2)
            continue

        length = None                    # len >= 3: 3..6, then 7..14 or 15..270
        dh = 2
        cl = 4
        while True:
            dh += 1
            if r.bit() == 1:
                length = dh
                break
            cl -= 1
            if cl == 0:
                break
        if length is None:
            if r.bit() == 1:
                length = r.byte() + 15
            else:
                length = r.bits(3) + 7
        _copy(out, dist, length)

    if expected_size is not None and len(out) != expected_size:
        raise Pmw1Error("decoded %d bytes, header says %d" % (len(out), expected_size))
    return bytes(out), r.pos


def _copy(out, dist, n):
    if dist <= 0 or dist > len(out):
        raise Pmw1Error("match distance %d outside the %d bytes produced so far"
                        % (dist, len(out)))
    for _ in range(n):
        out.append(out[len(out) - dist])


class Pmw1Image:
    def __init__(self, path):
        blob = open(path, "rb").read()
        self.path = path
        self.sha256 = hashlib.sha256(blob).hexdigest().upper()
        e = struct.unpack_from("<I", blob, 0x3C)[0]
        if blob[:2] != b"MZ":
            raise Pmw1Error("%s is not an MZ executable" % path)
        if blob[e:e + 4] != b"PMW1":
            raise Pmw1Error("%s has no PMW1 image at e_lfanew=%#x (LE/LX/PE?)"
                            % (path, e))
        self.stub = blob[:e]
        self.image = blob[e:]
        img = self.image
        self.version = (img[4], img[5])
        (self.flags,) = struct.unpack_from("<H", img, 6)
        (self.entry_obj, self.entry_off, self.stack_obj, self.stack_off,
         objtab, nobj, self.rt_off, self.data_off) = struct.unpack_from("<8I", img, 8)
        self.objects = []
        self.bases = []
        base = 0
        pos = self.data_off
        for i in range(nobj):
            vsize, stored, oflags, rpos, rcount, usize = struct.unpack_from(
                "<6I", img, objtab + i * 24)
            self.objects.append(dict(index=i + 1, virtual_size=vsize, stored=stored,
                                     flags=oflags, reloc_pos=rpos, relocs=rcount,
                                     usize=usize,
                                     packed=img[pos:pos + stored]))
            self.bases.append(base)
            base += vsize
            pos += stored
        self.trailer = img[pos:]
        self._decoded = {}

    # -- queries -----------------------------------------------------------
    @property
    def compressed(self):
        return bool(self.flags & 1)

    def decoded(self, index):
        if index not in self._decoded:
            o = self.objects[index - 1]
            data, used = decode(o["packed"], o["usize"])
            self._decoded[index] = (data, used)
        return self._decoded[index]

    def relocations(self):
        """Yield (type, source, target_obj, target) with compressed blocks expanded."""
        img = self.image
        pos = self.rt_off
        while pos + 4 <= self.data_off:
            actual, uncomp = struct.unpack_from("<HH", img, pos)
            pos += 4
            if actual == 0:
                return
            raw = img[pos:pos + actual]
            pos += actual
            if actual < uncomp:
                raw, _ = decode(raw, uncomp)
            for i in range(0, len(raw) - 9, 10):
                yield (raw[i],
                       struct.unpack_from("<I", raw, i + 1)[0],
                       raw[i + 5],
                       struct.unpack_from("<I", raw, i + 6)[0])

    def relocated_image(self):
        """Objects concatenated at their load bases, with 32-bit pointers patched.

        Useful for string cross-references: a format string's address in code is
        a relocation slot, so the reference can be resolved exactly instead of by
        pattern-matching its offset.
        """
        buf = bytearray()
        for o in self.objects:
            buf += self.decoded(o["index"])[0]
        refs = {}
        for _rtype, source, tobj, target in self.relocations():
            if source + 4 > len(buf) or not (1 <= tobj <= len(self.bases)):
                continue
            value = self.bases[tobj - 1] + target
            struct.pack_into("<I", buf, source, value)
            refs[source] = value
        return bytes(buf), refs


def _info(p):
    print("file            %s  (%d bytes)" % (p.path, len(p.stub) + len(p.image)))
    print("SHA-256         %s" % p.sha256)
    print("DOS stub        %d bytes (MZ + PMODE/W loader)" % len(p.stub))
    print("PMW1 version    %d.%02d" % (p.version[0], p.version[1]))
    print("flags           0x%04x  compressed=%s"
          % (p.flags, "yes" if p.compressed else "no"))
    print("entry           object %d +0x%x" % (p.entry_obj, p.entry_off))
    print("stack           object %d +0x%x" % (p.stack_obj, p.stack_off))
    print("objects         %d  objtab@0x%x  reloc@0x%x  data@0x%x"
          % (len(p.objects), 0x28, p.rt_off, p.data_off))
    rc = 0
    for o in p.objects:
        print("  obj%d: virtual=0x%x stored=0x%x usize=0x%x flags=0x%x "
              "relocs=%d@0x%x"
              % (o["index"], o["virtual_size"], o["stored"], o["usize"],
                 o["flags"], o["relocs"], o["reloc_pos"]))
        if p.compressed:
            data, used = p.decoded(o["index"])
            ok = (len(data) == o["usize"] and used == o["stored"])
            print("        decoded %d bytes, consumed %d of %d -> %s"
                  % (len(data), used, o["stored"], "OK" if ok else "MISMATCH"))
            if not ok:
                rc = 1
    print("trailer         %d bytes" % len(p.trailer))
    return rc


def main(argv=None):
    ap = argparse.ArgumentParser(description="PMW1 (PMODE/W 1.3x) unpacker, read-only")
    ap.add_argument("exe")
    ap.add_argument("--out", help="prefix for <prefix>.objN.bin")
    ap.add_argument("--info", action="store_true", help="header + decode self-check")
    ap.add_argument("--relocs", action="store_true", help="dump relocation entries")
    args = ap.parse_args(argv)

    try:
        p = Pmw1Image(args.exe)
    except (Pmw1Error, OSError) as exc:
        sys.stderr.write("pmw1: %s\n" % exc)
        return 2

    rc = _info(p) if (args.info or not (args.out or args.relocs)) else 0
    if args.relocs:
        for e in p.relocations():
            print("type %d  source 0x%06x -> obj %d 0x%06x" % e)
    if args.out:
        for o in p.objects:
            if not p.compressed:
                data = o["packed"]
            else:
                data = p.decoded(o["index"])[0]
            fn = "%s.obj%d.bin" % (args.out, o["index"])
            open(fn, "wb").write(data)
            print("wrote %s (%d bytes)" % (fn, len(data)))
    return rc


if __name__ == "__main__":
    sys.exit(main())
