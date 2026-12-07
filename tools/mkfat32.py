r"""Create a FAT32 volume (optionally inside an MBR) for a Clover ESP.

Clover's BIOS chain is:  MBR boot code (boot0) -> partition VBR (boot1f32)
-> \boot (boot7) -> \EFI\CLOVER\.  That needs a FAT32 volume, so this writer
produces one and can optionally drop a caller-supplied 440-byte boot0 into the
MBR and a 512-byte boot1f32 into the VBR.

Usage:
    mkfat32.py out.img --size-mb 64 --mbr \
        --boot0 boot0_af.bin --boot1 boot1f32.bin \
        "boot=path/to/boot7" \
        "EFI/CLOVER/config.plist=path/to/config.plist" \
        "EFI/CLOVER/drivers/UEFI/Sse42HvDxe.efi=out/Sse42HvDxe_RELEASE.efi"
"""
import struct
import sys


def name83(name):
    if "." in name:
        base, ext = name.rsplit(".", 1)
    else:
        base, ext = name, ""
    base = base.upper()
    ext = ext.upper()
    return base[:8].ljust(8), ext[:3].ljust(3)


def dirent(name, attr, cluster, size):
    base, ext = name83(name)
    return struct.pack(
        "<8s3sBBBHHHHHHHI",
        base.encode("ascii"), ext.encode("ascii"), attr,
        0, 0,                      # NTRes, CrtTimeTenth
        0, 0,                      # CrtTime, CrtDate
        0,                         # LstAccDate
        (cluster >> 16) & 0xFFFF,  # FstClusHI
        0, 0,                      # WrtTime, WrtDate
        cluster & 0xFFFF,          # FstClusLO
        size,
    )


def _split_83(name):
    if "." in name:
        base, ext = name.rsplit(".", 1)
    else:
        base, ext = name, ""
    return base, ext


def _fits_83(name):
    base, ext = _split_83(name)
    return 1 <= len(base) <= 8 and len(ext) <= 3 and " " not in base


def _checksum(short11):
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _short_entry(name, attr, cluster, size, used):
    """Return (short_name_bytes_11, dirent_bytes) for `name`."""
    base, ext = _split_83(name)
    if _fits_83(name):
        short = (base.upper()[:8].ljust(8) + ext.upper()[:3].ljust(3)).encode("ascii")
    else:
        stem = "".join(ch for ch in base.upper() if ch not in " .")[:6] or "FILE"
        n = 1
        while True:
            cand = (stem + "~" + str(n))[:8].ljust(8) + (ext.upper()[:3]).ljust(3)
            b = cand.encode("ascii")
            if b not in used:
                short = b
                break
            n += 1
    used.add(short)
    return short, dirent_from_short(short, attr, cluster, size)


def dirent_from_short(short11, attr, cluster, size):
    return struct.pack(
        "<11sBBBHHHHHHHI",
        short11, attr, 0, 0, 0, 0, 0,
        (cluster >> 16) & 0xFFFF, 0, 0,
        cluster & 0xFFFF, size,
    )


def lfn_entries(name, short11):
    """VFAT long-file-name entries (reverse order, to be placed before the short entry)."""
    csum = _checksum(short11)
    units = name.encode("utf-16-le")
    chars = [units[i:i + 2] for i in range(0, len(units), 2)]
    if len(chars) % 13:
        chars.append(b"\x00\x00")
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    count = len(chars) // 13
    out = []
    for i in range(count, 0, -1):
        grp = chars[(i - 1) * 13:i * 13]
        e = bytearray(32)
        e[0] = i | (0x40 if i == count else 0)
        e[1:11] = b"".join(grp[0:5])
        e[11] = 0x0F
        e[12] = 0
        e[13] = csum
        e[14:26] = b"".join(grp[5:11])
        e[26:28] = b"\x00\x00"
        e[28:32] = b"".join(grp[11:13])
        out.append(bytes(e))
    return b"".join(out)


def entry_for(name, attr, cluster, size, used):
    if _fits_83(name):
        short, ent = _short_entry(name, attr, cluster, size, used)
        return ent
    short, ent = _short_entry(name, attr, cluster, size, used)
    return lfn_entries(name, short) + ent

