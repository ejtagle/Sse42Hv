"""Regression KATs for the 16-bit (VM86) decode path.

Three vectors, each isolating one piece of the mode-aware decode:
  * POPCNT AX,[BX]        - 16-bit default operand size + 16-bit addressing
  * POPCNT EAX,[BX] (66)  - 66 toggles *up* to 32 bits in a 16-bit context
  * POPCNT EAX,SS:[DI+d16]- disp16, [DI] form and a segment-override base
All three point the data segment at the scratch buffer via the base, because a
16-bit offset cannot reach a driver-allocated buffer by itself.
"""
p = r'work\Sse42HvDxe\EmulatorKAT.c'
d = open(p, 'rb').read()
eol = b'\r\n' if b'\r\n' in d else b'\n'

def sub(old, new, tag):
    global d
    o = old.replace(b'\n', eol)
    if o not in d:
        raise SystemExit('anchor missing: ' + tag)
    d = d.replace(o, new.replace(b'\n', eol), 1)

# 1) instruction vectors next to the scratch buffer
sub(b'// KAT entry context: per-test scratch buffer for memory operands\nSTATIC UINT32  mKatMem32;',
    b'''// KAT entry context: per-test scratch buffer for memory operands
STATIC UINT32  mKatMem32;

//
// VM86 / 16-bit regression vectors (v0.25.11).  In a 16-bit context the
// default operand size is 16 bits and the 66/67 prefixes toggle *up* to 32,
// ModR/M uses the 16-bit addressing forms and the data-segment base is part
// of the effective address.  Before this, such an instruction was decoded as
// long-mode code: wrong length, wrong operand width, address without base.
//
STATIC CONST UINT8  mKatInsn_POPCNT16_MEM_VM86[]     = { 0xF3,0x0F,0xB8,0x07 };
STATIC CONST UINT8  mKatInsn_POPCNT32_MEM_VM86_66[]  = { 0x66,0xF3,0x0F,0xB8,0x07 };
STATIC CONST UINT8  mKatInsn_POPCNT32_SSDI_VM86[]    = { 0x66,0x36,0xF3,0x0F,0xB8,0x85,0x34,0x12 };''',
    'vectors')

# 2) three test bodies after KatPopcnt32_allset
sub(b'''  KAT_PASS (POPCNT32_EAX_EBX_allset);
}

STATIC
VOID
KatCrc32_byte (''',
    b'''  KAT_PASS (POPCNT32_EAX_EBX_allset);
}

//
// POPCNT AX, [BX] in a 16-bit context: no 66 prefix, so the operand is 16
// bits; [BX] is the 16-bit addressing form; DS base supplies the high part of
// the linear address.
//
STATIC
VOID
KatPopcnt16_mem_vm86 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0x0000000F;                      // low word = 0x000F -> 4 bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x10);
  gGuestCurrent->Rbx = 0x10;                   // [bx] -> the scratch buffer
  KAT_RUN (POPCNT16_MEM_VM86);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if ((gGuestCurrent->Rax & 0xFFFF) != 4) {
    KAT_FAIL (POPCNT16_MEM_VM86, "rax=0x%lx expected 4 (16-bit operand)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT16_MEM_VM86);
}

//
// POPCNT EAX, [BX] in a 16-bit context: the 66 prefix raises the operand to
// 32 bits (the opposite of its long-mode meaning).
//
STATIC
VOID
KatPopcnt32_mem_vm86_66 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0xF0F0F0F0;                      // 16 set bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, (UINT64)Base - 0x10);
  gGuestCurrent->Rbx = 0x10;
  KAT_RUN (POPCNT32_MEM_VM86_66);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_MEM_VM86_66, "rax=0x%lx expected 16 (66 raises to 32)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_MEM_VM86_66);
}

//
// POPCNT EAX, SS:[DI+0x1234]: disp16 addressing plus the SS override, whose
// base must be used instead of DS.
//
STATIC
VOID
KatPopcnt32_ssdi_vm86 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Base;

  KAT_BEGIN ();
  mKatMem32 = 0x0000FFFF;                      // 16 set bits
  Base = (UINTN)&mKatMem32;
  EmulatorSetDecodeMode16 (TRUE);
  EmulatorSetTestSegmentBase (X86_SEG_SS, (UINT64)Base - 0x1234);
  EmulatorSetTestSegmentBase (X86_SEG_DS, 0);
  gGuestCurrent->Rdi = 0;                      // [di+0x1234] -> the buffer
  KAT_RUN (POPCNT32_SSDI_VM86);
  EmulatorSetDecodeMode16 (FALSE);
  EmulatorSetTestSegmentBase (X86_SEG_SS, 0);
  if (gGuestCurrent->Rax != 16) {
    KAT_FAIL (POPCNT32_SSDI_VM86, "rax=0x%lx expected 16 (SS base + disp16)",
              gGuestCurrent->Rax);
    return;
  }
  KAT_PASS (POPCNT32_SSDI_VM86);
}

STATIC
VOID
KatCrc32_byte (''',
    'test bodies')

# 3) runner: call them and fix the entry count
sub(b'  KatPopcnt32_allset ();\n  KatCrc32_byte ();',
    b'''  KatPopcnt32_allset ();
  KatPopcnt16_mem_vm86 ();
  KatPopcnt32_mem_vm86_66 ();
  KatPopcnt32_ssdi_vm86 ();
  KatCrc32_byte ();''',
    'runner')

d = d.replace(b'(30 entries)', b'(33 entries)')

open(p, 'wb').write(d)
print('EmulatorKAT.c patched:', d.count(b'_vm86'), 'vm86 refs')
