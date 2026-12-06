p = r'work\Sse42HvDxe\S3Resume.c'
d = open(p, 'r', newline='').read()

anchor = (
    '  DEBUG ((DEBUG_INFO,\r\n'
    '          "[Sse42Hv] S3 resume: BSP re-launched into VMX non-root - "\r\n'
    '          "wake vector will run as a guest\\n"));'
)
if anchor not in d:
    raise SystemExit('anchor not found')

diag = anchor + '''

  //
  // DIAGNOSTIC: we are the guest now.  Report where the boot-script executor
  // will resume when this callback returns, plus the bytes at that address, so
  // a post-resume stall can be attributed to a bad captured RSP/return address
  // instead of being invisible (the executor's own DEBUG goes to the firmware's
  // debug channel, which is not captured in this rig).
  //
  {
    UINT64  Rsp;
    UINT64  Ret;

    __asm__ __volatile__ ("movq %%rsp, %0" : "=r" (Rsp));
    Ret = *(volatile UINT64 *)(UINTN)Rsp;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: guest rsp=0x%lx ret=0x%lx\\n", Rsp, Ret));
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: ret bytes %02x %02x %02x %02x %02x %02x %02x %02x\\n",
            *(volatile UINT8 *)(UINTN)Ret,
            *(volatile UINT8 *)(UINTN)(Ret + 1),
            *(volatile UINT8 *)(UINTN)(Ret + 2),
            *(volatile UINT8 *)(UINTN)(Ret + 3),
            *(volatile UINT8 *)(UINTN)(Ret + 4),
            *(volatile UINT8 *)(UINTN)(Ret + 5),
            *(volatile UINT8 *)(UINTN)(Ret + 6),
            *(volatile UINT8 *)(UINTN)(Ret + 7)));
  }'''

d = d.replace(anchor, diag, 1)
open(p, 'w', newline='').write(d)
print('S3 resume diagnostic inserted')
