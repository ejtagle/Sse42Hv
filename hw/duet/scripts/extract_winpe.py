import sys, os
sys.path.insert(0, r'work\duet')
from fatls import Fat
src = r'bochstest\winpe_m2_pristine.img'
out = r'work\duet\winpe'
want = {'EFI/MICROSOFT/BOOT/BOOTMGFW.EFI','EFI/MICROSOFT/BOOT/BCD','SOURCES/BOOT.WIM','BOOT/BOOT.SDI'}
os.makedirs(out, exist_ok=True)
with open(src,'rb') as img:
    f = Fat(img, 1048576)
    for p,e in f.walk():
        if p.upper() in want:
            dst = os.path.join(out, *p.split('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst,'wb') as o:
                o.write(f.read_chain(e['cluster'], e['size']))
            print('extracted', p, e['size'])
