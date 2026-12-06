"""Clean up the legacy CloverEFI/ExitBootServices deferral machinery.

SSE42HV_VM86_REALMODE_THUNKS makes the deferral unreachable: real-mode BIOS
thunks run as VM86 guests, so VMX is armed at driver entry on every firmware.
This removes mVmxDeferred, mCloverEfi, Sse42HvDetectCloverEfi() and the
deferred-launch branch of the ExitBootServices callback.
"""
import re

p = r'work\Sse42HvDxe\DxeMain.c'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'


def cut(start, end, tag, keep_end=True):
    """Remove [start, end) - end may be empty to remove to EOF."""
    global d
    s = d.find(start.replace(b'\n', eol))
    if s < 0:
        raise SystemExit('start missing: ' + tag)
    if end is None:
        e = len(d)
    else:
        e = d.find(end.replace(b'\n', eol), s)
        if e < 0:
            raise SystemExit('end missing: ' + tag)
        if not keep_end:
            e += len(end.replace(b'\n', eol))
    d = d[:s] + d[e:]
    print('cut', tag)


# 1) declarations
cut(b'STATIC BOOLEAN                mVmxDeferred = FALSE;\n',
    b'STATIC BOOLEAN                mCloverEfi  = FALSE;  // runtime: TRUE on CloverEFI-like firmware\n',
    'declarations')
d = d.replace(b'STATIC BOOLEAN                mCloverEfi  = FALSE;  // runtime: TRUE on CloverEFI-like firmware' + eol, b'', 1)

# 2) the whole detection routine (from its comment block to the blank line after
#    the function)
cut(b'//\n// v13: CloverEFI autodetection.',
    b'  DEBUG ((DEBUG_INFO,\n          "[Sse42Hv] not CloverEFI - arming before ExitBootServices\\n"));\n  return FALSE;\n}\n',
    'Sse42HvDetectCloverEfi')
d = d.replace(b'  DEBUG ((DEBUG_INFO,' + eol + b'          "[Sse42Hv] not CloverEFI - arming before ExitBootServices\\n"));' + eol + b'  return FALSE;' + eol + b'}' + eol, b'', 1)

# 3) EBS trace no longer mentions the flag
d = d.replace(b'''  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ExitBootServices callback FIRED (mVmxDeferred=%u)\\n",
          (UINT64)(mVmxDeferred ? 1 : 0)));'''.replace(b'\n', eol),
              b'''  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] ExitBootServices callback FIRED\\n"));'''.replace(b'\n', eol), 1)

# 4) the deferred-launch branch of the EBS callback: from its "if (mVmxDeferred)"
#    to the VmxHostNotifyExitBootServices() call that follows it
cut(b'  if (mVmxDeferred) {\n    //\n    // Deferred-launch path (CloverEFI).',
    b'  VmxHostNotifyExitBootServices ();',
    'EBS deferred launch')

# 5) the ReadyToBoot legacy-deferral block is already gone with (4)?  It is a
#    separate site: remove it here.
s = d.find(b'  if (!mCloverEfi && mVmxDeferred) {')
if s >= 0:
    e = d.find(b'    Sse42HvExitBootServicesCallback (NULL, NULL);' + eol + b'  }' + eol, s)
    if e < 0:
        raise SystemExit('ReadyToBoot deferral block end missing')
    d = d[:s] + d[e + len(b'    Sse42HvExitBootServicesCallback (NULL, NULL);' + eol + b'  }' + eol):]
    print('cut ReadyToBoot deferral block')

# 6) entry-time decision
cut(b'  mCloverEfi  = Sse42HvDetectCloverEfi ();\n',
    b'  mVmxDeferred = TRUE;\n#endif\n',
    'entry decision')
d = d.replace(b'  mVmxDeferred = TRUE;' + eol + b'#endif' + eol, b'', 1)

# 7) unguard the VmxInitialize call
d = d.replace(b'  if (!mVmxDeferred) {' + eol, b'  //' + eol + b'  // VMX is always armed at driver entry: the real-mode BIOS thunks that' + eol + b'  // used to force an ExitBootServices deferral run as VM86 guests.' + eol + b'  //' + eol + b'  {' + eol, 1)

# 8) entry-time stash for the deferred callback
cut(b'  ExitBtEvent = NULL;\n  if (mVmxDeferred) {\n    mImageHandle = ImageHandle;',
    b'    mVmxDeferred = TRUE;\n  }\n',
    'entry stash')

# 9) entry-time early return
cut(b'  if (mVmxDeferred) {\n    DEBUG ((DEBUG_INFO,\n            "[Sse42Hv] returning from DXE entry - VMX launch deferred to "',
    b'    return EFI_SUCCESS;\n  }\n',
    'entry early return')

open(p, 'wb').write(d)
left = [m.start() for m in re.finditer(b'mVmxDeferred|mCloverEfi', d)]
print('remaining flag references:', len(left))
for m in re.finditer(b'.{0,60}(mVmxDeferred|mCloverEfi).{0,40}', d):
    print('  ', m.group(0).decode('latin1').replace('\r', '')[:110])
