"""Build the private Clover S3 test disk (bochstest/clover_w.img).

Same geometry-exact layout as tools/make_clover_bios.py (640x16x63,
MBR boot0af + FAT32 VBR boot1f32 + \\BOOT = boot7), but \\BOOT is the patched
boot7 from tools/clover_s3_boot7.py, which carries S3SaveStateDxe in its
DUETEFIMAINFV64 firmware volume.

Shared images are never written: output is bochstest/clover_w.img.
"""
import pathlib
import struct
import sys

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace")
sys.path.insert(0, str(ROOT / "tools"))
from mkfat32 import Fat32  # noqa: E402

CLOVER = ROOT / "clover_src" / "CloverV2-5176" / "CloverV2"
BOOT7 = ROOT / "clover_src" / "CloverV2-5176" / "CloverV2" / "Bootloaders" / "x64" / "boot7"
OUT = ROOT / "bochstest" / "clover_w.img"
HARNESS = ROOT / "edkenv" / "edk2" / "Build" / "OvmfX64" / "DEBUG_CLANGPDB" / "X64" / "SelfTest.efi"
APP = ROOT / "edkenv" / "edk2" / "Build" / "Sse42HvTest" / "DEBUG_CLANGPDB" / "X64" / "Sse42TestApp.efi"

CYL, HEADS, SPT = 640, 16, 63
TOTAL_SECTORS = CYL * HEADS * SPT
PART_LBA = 2048
VOLUME_SECTORS = TOTAL_SECTORS - PART_LBA


def chs_bytes(lba):
    s = lba % SPT + 1
    h = (lba // SPT) % HEADS
    c = lba // (SPT * HEADS)
    if c > 1023:
        return bytes([0xFE, 0xFF, 0xFF])
    return bytes([h & 0xFF, ((c >> 2) & 0xC0) | (s & 0x3F), c & 0xFF])


files = {}
efi_root = CLOVER / "EFI"
for p in efi_root.rglob("*"):
    if p.is_file():
        files[f"EFI/{p.relative_to(efi_root).as_posix()}"] = p.read_bytes()
if "EFI/CLOVER/config.plist" not in files:
    sample = efi_root / "CLOVER" / "config-sample.plist"
    if sample.exists():
        files["EFI/CLOVER/config.plist"] = sample.read_bytes()

files["BOOT"] = BOOT7.read_bytes()
S3DRV = ROOT / r"cloverbuild\s3fw\Build\S3MiniPkg\RELEASE_CLANGDWARF\X64\S3SaveStateDxe.efi"
for d in ("drivers/UEFI", "drivers/BIOS"):
    files[f"EFI/CLOVER/{d}/00S3SaveState.efi"] = S3DRV.read_bytes()
assert len(files["BOOT"]) == 450048

assert HARNESS.exists(), HARNESS
hv = HARNESS.read_bytes()
files["EFI/CLOVER/drivers/BIOS/SelfTest.efi"] = hv
if APP.exists():
    files["EFI/CLOVER/tools/Sse42TestApp.efi"] = APP.read_bytes()

print(f"tree: {len(files)} files, {sum(len(v) for v in files.values()):,} bytes")

fs = Fat32(0, base=0, spc=8, total_sectors=VOLUME_SECTORS)
fs.make_tree(files)
fs.flush_fat()
fs.boot_sector(0)
struct.pack_into("<I", fs.img, 28, PART_LBA)
vol = bytes(fs.img)
assert len(vol) == VOLUME_SECTORS * 512, (len(vol), VOLUME_SECTORS * 512)

vbr = bytearray((CLOVER / "BootSectors" / "boot1f32").read_bytes()[:512])
vbr[3:90] = vol[3:90]
vbr[510:512] = b"\x55\xAA"

img = bytearray(TOTAL_SECTORS * 512)
img[PART_LBA * 512:] = vol
img[PART_LBA * 512:PART_LBA * 512 + 512] = vbr

mbr = bytearray(512)
b0 = (CLOVER / "BootSectors" / "boot0af").read_bytes()[:446]
mbr[0:len(b0)] = b0
e = 446
mbr[e] = 0x80
mbr[e + 1:e + 4] = chs_bytes(PART_LBA)
mbr[e + 4] = 0x0C
mbr[e + 5:e + 8] = chs_bytes(TOTAL_SECTORS - 1)
struct.pack_into("<I", mbr, e + 8, PART_LBA)
struct.pack_into("<I", mbr, e + 12, VOLUME_SECTORS)
mbr[510:512] = b"\x55\xAA"
img[0:512] = mbr

OUT.write_bytes(bytes(img))
print(f"wrote {OUT} ({len(img):,} bytes = {len(img)//512} sectors)")

