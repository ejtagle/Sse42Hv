import struct
img = open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\disk.img","rb").read()
base = 2048*512
bs = img[base:base+512]
print("jmp:", bs[0:3].hex(), " oem:", bs[3:11])
print("bytes/sec:", struct.unpack_from("<H",bs,11)[0])
print("sec/clus :", bs[13])
print("rsvd     :", struct.unpack_from("<H",bs,14)[0])
print("nfats    :", bs[16])
print("rootent  :", struct.unpack_from("<H",bs,17)[0])
print("totsec16 :", struct.unpack_from("<H",bs,19)[0])
print("media    : 0x%02X" % bs[21])
print("fatsz16  :", struct.unpack_from("<H",bs,22)[0])
print("spt/heads:", struct.unpack_from("<H",bs,24)[0], struct.unpack_from("<H",bs,26)[0])
print("hidden   :", struct.unpack_from("<I",bs,28)[0])
print("totsec32 :", struct.unpack_from("<I",bs,32)[0])
print("drv/bootsig/volid/label/fstype:", bs[36], "0x%02X"%bs[38], hex(struct.unpack_from("<I",bs,39)[0]), bs[43:54], bs[54:62])
print("sig      :", bs[510:512].hex())
fat = base + 1*512
print("FAT[0:12] :", img[fat:fat+12].hex())
mbr = img[446:462]
print("MBR entry: status=0x%02X type=0x%02X lba=%d sectors=%d" % (mbr[0], mbr[4], struct.unpack_from("<I",mbr,8)[0], struct.unpack_from("<I",mbr,12)[0]))
print("MBR sig   :", img[510:512].hex())
