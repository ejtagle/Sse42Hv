#!/usr/bin/env python3
"""Replace the hypervisor blob inside an SSE4 container, keeping kernel+initrd.

The test loader (Sse42Hv/SelfTest) reads:
    'SSE4' | hv_size | kernel_size | initrd_size | <hv> <kernel> <initrd>
so a new driver build can be tested without rebuilding the (verified) kernel
and initrd payload.

Usage:
    python tools/repack_container.py <src.bin> <hv.efi> <out.bin>
"""
import struct
import sys


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    src, hv_path, out = sys.argv[1:4]
    blob = open(src, 'rb').read()
    if blob[:4] != b'SSE4':
        raise SystemExit(f'{src}: not an SSE4 container')
    hv_size, kernel_size, initrd_size = struct.unpack_from('<III', blob, 4)
    off = 16
    hv = blob[off:off + hv_size]
    off += hv_size
    kernel = blob[off:off + kernel_size]
    off += kernel_size
    initrd = blob[off:off + initrd_size]
    if off + initrd_size != len(blob):
        raise SystemExit(f'{src}: size mismatch (trailing {len(blob) - off - initrd_size} B)')
    new_hv = open(hv_path, 'rb').read()
    with open(out, 'wb') as f:
        f.write(b'SSE4' + struct.pack('<III', len(new_hv), len(kernel), len(initrd)))
        f.write(new_hv)
        f.write(kernel)
        f.write(initrd)
    print(f'src hv    : {hv_size:,} bytes')
    print(f'new hv    : {len(new_hv):,} bytes')
    print(f'kernel    : {len(kernel):,} bytes')
    print(f'initrd    : {len(initrd):,} bytes')
    print(f'wrote     : {out}  {16 + len(new_hv) + len(kernel) + len(initrd):,} bytes')


if __name__ == '__main__':
    main()
