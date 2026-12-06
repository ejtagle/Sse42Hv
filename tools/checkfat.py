"""Validate the FAT12/MBR image produced by mkfat12.py and dump a file."""
import struct
import sys


def read_volume(img, base):
    bs = img[base:base + 512]
    if bs[510:512] != b"\x55\xAA":
        raise SystemExit("boot sector signature missing")
    (bps, spc, resv, nfats, rootent, totsec, media, spf) = struct.unpack_from(
        "<HBHBHHBH", bs, 11)
    print(f"  volume: {bps} B/sector, {spc} sec/cluster, {nfats} FATs, "
          f"{rootent} root entries, {totsec} sectors, {spf} sec/FAT")
    fat_start = base + resv * bps
    root_start = fat_start + nfats * spf * bps
    data_start = root_start + ((rootent * 32 + bps - 1) // bps) * bps

    def fat12(n):
        off = fat_start + n * 3 // 2
        v = struct.unpack_from("<H", img, off)[0]
        return (v >> 4) if (n & 1) else (v & 0x0FFF)

    def chain(first, limit=4096):
        out, cur = [], first
        while 2 <= cur < 0xFF8 and len(out) < limit:
            out.append(cur)
            cur = fat12(cur)
        return out

    def entries(raw):
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                continue
            attr = e[11]
            name = e[0:8].decode("ascii", "replace").strip()
            ext = e[8:11].decode("ascii", "replace").strip()
            cl = struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            if attr & 0x08:
                continue
            yield (name + ("." + ext if ext else ""), attr, cl, size)

    def read_dir(first):
        if first == 0:
            n = ((rootent * 32 + bps - 1) // bps) * bps
            return img[root_start:root_start + n]
        cl = chain(first)
        return b"".join(img[data_start + (c - 2) * spc * bps:
                            data_start + (c - 1) * spc * bps] for c in cl)

    def find(path):
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        cur = 0
        for i, part in enumerate(parts):
            hit = None
            for (name, attr, cl, size) in entries(read_dir(cur)):
                if name.upper() == part.upper():
                    hit = (name, attr, cl, size)
                    break
            if hit is None:
                raise SystemExit(f"  NOT FOUND: {'/'.join(parts[:i+1])}")
            name, attr, cl, size = hit
            print(f"  found {name:<14} attr=0x{attr:02x} cluster={cl:<5} size={size}")
            if i == len(parts) - 1:
                data = b""
                for c in chain(cl):
                    data += img[data_start + (c - 2) * spc * bps:
                                data_start + (c - 1) * spc * bps]
                return data[:size]
            cur = cl
        raise SystemExit("  empty path")

    return find


path = sys.argv[1]
img = open(path, "rb").read()
print(f"image: {path} ({len(img):,} bytes)")
mbr = img[0:512]
if mbr[510:512] == b"\x55\xAA" and any(mbr[446:510]):
    e = mbr[446:462]
    status, ptype = e[0], e[4]
    lba, count = struct.unpack_from("<II", e, 8)
    print(f"  MBR: partition type=0x{ptype:02x} start_lba={lba} sectors={count}")
    base = lba * 512
else:
    print("  no MBR (superfloppy)")
    base = 0

lookup = read_volume(img, base)
for target in ("EFI/BOOT/BOOTX64.EFI", "SSE42HVD.EFI"):
    data = lookup(target)
    print(f"  {target}: {len(data):,} bytes, first16={data[:16].hex()}")
    if data[:2] != b"MZ":
        raise SystemExit(f"  {target}: not a PE image!")
print("OK: image structure and both payloads verified")
