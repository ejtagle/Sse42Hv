#!/usr/bin/env python3
"""Extract a kernel + initrd from a TinyCore ISO and build an injection container.

The rig loads Linux without any block device: the emulator injects one container
file into guest RAM and the loader app boots the kernel from it.  This script
parses the ISO9660 directory tree (no external tools) to pull the two files, then
writes:

    offset 0   : magic 'SSE4' (4 bytes)
    offset 4   : hv_size     (LE u32)   hypervisor driver image (may be 0)
    offset 8   : kernel_size (LE u32)
    offset 12  : initrd_size (LE u32)
    offset 16  : hypervisor image, then kernel, then initrd

Usage:
    python tools/tc_iso_container.py <iso> <out.bin> [--hv PATH] [--kernel PATH] [--initrd PATH]
"""
import struct
import sys

SECTOR = 2048


def read_sector(fs, lba, count=1):
    fs.seek(lba * SECTOR)
    return fs.read(SECTOR * count)


def parse_dir(fs, extent, size):
    """Return {NAME: (extent_lba, size)} for one directory extent."""
    entries = {}
    data = read_sector(fs, extent, (size + SECTOR - 1) // SECTOR)
    pos = 0
    while pos < len(data):
        length = data[pos]
        if length == 0:
            # records never span a sector; skip to the next one
            pos = ((pos // SECTOR) + 1) * SECTOR
            if pos >= len(data):
                break
            continue
        rec = data[pos:pos + length]
        if len(rec) < 33:
            break
        ext_attr_len = rec[1]
        extent_lba = struct.unpack_from('<I', rec, 2)[0]
        data_len = struct.unpack_from('<I', rec, 10)[0]
        flags = rec[25]
        name_len = rec[32]
        raw = rec[33:33 + name_len]
        name = raw.decode('latin-1')
        if name not in ('\x00', '\x01'):
            name = name.split(';')[0].upper()
            entries[name] = (extent_lba, data_len, flags)
        pos += length
    return entries


def find_path(fs, components):
    pvd = read_sector(fs, 16)
    if pvd[0] != 1 or pvd[1:6] != b'CD001':
        raise SystemExit('not an ISO9660 image (no PVD at sector 16)')
    root = pvd[156:156 + 34]
    extent = struct.unpack_from('<I', root, 2)[0]
    size = struct.unpack_from('<I', root, 10)[0]
    entries = parse_dir(fs, extent, size)
    cur = None
    for comp in components:
        if comp == '':
            continue
        if cur is not None:
            entries = parse_dir(fs, cur[0], cur[1])
        key = comp.upper().split(';')[0]
        if key not in entries:
            # try the last path component as a prefix match (extensions vary)
            keys = [k for k in entries if k.startswith(key)]
            if not keys:
                raise SystemExit(f'{comp} not found under {components}')
            key = keys[0]
        cur = entries[key]
    return cur


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    iso, out = sys.argv[1], sys.argv[2]
    hv_path = None
    kernel_rel = 'boot/vmlinuz64'
    initrd_rel = 'boot/corepure64.gz'
    args = sys.argv[3:]
    for i, a in enumerate(args):
        if a == '--hv':
            hv_path = args[i + 1]
        elif a == '--kernel':
            kernel_rel = args[i + 1]
        elif a == '--initrd':
            initrd_rel = args[i + 1]

    with open(iso, 'rb') as fs:
        k_ext, k_size, _ = find_path(fs, kernel_rel.split('/'))
        i_ext, i_size, _ = find_path(fs, initrd_rel.split('/'))
        fs.seek(k_ext * SECTOR)
        kernel = fs.read(k_size)
        fs.seek(i_ext * SECTOR)
        initrd = fs.read(i_size)

    hv = b''
    if hv_path:
        with open(hv_path, 'rb') as fh:
            hv = fh.read()

    header = b'SSE4' + struct.pack('<III', len(hv), len(kernel), len(initrd))
    with open(out, 'wb') as f:
        f.write(header)
        f.write(hv)
        f.write(kernel)
        f.write(initrd)

    print(f'kernel : {kernel_rel}  {len(kernel):,} bytes at LBA {k_ext}')
    print(f'initrd : {initrd_rel}  {len(initrd):,} bytes at LBA {i_ext}')
    print(f'hv     : {hv_path}  {len(hv):,} bytes')
    print(f'wrote  : {out}  {16 + len(hv) + len(kernel) + len(initrd):,} bytes')
    print(f'kernel magic: {kernel[0]:02x}{kernel[1]:02x} '
          f'({"MZ (EFI stub)" if kernel[:2] == b"MZ" else "NOT a PE image"})')


if __name__ == '__main__':
    main()
