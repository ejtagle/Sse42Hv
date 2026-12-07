#!/usr/bin/env python3
"""Write a deterministic newc cpio archive for the CI guest initramfs.

The kernel's initramfs unpacker reads the newc ("070701") format; this script
exists so the image can be built from the repository alone, with no `cpio`
package and no timestamps that would make two runs differ.

Usage:
    python3 hw/ci/guest/mk-cpio.py OUT.cpio \
        --dir dev --dir proc --dir sys --dir tmp \
        --file init=build/guest/init

Each --file argument is NAME=PATH.  Entries are emitted in the order given:
a directory must precede anything that lives under it, which also makes the
archive byte-stable.
"""

import argparse
import sys

NEWC_MAGIC = b"070701"
MODE_DIR = 0o040755
MODE_FILE = 0o100755


def _field(value):
    return b"%08X" % value


def _pad4(length):
    return b"\0" * ((4 - (length % 4)) % 4)


def newc_entry(name, mode, data, ino):
    name_bytes = name.encode("ascii") + b"\0"
    header = b"".join(
        (
            NEWC_MAGIC,
            _field(ino),
            _field(mode),
            _field(0),          # uid
            _field(0),          # gid
            _field(1),          # nlink
            _field(0),          # mtime
            _field(len(data)),
            _field(0),          # devmajor
            _field(0),          # devminor
            _field(0),          # rdevmajor
            _field(0),          # rdevminor
            _field(len(name_bytes)),
            _field(0),          # check
        )
    )
    return header + name_bytes + _pad4(len(header) + len(name_bytes)) + data + _pad4(len(data))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output")
    parser.add_argument("--dir", action="append", default=[])
    parser.add_argument("--file", action="append", default=[])
    args = parser.parse_args()

    entries = []
    for name in args.dir:
        entries.append((name, MODE_DIR, b""))
    for spec in args.file:
        if "=" not in spec:
            raise SystemExit("--file wants NAME=PATH, got %r" % spec)
        name, path = spec.split("=", 1)
        with open(path, "rb") as handle:
            entries.append((name, MODE_FILE, handle.read()))

    blob = bytearray()
    for index, (name, mode, data) in enumerate(entries, 1):
        blob += newc_entry(name, mode, data, index)
    blob += newc_entry("TRAILER!!!", 0, b"", len(entries) + 1)

    with open(args.output, "wb") as handle:
        handle.write(blob)

    print("cpio: %d entries, %d bytes -> %s" % (len(entries) + 1, len(blob), args.output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
