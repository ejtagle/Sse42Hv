import binascii
fv = open(r'work\duet\edk2-201808\Build\DuetPkgX64\RELEASE_VS2015x86\FV\DUETEFIMAINFV.Fv', 'rb').read()
def g(s):
    p = s.split('-')
    return (binascii.unhexlify(p[0])[::-1] + binascii.unhexlify(p[1])[::-1] +
            binascii.unhexlify(p[2])[::-1] + binascii.unhexlify(p[3]) + binascii.unhexlify(p[4]))
mods = [('GraphicsConsole', 'CCCB0C28-4B24-11d5-9A5A-0090273FC14D'),
        ('Terminal', '9E863906-A40F-4875-977F-5B93FF237FC6'),
        ('Uhci', '2FB92EFA-2EE0-4bae-9EB6-7464125E1EF7'),
        ('Ehci', 'BDFE430E-8F2A-4db0-9991-6F856594777E'),
        ('UsbBus', '240612B7-A063-11d4-9A3A-0090273FC14D'),
        ('UsbMass', '9FB4B4A7-42C0-4bcd-8540-9BCC6711F83E')]
for name, guid in mods:
    b = g(guid)
    print(name, 'PRESENT' if b in fv else 'absent', fv.count(b))
