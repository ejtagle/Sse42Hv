import io
p = r'out\Sse42Hv_DUET_README.md'
s = open(p, encoding='utf-8').read()
rep = {'\u2014':'-','\u2013':'-','\u2192':'->','\u2190':'<-','\u00d7':'x','\u2019':"'",'\u2018':"'",'\u201c':'"','\u201d':'"','\u2026':'...','\u2500':'-','\u2502':'|','\u2514':'\\','\u251c':'+','\u00e9':'e','\u00a0':' '}
for k,v in rep.items(): s = s.replace(k,v)
s = ''.join(ch if ord(ch) < 128 else '?' for ch in s)
open(p,'w',encoding='ascii',newline='').write(s)
print('non-ascii left:', sum(1 for ch in open(p,encoding='ascii').read() if ord(ch)>127))
