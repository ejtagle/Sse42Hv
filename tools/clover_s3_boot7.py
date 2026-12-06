"""Add the standalone S3SaveStateDxe to boot7's compressed DUETEFIMAINFV64 FV.

This is the binary-repack equivalent of adding
  INF MdeModulePkg/Universal/Acpi/S3SaveStateDxe/S3SaveStateDxe.inf
to Clover.fdf and rebuilding: the FV inside boot7 is decompressed, a valid
FFS driver file is appended in the free space, the volume is LZMA-compressed
again, and the EFILDR image table in boot7 is updated (the page tables that
GenPage places at 0x68000 are left untouched).

Inputs:
  clover_src/.../Bootloaders/x64/boot7          original firmware image
  cloverbuild/s3fw/.../S3SaveStateDxe.efi       built module (no-LTO)
Outputs:
  tmp/clover_s3_boot7                           patched boot7
  tmp/clover_fv_s3.bin                          decompressed patched FV (check)
"""
import lzma
import pathlib
import struct
import uuid

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace")
BOOT7 = ROOT / "clover_src/CloverV2-5176/CloverV2/Bootloaders/x64/boot7"
DRV = ROOT / r"cloverbuild\s3fw\Build\S3MiniPkg\RELEASE_CLANGDWARF\X64\S3SaveStateDxe.efi"
LZMA = ROOT / r"edkenv\edk2\BaseTools\Bin\Win32\LzmaCompress.exe"
OUT_BOOT7 = ROOT / "tmp/clover_s3_boot7"
OUT_FV = ROOT / "tmp/clover_fv_s3.bin"

# S3SaveStateDxe FILE_GUID (MdeModulePkg/Universal/Acpi/S3SaveStateDxe/S3SaveStateDxe.inf)
FILE_GUID = uuid.UUID("BDCE85BB-FBAA-4f4e-9264-501A2C249581")

FV_HDR = 0x1E00          # EFILDR header offset in boot7
FV_ENTRY = 0x1ED0        # image entry 3 (DUETEFIMAINFV64.z)
FV_OFF = 0xB588          # payload offset relative to the EFILDR header
FV_LEN = 0x3B209         # old compressed length
FV_USIZE = 0x2A0000      # uncompressed FV size (0x2a blocks * 64 KiB)
PAGE_TABLES = 0x68000    # GenPage page tables in boot7


def ffs_checksum(data):
    return (-sum(data)) & 0xFF


def build_ffs(pe: bytes) -> bytes:
    # EFI_SECTION_PE32 = 0x10
    sec_len = 4 + len(pe)
    sec = struct.pack("<I", sec_len | (0x10 << 24)) + pe
    pad = (-len(sec)) & 3
    sec += b"\0" * pad
    size = 24 + len(sec)
    size = (size + 7) & ~7
    body = sec + b"\0" * (size - 24 - len(sec))
    hdr = bytearray(24)
    hdr[0:16] = FILE_GUID.bytes_le
    hdr[16] = 0                       # header checksum filled below
    hdr[17] = 0                       # file checksum filled below
    hdr[18] = 0x07                    # EFI_FV_FILETYPE_DRIVER
    hdr[19] = 0x00                    # attributes
    hdr[20:23] = size.to_bytes(3, "little")
    hdr[23] = 0xF8                    # ERASE_POLARITY=1: header+data valid
    hdr[17] = 0xAA                    # FFS2 marker (all Clover FV files use 0xAA)
    tmp = bytearray(hdr)
    tmp[16] = 0
    tmp[17] = 0
    tmp[23] = 0
    hdr[16] = ffs_checksum(tmp)       # header checksum (both integrity bytes zero)
    return bytes(hdr) + body


def main():
    image = bytearray(BOOT7.read_bytes())
    blob = image[FV_HDR + FV_OFF: FV_HDR + FV_OFF + FV_LEN]
    props = blob[0]
    usize = struct.unpack_from("<Q", blob, 5)[0]
    assert usize == FV_USIZE, hex(usize)
    filt = [{"id": lzma.FILTER_LZMA1, "dict_size": 0x01000000,
             "lc": props % 9, "lp": (props // 9) % 5, "pb": props // 45}]
    fv = bytearray(lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=filt).decompress(blob[13:]))
    assert len(fv) == FV_USIZE

    # Find the free-space start by walking the FFS chain from the FV header.
    off = struct.unpack_from("<H", fv, 0x30)[0]
    while True:
        g = bytes(fv[off:off + 16])
        if g == b"\xff" * 16:
            break
        size = fv[off + 20] | (fv[off + 21] << 8) | (fv[off + 22] << 16)
        off = (off + size + 7) & ~7
    free = off
    assert free % 8 == 0

    drv = DRV.read_bytes()
    ffs = build_ffs(drv)
    assert free + len(ffs) < FV_USIZE
    fv[free:free + len(ffs)] = ffs
    # The rest of the free space stays 0xFF (erased).
    print(f"driver {len(drv):,} B -> FFS {len(ffs):,} B at FV 0x{free:x}")

    OUT_FV.write_bytes(bytes(fv))

    # Re-compress with the same EDK2 LzmaCompress tool the Clover build uses.
    fv_path = ROOT / "tmp/clover_fv_s3.rawfv"
    out_z = ROOT / "tmp/clover_fv_s3.z"
    fv_path.write_bytes(bytes(fv))
    import subprocess
    r = subprocess.run([str(LZMA), "-e", "-o", str(out_z), str(fv_path)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    new_blob = out_z.read_bytes()
    print(f"compressed FV {len(blob):,} -> {len(new_blob):,} B")
    # Sanity: decompress what the tool produced with the EFI header rules.
    nprops = new_blob[0]
    nusize = struct.unpack_from("<Q", new_blob, 5)[0]
    nfilt = [{"id": lzma.FILTER_LZMA1, "dict_size": 0x01000000,
              "lc": nprops % 9, "lp": (nprops // 9) % 5, "pb": nprops // 45}]
    check = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=nfilt).decompress(new_blob[13:])
    assert check == bytes(fv), "LzmaCompress round-trip mismatch"
    assert nusize == FV_USIZE
    assert len(new_blob) <= FV_LEN + (PAGE_TABLES - (FV_HDR + FV_OFF + FV_LEN))

    # Rebuild boot7: new blob in place, update image entry length + FileLength.
    image[FV_HDR + FV_OFF: FV_HDR + FV_OFF + len(new_blob)] = new_blob
    struct.pack_into("<I", image, FV_ENTRY + 8, len(new_blob))
    struct.pack_into("<I", image, FV_HDR + 8, FV_OFF + len(new_blob))
    # Clear any old trailing bytes of the previous blob, but never touch the
    # GenPage structures: the last page-table entry (or PDPTE) starts at
    # 0x67e00, i.e. 0x200 bytes *before* the nominal 0x68000 tables, and is
    # live data.  Leftover compressed bytes after the new stream are ignored
    # by the LZMA decompressor (it stops at the header's uncompressed size).
    end = FV_HDR + FV_OFF + len(new_blob)
    assert end <= 0x67E00
    OUT_BOOT7.write_bytes(bytes(image))
    print(f"boot7 {len(image):,} B, payload end 0x{end:x} (page tables 0x{PAGE_TABLES:x})")


if __name__ == "__main__":
    main()
