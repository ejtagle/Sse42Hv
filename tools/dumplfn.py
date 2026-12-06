import struct
img = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\t32.img","rb").read()
bs = img[0:512]; rsvd = struct.unpack_from("<H",bs,14)[0]; nfats = bs[16]; fatsz = struct.unpack_from("<I",bs,36)[0]
data = rsvd*512 + nfats*fatsz*512
off = data + (4-2)*512
for i in range(0, 160, 32):
    e = img[off+i:off+i+32]
    attr = e[11]
    kind = "LFN" if attr == 0x0F else ("DIR" if attr & 0x10 else "FILE")
    if kind == "LFN":
        seq = e[0]; csum = e[13]
        txt = (e[1:11]+e[14:26]+e[28:32]).decode("utf-16-le", "replace").split("\x00")[0]
        print(f"  entry {i//32}: LFN seq=0x{seq:02X} csum=0x{csum:02X} text={txt!r}")
    else:
        short = e[0:11]
        s = 0
        for b in short: s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
        print(f"  entry {i//32}: {kind} short={short!r} own_csum=0x{s:02X} clus={struct.unpack_from('<H',e,26)[0]} size={struct.unpack_from('<I',e,28)[0]}")
