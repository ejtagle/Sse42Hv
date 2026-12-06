import re

p = r'work\Sse42HvDxe\VmxExit.c'
d = open(p, 'rb').read()

start = d.find(b'//\r\n// DIAGNOSTIC (temporary, investigation of the decompression livelock):')
if start < 0:
    raise SystemExit('diag block start not found')
# end = right before "STATIC\r\nVOID\r\nVmxExitAccount ("
endmark = d.find(b'STATIC\r\nVOID\r\nVmxExitAccount (', start)
if endmark < 0:
    raise SystemExit('VmxExitAccount not found')
diag = d[start:endmark]
assert b'VmxDiagDump' in diag and b'VmxDiagPutC' in diag, 'unexpected block'
d = d[:start] + d[endmark:]

# restore the per-exit ring recording inside VmxExitAccount
ring = d.find(b'  if (VmxRead (VMCS_GUEST_RIP, &Rip) != EFI_SUCCESS) {')
if ring < 0:
    raise SystemExit('ring code not found')
endring = d.find(b'\r\n\r\n  if ((mTotalExits % 2000) != 0) {', ring)
if endring < 0:
    raise SystemExit('ring code end not found')
d = d[:ring] + b'  (VOID)Rip;' + d[endring + 2:]

# drop the now-unused locals
d = d.replace(b'  UINTN  i;\r\n  UINTN  Rip = 0;\r\n', b'  UINTN  i;\r\n', 1)
open(p, 'wb').write(d)
print('removed diag block bytes:', len(diag))
print('VmxDiag count now:', d.count(b'VmxDiag'))
