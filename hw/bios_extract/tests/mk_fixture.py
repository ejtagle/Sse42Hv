#!/usr/bin/env python3
"""Generate the synthetic AMI95 images used by tests/selftest.py.

The ASUS P5G41T-M LX 1101 ROM that motivated the fix is not redistributable,
so the regression test uses these images instead.  They are built from the same
on-disk layout the ROM has (a 64 KiB-addressable image mapped at the top of the
1 MiB ROM space, an ``AMIBIOSC`` ABC header, and a backwards AMI95 part chain),
and they reproduce the two failure shapes measured on the real ROM:

  fixture_bad_parts.rom   the measured defect: a part header whose ExpSize is
                          garbage (51,753,006 bytes) and whose payload is the
                          header of its neighbour, plus a part whose LH5 stream
                          is not LH5 at all.  Two valid LH5 parts surround them
                          so that "the good parts still decode" is tested too.
  fixture_bad_chain.rom   a valid part whose PrePart points into 0xFF padding:
                          the chain must be stopped by the module-ID check.
  fixture_out_of_image.rom
                          a valid part whose PrePart leaves the mapped image:
                          the chain must be stopped by the address check.

The LH5 encoder below is a literal-only LZHUFF5 encoder.  It is enough to build
a stream that the *real* decoder in src/lh5_extract.c expands exactly: every
literal gets an 8-bit canonical code and a block is 16 bits of symbol count,
the two table headers (all lengths 8, no matches), then 8 bits per byte.  It was
validated by decoding its output with the unpatched upstream tool.

Run without arguments to rewrite the committed fixtures; the self-test
regenerates them in memory and fails if the committed bytes differ.
"""

import os
import struct
import sys

IMAGE_SIZE = 0x10000           # 64 KiB: the size of the real ROM's low half
CHAIN_IMAGE_SIZE = 0x4000      # 16 KiB is enough for the chain fixtures
ROM_TOP = 0x100000             # the image is mapped at ROM_TOP - size

# Absolute addresses in the image, as AMI95 stores them in PrePart/Begin.
BOOT_STRING_OFFSET = 0x40
ABC_OFFSET = 0x200

# Part offsets inside the images.
GOOD1_HEADER = 0x1004
CORRUPT_HEADER = GOOD1_HEADER - 0x14    # immediately before GOOD1, as on the ROM
GOOD2_HEADER = 0x2000
BAD_LH5_HEADER = 0x3000
CHAIN_PADDING = 0x3000                  # inside the 16 KiB chain images
OUT_OF_IMAGE = 0x10FEF                  # below the 16 KiB image's base


def payload_one():
    return (b"Sse42Hv bios_extract self-test: valid LH5 part one.\n" +
            bytes(range(256)) * 3)


def payload_two():
    return (b"Sse42Hv bios_extract self-test: valid LH5 part two.\n" +
            bytes((i * 131 + 17) & 0xFF for i in range(2600)))


class _BitWriter:
    def __init__(self):
        self.out = bytearray()
        self.acc = 0
        self.nbits = 0

    def put(self, value, n):
        for bit in range(n - 1, -1, -1):
            self.acc = (self.acc << 1) | ((value >> bit) & 1)
            self.nbits += 1
            if self.nbits == 8:
                self.out.append(self.acc)
                self.acc = 0
                self.nbits = 0

    def finish(self):
        if self.nbits:
            self.out.append(self.acc << (8 - self.nbits))
        return bytes(self.out)


def lh5_encode_literals(data, block=4096):
    """Encode data as an LH5 stream of literal-only blocks."""
    writer = _BitWriter()
    for offset in range(0, len(data), block):
        chunk = data[offset:offset + block]
        writer.put(len(chunk), 16)   # symbols in this block
        writer.put(0, 5)             # read_pt_len(NT, TBIT, 3): n = 0
        writer.put(10, 5)            # that single code means c_len == 8
        writer.put(256, 9)           # read_c_len(): 256 entries ...
        writer.put(0, 4)             # read_pt_len(NP, PBIT, -1): n = 0
        writer.put(0, 4)             # ... single p code 0 (no matches)
        for byte in chunk:
            writer.put(byte, 8)      # the 8-bit literal code is the byte value
    return writer.finish()


def _split_address(absolute):
    """AMI95 stores an absolute ROM address as (hi << 4) + lo."""
    return absolute >> 4, absolute & 0xF


def _part_header(pre, csize, part_id, flags, realcs, romsize, expsize):
    if pre is None:                  # last part: 0xFFFF in either half
        lo = hi = 0xFFFF
    else:
        hi, lo = _split_address(pre)
    return struct.pack('<HHHBBIII', lo, hi, csize, part_id, flags,
                       realcs, romsize, expsize)


def _image(size):
    return bytearray(b'\xFF' * size)


def _put(image, offset, blob):
    image[offset:offset + len(blob)] = blob


