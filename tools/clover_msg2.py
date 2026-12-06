"""Make the CloverEFI path honest (CRLF-aware)."""
p = r'work\Sse42HvDxe\DxeMain.c'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'


def sub(old, new, tag):
    global d
    o = old.replace(b'\n', eol)
    if o not in d:
        raise SystemExit('anchor missing: ' + tag)
    d = d.replace(o, new.replace(b'\n', eol), 1)


sub(b'''      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CloverEFI detected - deferring VMXON to ExitBootServices\\n"));
      return TRUE;''',
    b'''      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CloverEFI detected - real-mode BIOS thunks are "
              "virtualised in VM86, so VMX is armed at entry like everywhere "
              "else (no ExitBootServices deferral)\\n"));
      return TRUE;''',
    'clover message')

sub(b'''  if (!mCloverEfi && mVmxDeferred) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] OVMF path: arming VMX at ReadyToBoot (CloverEFI defers to EBS)\\n"));
    Sse42HvExitBootServicesCallback (NULL, NULL);
  }''',
    b'''  if (!mCloverEfi && mVmxDeferred) {
    //
    // Only reachable when SSE42HV_VM86_REALMODE_THUNKS is 0.  With it set,
    // mVmxDeferred is forced FALSE and VMX is already armed at driver entry -
    // on CloverEFI too, because the real-mode BIOS thunks run as VM86 guests
    // instead of being a reason to wait for ExitBootServices.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] legacy deferral path: arming VMX at ReadyToBoot\\n"));
    Sse42HvExitBootServicesCallback (NULL, NULL);
  }''',
    'arming site')

sub(b'''  // Defer to ExitBootServices only when we positively see "Clover": CloverEFI is
  // the one firmware that thunks to 16-bit Real Mode during the boot menu and the
  // OS-loader disk reads, which VMX non-root cannot run on a UG-less Wolfdale.''',
    b'''  // Identify CloverEFI: it is the one firmware that thunks to 16-bit Real Mode
  // during the boot menu and the OS-loader disk reads.  That used to force the
  // VMXON deferral to ExitBootServices (a UG-less Wolfdale cannot run PE=0 in
  // VMX non-root).  With SSE42HV_VM86_REALMODE_THUNKS those thunks run as VM86
  // guests, so this result no longer changes when VMX is armed: the single,
  // firmware-independent path is arming at driver entry.''',
    'detection comment')

open(p, 'wb').write(d)
print('DxeMain.c messages corrected')
