import struct
img = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\probe_official.img","rb").read()
base = 2048*512
bs = img[base:base+512]
f = lambda fmt, off: struct.unpack_from(fmt, bs, off)[0]
print("jmp          :", bs[0:3].hex())
print("OEM          :", bs[3:11])
print("BytsPerSec   :", f("<H",11))
print("SecPerClus   :", bs[13])
print("RsvdSecCnt   :", f("<H",14))
print("NumFATs      :", bs[16])
print("RootEntCnt   :", f("<H",17))
print("TotSec16     :", f("<H",19))
print("Media        : 0x%02X" % bs[21])
print("FATSz16      :", f("<H",22))
print("SecPerTrk    :", f("<H",24))
print("NumHeads     :", f("<H",26))
print("HiddSec      :", f("<I",28))
print("TotSec32     :", f("<I",32))
print("FATSz32      :", f("<I",36))
print("ExtFlags     :", f("<H",40))
print("FSVer        :", f("<H",42))
print("RootClus     :", f("<I",44))
print("FSInfo       :", f("<H",48))
print("BkBootSec    :", f("<H",50))
print("DrvNum       :", bs[64])
print("BootSig      : 0x%02X" % bs[66])
print("VolID        : 0x%08X" % f("<I",67))
print("VolLab       :", bs[71:82])
print("FilSysType   :", bs[82:90])
print("Signature    :", bs[510:512].hex())
tot = f("<I",32); fatsz = f("<I",36); rsvd = f("<H",14); nfats = bs[16]
clusters = (tot - rsvd - nfats*fatsz)//bs[13]
print(f"computed clusters = {clusters}  -> {'FAT32' if clusters >= 65525 else 'FAT12/16'}")