def _finish(image):
    base = ROM_TOP - len(image)
    # The ABC header points at the first part of the chain; its address is
    # absolute, the image itself is mapped at `base`.
    begin = base + GOOD1_HEADER
    hi, lo = _split_address(begin)
    _put(image, ABC_OFFSET,
         struct.pack('<8s4sHIHH', b'AMIBIOSC', b'0800', 0, 0, lo, hi))
    _put(image, 0x00, b'BIOS_EXTRACT_SELFTEST')
    _put(image, BOOT_STRING_OFFSET, b'AMIBOOT ROM')
    return bytes(image)


def _add_good1(image, pre, payload):
    stream = lh5_encode_literals(payload)
    _put(image, GOOD1_HEADER,
         _part_header(pre, len(stream) + 2, 0x20, 0x00, 0x10631969,
                      len(stream), len(payload)))
    _put(image, GOOD1_HEADER + 0x14, stream)
    return stream


def build_bad_parts():
    """The measured defect plus a part that is not LH5."""
    image = _image(IMAGE_SIZE)
    base = ROM_TOP - IMAGE_SIZE
    one, two = payload_one(), payload_two()
    stream_one = lh5_encode_literals(one)
    stream_two = lh5_encode_literals(two)

    _add_good1(image, base + CORRUPT_HEADER, one)

    # The corrupt part: 51,753,006 bytes of expansion in a 64 KiB image, and a
    # payload that starts exactly at GOOD1's header (so it also overlaps it).
    _put(image, CORRUPT_HEADER,
         _part_header(base + GOOD2_HEADER, 26912, 0x20, 0x40,
                      0x10831969, 26912, 51753006))

    _put(image, GOOD2_HEADER,
         _part_header(base + BAD_LH5_HEADER, len(stream_two) + 2, 0x1B, 0x00,
                      0, len(stream_two), len(two)))
    _put(image, GOOD2_HEADER + 0x14, stream_two)

    bogus = b'\xFF' * 64
    _put(image, BAD_LH5_HEADER,
         _part_header(None, len(bogus) + 2, 0x21, 0x00, 0x00005553,
                      len(bogus), 4096))
    _put(image, BAD_LH5_HEADER + 0x14, bogus)

    return {
        'name': 'fixture_bad_parts.rom',
        'image': _finish(image),
        'extracted': {'amipci_1969_1063.rom': one, 'amibody_1b.rom': two},
        'absent': ['amipci_1969_1083.rom', 'amilang_US.rom'],
        'errors': [
            'Error: part at 0x00FF0: expanded size 51753006 does not fit in '
            'the 65536-byte image (packed 26912 bytes)',
            'Error: part at 0x00FF0: data at 0x01004 (26912 bytes) overlaps '
            'part at 0x01004',
            'Error: part at 0x03000: LH5 decode of 64 packed bytes into 4096 '
            'bytes failed; not extracted',
            'Error: 2 part(s) failed to extract; the output is incomplete.',
        ],
        'boot_carve': IMAGE_SIZE,
    }


def build_bad_chain():
    """A chain link that lands in 0xFF padding (an implausible module ID)."""
    image = _image(CHAIN_IMAGE_SIZE)
    base = ROM_TOP - CHAIN_IMAGE_SIZE
    one = payload_one()

    _add_good1(image, base + CHAIN_PADDING, one)

    return {
        'name': 'fixture_bad_chain.rom',
        'image': _finish(image),
        'extracted': {'amipci_1969_1063.rom': one},
        'absent': [],
        'errors': [
            'Error: part at 0x03000: implausible module ID 0xFF; '
            'stopping the chain',
        ],
        'boot_carve': CHAIN_IMAGE_SIZE,
    }


def build_out_of_image():
    """A chain link that falls below the mapped image."""
    image = _image(CHAIN_IMAGE_SIZE)
    base = ROM_TOP - CHAIN_IMAGE_SIZE
    one = payload_one()

    _add_good1(image, OUT_OF_IMAGE, one)

    return {
        'name': 'fixture_out_of_image.rom',
        'image': _finish(image),
        'extracted': {'amipci_1969_1063.rom': one},
        'absent': [],
        'errors': [
            'Error: part address 0x10FEF is below the image base 0xFC000; '
            'stopping the chain',
        ],
        'boot_carve': CHAIN_IMAGE_SIZE,
    }


BUILDERS = (build_bad_parts, build_bad_chain, build_out_of_image)


def fixtures():
    return [builder() for builder in BUILDERS]


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(here, 'fixtures')
    os.makedirs(out_dir, exist_ok=True)
    for fixture in fixtures():
        path = os.path.join(out_dir, fixture['name'])
        with open(path, 'wb') as handle:
            handle.write(fixture['image'])
        print('wrote %s (%d bytes)' % (path, len(fixture['image'])))
    return 0


if __name__ == '__main__':
    sys.exit(main())
