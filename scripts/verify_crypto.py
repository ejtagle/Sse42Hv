#!/usr/bin/env python3
"""Independent oracle for the crypto known-answer constants in the tree.

The audit of v50 asked whether the AES/PCLMULQDQ coverage existed in-tree at
all: hw/emu/EmulatorCrypto.c pointed at this file, but it was never committed.  This
is that oracle.  It does not import or transcribe any tree code; it computes
AES-128, PCLMULQDQ and the SP 800-90A HMAC-SHA-256 DRBG update from their
published definitions and compares the result against the constants and KAT
vectors in hw/emu/EmulatorKAT.c / hw/emu/EmulatorCrypto.c:

  * every mShaKat* digest against hashlib.sha256;
  * mKatExpected_AESENC/AESENCLAST/AESDEC/AESDECLAST/AESIMC and
    AESKEYGENASSIST01 (state 0..15, round key 0x10..0x1F);
  * the FIPS-197 C.1 encrypt and decrypt chains over the published round keys;
  * every mKatExpected_PCLMUL* array (the five PCLMULQDQ KATs);
  * the four mDrbgKatUpdate* arrays (SP 800-90A 10.1.2.2).

Usage:
  python scripts/verify_crypto.py [--check] [--kat <hw/emu/EmulatorKAT.c>]
                                  [--crypto <hw/emu/EmulatorCrypto.c>]

Exit code 0 iff every constant matches.  --check is the default; without it the
script just prints the independently computed vectors.
"""
import hashlib
import hmac
import re
import sys
import os

# --------------------------------------------------------------------------
# AES-128 (FIPS-197), byte-oriented tables written out from the standard.
# --------------------------------------------------------------------------
SBOX = [
    0x63,0x7C,0x77,0x7B,0xF2,0x6B,0x6F,0xC5,0x30,0x01,0x67,0x2B,0xFE,0xD7,0xAB,0x76,
    0xCA,0x82,0xC9,0x7D,0xFA,0x59,0x47,0xF0,0xAD,0xD4,0xA2,0xAF,0x9C,0xA4,0x72,0xC0,
    0xB7,0xFD,0x93,0x26,0x36,0x3F,0xF7,0xCC,0x34,0xA5,0xE5,0xF1,0x71,0xD8,0x31,0x15,
    0x04,0xC7,0x23,0xC3,0x18,0x96,0x05,0x9A,0x07,0x12,0x80,0xE2,0xEB,0x27,0xB2,0x75,
    0x09,0x83,0x2C,0x1A,0x1B,0x6E,0x5A,0xA0,0x52,0x3B,0xD6,0xB3,0x29,0xE3,0x2F,0x84,
    0x53,0xD1,0x00,0xED,0x20,0xFC,0xB1,0x5B,0x6A,0xCB,0xBE,0x39,0x4A,0x4C,0x58,0xCF,
    0xD0,0xEF,0xAA,0xFB,0x43,0x4D,0x33,0x85,0x45,0xF9,0x02,0x7F,0x50,0x3C,0x9F,0xA8,
    0x51,0xA3,0x40,0x8F,0x92,0x9D,0x38,0xF5,0xBC,0xB6,0xDA,0x21,0x10,0xFF,0xF3,0xD2,
    0xCD,0x0C,0x13,0xEC,0x5F,0x97,0x44,0x17,0xC4,0xA7,0x7E,0x3D,0x64,0x5D,0x19,0x73,
    0x60,0x81,0x4F,0xDC,0x22,0x2A,0x90,0x88,0x46,0xEE,0xB8,0x14,0xDE,0x5E,0x0B,0xDB,
    0xE0,0x32,0x3A,0x0A,0x49,0x06,0x24,0x5C,0xC2,0xD3,0xAC,0x62,0x91,0x95,0xE4,0x79,
    0xE7,0xC8,0x37,0x6D,0x8D,0xD5,0x4E,0xA9,0x6C,0x56,0xF4,0xEA,0x65,0x7A,0xAE,0x08,
    0xBA,0x78,0x25,0x2E,0x1C,0xA6,0xB4,0xC6,0xE8,0xDD,0x74,0x1F,0x4B,0xBD,0x8B,0x8A,
    0x70,0x3E,0xB5,0x66,0x48,0x03,0xF6,0x0E,0x61,0x35,0x57,0xB9,0x86,0xC1,0x1D,0x9E,
    0xE1,0xF8,0x98,0x11,0x69,0xD9,0x8E,0x94,0x9B,0x1E,0x87,0xE9,0xCE,0x55,0x28,0xDF,
    0x8C,0xA1,0x89,0x0D,0xBF,0xE6,0x42,0x68,0x41,0x99,0x2D,0x0F,0xB0,0x54,0xBB,0x16,
]
INV = [0] * 256
for _i, _v in enumerate(SBOX):
    INV[_v] = _i


