#!/usr/bin/env python3
"""Is PcdSse42HvVm86OnlyIntrArming=TRUE byte-identical to the pre-switch build?

The pre-switch `lin` driver is still embedded in the lifeboat container that the
JOB 1 rigs ran (bochstest\\lb_m2_lin.bin), so the exact bytes are recoverable.
The switch added a PCD, which grows the generated PCD database even when the
value folds to the same code path - so an exact match is not expected.  What
matters is WHERE the difference is: if it is outside the PE .text section, the
executable code is unchanged and the default build is behaviourally identical.

Usage: python tmp/pcd_neutrality.py <container.bin> <new.efi>
"""
import hashlib
import struct
import sys


def sections(pe):
    e_lfanew = struct.unpack_from('<I', pe, 0x3C)[0]
    assert pe[e_lfanew:e_lfanew + 4] == b'PE\0\0'
    coff = e_lfanew + 4
    nsec = struct.unpack_from('<H', pe, coff + 2)[0]
    optsz = struct.unpack_from('<H', pe, coff + 16)[0]
    opt = coff + 20
    magic = struct.unpack_from('<H', pe, opt)[0]
    assert magic == 0x20B, hex(magic)          # PE32+
    sect = opt + optsz
    out = []
    for i in range(nsec):
        o = sect + i * 40
        name = pe[o:o + 8].rstrip(b'\0').decode('latin-1')
        vsize, vaddr, rsize, raddr = struct.unpack_from('<IIII', pe, o + 8)
        out.append((name, vaddr, vsize, raddr, rsize))
    return out


def main():
    cont, newp = sys.argv[1], sys.argv[2]
    blob = open(cont, 'rb').read()
    assert blob[:4] == b'SSE4', 'not an SSE4 container'
    hv = struct.unpack_from('<III', blob, 4)[0]
    old = blob[16:16 + hv]
    new = open(newp, 'rb').read()
    print('old (in container): %d B sha256 %s' % (len(old), hashlib.sha256(old).hexdigest().upper()))
    print('new (PCD build)   : %d B sha256 %s' % (len(new), hashlib.sha256(new).hexdigest().upper()))

    secs = sections(new)
    print('\nPE sections of the new image:')
    for n, va, vs, ra, rs in secs:
        print('  %-8s va=0x%08x vsize=0x%-6x raw=0x%08x rsize=0x%-6x' % (n, va, vs, ra, rs))

    n = min(len(old), len(new))
    diffs = [i for i in range(n) if old[i] != new[i]]
    tail_extra = len(new) - n
    print('\ndiffering bytes in the common prefix: %d of %d' % (len(diffs), n))
    if tail_extra > 0:
        print('new image has %d trailing byte(s) beyond the old one' % tail_extra)

    def where(off):
        for name, va, vs, ra, rs in secs:
            if ra <= off < ra + rs:
                return name
        # headers
        if off < min(r for _, _, _, r, _ in secs):
            return 'HEADERS'
        return '?'

    bucket = {}
    for off in diffs:
        bucket.setdefault(where(off), 0)
        bucket[where(off)] += 1

    print('\ndifferences by section:')
    for k in sorted(bucket, key=lambda x: -bucket[x]):
        print('  %-10s %d byte(s)' % (k, bucket[k]))

    # contiguous ranges, capped
    ranges = []
    if diffs:
        s = p = diffs[0]
        for o in diffs[1:]:
            if o == p + 1:
                p = o
                continue
            ranges.append((s, p))
            s = p = o
        ranges.append((s, p))
    print('\ndiffering ranges: %d' % len(ranges))
    for s, e in ranges[:20]:
        print('  0x%06x..0x%06x (%d B) in %s' % (s, e, e - s + 1, where(s)))

    text = [b for b in bucket if b == '.text']
    print('\nVERDICT:',
          'code (.text) identical - only the PCD database differs'
          if not text else '.text DIFFERS - the switch changes executed code')
    return 0


if __name__ == '__main__':
    sys.exit(main())
