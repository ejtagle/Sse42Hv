"""Remove the orphaned comments for the deleted deferral PCD, and the dead
PcdSse42HvTestVmxonAtReadyToBoot (it is not referenced by any source file)."""
import re

# ---- .dec: drop the whole comment block that documents the deleted PCD
p = r'work\Sse42HvDxe\Sse42HvDxe.dec'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'
lines = d.decode('latin1').replace('\r\n', '\n').split('\n')

start = None
for i, l in enumerate(lines):
    if 'Defer VMXON + the guest launch to the ExitBootServices callback' in l:
        start = i - 1 if lines[i - 1].strip() == '#' else i
        break
if start is None:
    raise SystemExit('.dec comment start not found')
end = None
for j in range(start, len(lines)):
    if lines[j].strip().startswith('gSse42HvTokenSpaceGuid.'):
        end = j          # the next PCD declaration is the end of the orphan block
        break
if end is None:
    raise SystemExit('.dec comment end not found')
del lines[start:end]
open(p, 'wb').write('\n'.join(lines).replace('\n', eol.decode('latin1')).encode('latin1'))
print('.dec: removed %d orphan comment lines' % (end - start))

# ---- .dsc: drop the v13 runtime-decision comment and the dead PCD
p = r'work\Sse42HvDxe\Sse42HvDxe.dsc'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'
lines = d.decode('latin1').replace('\r\n', '\n').split('\n')
out = []
skip_until = None
for i, l in enumerate(lines):
    if 'v13: the arming point is now decided at RUNTIME' in l:
        skip_until = 'block'
        continue
    if skip_until == 'block':
        if l.strip() == '' or l.strip().startswith('gSse42HvTokenSpaceGuid.'):
            skip_until = None
            if l.strip().startswith('gSse42HvTokenSpaceGuid.'):
                continue          # drop the dead PCD line too
        continue
    out.append(l)
open(p, 'wb').write('\n'.join(out).replace('\n', eol.decode('latin1')).encode('latin1'))
print('.dsc: cleaned %d -> %d lines' % (len(lines), len(out)))