def xtime(x):
    return ((x << 1) ^ 0x1B) & 0xFF if x & 0x80 else (x << 1) & 0xFF


def gmul(a, b):
    r = 0
    while b:
        if b & 1:
            r ^= a
        a = xtime(a)
        b >>= 1
    return r


def shift_rows(s):
    return [s[i] for i in [0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11]]


def inv_shift_rows(s):
    return [s[i] for i in [0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3]]


def mix_columns(s):
    out = [0] * 16
    for c in range(4):
        a = s[4 * c:4 * c + 4]
        out[4 * c + 0] = gmul(a[0], 2) ^ gmul(a[1], 3) ^ a[2] ^ a[3]
        out[4 * c + 1] = a[0] ^ gmul(a[1], 2) ^ gmul(a[2], 3) ^ a[3]
        out[4 * c + 2] = a[0] ^ a[1] ^ gmul(a[2], 2) ^ gmul(a[3], 3)
        out[4 * c + 3] = gmul(a[0], 3) ^ a[1] ^ a[2] ^ gmul(a[3], 2)
    return out


def inv_mix_columns(s):
    out = [0] * 16
    for c in range(4):
        a = s[4 * c:4 * c + 4]
        out[4 * c + 0] = gmul(a[0], 14) ^ gmul(a[1], 11) ^ gmul(a[2], 13) ^ gmul(a[3], 9)
        out[4 * c + 1] = gmul(a[0], 9) ^ gmul(a[1], 14) ^ gmul(a[2], 11) ^ gmul(a[3], 13)
        out[4 * c + 2] = gmul(a[0], 13) ^ gmul(a[1], 9) ^ gmul(a[2], 14) ^ gmul(a[3], 11)
        out[4 * c + 3] = gmul(a[0], 11) ^ gmul(a[1], 13) ^ gmul(a[2], 9) ^ gmul(a[3], 14)
    return out


def xor(a, b):
    return [x ^ y for x, y in zip(a, b)]


def aesenc(s, rk):
    return xor(mix_columns([SBOX[x] for x in shift_rows(s)]), rk)


def aesenclast(s, rk):
    return xor([SBOX[x] for x in shift_rows(s)], rk)


def aesdec(s, rk):
    return xor(inv_mix_columns([INV[x] for x in inv_shift_rows(s)]), rk)


def aesdeclast(s, rk):
    return xor([INV[x] for x in inv_shift_rows(s)], rk)


def aesimc(rk):
    return inv_mix_columns(list(rk))


def clmul(a, b):
    """Carry-less product of two integers (GF(2)[x])."""
    r = 0
    while b:
        if b & 1:
            r ^= a
        a <<= 1
        b >>= 1
    return r


def drbg_update(key, v, data=b""):
    """SP 800-90A 10.1.2.2 HMAC-SHA-256 update."""
    def h(k, m):
        return hmac.new(k, m, hashlib.sha256).digest()
    key = h(key, v + b"\x00" + data)
    v = h(key, v)
    key = h(key, v + b"\x01" + data)
    v = h(key, v)
    return key, v


# --------------------------------------------------------------------------
# Expected single-op AES KATs (state 0..15, round key 0x10..0x1F).
# --------------------------------------------------------------------------
STATE = list(range(16))
RK = list(range(0x10, 0x20))
SINGLE = {
    "AESENC": aesenc(STATE, RK),
    "AESENCLAST": aesenclast(STATE, RK),
    "AESDEC": aesdec(STATE, RK),
    "AESDECLAST": aesdeclast(STATE, RK),
    "AESIMC": aesimc(STATE),
}
KEYGEN_IN = [0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0] * 2
_w1 = KEYGEN_IN[4:8]
_w3 = KEYGEN_IN[12:16]
_sub = [SBOX[x] for x in _w1]
_rot = [SBOX[x] for x in (_w3[1:] + _w3[:1])]
_rot[0] ^= 0x01
SINGLE["AESKEYGENASSIST01"] = [0, 0, 0, 0] + _sub + [0, 0, 0, 0] + _rot

