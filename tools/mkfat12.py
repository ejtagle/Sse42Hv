"""Create a FAT12 volume, optionally wrapped in an MBR disk image.

Usage:
    python mkfat12.py out.img [--mbr] "EFI/BOOT/BOOTX64.EFI=app.efi" "SSE42HVD.EFI=drv.efi"

Without --mbr: a 1.44 MB floppy image (no partition table).
With    --mbr: a 15.75 MB (32/16/63 CHS) disk whose first partition (type 0x01,
               LBA 2048, 2880 sectors) holds the same FAT12 volume.  UEFI needs
               this form for an ATA disk.

8.3 names only, uppercase.  One cluster per file or directory, no LFN.
"""
import struct
import sys

SECTOR = 512
SPC = 1
RESERVED = 1
NFATS = 2
ROOT_ENTRIES = 224
VOLUME_SECTORS = 2880           # 1.44 MB FAT12 volume
SPF = 9
MEDIA = 0xF0
SEC_PER_TRACK = 18
HEADS = 2
ROOT_SECTORS = (ROOT_ENTRIES * 32 + SECTOR - 1) // SECTOR
DISK_SECTORS = 32 * 16 * 63     # MBR mode geometry
PART_START = 2048


def fat12_set(fat, n, value):
    off = n * 3 // 2
    if n & 1:
        fat[off] = (fat[off] & 0x0F) | ((value << 4) & 0xF0)
        fat[off + 1] = (value >> 4) & 0xFF
    else:
        fat[off] = value & 0xFF
        fat[off + 1] = (fat[off + 1] & 0xF0) | ((value >> 8) & 0x0F)


def name83(name):
    name = name.upper()
    parts = name.split(".", 1)
    base = parts[0]
    ext = parts[1] if len(parts) > 1 else ""
    if len(base) > 8 or len(ext) > 3:
        raise ValueError("not an 8.3 name: " + name)
    return base.ljust(8)[:8].encode("ascii"), ext.ljust(3)[:3].encode("ascii")


def dirent(name, attr, cluster, size):
    """32-byte FAT directory entry (see the FAT specification, offsets 0..31)."""
    base, ext = name83(name)
    return struct.pack(
        "<8s3sBBBHHHHHHHI",
        base, ext, attr,
        0,                      # NTRes
        0,                      # CrtTimeTenth
        0, 0,                   # CrtTime, CrtDate
        0,                      # LstAccDate
        (cluster >> 16) & 0xFFFF,   # FstClusHI
        0, 0,                   # WrtTime, WrtDate
        cluster & 0xFFFF,       # FstClusLO
        size,
    )


class Image:
    def __init__(self, base_sector, total_sectors):
        self.base = base_sector * SECTOR
        self.img = bytearray(total_sectors * SECTOR)
        self.fat = bytearray(SPF * SECTOR)
        fat12_set(self.fat, 0, 0xF00 | MEDIA)
        fat12_set(self.fat, 1, 0xFFF)
        self.next_cluster = 2
        self.root = []
        self.data_start = (base_sector + RESERVED + NFATS * SPF + ROOT_SECTORS) * SECTOR

    def _chain(self, n):
        first = self.next_cluster
        for i in range(n):
            fat12_set(self.fat, first + i, first + i + 1 if i + 1 < n else 0xFFF)
        self.next_cluster += n
        return first

    def reserve(self, n=1):
        return self._chain(n)

    def write(self, first, data):
        off = self.data_start + (first - 2) * SECTOR
        self.img[off:off + len(data)] = data

    def alloc(self, data):
        if not data:
            return 0
        first = self._chain((len(data) + SECTOR - 1) // SECTOR)
        self.write(first, data)
        return first

    def finish(self, path, mbr):
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xEB\x3C\x90"
        bs[3:11] = b"MSDOS5.0"
        struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, SPC, RESERVED, NFATS,
                         ROOT_ENTRIES, VOLUME_SECTORS, MEDIA, SPF,
                         SEC_PER_TRACK, HEADS, 0, 0)
        struct.pack_into("<BBBI11s8s", bs, 36, 0x00, 0, 0x29, 0x12345678,
                         b"SSE42HV    ", b"FAT12   ")
        bs[510:512] = b"\x55\xAA"
        self.img[self.base:self.base + SECTOR] = bs

        for i in range(NFATS):
            start = self.base + (RESERVED + i * SPF) * SECTOR
            self.img[start:start + len(self.fat)] = self.fat

        root_start = self.base + (RESERVED + NFATS * SPF) * SECTOR
        root_bytes = b"".join(self.root)
        if len(root_bytes) > ROOT_SECTORS * SECTOR:
            raise ValueError("root directory too large")
        self.img[root_start:root_start + len(root_bytes)] = root_bytes

        if mbr:
            m = bytearray(SECTOR)
            entry = struct.pack("<BBBBBBBBII", 0x00, 0x00, 0x00, 0x00,
                                0x01, 0xFE, 0xFF, 0xFF, PART_START, VOLUME_SECTORS)
            m[446:446 + 16] = entry
            m[510:512] = b"\x55\xAA"
            self.img[0:SECTOR] = m

        with open(path, "wb") as f:
            f.write(self.img)


def build(specs, out, mbr):
    base = PART_START if mbr else 0
    total = DISK_SECTORS if mbr else VOLUME_SECTORS
    im = Image(base, total)

    tree = {}
    for spec in specs:
        dest, src = spec.split("=", 1)
        with open(src, "rb") as f:
            data = f.read()
        parts = dest.replace("\\", "/").strip("/").split("/")
        node = tree
        for p in parts[:-1]:
            node = node.setdefault(p, {})
        node[parts[-1]] = data

    def emit(node, parent_cluster, is_root=False):
        my_cluster = 0 if is_root else im.reserve(1)
        entries = []
        if not is_root:
            entries.append(dirent(".", 0x10, my_cluster, 0))
            entries.append(dirent("..", 0x10, parent_cluster, 0))
        for name, value in node.items():
            if isinstance(value, dict):
                child = emit(value, my_cluster, False)
                entries.append(dirent(name, 0x10, child, 0))
            else:
                entries.append(dirent(name, 0x20, im.alloc(value), len(value)))
        if is_root:
            im.root = entries
        else:
            im.write(my_cluster, b"".join(entries))
        return my_cluster

    emit(tree, 0, True)
    im.finish(out, mbr)
    print("wrote %s: %d bytes, %d clusters, mbr=%s"
          % (out, len(im.img), im.next_cluster - 2, mbr))


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    use_mbr = "--mbr" in sys.argv
    args = [a for a in sys.argv[2:] if a != "--mbr"]
    build(args, sys.argv[1], use_mbr)
