"""List/extract a FAT32 volume that starts at a given byte offset of a disk image."""
import struct, sys, os

def read_bpb(img, off):
    img.seek(off)
    b = img.read(512)
    bps = struct.unpack_from('<H', b, 11)[0]
    spc = b[13]
    rsvd = struct.unpack_from('<H', b, 14)[0]
    nfats = b[16]
    rootent = struct.unpack_from('<H', b, 17)[0]
    tot16 = struct.unpack_from('<H', b, 19)[0]
    fatsz16 = struct.unpack_from('<H', b, 22)[0]
    tot32 = struct.unpack_from('<I', b, 32)[0]
    fatsz32 = struct.unpack_from('<I', b, 36)[0]
    rootclus = struct.unpack_from('<I', b, 44)[0]
    hidden = struct.unpack_from('<I', b, 28)[0]
    fatsz = fatsz16 or fatsz32
    total = tot16 or tot32
    root_dir_sectors = ((rootent * 32) + (bps - 1)) // bps
    first_data = rsvd + nfats * fatsz + root_dir_sectors
    clusters = (total - first_data) // spc
    fat_type = 'FAT32' if (fatsz16 == 0 and clusters >= 65525) else ('FAT16' if clusters >= 4085 else 'FAT12')
    return dict(bps=bps, spc=spc, rsvd=rsvd, nfats=nfats, rootent=rootent,
                total=total, fatsz=fatsz, rootclus=rootclus, hidden=hidden,
                first_data=first_data, clusters=clusters, type=fat_type, boot=b)


class Fat:
    def __init__(self, img, off):
        self.img = img
        self.off = off
        self.b = read_bpb(img, off)
        self.fat_off = off + self.b['rsvd'] * self.b['bps']
        self.data_off = off + self.b['first_data'] * self.b['bps']
        self.clbytes = self.b['spc'] * self.b['bps']

    def next_cluster(self, c):
        if self.b['type'] == 'FAT32':
            self.img.seek(self.fat_off + c * 4)
            v = struct.unpack('<I', self.img.read(4))[0] & 0x0FFFFFFF
            return None if v >= 0x0FFFFFF8 else v
        if self.b['type'] == 'FAT16':
            self.img.seek(self.fat_off + c * 2)
            v = struct.unpack('<H', self.img.read(2))[0]
            return None if v >= 0xFFF8 else v
        # FAT12
        self.img.seek(self.fat_off + c * 3 // 2)
        v = struct.unpack('<H', self.img.read(2))[0]
        return (v >> 4) if c & 1 else (v & 0xFFF)

    def chain(self, first):
        out = []
        c = first
        seen = 0
        while c and c >= 2 and seen < 2000000:
            out.append(c)
            c = self.next_cluster(c)
            seen += 1
        return out

    def read_cluster(self, c):
        self.img.seek(self.data_off + (c - 2) * self.clbytes)
        return self.img.read(self.clbytes)

    def read_chain(self, first, size):
        data = b''.join(self.read_cluster(c) for c in self.chain(first))
        return data[:size]

    def listdir(self, first, is_root=False):
        data = b''.join(self.read_cluster(c) for c in self.chain(first))
        out = []
        lfn = []
        for i in range(0, len(data), 32):
            e = data[i:i+32]
            if len(e) < 32:
                break
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn = []
                continue
            attr = e[11]
            if attr == 0x0F:
                lfn.append(e)
                continue
            name = e[0:11]
            if name == b'.          ' or name == b'..         ':
                lfn = []
                continue
            base = name[0:8].decode('ascii', 'replace').rstrip()
            ext = name[8:11].decode('ascii', 'replace').rstrip()
            short = base + ('.' + ext if ext else '')
            longname = None
            if lfn:
                units = b''.join(x[1:11] + x[14:26] + x[28:32] for x in reversed(lfn))
                s = units.decode('utf-16-le', 'replace').split('\x00')[0]
                longname = s
                lfn = []
            cl = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            out.append(dict(name=longname or short, short=short, attr=attr, cluster=cl, size=size))
        return out

    def walk(self):
        root = self.b['rootclus']
        stack = [('', root)]
        while stack:
            path, cl = stack.pop()
            for e in self.listdir(cl, is_root=(path == '')):
                p = path + '/' + e['name'] if path else e['name']
                if e['attr'] & 0x10 and e['name'] not in ('.', '..'):
                    stack.append((p, e['cluster']))
                else:
                    yield p, e


def main():
    img_path = sys.argv[1]
    off = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    outdir = sys.argv[3] if len(sys.argv) > 3 else None
    with open(img_path, 'rb') as img:
        f = Fat(img, off)
        print(f"BPB: {f.b['type']} bps={f.b['bps']} spc={f.b['spc']} rsvd={f.b['rsvd']} "
              f"fatsz={f.b['fatsz']} total={f.b['total']} clusters={f.b['clusters']} "
              f"rootclus={f.b['rootclus']} hidden={f.b['hidden']}")
        for p, e in f.walk():
            print(f"{p}  size={e['size']} cluster={e['cluster']} attr=0x{e['attr']:02X}")
            if outdir:
                dst = os.path.join(outdir, *p.split('/'))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                with open(dst, 'wb') as o:
                    o.write(f.read_chain(e['cluster'], e['size']))


if __name__ == '__main__':
    main()

