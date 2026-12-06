import struct, sys
p = sys.argv[1]
img = open(p,"rb").read()
mbr = img[0:512]
lba = struct.unpack_from("<I", mbr, 446+8)[0]
base = lba*512 if mbr[510:512]==b"\x55\xAA" and mbr[446] in (0,0x80) and mbr[450] else 0
bs = img[base:base+512]
bps = struct.unpack_from("<H",bs,11)[0]; spc = bs[13]; rsvd = struct.unpack_from("<H",bs,14)[0]
nfats = bs[16]; fatsz = struct.unpack_from("<I",bs,36)[0]; root = struct.unpack_from("<I",bs,44)[0]
print(f"FAT32: base={base} bps={bps} spc={spc} rsvd={rsvd} nfats={nfats} fatsz={fatsz} rootclus={root}")
fat0 = base + rsvd*bps
def fat(c):
    return struct.unpack_from("<I", img, fat0 + c*4)[0] & 0x0FFFFFFF
data = base + rsvd*bps + nfats*fatsz*bps
def readdir(clus):
    out=b""
    guard = 0
    while True:
        guard += 1
        if guard > 4096: raise SystemExit("bad cluster chain")
        off = data + (clus-2)*spc*bps
        out += img[off:off+spc*bps]
        nxt = fat(clus)
        if nxt >= 0x0FFFFFF8: break
        clus = nxt
    return out
def entries(raw):
    lfn = []
    for i in range(0,len(raw),32):
        e = raw[i:i+32]
        if e[0]==0: break
        if e[0]==0xE5: lfn = []; continue
        attr = e[11]
        if attr == 0x0F:
            txt = (e[1:11]+e[14:26]+e[28:32]).decode('utf-16-le','replace')
            lfn.append((e[0] & 0x1F, txt.split('\x00')[0]))
            continue
        nm = e[0:8].decode('ascii','replace').strip(); ext = e[8:11].decode('ascii','replace').strip()
        cl = struct.unpack_from("<H",e,26)[0] | (struct.unpack_from("<H",e,20)[0]<<16)
        size = struct.unpack_from("<I",e,28)[0]
        long_name = ""
        if lfn:
            long_name = "".join(t for _, t in sorted(lfn))
        lfn = []
        if attr & 0x08: continue
        yield (nm+("."+ext if ext else ""), long_name, attr, cl, size)
def find(path):
    cur = root
    parts=[x for x in path.split("/") if x]
    for i,part in enumerate(parts):
        hit=None
        for (n,ln,a,cl,sz) in entries(readdir(cur)):
            if n.upper()==part.upper() or ln.upper()==part.upper(): hit=(n,ln,a,cl,sz); break
        if not hit: raise SystemExit("NOT FOUND "+path)
        n,ln,a,cl,sz = hit
        print(f"  {n:<14} {ln:<22} attr=0x{a:02x} clus={cl:<4} size={sz}")
        if i==len(parts)-1:
            c=cl; d=b""
            while True:
                off=data+(c-2)*spc*bps; d+=img[off:off+spc*bps]
                nx=fat(c)
                if nx>=0x0FFFFFF8: break
                c=nx
            return d[:sz]
        cur=cl
for t in ("BOOT","EFI/CLOVER/config.plist"):
    try:
        data_ = find(t)
        print(f"  {t}: {len(data_)} bytes = {data_[:20]!r}")
    except SystemExit as e:
        print("  ", e)
