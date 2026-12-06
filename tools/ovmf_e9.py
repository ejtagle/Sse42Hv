p = r'edkenv\edk2\OvmfPkg\OvmfPkgX64.dsc'
d = open(p, 'r', newline='').read()
anchor = '  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80400040'
if anchor not in d:
    raise SystemExit('anchor missing')
if 'PcdDebugIoPort' in d:
    raise SystemExit('already patched')
add = anchor + '''
  #
  # The PEI phase (S3Resume2Pei + the standalone S3 boot-script executor) uses
  # OvmfPkg/Library/PlatformDebugLibIoPort, whose destination port is this PCD.
  # The default 0x402 has no sink under Bochs, so every S3-resume message was
  # discarded.  0xE9 is the Bochs/QEMU debug console: with
  # "port_e9_hack: enabled=1" in the bochsrc the library's presence check
  # passes and every character lands on Bochs stdout.
  #
  gUefiOvmfPkgTokenSpaceGuid.PcdDebugIoPort|0xE9'''
d = d.replace(anchor, add, 1)
open(p, 'w', newline='').write(d)
print('PcdDebugIoPort|0xE9 added')
