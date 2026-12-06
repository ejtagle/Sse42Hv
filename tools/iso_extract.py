#!/usr/bin/env python3
"""Extract a single file from an ISO9660 image (no external tools)."""
import struct, sys

SECTOR = 2048

def read_sector(fs, lba, count=1):
    fs.seek(lba * SECTOR)
    return fs.read(SECTOR * count)

def parse_dir(fs, extent, size):
    entries = {}
    data = read_sector(fs, extent, (size + SECTOR - 1) // SECTOR)
    pos = 0
    while pos < len(data):
        length = data[pos]
        if length == 0:
            pos = ((pos // SECTOR) + 1) * SECTOR
            if pos >= len(data):
                break
            continue
        rec = data[pos:pos + length]
        if len(rec) < 33:
            break
        extent_lba = struct.unpack_from('<I', rec, 2)[0]
        data_len = struct.unpack_from('<I', rec, 10)[0]
        flags = rec[25]
        name_len = rec[32]
        name = rec[33:33 + name_len].decode('latin-1')
        if name not in ('\x00', '\x01'):
            name = name.split(';')[0].upper()
            entries[name] = (extent_lba, data_len, flags)
        pos += length
    return entries

def find_path(fs, components):
    pvd = read_sector(fs, 16)
    root = parse_dir(fs, struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0])
    cur = root
    entry = None
    for comp in components:
        entry = cur.get(comp.upper())
        if entry is None:
            return None
        if comp != components[-1]:
            cur = parse_dir(fs, entry[0], entry[1])
    return entry

def main():
    iso, inner, out = sys.argv[1], sys.argv[2], sys.argv[3]
    with open(iso, 'rb') as fs:
        e = find_path(fs, inner.split('/'))
        if e is None:
            raise SystemExit(f'not found: {inner}')
        lba, size, flags = e
        data = read_sector(fs, lba, (size + SECTOR - 1) // SECTOR)[:size]
        open(out, 'wb').write(data)
        print(f'wrote {out}  {size} bytes  (lba {lba})')

main()
