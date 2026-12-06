import struct, sys
p = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\out\Sse42HvDxe_RELEASE.efi"
img = open(p,"rb").read()
pe = struct.unpack_from("<I", img, 0x3C)[0]
nsec = struct.unpack_from("<H", img, pe+6)[0]
optsz = struct.unpack_from("<H", img, pe+20)[0]
sec = pe + 24 + optsz
target = 0x15478
for i in range(nsec):
    off = sec + i*40
    name = img[off:off+8].rstrip(b"\x00").decode()
    vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", img, off+8)
    if vaddr <= target < vaddr + max(vsize, rawsize):
        delta = target - vaddr
        print(f"RVA 0x{target:X} -> section {name} (vaddr 0x{vaddr:X}) file offset 0x{rawptr+delta:X}")
        start = rawptr + delta - 32
        data = img[start:start+96]
        open(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\bochstest\code.bin","wb").write(data)
        print(f"dumped 96 bytes from file offset 0x{start:X}; disassemble base = 0x{target-32:X}")
        break
