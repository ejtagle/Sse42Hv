import struct, sys
p = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\clover.img"
img = open(p,"rb").read()
mbr = img[0:512]
base = struct.unpack_from("<I", mbr, 446+8)[0]*512
bs = img[base:base+512]
rsvd = struct.unpack_from("<H",bs,14)[0]; nfats=bs[16]; fatsz=struct.unpack_from("<I",bs,36)[0]; spc=bs[13]
root = struct.unpack_from("<I",bs,44)[0]
fat0 = base + rsvd*512
data = fat0 + nfats*fatsz*512
def fat(c): return struct.unpack_from("<I", img, fat0 + c*4)[0] & 0x0FFFFFFF
def chain(c):
    out=[]
    while 2 <= c < 0x0FFFFFF8 and len(out)<100000:
        out.append(c); n=fat(c)
        if n>=0x0FFFFFF8: break
        c=n
    return out
def readdir(c):
    return b"".join(img[data+(x-2)*spc*512:data+(x-1)*spc*512] for x in chain(c))
def entries(raw):
    for i in range(0,len(raw),32):
        e=raw[i:i+32]
        if e[0]==0: break
        if e[0]==0xE5 or e[11]==0x0F: continue
        nm=e[0:8].decode('ascii','replace').strip(); ext=e[8:11].decode('ascii','replace').strip()
        cl=struct.unpack_from("<H",e,26)[0]|(struct.unpack_from("<H",e,20)[0]<<16)
        sz=struct.unpack_from("<I",e,28)[0]
        yield (nm+("."+ext if ext else ""), e[11], cl, sz)
def find(path):
    cur = root
    for part in [x for x in path.split("/") if x]:
        hit=None
        for (n,a,c,s) in entries(readdir(cur)):
            if n.upper()==part.upper(): hit=(n,a,c,s); break
        if not hit: return None
        if part == path.split("/")[-1]: return hit
        cur = hit[2]
    return None
for p2 in ("EFI/CLOVER","EFI/CLOVER/misc","EFI/CLOVER/drivers/UEFI"):
    hit = find(p2)
    print(f"{p2}: {'found clus='+str(hit[2]) if hit else 'MISSING'}")
    if hit:
        for (n,a,c,s) in entries(readdir(hit[2])):
            print(f"    {n:<24} attr=0x{a:02x} clus={c:<6} size={s}")
