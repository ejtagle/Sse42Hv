"""LH5 ("-lh5-", LZHUFF5) decoder — pure Python port of LHA's decode path.

This is the codec AMIBIOS8 uses for its compressed modules: an 8 KiB sliding
dictionary LZSS whose literals/lengths/offsets are coded with static Huffman
tables that are rebuilt at every 64 KiB block (``blocksize`` = 16-bit symbol
count).  The reference implementation is LHA (Haruyasu Yoshizaki, Koji Arai);
this port follows the cut-down version in coreboot/bios_extract
(``src/lh5_extract.c``), which is itself derived from lha-svn894.

Constants (LHA LH5):
    DICBIT = 13   -> 8 KiB dictionary
    MAXMATCH = 256
    THRESHOLD = 3
    NP = 14, NT = 19, NC = 510
    PBIT = 4, TBIT = 5, CBIT = 9, NPT = 0x80

Notes that cost time and are worth keeping:
  * the bit buffer is a 16-bit *left-shifting* register; ``fillbuf`` shifts the
    next input byte in from the right, MSB first;
  * ``make_table`` builds a first-level lookup table plus a binary tree for the
    codes longer than the table bits, and fails when the Kraft sum is not
    exactly 0x10000 — that failure is the reliable "this is not LH5 data"
    signal, and it is what rejects the false AMI chain entries in decode_parts.py.
"""
import struct

DICBIT = 13
MAXMATCH = 256
THRESHOLD = 3
NP = DICBIT + 1          # 14
NT = 16 + 3              # 19
NC = 255 + MAXMATCH + 2 - THRESHOLD   # 510
PBIT = 4
TBIT = 5
CBIT = 9
NPT = 0x80


class LH5Error(Exception):
    pass


class _Tables:
    __slots__ = ("left", "right")

    def __init__(self):
        self.left = [0] * (2 * NC)
        self.right = [0] * (2 * NC)


def make_table(nchar, bitlen, tablebits, table):
    """Build a decode table; raise LH5Error if the code lengths are not a valid
    canonical prefix code (Kraft sum != 0x10000)."""
    trees = make_table.trees
    left, right = trees.left, trees.right

    avail = nchar
    count = [0] * 17
    weight = [0] * 17
    start = [0] * 17
    for i in range(1, 17):
        count[i] = 0
        weight[i] = 1 << (16 - i)

    for i in range(nchar):
        bl = bitlen[i]
        if bl > 16:
            raise LH5Error("bad table (case a): bit length > 16")
        count[bl] += 1

    total = 0
    for i in range(1, 17):
        start[i] = total
        total += weight[i] * count[i]
    if (total & 0xFFFF) != 0 or tablebits > 16:
        raise LH5Error("bad table (case b): Kraft sum 0x%X != 0x10000" % (total & 0xFFFF))

    m = 16 - tablebits
    for i in range(1, tablebits + 1):
        start[i] >>= m
        weight[i] >>= m

    j = start[tablebits + 1] >> m
    k = min(1 << tablebits, 4096)
    if j != 0:
        for i in range(j, k):
            table[i] = 0

    for j in range(nchar):
        k = bitlen[j]
        if k == 0:
            continue
        length = start[k] + weight[k]
        if k <= tablebits:
            length = min(length, 4096)
            for i in range(start[k], length):
                table[i] = j
        else:
            i = start[k]
            if (i >> m) >= len(table):
                raise LH5Error("bad table (case c): index out of range")
            # `p` points into `table` for the first node, then into left[]/right[].
            slot = ["table", i >> m]
            i <<= tablebits
            n = k - tablebits
            while True:
                n -= 1
                if n < 0:
                    break
                holder = table if slot[0] == "table" else (left if slot[0] == "left" else right)
                if holder[slot[1]] == 0:
                    left[avail] = 0
                    right[avail] = 0
                    holder[slot[1]] = avail
                    avail += 1
                nxt = holder[slot[1]]
                slot = ["right" if i & 0x8000 else "left", nxt]
                i = (i << 1) & 0xFFFF
            holder = table if slot[0] == "table" else (left if slot[0] == "left" else right)
            holder[slot[1]] = j
        start[k] = length


