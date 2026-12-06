#!/usr/bin/env python3
"""Package a hypervisor driver + a self-contained Linux EFI image into the
container the test loader (Sse42Hv/SelfTest) understands.

Layout:
    'SSE4' | hv_size | kernel_size | initrd_size | <hv> <kernel> <initrd>

`--kernel` is any EFI-bootable image: a bzImage with an EFI stub plus an initrd
supplied separately, or a self-contained UKI-style binary such as
LifeboatLinux.efi (which embeds its own initrd, so --initrd is omitted).

Usage:
    python tools/mk_container.py <out.bin> --hv HV.efi [--kernel K.efi] [--initrd I.gz]
"""
import struct
import sys


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    out = sys.argv[1]
    hv = kernel = initrd = b''
    args = sys.argv[2:]
    i = 0
    while i < len(args):
        if args[i] == '--hv':
            hv = open(args[i + 1], 'rb').read()
            i += 2
        elif args[i] == '--kernel':
            kernel = open(args[i + 1], 'rb').read()
            i += 2
        elif args[i] == '--initrd':
            initrd = open(args[i + 1], 'rb').read()
            i += 2
        else:
            raise SystemExit(f'unknown option {args[i]}')

    with open(out, 'wb') as f:
        f.write(b'SSE4' + struct.pack('<III', len(hv), len(kernel), len(initrd)))
        f.write(hv)
        f.write(kernel)
        f.write(initrd)

    print(f'hv     : {len(hv):,} bytes')
    print(f'kernel : {len(kernel):,} bytes'
          + ('  (self-contained: MZ/PE)' if kernel[:2] == b'MZ' else ''))
    print(f'initrd : {len(initrd):,} bytes')
    print(f'wrote  : {out}  {16 + len(hv) + len(kernel) + len(initrd):,} bytes')


if __name__ == '__main__':
    main()
