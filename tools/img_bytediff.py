#!/usr/bin/env python3
"""List the exact differing byte offsets between two equal-sized images.

1452 differing bytes in a 538 MB image is small enough to print every offset
and the surrounding bytes, which is what actually identifies the difference
(FAT metadata vs. payload vs. bootsector) instead of guessing from block hashes.
"""
import sys

a, b = sys.argv[1], sys.argv[2]
da = open(a, 'rb').read()
db = open(b, 'rb').read()
assert len(da) == len(db), (len(da), len(db))

diffs = [i for i in range(len(da)) if da[i] != db[i]]
print('differing bytes: %d' % len(diffs))
# group runs
runs = []
if diffs:
    s = p = diffs[0]
    for o in diffs[1:]:
        if o == p + 1:
            p = o
            continue
        runs.append((s, p))
        s = p = o
    runs.append((s, p))
print('runs: %d' % len(runs))
for s, e in runs[:60]:
    ctx = 16
    lo = max(0, s - ctx)
    hi = min(len(da), e + 1 + ctx)
    print('  off 0x%08x..0x%08x (%d B)' % (s, e, e - s + 1))
    print('    A: %s' % da[lo:hi].hex())
    print('    B: %s' % db[lo:hi].hex())
if len(runs) > 60:
    print('  ... %d more runs' % (len(runs) - 60))

# interpret offsets as LBAs
print()
lbas = sorted({o // 512 for o in diffs})
print('differing 512-B sectors (%d): %s%s'
      % (len(lbas), lbas[:40], ' ...' if len(lbas) > 40 else ''))
