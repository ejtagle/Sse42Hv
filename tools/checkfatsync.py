import struct, sys
p = sys.argv[1]
img = open(p,"rb").read()
mbr = img[0:512]
base = 0
if mbr[510:512] == b"\x55\xaa" and mbr[446] in (0,0x80) and mbr[450]:
    base = struct.unpack_from("<I", mbr, 446+8)[0] * 512
bs = img[base:base+512]
rsvd = struct.unpack_from("<H", bs, 14)[0]
nfats = bs[16]
fatsz = struct.unpack_from("<I", bs, 36)[0]
fat0 = base + rsvd*512
fat1 = fat0 + fatsz*512
f0 = img[fat0:fat0+fatsz*512]
f1 = img[fat1:fat1+fatsz*512]
print(f"{p}: base={base} rsvd={rsvd} nfats={nfats} fatsz={fatsz}")
print(f"  FAT copies identical: {f0 == f1}")
if f0 != f1:
    diffs = [i for i in range(0, len(f0), 4) if f0[i:i+4] != f1[i:i+4]]
    print(f"  differing FAT entries: {len(diffs)}  first at entry {diffs[0]//4 if diffs else -1}")
    for i in diffs[:5]:
        e = i//4
        print(f"    entry {e}: fat0=0x{struct.unpack_from('<I',f0,i)[0]:08X} fat1=0x{struct.unpack_from('<I',f1,i)[0]:08X}")
# check the BOOT file chain in both
def chain(fat, first):
    out, c = [], first
    while 2 <= c < len(fat)//4 and len(out) < 100000:
        out.append(c); nxt = struct.unpack_from("<I", fat, c*4)[0] & 0x0FFFFFFF
        if nxt >= 0x0FFFFFF8: break
        c = nxt
    return out
data_start = base + rsvd*512 + nfats*fatsz*512
root = img[data_start:data_start+512]
for i in range(0,512,32):
    e = root[i:i+32]
    if e[0] in (0,0xE5): continue
    name = e[0:11]
    clus = struct.unpack_from("<H",e,26)[0] | (struct.unpack_from("<H",e,20)[0]<<16)
    size = struct.unpack_from("<I",e,28)[0]
    print(f"  entry {name!r} clus={clus} size={size}")
    if name == b"BOOT       ":
        c0 = chain(f0, clus); c1 = chain(f1, clus)
        print(f"    chain from FAT0: {len(c0)} clusters; from FAT1: {len(c1)} clusters; same={c0==c1}")