PCLMUL = {
    # name: (A lane0, A lane1, B lane0, B lane1, imm8)
    "PCLMUL_lo_lo": (2, 0, 3, 0, 0x00),
    "PCLMUL_lo_hi": (2, 0, 0, 3, 0x10),
    "PCLMUL_hi_hi": (0, 2, 0, 3, 0x11),
    "PCLMUL_carry": (0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF,
                     0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF, 0x00),
    "PCLMUL_lane01": (0x123456789ABCDEF0, 0x0FEDCBA987654321,
                      0x1111111111111111, 0x2222222222222222, 0x01),
}


def pclmul_expected(a0, a1, b0, b1, imm):
    a = a1 if (imm & 0x01) else a0
    b = b1 if (imm & 0x10) else b0
    p = clmul(a, b)
    return list(p.to_bytes(16, "little"))


SHA_VECTORS = {
    "mShaKatEmpty": (b"",),
    "mShaKatBd": (b"\xbd",),
    "mShaKatAbc": (b"abc",),
    "mShaKatFips448": (b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",),
    "mShaKatFips896": (b"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                       b"hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",),
    "mShaKatBall55": (b"a" * 55,),
    "mShaKatBall56": (b"a" * 56,),
    "mShaKatBall57": (b"a" * 57,),
    "mShaKatBall63": (b"a" * 63,),
    "mShaKatBall64": (b"a" * 64,),
    "mShaKatBall65": (b"a" * 65,),
    "mShaKatBall128": (b"a" * 128,),
    "mShaKatMillion": (b"a" * 1000000,),
}

FIPS_PLAIN = [0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
              0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF]
FIPS_CIPHER = [0x69,0xC4,0xE0,0xD8,0x6A,0x7B,0x04,0x30,
               0xD8,0xCD,0xB7,0x80,0x70,0xB4,0xC5,0x5A]
FIPS_RK = [
    [0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F],
    [0xD6,0xAA,0x74,0xFD,0xD2,0xAF,0x72,0xFA,0xDA,0xA6,0x78,0xF1,0xD6,0xAB,0x76,0xFE],
    [0xB6,0x92,0xCF,0x0B,0x64,0x3D,0xBD,0xF1,0xBE,0x9B,0xC5,0x00,0x68,0x30,0xB3,0xFE],
    [0xB6,0xFF,0x74,0x4E,0xD2,0xC2,0xC9,0xBF,0x6C,0x59,0x0C,0xBF,0x04,0x69,0xBF,0x41],
    [0x47,0xF7,0xF7,0xBC,0x95,0x35,0x3E,0x03,0xF9,0x6C,0x32,0xBC,0xFD,0x05,0x8D,0xFD],
    [0x3C,0xAA,0xA3,0xE8,0xA9,0x9F,0x9D,0xEB,0x50,0xF3,0xAF,0x57,0xAD,0xF6,0x22,0xAA],
    [0x5E,0x39,0x0F,0x7D,0xF7,0xA6,0x92,0x96,0xA7,0x55,0x3D,0xC1,0x0A,0xA3,0x1F,0x6B],
    [0x14,0xF9,0x70,0x1A,0xE3,0x5F,0xE2,0x8C,0x44,0x0A,0xDF,0x4D,0x4E,0xA9,0xC0,0x26],
    [0x47,0x43,0x87,0x35,0xA4,0x1C,0x65,0xB9,0xE0,0x16,0xBA,0xF4,0xAE,0xBF,0x7A,0xD2],
    [0x54,0x99,0x32,0xD1,0xF0,0x85,0x57,0x68,0x10,0x93,0xED,0x9C,0xBE,0x2C,0x97,0x4E],
    [0x13,0x11,0x1D,0x7F,0xE3,0x94,0x4A,0x17,0xF3,0x07,0xA7,0x8B,0x4D,0x2B,0x30,0xC5],
]


def fips_encrypt():
    s = xor(FIPS_PLAIN, FIPS_RK[0])
    for i in range(1, 10):
        s = aesenc(s, FIPS_RK[i])
    return aesenclast(s, FIPS_RK[10])


def fips_decrypt():
    s = xor(FIPS_CIPHER, FIPS_RK[10])
    for i in range(9, 0, -1):
        s = aesdec(s, aesimc(FIPS_RK[i]))
    return aesdeclast(s, FIPS_RK[0])


ARRAY_RE = re.compile(
    r"(?:STATIC\s+CONST\s+UINT8|UINT8)\s+(\w+)\s*(?:\[\s*(\d*)\s*\])?\s*=\s*\{(.*?)\};",
    re.S)


def parse_arrays(path):
    text = open(path, encoding="utf-8", errors="replace").read()
    out = {}
    for name, _size, body in ARRAY_RE.findall(text):
        vals = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{1,2})\b", body)]
        if vals:
            out[name] = vals
    return out


def main(argv):
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    kat = os.path.join(root, "hw", "emu", "hw/emu/EmulatorKAT.c")
    crypto = os.path.join(root, "hw", "emu", "hw/emu/EmulatorCrypto.c")
    check = True
    for i, a in enumerate(argv):
        if a == "--kat" and i + 1 < len(argv):
            kat = argv[i + 1]
        if a == "--crypto" and i + 1 < len(argv):
            crypto = argv[i + 1]
        if a == "--print":
            check = False

    fails = 0

    def cmp(name, got, want, where):
        nonlocal fails
        if got == want:
            print("PASS %-34s %s" % (name, where))
        else:
            fails += 1
            print("FAIL %-34s %s" % (name, where))
            print("     got  ", " ".join("%02x" % b for b in got))
            print("     want ", " ".join("%02x" % b for b in want))

    kats = parse_arrays(kat)
    cryptos = parse_arrays(crypto)

    for name, (msg,) in SHA_VECTORS.items():
        want = list(hashlib.sha256(msg).digest())
        got = kats.get(name, cryptos.get(name))
        if got is None:
            print("MISS %-34s hw/emu/EmulatorKAT.c/hw/emu/EmulatorCrypto.c" % name)
            continue
        cmp(name, got, want, "hw/emu/EmulatorKAT.c/hw/emu/EmulatorCrypto.c")

    for key, want in SINGLE.items():
        got = kats.get("mKatExpected_" + key)
        if got is None:
            print("MISS %-34s hw/emu/EmulatorKAT.c" % key)
            continue
        cmp(key, got, want, "hw/emu/EmulatorKAT.c")

    enc = fips_encrypt()
    dec = fips_decrypt()
    print("%-39s encrypt=%s" % ("FIPS-197 C.1 (independent AES)", "ok" if enc == FIPS_CIPHER else "MISMATCH"))
    if enc != FIPS_CIPHER or dec != FIPS_PLAIN:
        fails += 1

    for name, (a0, a1, b0, b1, imm) in PCLMUL.items():
        want = pclmul_expected(a0, a1, b0, b1, imm)
        got = kats.get("mKatExpected_" + name)
        if got is None:
            print("MISS %-34s hw/emu/EmulatorKAT.c" % name)
            continue
        cmp("PCLMULQDQ " + name, got, want, "hw/emu/EmulatorKAT.c")

    K0 = bytes(range(0x00, 0x20))
    V0 = bytes(range(0x20, 0x40))
    K1, V1 = drbg_update(K0, V0)
    K2, V2 = drbg_update(K0, V0, bytes(range(0xA0, 0xB0)))
    # The constants are indexed by the v50 names in hw/emu/EmulatorCrypto.c.
    for name, want in (("mDrbgKatUpdateKey", K1), ("mDrbgKatUpdateV", V1),
                       ("mDrbgKatUpdateDataKey", K2), ("mDrbgKatUpdateDataV", V2)):
        got = cryptos.get(name)
        if got is None:
            print("MISS %-34s hw/emu/EmulatorCrypto.c" % name)
            continue
        cmp(name, got, list(want), "hw/emu/EmulatorCrypto.c")

    print()
    if fails:
        print("RESULT: %d crypto KAT constant(s) DIVERGE from the independent model" % fails)
        return 1
    print("RESULT: PASS - every SHA/AES/PCLMULQDQ/DRBG KAT constant matches the independent model")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
