p = r'work\Sse42HvDxe\VmxHost.c'
d = open(p, 'rb').read()
bad = b'EfiReservedMemoryType,$11, &Pdpt32Phys'
good = b'EfiReservedMemoryType,\r\n                                       1, &Pdpt32Phys'
if bad not in d:
    raise SystemExit('pattern missing')
open(p, 'wb').write(d.replace(bad, good))
print('fixed line')
