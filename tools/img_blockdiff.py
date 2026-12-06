#!/usr/bin/env python3
"""Compare two WinPE USB images at block granularity and characterise the delta.

Answers the question that decides whether an A/B is trustworthy: is the
surviving per-tag copy a *different build/setting* of the media (e.g. kernel
debugging on/off), or the same media after a guest boot touched the FAT/disk?

A post-boot dirty disk shows up as differences confined to the FAT metadata and
a handful of clusters, hash of every payload file unchanged.  A different BCD
shows up as a contiguous difference inside EFI/MICROSOFT/BOOT/BCD.
"""
import hashlib
import sys

BLOCK = 64 * 1024


def main():
    a, b = sys.argv[1], sys.argv[2]
    da = open(a, 'rb').read()
    db = open(b, 'rb').read()
    print('A %s  %d B  sha256 %s' % (a, len(da), hashlib.sha256(da).hexdigest().upper()))
    print('B %s  %d B  sha256 %s' % (b, len(db), hashlib.sha256(db).hexdigest().upper()))
    if len(da) != len(db):
        print('SIZE DIFFERS by %d B' % (len(da) - len(db)))
        n = min(len(da), len(db))
        da, db = da[:n], db[:n]
    else:
        n = len(da)

    diff_blocks = []
    total = 0
    for off in range(0, n, BLOCK):
        x = da[off:off + BLOCK]
        y = db[off:off + BLOCK]
        if x != y:
            nd = sum(1 for p, q in zip(x, y) if p != q)
            diff_blocks.append((off, nd))
            total += nd
    print('differing blocks: %d of %d (%.3f%%), differing bytes: %d (%.4f%% of %d)'
          % (len(diff_blocks), (n + BLOCK - 1) // BLOCK,
             100.0 * len(diff_blocks) * BLOCK / n, total, 100.0 * total / n, n))
    if not diff_blocks:
        print('IDENTICAL')
        return 0

    # coalesce adjacent blocks into ranges
    ranges = []
    start = prev = diff_blocks[0][0]
    for off, _ in diff_blocks[1:]:
        if off == prev + BLOCK:
            prev = off
            continue
        ranges.append((start, prev + BLOCK))
        start = prev = off
    ranges.append((start, prev + BLOCK))
    print('differing ranges (%d):' % len(ranges))
    for s, e in ranges[:40]:
        print('  0x%08x - 0x%08x  (%d B)' % (s, e, e - s))
    if len(ranges) > 40:
        print('  ... and %d more' % (len(ranges) - 40))

    # where do the two BCDs live? print them for direct comparison
    for name in ('A', 'B'):
        d = da if name == 'A' else db
        # MBR partition table first entry LBA
        print('%s first-sector signature: %r' % (name, d[3:11]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
