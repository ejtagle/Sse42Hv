h = r'work\Sse42HvDxe\EmulatorKAT.h'
d = open(h, 'rb').read().decode('latin1')
anchor = d.find('mKatInsn_PCMPISTRI_word_eqany[] =')
add = ''

vecs = [
    # name, bytes, comment
    ('PCMPISTRI_word_ranges_signed',
     '{ 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x05 }',
     'imm8=0x05: word (bit0), signed (bit1=0), ranges'),
    ('PCMPISTRI_byte_ranges_signed',
     '{ 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x04 }',
     'imm8=0x04: byte, signed, ranges'),
    ('PCMPISTRI_word_eqordered',
     '{ 0x66, 0x0F, 0x3A, 0x63, 0xC1, 0x0C }',
     'imm8=0x0C: word, unsigned, equal ordered'),
]
for name, insn, note in vecs:
    if ('mKatInsn_' + name) in d:
        continue
    add += ('\n// %s\nSTATIC CONST UINT8  mKatInsn_%s[] = %s;\n'
            % (note, name, insn))
if add:
    i = d.find('\n', anchor) + 1
    d = d[:i] + add + d[i:]
    open(h, 'wb').write(d.encode('latin1'))
    print('header arrays added:', len(vecs))

c = r'work\Sse42HvDxe\EmulatorKAT.c'
d = open(c, 'rb').read().decode('latin1')
if 'KatPcmpistriMore' in d:
    print('already patched')
else:
    anchor = 'STATIC\nVOID\nKatPcmpistrm ('
    if anchor not in d:
        raise SystemExit('c anchor missing')
    fn = '''STATIC
VOID
KatPcmpistriMore (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       WordA[16] = { 0xF9,0xFF, 0x0A,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       WordB[16] = { 0x01,0x00, 0x14,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       ByteA[16] = { 0xFE, 0x02, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       ByteB[16] = { 0x01, 0x05, 0x00, 0,0,0,0,0,0,0,0,0,0,0,0,0 };
  UINT8       OrdA[16]  = { 0x41,0x00, 0x42,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0,0,0 };
  UINT8       OrdB[16]  = { 0x58,0x00, 0x41,0x00, 0x42,0x00, 0x00,0x00, 0,0,0,0,0,0,0,0 };
  UINT32      Rcx;

  //
  // Word, signed, ranges: A = { -7, +10 } (one range), B = { +1, +20 }.
  // +1 is inside [-7, +10], +20 is not, so ECX = 0.  With the old unsigned
  // byte view -7 would read as 0xF9 = 249 and the range would be empty.
  //
  KAT_BEGIN ();
  X86SetXmm (0, WordA);
  X86SetXmm (1, WordB);
  KAT_RUN (PCMPISTRI_word_ranges_signed);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 0) {
    KAT_FAIL (PCMPISTRI_word_ranges_signed, "rcx=0x%x expected 0", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_ranges_signed);

  //
  // Byte, signed, ranges: A = { -2, +2 }, B = { +1, +5 }: ECX = 0.
  //
  KAT_BEGIN ();
  X86SetXmm (0, ByteA);
  X86SetXmm (1, ByteB);
  KAT_RUN (PCMPISTRI_byte_ranges_signed);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 0) {
    KAT_FAIL (PCMPISTRI_byte_ranges_signed, "rcx=0x%x expected 0", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_byte_ranges_signed);

  //
  // Word, unsigned, equal ordered: A = L"AB", B = L"XAB" - the match starts at
  // B lane 1, so ECX = 1.
  //
  KAT_BEGIN ();
  X86SetXmm (0, OrdA);
  X86SetXmm (1, OrdB);
  KAT_RUN (PCMPISTRI_word_eqordered);
  Rcx = X86GetGpr32 (REG_RCX);
  if (Rcx != 1) {
    KAT_FAIL (PCMPISTRI_word_eqordered, "rcx=0x%x expected 1", Rcx);
    return;
  }
  KAT_PASS (PCMPISTRI_word_eqordered);
}

'''
    d = d.replace(anchor, fn + anchor, 1)
    d = d.replace('  KatPcmpistriWord ();',
                  '  KatPcmpistriWord ();\n  KatPcmpistriMore ();', 1)
    d = d.replace('(34 entries)', '(37 entries)')
    open(c, 'wb').write(d.encode('latin1'))
    print('three more vectors added')
