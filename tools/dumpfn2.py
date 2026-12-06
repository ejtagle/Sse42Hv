import struct
p = r'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\out\Sse42HvDxe_RELEASE.efi'
img = open(p,'rb').read()
pe = struct.unpack_from('<I', img, 0x3C)[0]
nsec = struct.unpack_from('<H', img, pe+6)[0]
optsz = struct.unpack_from('<H', img, pe+20)[0]
sec = pe + 24 + optsz
start, ln = 87325, 96
for i in range(nsec):
    off = sec + i*40
    vsize, vaddr, rawsize, rawptr = struct.unpack_from('<IIII', img, off+8)
    if vaddr <= start < vaddr + max(vsize, rawsize):
        d = img[rawptr + (start - vaddr): rawptr + (start - vaddr) + ln]
        open(r'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\fn2.bin','wb').write(d)
        print('dumped', len(d))
        break
