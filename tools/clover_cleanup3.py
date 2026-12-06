"""Drop the stale comments that still describe the removed deferral."""
p = r'work\Sse42HvDxe\DxeMain.c'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'


def sub(old, new, tag):
    global d
    o = old.replace(b'\n', eol)
    if o not in d:
        raise SystemExit('anchor missing: ' + tag)
    d = d.replace(o, new.replace(b'\n', eol), 1)


sub(b'''// v0.24.0 - when PcdSse42HvDeferVmxonToExitBootServices is TRUE, this
// callback is also where VmxInitialize / StartupAllAPs / VmxLaunchGuest
// actually run.  CloverEFI's BiosVideo.efi / BiosBlockIO.efi switch back
// to 16-bit Real Mode in the pre-boot menu and during the bootmgfw.efi
// load; Wolfdale lacks Unrestricted Guest, so VMX non-root cannot run
// Real-Mode code.  By ExitBootServices() the CPU is permanently in
// 64-bit Long Mode with paging, and CloverEFI will never again make a
// Real-Mode BIOS call - that is the only safe place to launch VMX on a
// CloverEFI + Wolfdale platform.  See PcdSse42HvDeferVmxonToExitBootServices
// in Sse42HvDxe.dec.
//
//
// Module-static state captured at entry, consumed by the ExitBootServices
// callback when VMXON is deferred.  Populated only when
// PcdSse42HvDeferVmxonToExitBootServices is TRUE; otherwise unused.
//''',
    b'''// There is no deferred-VMXON path any more.  It existed because CloverEFI's
// BiosVideo.efi / BiosBlockIO.efi drop to 16-bit Real Mode for BIOS calls and
// Wolfdale has no Unrestricted Guest, so VMX non-root used to be unable to run
// them - the launch had to wait for ExitBootServices.  With
// SSE42HV_VM86_REALMODE_THUNKS those thunks run as VM86 guests, so VMX is armed
// at driver entry on every firmware and this callback only records the
// transition.
//''',
    'EBS comment')

# module-static state comment: mImageHandle/mMpServices/mNumCpus are no longer
# stashed for a deferred launch
sub(b'''STATIC EFI_HANDLE             mImageHandle;
STATIC EFI_MP_SERVICES_PROTOCOL *mMpServices;
STATIC UINTN                  mNumCpus;''',
    b'''STATIC EFI_HANDLE             mImageHandle;
STATIC EFI_MP_SERVICES_PROTOCOL *mMpServices;
STATIC UINTN                  mNumCpus;
// (kept for the teardown paths; no longer captured for a deferred launch)''',
    'static state note')

open(p, 'wb').write(d)
print('comments updated')
