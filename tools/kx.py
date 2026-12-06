"""Extract the compressed payload from the Lifeboat Linux bzImage-inside-PE.

Usage: python tools/kx.py <kernel-file> <out-payload> [out-info]
"""
import sys, struct, hashlib

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

def find_setup(data):
    """Locate the bzImage setup header: HdrS magic at +0x202, AA55 at +0x1FE."""
    magic = b'HdrS'
    o = 0
    hits = []
    while True:
        o = data.find(magic, o)
        if o < 0:
            break
        base = o - 0x202
        if base >= 0 and u16(data, base + 0x1FE) == 0xAA55:
            hits.append(base)
        o += 1
    return hits

def main():
    path, out = sys.argv[1], sys.argv[2]
    data = open(path, 'rb').read()
    print(f'file={path} size=0x{len(data):x}')
    hits = find_setup(data)
    print(f'setup-header candidates={len(hits)}: {[hex(h) for h in hits[:4]]}')
    base = hits[0]
    setup_sects = data[base + 0x1F1] or 4
    setup_bytes = (setup_sects + 1) * 512
    payload_off = u32(data, base + 0x248)
    payload_len = u32(data, base + 0x24C)
    pref = u64(data, base + 0x258)
    init_size = u32(data, base + 0x260)
    kern_bytes = u32(data, base + 0x1F4) if False else 0
    print(f'setup_sects=0x{setup_sects:x} setup_bytes=0x{setup_bytes:x}')
    print(f'payload_offset=0x{payload_off:x} payload_length=0x{payload_len:x}')
    print(f'pref_address=0x{pref:x} init_size=0x{init_size:x}')
    start = base + setup_bytes + payload_off
    pay = data[start:start + payload_len]
    print(f'payload file range 0x{start:x}..0x{start+len(pay):x} len=0x{len(pay):x}')
    print(f'first16={pay[:16].hex()} magic_ok={pay[:4] == bytes.fromhex("28b52ffd")}')
    open(out, 'wb').write(pay)
    print(f'wrote {out} sha256={hashlib.sha256(pay).hexdigest()[:16]}')

main()
