"""Convert a raw framebuffer dump into a PNG (no third-party libraries).

Usage: raw2png.py raw.bin out.png WIDTH HEIGHT [bpp]

The dump is a plain copy of the VBE linear framebuffer, rows top to bottom.
"""
import struct
import sys
import zlib


def write_png(path, width, height, rgb_rows):
    raw = b"\x00" + b""  # placeholder
    raw = b"".join(b"\x00" + row for row in rgb_rows)   # filter 0 per scanline
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
           chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    open(path, "wb").write(png)


def main():
    src, dst, width, height = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    bpp = int(sys.argv[5]) if len(sys.argv) > 5 else 32
    data = open(src, "rb").read()
    bpp_bytes = bpp // 8
    stride = width * bpp_bytes
    rows = []
    for y in range(height):
        off = y * stride
        if off + stride > len(data):
            rows.append(b"\x00" * (width * 3))
            continue
        line = data[off:off + stride]
        if bpp == 32:
            # BGRX -> RGB
            row = bytearray(width * 3)
            row[0::3] = line[2::4]
            row[1::3] = line[1::4]
            row[2::3] = line[0::4]
            rows.append(bytes(row))
        elif bpp == 24:
            row = bytearray(width * 3)
            row[0::3] = line[2::3]
            row[1::3] = line[1::3]
            row[2::3] = line[0::3]
            rows.append(bytes(row))
        else:
            rows.append(b"\x00" * (width * 3))
    write_png(dst, width, height, rows)
    print(f"wrote {dst} ({width}x{height}x{bpp}) from {len(data):,} bytes")


if __name__ == "__main__":
    main()
