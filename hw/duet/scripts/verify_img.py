import hashlib
import struct
import sys
sys.path.insert(0, r"work\duet")
from fatls import Fat

IMG = r"out\Sse42Hv_DUET.img"
PART_LBA = 2048

def sha(b):
    return hashlib.sha256(b).hexdigest().upper()

data = open(IMG, "rb").read()
print(f"image bytes      : {len(data):,}")
print(f"image >= 530 MiB : {len(data) >= 530 * 1024 * 1024}")
print(f"MBR sig          : {data[510:512].hex().upper()}")
e = 0x1BE
print(f"part1 status     : 0x{data[e]:02X}")
print(f"part1 type       : 0x{data[e+4]:02X}")
print(f"part1 LBA        : {struct.unpack_from('<I', data, e+8)[0]}")
print(f"part1 sectors    : {struct.unpack_from('<I', data, e+12)[0]}")
print(f"part1 CHS start  : {data[e+1:e+4].hex().upper()}  end: {data[e+5:e+8].hex().upper()}")
print(f"MBR code 0..0x1B5: {sha(data[0:0x1B6])}")

vbr = data[PART_LBA*512:PART_LBA*512+512]
print(f"VBR sig          : {vbr[510:512].hex().upper()}")
print(f"VBR bps/spc      : {struct.unpack_from('<H', vbr, 11)[0]} / {vbr[13]}")
print(f"VBR hidden       : {struct.unpack_from('<I', vbr, 28)[0]}")
print(f"VBR total        : {struct.unpack_from('<I', vbr, 32)[0]}")
print(f"VBR fatsz        : {struct.unpack_from('<I', vbr, 36)[0]}")
print(f"VBR root cluster : {struct.unpack_from('<I', vbr, 44)[0]}")
print(f"VBR label        : {vbr[71:82].decode('ascii')}")
print(f"VBR LBA offset   : {struct.unpack_from('<I', vbr, 0x1FA)[0]}")
print(f"VBR patch 0x8C   : {vbr[0x8C:0xA2].hex().upper()}")
print(f"VBR patch 0xB0   : {vbr[0xB0:0xB2].hex().upper()}")

f = Fat(open(IMG, "rb"), PART_LBA*512)
print(f"volume           : {f.b['type']} clusters={f.b['clusters']} spc={f.b['spc']} "
      f"cluster_bytes={f.b['spc']*f.b['bps']} hidden={f.b['hidden']}")
entries = {}
for p, ent in f.walk():
    entries[p.upper()] = ent
    print(f"  {p:<34} size={ent['size']:>10,} cluster={ent['cluster']} attr=0x{ent['attr']:02X}")

checks = [
    ("EFILDR20", r"work\duet\edk2-201808\Build\DuetPkgX64\DEBUG_VS2015x86\FV\EfiLdr20"),
    ("SSE42HVD.EFI", r"bochstest\Sse42HvDxe_hw_hw.efi"),
    ("EFI/BOOT/BOOTX64.EFI", r"work\duet\edk2-201808\Build\DuetPkgX64\DEBUG_VS2015x86\X64\DuetPkg\Launcher\Launcher\DEBUG\Sse42HvLauncher.efi"),
    ("EFI/MICROSOFT/BOOT/BOOTMGFW.EFI", r"work\duet\winpe\EFI\MICROSOFT\BOOT\BOOTMGFW.EFI"),
    ("EFI/MICROSOFT/BOOT/BCD", r"work\duet\winpe\EFI\MICROSOFT\BOOT\BCD"),
    ("BOOT/BOOT.SDI", r"work\duet\winpe\BOOT\BOOT.SDI"),
    ("SOURCES/BOOT.WIM", r"work\duet\winpe\SOURCES\BOOT.WIM"),
]
ok = True
for path, src in checks:
    ent = entries.get(path.upper())
    if not ent:
        print(f"MISSING {path}")
        ok = False
        continue
    blob = f.read_chain(ent["cluster"], ent["size"])
    srcblob = open(src, "rb").read()
    same = sha(blob) == sha(srcblob)
    ok &= same
    print(f"hash {path:<32} {'OK ' if same else 'BAD'} {sha(blob)}")
print("ALL OK" if ok else "FAILURES")
