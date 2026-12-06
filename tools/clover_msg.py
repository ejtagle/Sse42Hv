"""Make the CloverEFI path honest.

SSE42HV_VM86_REALMODE_THUNKS forces mVmxDeferred = FALSE, so VMX is armed at
driver entry on every firmware and the ExitBootServices deferral is dead code.
The detection message still announced the old behaviour, which is exactly what
made a CloverEFI run look like it was waiting for ExitBootServices.
"""
p = r'work\Sse42HvDxe\DxeMain.c'
d = open(p, 'rb').read()

old = b'''      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CloverEFI detected - deferring VMXON to ExitBootServices\\n"));
      return TRUE;'''
new = b'''      DEBUG ((DEBUG_INFO,
              "[Sse42Hv] CloverEFI detected - real-mode BIOS thunks are "
              "virtualised in VM86, so VMX is armed at entry like everywhere "
              "else (no ExitBootServices deferral)\\n"));
      return TRUE;'''
if old not in d:
    raise SystemExit('clover message anchor missing')
d = d.replace(old, new, 1)

old = b'''  if (!mCloverEfi && mVmxDeferred) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] OVMF path: arming VMX at ReadyToBoot (CloverEFI defers to EBS)\\n"));
    Sse42HvExitBootServicesCallback (NULL, NULL);
  }'''
new = b'''  if (!mCloverEfi && mVmxDeferred) {
    //
    // Only reachable when SSE42HV_VM86_REALMODE_THUNKS is 0.  With it set,
    // mVmxDeferred is forced FALSE and VMX is already armed at driver entry -
    // on CloverEFI too, because the real-mode BIOS thunks now run as VM86
    // guests instead of being a reason to wait for ExitBootServices.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] legacy deferral path: arming VMX at ReadyToBoot\\n"));
    Sse42HvExitBootServicesCallback (NULL, NULL);
  }'''
if old not in d:
    raise SystemExit('arming anchor missing')
d = d.replace(old, new, 1)

# The detection routine's own comment still claims it defers; keep the code but
# make the intent clear.
old = b'''  // Defer to ExitBootServices only when we positively see "Clover": CloverEFI is
  // the one firmware that thunks to 16-bit Real Mode during the boot menu and the
  // OS-loader disk reads, which VMX non-root cannot run on a UG-less Wolfdale.'''
new = b'''  // Identify CloverEFI: it is the one firmware that thunks to 16-bit Real Mode
  // during the boot menu and the OS-loader disk reads.  That used to force the
  // VMXON deferral to ExitBootServices (a UG-less Wolfdale cannot run PE=0 in
  // VMX non-root).  With SSE42HV_VM86_REALMODE_THUNKS those thunks are
  // virtualised as VM86 guests, so the result no longer changes when VMX is
  // armed - the single, firmware-independent path is arming at entry.'''
if old not in d:
    raise SystemExit('detection comment anchor missing')
d = d.replace(old, new, 1)

open(p, 'wb').write(d)
print('DxeMain.c messages corrected')
