"""Shrink the VMX root window to memory-only work.

1) S3Resume.c: split S3ResumeInit into
     S3ResumePrepare() - firmware only: LocateProtocol, AllocatePages, MP
                         GetProcessorInfo, S3SaveState->Write (dispatch hook)
     S3ResumeArm()     - VMX/memory only: build the AP park VMCSes
   (the park build re-VMPTRLDs, so it must run after VMXON and before the
   BSP launch - i.e. inside the window, where only memory/VMX work is legal).

2) DxeMain.c: hoist VmxInitialize out of the top of the window and place
   VMXON -> S3ResumeArm -> VMLAUNCH together at the bottom, after every
   firmware call.
"""
import re

# ===========================================================================
# S3Resume.c
# ===========================================================================
p = r'work\Sse42HvDxe\S3Resume.c'
raw = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in raw else b'\n'
src = raw.decode('latin1').replace('\r\n', '\n')
lines = src.split('\n')

# --- locate the park-build region inside S3ResumeInit -----------------------
start = None
for i, l in enumerate(lines):
    if l.startswith('  if (!gVmxContext[0].VmxOn) {'):
        start = i
        break
if start is None:
    raise SystemExit('park-build start not found')
# it ends at the closing brace of the `if (EFI_ERROR (Status))` that follows
end = None
for j in range(start, len(lines)):
    if lines[j].startswith('  gVmxContext[0].S3NumCpus = (UINT32)NumCpus;'):
        end = j
        break
if end is None:
    raise SystemExit('park-build end not found')
park = lines[start:end]
lines[start:end] = ['  //',
                    '  // The AP park VMCSes are built by S3ResumeArm(), which runs inside',
                    '  // the VMX root window (after VMXON, before the BSP launch): building',
                    '  // them re-VMPTRLDs this CPU, which is only legal while the BSP VMCS has',
                    '  // not been launched yet.',
                    '  //',
                    '  gVmxContext[0].S3NumCpus = (UINT32)NumCpus;']

# --- rename the firmware half ----------------------------------------------
src = '\n'.join(lines)
if 'S3ResumeInit (' not in src:
    raise SystemExit('S3ResumeInit not found')
src = src.replace('S3ResumeInit (\n  IN EFI_MP_SERVICES_PROTOCOL  *MpServices,',
                  'S3ResumePrepare (\n  IN EFI_MP_SERVICES_PROTOCOL  *MpServices,', 1)

# --- statics + the new arm function, inserted before S3ResumePrepare ---------
statics = '''//
// State handed from S3ResumePrepare() (firmware phase, runs before VMXON) to
// S3ResumeArm() (VMX/memory phase, runs inside the root window).
//
STATIC EFI_PHYSICAL_ADDRESS  mParkLowPage = 0;
STATIC UINTN                 mS3NumCpus   = 0;

'''
anchor = 'EFI_STATUS\nS3ResumePrepare ('
if anchor not in src:
    raise SystemExit('prepare anchor not found')
src = src.replace(anchor, statics + anchor, 1)

# remember the park page
src = src.replace('''  LowPage = 0xFFFF;                  // AllocateMaxAddress: highest page <= 64KB''',
                  '''  mParkLowPage = 0xFFFF;             // AllocateMaxAddress: highest page <= 64KB
  LowPage      = mParkLowPage;''', 1)

# --- the arm function ------------------------------------------------------
arm = '''/**
  Build the per-AP park VMCSes.

  This runs inside the VMX root window - after VMXON, before the BSP's
  VMLAUNCH - and must therefore contain no firmware call at all: it only
  touches our own memory, the park slots in the pre-allocated low page, and
  VMX instructions (VMPTRLD/VMCLEAR/VMWRITE).  The park build has to happen
  before the launch because it re-VMPTRLDs this CPU, and the current VMCS may
  not be swapped out once the BSP has been launched.
**/
VOID
S3ResumeArm (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       i;
  UINT8       *Slot;
  UINT32      Err;
  UINTN       NumCpus = mS3NumCpus;

  if ((NumCpus < 2) || (mParkLowPage == 0)) {
    return;
  }

''' + '\n'.join(('  ' + l[2:] if l.startswith('  ') else l) for l in park) + '''
}

'''
anchor2 = '/**\n  Build the per-AP park VMCSes.'
src = src.replace(anchor2, '', 1)     # idempotence guard (re-run)
src = src.replace(statics + anchor, statics + arm + anchor, 1)

open(p, 'wb').write(src.replace('\n', eol.decode('latin1')).encode('latin1'))
print('S3Resume.c: split into S3ResumePrepare + S3ResumeArm')
