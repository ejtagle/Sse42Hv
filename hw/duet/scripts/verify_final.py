import hashlib
import struct
import sys
sys.path.insert(0, r"work\duet")
from fatls import Fat

IMG = r"out\Sse42Hv_DUET.img"
PART_LBA = 2048
REL = r"work\duet\edk2-201808\Build\DuetPkgX64\RELEASE_VS2015x86"
SRC = {
    "EFILDR20": REL + r"\FV\EfiLdr20",
    "Sse42HvDxe.efi": r"bochstest\Sse42HvDxe_hw_hw.efi",
    "EFI/BOOT/BOOTX64.EFI": REL + r"\X64\DuetPkg\Launcher\Launcher\DEBUG\Sse42HvLauncher.efi",
    "EFI/Microsoft/BOOT/bootmgfw.efi": r"work\duet\winpe\EFI\MICROSOFT\BOOT\BOOTMGFW.EFI",
    "EFI/Microsoft/BOOT/BCD": r"work\duet\winpe\EFI\MICROSOFT\BOOT\BCD",
    "BOOT/BOOT.SDI": r"work\duet\winpe\BOOT\BOOT.SDI",
    "SOURCES/BOOT.WIM": r"work\duet\winpe\SOURCES\BOOT.WIM",
}


def sha(b):
    return hashlib.sha256(b).hexdigest().upper()


data = open(IMG, "rb").read()
print(f"image            : {IMG}")
print(f"size bytes       : {len(data):,}  ({len(data)/1024/1024:.1f} MiB)")
print(f"sha256           : {sha(data)}")
print(f">= 530 MiB       : {len(data) >= 530*1024*1024}")
print(f"MBR signature    : {data[510:512].hex().upper()}")
e = 0x1BE
print(f"partition 1      : status=0x{data[e]:02X} type=0x{data[e+4]:02X} "
      f"LBA={struct.unpack_from('<I', data, e+8)[0]} sectors={struct.unpack_from('<I', data, e+12)[0]} "
      f"CHS={data[e+1:e+4].hex().upper()}..{data[e+5:e+8].hex().upper()}")
print(f"MBR code sha256  : {sha(data[0:0x1B6])}")
print(f"MBR 55AA         : {data[510:512] == bytes([0x55,0xAA])}")

vbr = data[PART_LBA*512:PART_LBA*512+512]
print(f"VBR signature    : {vbr[510:512].hex().upper()}")
print(f"VBR bps/spc      : {struct.unpack_from('<H', vbr, 11)[0]} / {vbr[13]}  ({vbr[13]*512} B clusters)")
print(f"VBR hidden       : {struct.unpack_from('<I', vbr, 28)[0]}")
print(f"VBR total        : {struct.unpack_from('<I', vbr, 32)[0]}")
print(f"VBR fatsz32      : {struct.unpack_from('<I', vbr, 36)[0]}")
print(f"VBR root cluster : {struct.unpack_from('<I', vbr, 44)[0]}")
print(f"VBR label        : {vbr[71:82].decode('ascii')}")
print(f"VBR LBAOffset    : {struct.unpack_from('<I', vbr, 0x1FA)[0]}")
print(f"VBR FAT32 fix    : {vbr[0x8C:0xA2].hex().upper()}")
print(f"VBR add-bx NOPed : {vbr[0xB0:0xB2].hex().upper()}")

f = Fat(open(IMG, "rb"), PART_LBA*512)
print(f"FAT volume       : {f.b['type']} clusters={f.b['clusters']} spc={f.b['spc']} "
      f"cluster={f.b['spc']*f.b['bps']} hidden={f.b['hidden']}")

entries = {}
names = {}
for p, ent in f.walk():
    entries[p.upper()] = ent
    names[p.upper()] = p
    print(f"  {p:<34} {ent['size']:>12,} B  cluster={ent['cluster']:<6} attr=0x{ent['attr']:02X}")

ok = True
for key, src in SRC.items():
    ent = entries.get(key.upper())
    if not ent:
        print(f"MISSING {key}")
        ok = False
        continue
    blob = f.read_chain(ent["cluster"], ent["size"])
    srcb = open(src, "rb").read()
    same = sha(blob) == sha(srcb) and len(blob) == len(srcb)
    ok &= same
    print(f"hash {names[key.upper()]:<32} {'OK ' if same else 'BAD'} {sha(blob)}")

#
# NV store: must be present, exactly 16 KiB, at a 4-cluster contiguous range,
# and a valid empty store (this is the preallocated file the runtime flush
# rewrites in place).
#
ent = entries.get("EFIVAR.BIN")
if ent is None:
    print("EFIVAR.BIN MISSING")
    ok = False
else:
    chain = f.chain(ent["cluster"])
    lba = PART_LBA + f.b["first_data"] + (ent["cluster"] - 2) * f.b["spc"]
    store = f.read_chain(ent["cluster"], ent["size"])
    hdr = store[0:16]
    size32, fmt, state = struct.unpack_from("<IBB", store, 16)
    valid = (hdr.hex().upper() == "1636CFDD7532644198B6FE85707FFE7D"
             and size32 == 0x4000 and fmt == 0x5A and state == 0xFE)
    contiguous = chain == list(range(ent["cluster"], ent["cluster"] + len(chain)))
    print(f"EFIVAR.BIN size={ent['size']} chain={chain} contiguous={contiguous} "
          f"LBA={lba} valid_empty_store={valid}")
    ok &= contiguous and len(chain) == 4 and ent["size"] == 0x4000 and valid

print(f"NVTEST.RT absent (shipped image): {'NVTEST.RT' not in entries}")
print(f"driver sha256   : {sha(open(SRC['Sse42HvDxe.efi'], 'rb').read())}")
print("RESULT:", "ALL STRUCTURAL CHECKS + FILE HASHES OK" if ok else "FAILURES")

