import struct
img = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\t32.img","rb").read()
bs = img[0:512]
rsvd = struct.unpack_from("<H",bs,14)[0]; nfats = bs[16]; fatsz = struct.unpack_from("<I",bs,36)[0]
data = rsvd*512 + nfats*fatsz*512
for clus in (2,3,4,5,6):
    off = data + (clus-2)*512
    print(f"cluster {clus}: {img[off:off+96]!r}")
