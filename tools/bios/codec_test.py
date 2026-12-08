#!/usr/bin/env python3
import zlib, lzma, bz2, math, collections
from rompath import ROM  # noqa: E402  (see rompath.py)
d = open(ROM,'rb').read()

print("=== how far do 0xC1000 and 0xE002C match? ===")
A,B = 0xC1000, 0xE002C
n=0
while n < 0x10000 and A+n < len(d) and B+n < len(d) and d[A+n]==d[B+n]:
    n+=1
print("  identical for %d (0x%X) bytes; first diff at 0xC%05X vs 0xE%05X" % (n,n,A+n,B+n))
if n:
    print("  bytes at diff: C: %s" % ' '.join('%02x'%c for c in d[A+n:A+n+16]))
    print("                 E: %s" % ' '.join('%02x'%c for c in d[B+n:B+n+16]))

print()
print("=== entropy of the high-entropy blobs (precise) ===")
def H(b):
    c=collections.Counter(b); n=len(b)
    return -sum((v/n)*math.log2(v/n) for v in c.values())
for a,b in [(0x0C0,0x20000),(0x20000,0x7F000),(0xB8000,0xC0000),(0xF7000,0xFC000),(0x00000,0x10000)]:
    print("  %06X-%06X  n=%7d  H=%.4f" % (a,b,b-a,H(d[a:b])))

print()
print("=== empirical codec tests on 0x20000 and 0xC0 blobs ===")
cands = {'0x000C0':0x0C0, '0x20000':0x20000, '0xB8000':0xB8000, '0xF7000':0xF7000}
for name,off in cands.items():
    blob = d[off:off+0x8000]
    results = []
    for wbits in (-15, 15, 31, 47):
        try:
            o = zlib.decompressobj(wbits)
            out = o.decompress(blob)
            if len(out) > 512: results.append(('zlib wbits=%d'%wbits, len(out)))
        except Exception: pass
    for fmt in (lzma.FORMAT_ALONE, lzma.FORMAT_XZ, lzma.FORMAT_RAW):
        try:
            f = [{'id':lzma.FILTER_LZMA1}] if fmt==lzma.FORMAT_RAW else None
            out = lzma.decompress(blob, format=fmt, filters=f) if f else lzma.decompress(blob, format=fmt)
            if len(out) > 512: results.append(('lzma fmt=%d'%fmt, len(out)))
        except Exception: pass
    try:
        out = bz2.decompress(blob)
        if len(out)>512: results.append(('bz2', len(out)))
    except Exception: pass
    try:
        o = zlib.decompressobj(-15)
        out = o.decompress(blob, 4*1024*1024)
        results.append(('raw-deflate partial', len(out), o.unconsumed_tail[:0]))
    except Exception as e:
        pass
    print("  %s -> %s" % (name, results if results else 'no standard codec matched'))

print()
print("=== 'MZ'-module size probe: look for end of module at 0xE002C copy ===")
# locate FF run boundaries in E bank
for o in range(0xE0000,0xF0000,0x1000):
    blk=d[o:o+0x1000]
    print("  %06X  nonFF=%d" % (o, sum(1 for x in blk if x!=0xFF)))