class Fat32:
    def __init__(self, size_mb, base=0, spc=1, total_sectors=None):
        self.base = base
        self.bps = 512
        self.spc = spc
        self.rsvd = 32                        # boot + FSInfo + backup boot
        self.nfats = 2
        self.total = total_sectors if total_sectors else size_mb * 1024 * 1024 // self.bps
        # FAT size: enough for (total - reserved) / spc entries, 4 bytes each
        clusters_guess = self.total // self.spc
        fatsz = ((clusters_guess + 2) * 4 + self.bps - 1) // self.bps
        # iterate once for exactness
        for _ in range(8):
            data_start = self.rsvd + self.nfats * fatsz
            clusters = (self.total - data_start) // self.spc
            need = ((clusters + 2) * 4 + self.bps - 1) // self.bps
            if need == fatsz:
                break
            fatsz = need
        self.fatsz = fatsz
        self.data_start = self.rsvd + self.nfats * fatsz
        self.clusters = (self.total - self.data_start) // self.spc
        self.img = bytearray(self.total * self.bps)
        self.fat = [0] * (self.clusters + 2)
        self.next_free = 2
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF

    def alloc(self, count=1):
        first = self.next_free
        for i in range(count):
            c = self.next_free
            self.next_free += 1
            self.fat[c] = (c + 1) if i < count - 1 else 0x0FFFFFFF
        return first

    def chain(self, first):
        out, c = [], first
        while 2 <= c < len(self.fat) and self.fat[c] != 0x0FFFFFFF:
            out.append(c)
            c = self.fat[c]
        if 2 <= c < len(self.fat):
            out.append(c)
        return out

    def write_chain(self, first, data):
        cl = self.chain(first)
        for i, c in enumerate(cl):
            off = self.base + (self.data_start + (c - 2) * self.spc) * self.bps
            chunk = data[i * self.spc * self.bps:(i + 1) * self.spc * self.bps]
            self.img[off:off + len(chunk)] = chunk
        return first

    def clusters_for(self, size):
        return max(1, (size + self.spc * self.bps - 1) // (self.spc * self.bps))

    def make_tree(self, files):
        """files: dict path -> bytes.  Creates directories as needed.  Root = cluster 2."""
        root = self.alloc(1)
        assert root == 2
        dirs = {"": root}
        # ensure parent dirs exist, shallowest first
        for path in sorted(files, key=lambda p: p.count("/")):
            parts = path.split("/")
            for i in range(1, len(parts)):
                d = "/".join(parts[:i])
                if d not in dirs:
                    dirs[d] = self.alloc(1)
        # write files, then directory entries
        contents = {}          # dir -> list of dirent bytes
        used = set()
        for path, data in files.items():
            parent = "/".join(path.split("/")[:-1])
            name = path.split("/")[-1]
            cl = self.alloc(self.clusters_for(len(data)))
            self.write_chain(cl, data)
            contents.setdefault(parent, []).append(entry_for(name, 0x20, cl, len(data), used))
        for d in sorted(dirs, key=lambda p: p.count("/")):
            for sub in dirs:
                if sub and "/".join(sub.split("/")[:-1]) == d:
                    contents.setdefault(d, []).append(
                        entry_for(sub.split("/")[-1], 0x10, dirs[sub], 0, used))
            blob = b"".join(contents.get(d, []))
            # a directory needs at least "." and ".." entries
            if d:
                dot = dirent_from_short(b".          ", 0x10, dirs[d], 0)
                parent_key = "/".join(d.split("/")[:-1])
                dotdot = dirent_from_short(b"..         ", 0x10, dirs[parent_key], 0)
                blob = dot + dotdot + blob
            self.write_chain(dirs[d], blob)
        return dirs

    def flush_fat(self):
        for i, val in enumerate(self.fat):
            if val:
                off = self.base + (self.rsvd * self.bps) + i * 4
                struct.pack_into("<I", self.img, off, val)
        # mirror the FAT
        fat_bytes = self.fatsz * self.bps
        for n in range(1, self.nfats):
            src = self.base + self.rsvd * self.bps
            dst = src + n * fat_bytes
            self.img[dst:dst + fat_bytes] = self.img[src:src + fat_bytes]

    def boot_sector(self, base, volume_label=b"CLOVER     "):
        bs = bytearray(512)
        bs[0:3] = b"\xEB\x58\x90"
        bs[3:11] = b"MSWIN4.1"
        struct.pack_into("<H", bs, 11, self.bps)
        bs[13] = self.spc
        struct.pack_into("<H", bs, 14, self.rsvd)
        bs[16] = self.nfats
        struct.pack_into("<H", bs, 17, 0)             # RootEntCnt = 0 (FAT32)
        struct.pack_into("<H", bs, 19, 0)             # TotSec16 = 0
        bs[21] = 0xF8
        struct.pack_into("<H", bs, 22, 0)             # FATSz16 = 0
        struct.pack_into("<H", bs, 24, 63)            # sectors/track (must match the disk)
        struct.pack_into("<H", bs, 26, 16)            # heads (must match the disk)
        struct.pack_into("<I", bs, 28, 0)             # hidden (patched for partitions)
        struct.pack_into("<I", bs, 32, self.total)    # TotSec32
        struct.pack_into("<I", bs, 36, self.fatsz)    # FATSz32
        struct.pack_into("<H", bs, 40, 0)             # ExtFlags
        struct.pack_into("<H", bs, 42, 0)             # FSVer
        struct.pack_into("<I", bs, 44, 2)             # RootClus
        struct.pack_into("<H", bs, 48, 1)             # FSInfo
        struct.pack_into("<H", bs, 50, 6)             # BkBootSec
        bs[64] = 0x80                                 # BS_DrvNum
        bs[66] = 0x29                                 # BS_BootSig
        struct.pack_into("<I", bs, 67, 0x1A2B3C4D)    # BS_VolID
        bs[71:82] = volume_label
        bs[82:90] = b"FAT32   "
        bs[510:512] = b"\x55\xAA"
        self.img[base:base + 512] = bs
        # FSInfo
        fsinfo = bytearray(512)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)
        struct.pack_into("<I", fsinfo, 484, 0x61417272)
        struct.pack_into("<I", fsinfo, 488, 0xFFFFFFFF)
        struct.pack_into("<I", fsinfo, 492, self.next_free)
        struct.pack_into("<I", fsinfo, 508, 0xAA550000)
        self.img[base + 512:base + 1024] = fsinfo
        self.img[base + 6 * 512:base + 7 * 512] = bytes(bs)   # backup boot