class LH5Decoder:
    def __init__(self, packed):
        self.buf = packed
        self.size = len(packed)
        self.pos = 0
        self.bitbuf = 0
        self.subbitbuf = 0
        self.bitcount = 0
        self.c_len = [0] * NC
        self.pt_len = [0] * NPT
        self.c_table = [0] * 4096
        self.pt_table = [0] * 256
        make_table.trees = _Tables()

    # ---- bit input ------------------------------------------------------
    def _fillbuf(self, n):
        while n > self.bitcount:
            n -= self.bitcount
            self.bitbuf = ((self.bitbuf << self.bitcount) +
                           (self.subbitbuf >> (8 - self.bitcount))) & 0xFFFF
            if self.pos < self.size:
                self.subbitbuf = self.buf[self.pos]
                self.pos += 1
            else:
                self.subbitbuf = 0
            self.bitcount = 8
        self.bitcount -= n
        self.bitbuf = ((self.bitbuf << n) + (self.subbitbuf >> (8 - n))) & 0xFFFF
        self.subbitbuf = (self.subbitbuf << n) & 0xFF

    def getbits(self, n):
        x = self.bitbuf >> (16 - n)
        self._fillbuf(n)
        return x

    def peekbits(self, n):
        return self.bitbuf >> (16 - n)

    # ---- table decoding -------------------------------------------------
    def _read_pt_len(self, nn, nbit, i_special):
        n = self.getbits(nbit)
        if n == 0:
            c = self.getbits(nbit)
            for i in range(nn):
                self.pt_len[i] = 0
            for i in range(256):
                self.pt_table[i] = c
        else:
            i = 0
            while i < min(n, NPT):
                c = self.peekbits(3)
                if c != 7:
                    self._fillbuf(3)
                else:
                    mask = 1 << (16 - 4)
                    while self.bitbuf & mask:
                        mask >>= 1
                        c += 1
                    self._fillbuf(c - 3)
                self.pt_len[i] = c
                i += 1
                if i == i_special:
                    c = self.getbits(2)
                    while c > 0 and i < NPT:
                        self.pt_len[i] = 0
                        i += 1
                        c -= 1
            while i < nn:
                self.pt_len[i] = 0
                i += 1
            make_table(nn, self.pt_len, 8, self.pt_table)

    def _read_c_len(self):
        n = self.getbits(CBIT)
        if n == 0:
            c = self.getbits(CBIT)
            for i in range(NC):
                self.c_len[i] = 0
            for i in range(4096):
                self.c_table[i] = c
        else:
            i = 0
            while i < min(n, NC):
                c = self.pt_table[self.peekbits(8)]
                if c >= NT:
                    mask = 1 << (16 - 9)
                    while True:
                        if self.bitbuf & mask:
                            c = make_table.trees.right[c]
                        else:
                            c = make_table.trees.left[c]
                        mask >>= 1
                        if not (c >= NT and (mask or c != make_table.trees.left[c])):
                            break
                self._fillbuf(self.pt_len[c])
                if c <= 2:
                    if c == 0:
                        c = 1
                    elif c == 1:
                        c = self.getbits(4) + 3
                    else:
                        c = self.getbits(CBIT) + 20
                    while c > 0:
                        self.c_len[i] = 0
                        i += 1
                        c -= 1
                else:
                    self.c_len[i] = c - 2
                    i += 1
            while i < NC:
                self.c_len[i] = 0
                i += 1
            make_table(NC, self.c_len, 12, self.c_table)

    def _decode_c(self):
        j = self.c_table[self.peekbits(12)]
        if j < NC:
            self._fillbuf(self.c_len[j])
        else:
            self._fillbuf(12)
            mask = 1 << 15
            while True:
                if self.bitbuf & mask:
                    j = make_table.trees.right[j]
                else:
                    j = make_table.trees.left[j]
                mask >>= 1
                if not (j >= NC and (mask or j != make_table.trees.left[j])):
                    break
            self._fillbuf(self.c_len[j] - 12)
        return j

    def _decode_p(self):
        j = self.pt_table[self.peekbits(8)]
        if j < NP:
            self._fillbuf(self.pt_len[j])
        else:
            self._fillbuf(8)
            mask = 1 << 15
            while True:
                if self.bitbuf & mask:
                    j = make_table.trees.right[j]
                else:
                    j = make_table.trees.left[j]
                mask >>= 1
                if not (j >= NP and (mask or j != make_table.trees.left[j])):
                    break
            self._fillbuf(self.pt_len[j] - 8)
        if j != 0:
            j = (1 << (j - 1)) + self.getbits(j - 1)
        return j

    # ---- main loop ------------------------------------------------------
    def decode(self, outsize):
        out = bytearray()
        blocksize = 0
        self._fillbuf(16)
        while len(out) < outsize:
            if blocksize == 0:
                blocksize = self.getbits(16)
                self._read_pt_len(NT, TBIT, 3)
                self._read_c_len()
                self._read_pt_len(NP, PBIT, -1)
            blocksize -= 1
            c = self._decode_c()
            if c < 256:
                out.append(c)
            else:
                length = c - 256 + THRESHOLD
                offset = 1 + self._decode_p()
                if offset > len(out) + 0x1000:
                    raise LH5Error("match offset %d is outside the 8 KiB window at %d"
                                   % (offset, len(out)))
                for _ in range(length):
                    # The decoder's dictionary is initialised to zero, so the
                    # first bytes of an update may legitimately reference
                    # "negative" output positions (bios_extract mmaps a
                    # zero-filled file for exactly this reason).
                    idx = len(out) - offset
                    out.append(out[idx] if idx >= 0 else 0)
        return bytes(out)


def decode_lh5(packed, outsize):
    """Decode ``packed`` into exactly ``outsize`` bytes, or raise LH5Error."""
    return LH5Decoder(packed).decode(outsize)


def crc16(data):
    """LHA CRC-16 (poly 0xA001), used by the LHA header and by AMI part CRCs."""
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc
