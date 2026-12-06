import struct
def load(p):
    img = open(p,"rb").read()
    mbr = img[0:512]
    lba = struct.unpack_from("<I", mbr, 446+8)[0]
    base = lba*512
    return img, mbr, base
a, ambr, abase = load(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\probe_mbr.img")
b, bmbr, bbase = load(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\clover.img")
print(f"probe : size={len(a):,} lba={abase//512} mbr_pt[446:462]={ambr[446:462].hex()}")
print(f"clover: size={len(b):,} lba={bbase//512} mbr_pt[446:462]={bmbr[446:462].hex()}")
print("MBR code identical:", ambr[:446] == bmbr[:446])
for i in range(446, 512, 16):
    print(f"  pt {i:3d}: probe={ambr[i:i+16].hex()} clover={bmbr[i:i+16].hex()} same={ambr[i:i+16]==bmbr[i:i+16]}")
av = a[abase:abase+512]; bv = b[bbase:bbase+512]
print("VBR identical:", av == bv)
if av != bv:
    diffs = [i for i in range(512) if av[i] != bv[i]]
    print("  differing VBR bytes:", len(diffs), "first:", diffs[:12])
    for i in diffs[:8]:
        print(f"    off 0x{i:03X}: probe=0x{av[i]:02X} clover=0x{bv[i]:02X}")
