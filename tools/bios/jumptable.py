#!/usr/bin/env python3
"""Decode the F000:0070 jump table and dump boot-block structure."""
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()
F = 0xF0000

print("=== jump table at F000:0070 (file 0x%05X) ===" % (F+0x70))
i = 0
entries = []
while True:
    off = F + 0x70 + i*3
    if d[off] != 0xE9: break
    rel = int.from_bytes(d[off+1:off+3],'little',signed=True)
    tgt = (off + 3 + rel) & 0xFFFF
    entries.append((0x70 + i*3, tgt))
    i += 1
for idx,(off,tgt) in enumerate(entries):
    print("  [%2d] F000:%04X  E9 %s -> F000:%04X   (file %06X)" % (
        idx, off, d[F+off+1:F+off+3].hex(), tgt, F+tgt))
print("  total entries: %d" % len(entries))

print()
print("=== bytes after the table ===")
end = F + 0x70 + len(entries)*3
for r in range(0, 0x60, 16):
    chunk = d[end+r:end+r+16]
    print("  %06X  %-47s  %s" % (end+r, ' '.join('%02x'%c for c in chunk),
          ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)))

print()
print("=== header at F000:0000 (file 0xF0000) ===")
for r in range(0, 0x70, 16):
    chunk = d[F+r:F+r+16]
    print("  %06X  %-47s  %s" % (F+r, ' '.join('%02x'%c for c in chunk),
          ''.join(chr(c) if 32<=c<127 else '.' for c in chunk)))
