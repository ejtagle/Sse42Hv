import struct
a = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\clover_fresh.img","rb").read()
b = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\clover_after.img","rb").read()
print(f"sizes: fresh={len(a):,} after={len(b):,}")
n = min(len(a), len(b))
ranges = []
i = 0
while i < n:
    if a[i] != b[i]:
        start = i
        while i < n and a[i] != b[i]:
            i += 1
        ranges.append((start, i))
    else:
        i += 1
print(f"differing ranges: {len(ranges)}")
for (s, e) in ranges[:20]:
    print(f"  0x{s:08X}..0x{e:08X}  ({e-s} bytes)")
# interpret some
base = struct.unpack_from("<I", b, 446+8)[0]*512
bs = b[base:base+512]
rsvd = struct.unpack_from("<H",bs,14)[0]; nfats=bs[16]; fatsz=struct.unpack_from("<I",bs,36)[0]; spc=bs[13]
data = base + rsvd*512 + nfats*fatsz*512
for (s,e) in ranges[:10]:
    if s >= data:
        cl = (s - data)//(spc*512) + 2
        print(f"  0x{s:08X} -> volume cluster {cl}, offset {((s-data) % (spc*512))}")
    elif s >= base + rsvd*512:
        print(f"  0x{s:08X} -> inside FAT/boot area (offset {s-(base+rsvd*512)})")
    else:
        print(f"  0x{s:08X} -> outside volume (MBR area/base)")
