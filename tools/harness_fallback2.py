paths = [r'edkenv\edk2\Sse42Hv\SelfTest\SelfTest.c',
         r'work\Sse42HvDxe\harness\SelfTest.c']

old = ('      Serial ("[SELFTEST] kernel boot scheduled at ReadyToBoot\\r\\n");\r\n'
       '    }\r\n'
       '  }\r\n'
       '  return HvSize;')

new = ('      Serial ("[SELFTEST] kernel boot scheduled at ReadyToBoot\\r\\n");\r\n'
       '\r\n'
       '      //\r\n'
       '      // Legacy-BIOS boot managers (CloverEFI boot7) never signal\r\n'
       '      // gEfiEventReadyToBootGuid, so the kernel would never start.  Arm a\r\n'
       '      // one-shot fallback timer as well: a real UEFI BDS always reaches\r\n'
       '      // ReadyToBoot long before this expires (and starting the kernel leaves\r\n'
       '      // boot services, after which no timer can fire), so the fallback only\r\n'
       '      // ever runs on a BIOS-resident loader.\r\n'
       '      //\r\n'
       '      {\r\n'
       '        EFI_EVENT  Fallback = NULL;\r\n'
       '\r\n'
       '        if (!EFI_ERROR (gBS->CreateEvent (\r\n'
       '                               EVT_TIMER | EVT_NOTIFY_SIGNAL,\r\n'
       '                               TPL_CALLBACK,\r\n'
       '                               BootKernel,\r\n'
       '                               NULL,\r\n'
       '                               &Fallback\r\n'
       '                               )))\r\n'
       '        {\r\n'
       '          gBS->SetTimer (Fallback, TimerRelative, 5 * 10000000ull);   // 5 s\r\n'
       '          Serial ("[SELFTEST] kernel boot fallback timer armed (5 s, no "\r\n'
       '                  "ReadyToBoot)\\r\\n");\r\n'
       '        }\r\n'
       '      }\r\n'
       '    }\r\n'
       '  }\r\n'
       '  return HvSize;')

for p in paths:
    raw = open(p, 'rb').read()
    d = raw.decode('utf-8', 'surrogateescape')
    if 'kernel boot fallback timer armed' in d:
        print(p, 'already patched')
        continue
    if old not in d:
        raise SystemExit('anchor not found in ' + p)
    open(p, 'w', newline='', encoding='utf-8', errors='surrogateescape').write(d.replace(old, new, 1))
    print('patched', p)
