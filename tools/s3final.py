p = r'work\Sse42HvDxe\S3Resume.c'
d = open(p, 'r', newline='').read()

# Drop the byte-dump half of the diagnostic: reading 8 bytes at an arbitrary
# return address is not safe in production.  Keep the register-free line.
start = d.find('    DEBUG ((DEBUG_INFO,\r\n            "[Sse42Hv] S3 resume: ret bytes')
if start < 0:
    raise SystemExit('byte-dump block not found')
end = d.find('  }', d.find('*(volatile UINT8 *)(UINTN)(Ret + 7)));', start))
if end < 0:
    raise SystemExit('end not found')
d = d[:start] + d[end:]

# Revert the DSC to the production setting (S3 armed, self-test trigger off).
q = r'work\Sse42HvDxe\Sse42HvDxe.dsc'
s = open(q, 'r', newline='').read()
if 'PcdSse42HvTestTriggerS3|TRUE' not in s:
    raise SystemExit('trigger not TRUE')
s = s.replace('PcdSse42HvTestTriggerS3|TRUE', 'PcdSse42HvTestTriggerS3|FALSE')
open(q, 'w', newline='').write(s)

open(p, 'w', newline='').write(d)
print('diagnostic trimmed, production DSC restored')
