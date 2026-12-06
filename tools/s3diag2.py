p = r'work\Sse42HvDxe\S3Resume.c'
d = open(p, 'r', newline='').read()

old = '''  {
    UINT64  Rsp;
    UINT64  Ret;

    __asm__ __volatile__ ("movq %%rsp, %0" : "=r" (Rsp));
    Ret = *(volatile UINT64 *)(UINTN)Rsp;
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: guest rsp=0x%lx ret=0x%lx\\n", Rsp, Ret));'''
new = '''  {
    UINT64  Rsp;
    UINT64  Ret;

    __asm__ __volatile__ ("movq %%rsp, %0" : "=r" (Rsp));
    Ret = (UINT64)(UINTN)__builtin_return_address (0);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: guest rsp=0x%lx caller=0x%lx\\n", Rsp, Ret));'''
if old not in d:
    raise SystemExit('diagnostic block not found')
open(p, 'w', newline='').write(d.replace(old, new, 1))
print('diagnostic corrected')
