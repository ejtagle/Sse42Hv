h = r'work\Sse42HvDxe\EmulatorKAT.h'
d = open(h, 'rb').read().decode('latin1')
i = d.find('mKatInsn_PCMPISTRI_equal_any[] =')
if i < 0:
    raise SystemExit('header anchor missing')
j = d.find('\n', i) + 1
add = ('STATIC CONST UINT8  mKatInsn_PCMPISTRI_word_eqany[] = '
       '{ 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x03 };\n')
if 'PCMPISTRI_word_eqany' not in d:
    d = d[:j] + add + d[j:]
    open(h, 'wb').write(d.encode('latin1'))
    print('header array added')

c = r'work\Sse42HvDxe\EmulatorKAT.c'
d = open(c, 'rb').read().decode('latin1')
if 'KatPcmpistriWord' in d:
    print('already patched')
else:
    anchor = 'STATIC\nVOID\nKatPcmpistrm ('
    if anchor not in d:
        raise SystemExit('c anchor missing')
    fn = '''STATIC
VOID
KatPcmpistriWord (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       A[16] = { 0x41,0x00,0x42,0x00,0x00,0x00,0,0,0,0,0,0,0,0,0,0 };
  UINT8       B[16] = { 0x43,0x00,0x42,0x00,0x00,0x00,0,0,0,0,0,0,0,0,0,0 };
  UINT32      Rcx;

  KAT_BEGIN ();
  X86SetXmm (0, A);
  X86SetXmm (1, B);
  KAT_RUN (PCMPISTRI_word_eqany);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 1) {
    KAT_FAIL (PCMPISTRI_word_eqany, "rcx=0x%x expected 1 (word equal-any)", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_eqany);
}

'''
    d = d.replace(anchor, fn + anchor, 1)
    d = d.replace('  KatPcmpistri ();', '  KatPcmpistri ();\n  KatPcmpistriWord ();', 1)
    d = d.replace('(33 entries)', '(34 entries)')
    open(c, 'wb').write(d.encode('latin1'))
    print('test fn + runner added')
