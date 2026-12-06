#!/usr/bin/env python3
"""Compare the PAYLOAD FILES of two FAT32 USB images, file by file.

Block-level hash equality is the wrong test for a disk image that a guest may
have booted: the FAT tables, directory entry timestamps and the dirty/clean
bits legitimately change.  What matters is whether every file the builder wrote
is still byte-identical.

Prints one line per file (name, size, sha256) and a final verdict.
Exit 0 iff every file present in A is present in B with identical content.
"""
import hashlib
import struct
import sys


class Fat32:
    def __init__(self, path):
        self.f = open(path, 'rb')
        mbr = self.raw(0, 512)
        assert mbr[510:512] == b'\x55\xaa', 'no MBR signature'
        self.part_lba = struct.unpack_from('<I', mbr, 446 + 8)[0]
        bs = self.raw(self.part_lba, 512)
        assert bs[82:90] == b'FAT32   ', repr(bs[82:90])
        self.bps = struct.unpack_from('<H', bs, 11)[0]
        self.spc = bs[13]
        self.rsvd = struct.unpack_from('<H', bs, 14)[0]
        self.nfats = bs[16]
        self.fatsz = struct.unpack_from('<I', bs, 36)[0]
        self.root_clus = struct.unpack_from('<I', bs, 44)[0]
        self.data_lba = self.part_lba + self.rsvd + self.nfats * self.fatsz
        self.fat_lba = self.part_lba + self.rsvd
        self.cluster_bytes = self.bps * self.spc
        # one contiguous read of the whole FAT (NFATs are identical)
        fat = self.raw(self.fat_lba, self.fatsz * self.bps)
        self.fat = struct.unpack_from('<%dI' % (len(fat) // 4), fat, 0)

    def raw(self, lba, n):
        self.f.seek(lba * 512)
        return self.f.read(n)

    def fat_next(self, clus):
        return self.fat[clus] & 0x0FFFFFFF

    def chain(self, clus):
        out = []
        seen = set()
        while 2 <= clus < 0x0FFFFFF8:
            if clus in seen:
                raise SystemExit('FAT loop at cluster %d' % clus)
            seen.add(clus)
            out.append(clus)
            clus = self.fat_next(clus)
        return out

    def read_clusters(self, clus, size):
        if size == 0:
            return b''
        data = bytearray()
        for c in self.chain(clus):
            lba = self.data_lba + (c - 2) * self.spc
            self.f.seek(lba * 512)
            data += self.f.read(self.cluster_bytes)
            if len(data) >= size:
                break
        return bytes(data[:size])

    def walk(self, clus=None, prefix=''):
        clus = self.root_clus if clus is None else clus
        raw = self.read_clusters(clus, 1 << 20) if clus else b''
        # a directory can be longer than 1 MiB only with very many entries;
        # fall back to the full chain when the read is saturated
        if len(raw) >= (1 << 20):
            raw = self.read_clusters(clus, 1 << 26)
        out = {}
        for off in range(0, len(raw), 32):
            e = raw[off:off + 32]
            if len(e) < 32 or e[0] == 0:
                break
            if e[0] == 0xE5 or e[11] == 0x0F:
                continue
            name = bytearray(e[0:8].rstrip(b' '))
            ext = bytearray(e[8:11].rstrip(b' '))
            if e[0] == 0x05:
                name[0] = 0xE5
            name = name.decode('latin-1')
            ext = ext.decode('latin-1')
            full = prefix + (name + ('.' + ext if ext else ''))
            start = (struct.unpack_from('<H', e, 26)[0] << 16) | struct.unpack_from('<H', e, 20)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            if e[11] & 0x10:
                if name in ('.', '..'):
                    continue
                out.update(self.walk(start, full + '/'))
            else:
                out[full] = (start, size)
        return out


def main():
    a, b = sys.argv[1], sys.argv[2]
    fa, fb = Fat32(a), Fat32(b)
    la, lb = fa.walk(), fb.walk()
    print('%s: %d files' % (a, len(la)))
    print('%s: %d files' % (b, len(lb)))
    bad = 0
    for name in sorted(la):
        if name not in lb:
            print('MISSING in B: %s' % name)
            bad += 1
            continue
        ca = hashlib.sha256(fa.read_clusters(*la[name])).hexdigest()
        cb = hashlib.sha256(fb.read_clusters(*lb[name])).hexdigest()
        if ca != cb:
            bad += 1
        print('%s %-40s %10d  %s' % ('OK  ' if ca == cb else 'DIFF', name,
                                     la[name][1], ca[:16]))
    for name in sorted(set(lb) - set(la)):
        print('EXTRA in B: %s (%d B)' % (name, lb[name][1]))
        bad += 1
    print('VERDICT:', 'payload identical' if bad == 0 else '%d file(s) differ' % bad)
    return 0 if bad == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
