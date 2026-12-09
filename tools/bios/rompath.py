"""Locate the ASUS P5G41T-M LX BIOS 1101 ROM image used by every script here.

The ROM is third-party firmware and is deliberately **not** part of this
repository (see README.md).  Point `BIOS_ROM` at your own copy, or drop the file
next to this one.

Resolution order
  1. $BIOS_ROM
  2. ./P5G41T-M-LX-ASUS-1101.ROM            (script directory, then cwd)
  3. ../../tmp/bios/P5G41T-M-LX-ASUS-1101.ROM   (the original workspace layout)

Expected image: 1 048 576 bytes
SHA-256: 371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403
"""
import hashlib
import os
import sys

NAME = "P5G41T-M-LX-ASUS-1101.ROM"
SHA256 = "371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403"
HERE = os.path.dirname(os.path.abspath(__file__))


def candidates():
    env = os.environ.get("BIOS_ROM")
    if env:
        yield env
    yield os.path.join(HERE, NAME)
    yield os.path.join(os.getcwd(), NAME)
    yield os.path.join(HERE, "..", "..", "tmp", "bios", NAME)


def find_rom(required=True):
    for path in candidates():
        if path and os.path.isfile(path):
            return os.path.abspath(path)
    if not required:
        return None
    sys.stderr.write(
        "error: cannot find %s\n"
        "       The ROM is not distributed with this repository.  Download\n"
        "       P5G41T-M-LX-ASUS-1101.zip (ASUS P5G41T-M LX, BIOS 1101) and\n"
        "       unzip it, then either:\n"
        "         set BIOS_ROM=C:\\path\\to\\%s      (Windows)\n"
        "         export BIOS_ROM=/path/to/%s       (POSIX)\n"
        "       or copy the file next to the scripts in tools/bios/.\n"
        "       Expected SHA-256: %s\n" % (NAME, NAME, NAME, SHA256))
    raise SystemExit(2)


def verify(path=None):
    """Return (path, actual_sha256); warn loudly if it is not the expected image."""
    path = path or find_rom()
    with open(path, "rb") as fh:
        digest = hashlib.sha256(fh.read()).hexdigest().upper()
    if digest != SHA256:
        sys.stderr.write("warning: %s\n         sha256 %s\n         does not match the analysed image %s\n"
                         % (path, digest, SHA256))
    return path, digest


ROM = find_rom()


if __name__ == "__main__":
    path, digest = verify()
    print("rom    : %s" % path)
    print("sha256 : %s" % digest)
    print("match  : %s" % (digest == SHA256))
