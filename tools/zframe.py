"""Parse the zstd frame in the extracted payload and report its exact size."""
import struct, sys

data = open(sys.argv[1], 'rb').read()
magic = struct.unpack_from('<I', data, 0)[0]
assert magic == 0xFD2FB528, hex(magic)
p = 4
fhd = data[p]; p += 1
fcs_flag = fhd >> 6
single = (fhd >> 5) & 1
checksum = (fhd >> 2) & 1
dict_flag = fhd & 3
if not single:
    wd = data[p]; p += 1
    exp = wd >> 3
    mant = wd & 7
    window = (1 << (10 + exp)) + (mant << (10 + exp - 3))
else:
    window = None
dict_size = [0, 1, 2, 4][dict_flag]
dict_id = int.from_bytes(data[p:p + dict_size], 'little') if dict_size else 0
p += dict_size
if fcs_flag == 0:
    fcs_size = 1 if single else 0
else:
    fcs_size = [0, 2, 4, 8][fcs_flag]
fcs = int.from_bytes(data[p:p + fcs_size], 'little') if fcs_size else None
p += fcs_size
print(f'magic ok  fhd=0x{fhd:02x} single={single} checksum={checksum} dict={dict_id} window={window} fcs={fcs} (0x{(fcs or 0):x})')
print(f'first block header offset = 0x{p:x}')
blocks = 0
raw = rle = comp = 0
while True:
    hdr = data[p] | (data[p + 1] << 8) | (data[p + 2] << 16)
    p += 3
    last = hdr & 1
    btype = (hdr >> 1) & 3
    bsize = hdr >> 3
    if btype == 0:
        raw += bsize; p += bsize
    elif btype == 1:
        rle += 1; p += 1
    elif btype == 2:
        comp += bsize; p += bsize
    else:
        print('reserved block type!'); break
    blocks += 1
    if last:
        break
if checksum:
    p += 4
print(f'blocks={blocks} raw={raw} rle={rle} compressed={comp}')
print(f'frame size = 0x{p:x} ({p})  payload_length = 0x20e43ee ({0x20e43ee})  delta = {p - 0x20e43ee}')
print(f'available from this offset to EOF = 0x{len(data):x}')