def main(argv):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--size-mb", type=int, default=64)
    ap.add_argument("--spc", type=int, default=1)
    ap.add_argument("--chs", help="cylinders,heads,spt - size the volume to an exact CHS geometry")
    ap.add_argument("--mbr", action="store_true")
    ap.add_argument("--boot0")
    ap.add_argument("--boot1")
    # BPB volume label.  Callers that hand the image to DUET's boot menu use it
    # so the menu's "volume N label=..." line names the payload disk; the
    # default keeps the historical Clover output byte-identical.
    ap.add_argument("--label", default="CLOVER")
    a, extra = ap.parse_known_args(argv[1:])
    a.files = extra
    label = a.label.upper().encode("ascii")[:11].ljust(11)

    total_sectors = None
    if a.chs:
        cyl, hd, spt = (int(x) for x in a.chs.split(","))
        total_sectors = cyl * hd * spt
    part_lba = 2048
    fs = Fat32(a.size_mb, base=part_lba * 512 if a.mbr else 0, spc=a.spc, total_sectors=total_sectors)
    mapping = {}
    for spec in a.files:
        if "=" not in spec:
            raise SystemExit(f"bad file spec: {spec}")
        name, src = spec.split("=", 1)
        mapping[name.strip("/")] = open(src, "rb").read()
    fs.make_tree(mapping)
    fs.flush_fat()

    if a.mbr:
        base = part_lba * fs.bps
        # shrink the volume description to the partition by carving it out
        part_sectors = fs.total
        fs.boot_sector(base, volume_label=label)
        if a.boot1:
            # boot1f32 replaces the VBR code but the BPB must stay ours
            b1 = bytearray(open(a.boot1, "rb").read()[:512])
            while len(b1) < 512:
                b1.append(0)
            ours = bytes(fs.img[base:base + 512])
            b1[3:90] = ours[3:90]
            b1[510:512] = b"\x55\xAA"
            fs.img[base:base + 512] = bytes(b1)
        mbr = bytearray(512)
        if a.boot0:
            b0 = open(a.boot0, "rb").read()[:446]     # code region ends at 0x1BE
            mbr[0:len(b0)] = b0
        e = 446
        mbr[e] = 0x80                       # active
        mbr[e + 1:e + 4] = bytes([0xFE, 0xFF, 0xFF])
        mbr[e + 4] = 0x0C                   # FAT32 LBA
        mbr[e + 5:e + 8] = bytes([0xFE, 0xFF, 0xFF])
        struct.pack_into("<I", mbr, e + 8, part_lba)
        struct.pack_into("<I", mbr, e + 12, part_sectors)
        mbr[510:512] = b"\x55\xAA"
        fs.img[0:512] = mbr
        # patch the volume's hidden-sectors field
        struct.pack_into("<I", fs.img, base + 28, part_lba)
        out = bytes(fs.img[:512]) + bytes(fs.img[512:base]) + bytes(fs.img[base:base + part_sectors * 512])
    else:
        fs.boot_sector(0, volume_label=label)
        out = bytes(fs.img)

    open(a.image, "wb").write(out)
    print(f"wrote {a.image}: {len(out):,} bytes, {fs.clusters} clusters, "
          f"FAT {fs.fatsz} sectors, {'MBR' if a.mbr else 'superfloppy'}")


if __name__ == "__main__":
    main(sys.argv)
