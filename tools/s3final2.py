p = r'work\Sse42HvDxe\S3Resume.c'
d = open(p, 'rb').read()

start = d.find(b'    DEBUG ((DEBUG_INFO,\n            "[Sse42Hv] S3 resume: ret bytes')
if start < 0:
    raise SystemExit('byte-dump start not found')
endmark = b'*(volatile UINT8 *)(UINTN)(Ret + 7)));\n'
end = d.find(endmark, start)
if end < 0:
    raise SystemExit('byte-dump end not found')
d = d[:start] + d[end + len(endmark):]
open(p, 'wb').write(d)

q = r'work\Sse42HvDxe\Sse42HvDxe.dsc'
s = open(q, 'rb').read()
if b'PcdSse42HvTestTriggerS3|TRUE' not in s:
    raise SystemExit('trigger not TRUE')
s = s.replace(b'PcdSse42HvTestTriggerS3|TRUE', b'PcdSse42HvTestTriggerS3|FALSE')
open(q, 'wb').write(s)
print('trimmed + production DSC restored')
print('ret bytes left:', d.count(b'ret bytes'), ' trigger|TRUE left:', s.count(b'TestTriggerS3|TRUE'))
