import sys, os, io
sys.path.insert(0, r'work\duet')
from fatls import Fat
src = r'bochstest\winpe_m2_pristine.img'
out = r'work\duet\winpe'
want = {'SOURCES/BOOT.WIM'}
data = open(src,'rb').read()
f = Fat(io.BytesIO(data), 1048576)
for p,e in f.walk():
    if p.upper() in want:
        dst = os.path.join(out, *p.split('/'))
        blob = f.read_chain(e['cluster'], e['size'])
        open(dst,'wb').write(blob)
        print('extracted', p, len(blob), 'expect', e['size'])
