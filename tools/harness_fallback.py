import re

paths = [r'edkenv\edk2\Sse42Hv\SelfTest\SelfTest.c',
         r'work\Sse42HvDxe\harness\SelfTest.c']

old = '''      Serial ("[SELFTEST] kernel boot scheduled at ReadyToBoot\\r\\n");
    }
  }
  return HvSize;'''

new = '''      Serial ("[SELFTEST] kernel boot scheduled at ReadyToBoot\\r\\n");

      //
      // Legacy-BIOS boot managers (CloverEFI's boot7) never signal
      // gEfiEventReadyToBootGuid, so the kernel would never start.  Arm a
      // one-shot fallback timer as well: a real UEFI BDS always reaches
      // ReadyToBoot long before this expires (and starting the kernel leaves
      // boot services, after which no timer can fire), so the fallback only
      // ever runs on a BIOS-resident loader.
      //
      {
        EFI_EVENT  Fallback = NULL;

        if (!EFI_ERROR (gBS->CreateEvent (
                               EVT_TIMER | EVT_NOTIFY_SIGNAL,
                               TPL_CALLBACK,
                               BootKernel,
                               NULL,
                               &Fallback
                               )))
        {
          gBS->SetTimer (Fallback, TimerRelative, 5 * 10000000ull);   // 5 s
          Serial ("[SELFTEST] kernel boot fallback timer armed (5 s, no ReadyToBoot)\\r\\n");
        }
      }
    }
  }
  return HvSize;'''

for p in paths:
    d = open(p, 'r', newline='').read()
    if 'kernel boot fallback timer armed' in d:
        print(p, 'already patched')
        continue
    if old not in d:
        raise SystemExit('anchor not found in ' + p)
    open(p, 'w', newline='').write(d.replace(old, new, 1))
    print('patched', p)
