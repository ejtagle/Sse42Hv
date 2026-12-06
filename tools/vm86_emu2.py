p = r'work\Sse42HvDxe\Emulator.c'
d = open(p, 'rb').read()

if b'mDecodeMode16' in d:
    raise SystemExit('already patched')

# ---------------------------------------------------------------------------
# 1) new statics + setters.  Anchor: the mPendingFault array declaration.
# ---------------------------------------------------------------------------
anchor = b'STATIC EMULATOR_PENDING_FAULT mPendingFault[SSE42HV_MAX_VCPU];'
if anchor not in d:
    raise SystemExit('statics anchor missing')
add = anchor + b'''

//
// Decoder execution mode (v0.25.11).  FALSE = long mode (the Windows/Wolfdale
// case).  TRUE = 16-bit default operand/address size: VM86 stubs, BIOS
// real-mode thunks, 16-bit protected mode.  There the 66/67 prefixes TOGGLE
// the default size, ModR/M uses the 16-bit addressing forms and the
// data-segment base must be added - none of which the long-mode decoder does.
//
STATIC BOOLEAN  mDecodeMode16 = FALSE;

//
// Segment bases for the synthetic (KAT) path; only used while VMX is off,
// because then no VMCS is available to read the real ones from.
//
STATIC UINT64  mTestSegBase[8];

VOID
EmulatorSetDecodeMode16 (
  IN BOOLEAN  Mode16
  )
{
  mDecodeMode16 = Mode16;
}

VOID
EmulatorSetTestSegmentBase (
  IN UINT32  Seg,
  IN UINT64  Base
  )
{
  if ((Seg & 7) < 8) {
    mTestSegBase[Seg & 7] = Base;
  }
}
'''
d = d.replace(anchor, add, 1)

# ---------------------------------------------------------------------------
# 2) resolve the instruction's mode/sizes right after the opcode is parsed.
# ---------------------------------------------------------------------------
anchor = b'''  Opcode = *p++;
  Out->Map = Map;
  Out->Opcode = Opcode;

  //
  // SSE4.2 instructions all have a ModR/M byte.  Parse it.
  //
  Out->HasModRm = TRUE;'''
if anchor not in d:
    raise SystemExit('opcode anchor missing')
add = b'''  Opcode = *p++;
  Out->Map = Map;
  Out->Opcode = Opcode;

  //
  // Resolve operand/address size for this execution mode.  In long mode the
  // defaults are 64-bit with 66/67 dropping to 32 and 16 bits; in a 16-bit
  // segment the default is 16 bits and 66/67 *raise* it to 32.  REX.W is
  // long-mode only and always means a 64-bit operand.
  //
  Out->Mode16   = mDecodeMode16;
  Out->Addr16   = (BOOLEAN)(mDecodeMode16 ? (Out->Legacy.HasAddrSize67 == 0)
                                          : FALSE);
  Out->OpSize16 = (BOOLEAN)(mDecodeMode16 ? (Out->Legacy.Has66 == 0)
                                          : (Out->Legacy.Has66 != 0));
  if ((Rex & REX_W) != 0) {
    Out->OpSize16 = FALSE;
  }

  //
  // SSE4.2 instructions all have a ModR/M byte.  Parse it.
  //
  Out->HasModRm = TRUE;'''
d = d.replace(anchor, add, 1)

# ---------------------------------------------------------------------------
# 3) SIB only exists in 32/64-bit addressing.
# ---------------------------------------------------------------------------
anchor = b'''  if (Out->Mod != 3 && (ModRm & 7) == 4) {
    Out->HasSib = TRUE;'''
if anchor not in d:
    raise SystemExit('sib anchor missing')
d = d.replace(anchor, b'''  if (!Out->Addr16 && Out->Mod != 3 && (ModRm & 7) == 4) {
    Out->HasSib = TRUE;''', 1)

# ---------------------------------------------------------------------------
# 4) displacement: 16-bit addressing uses disp8/disp16, and mod=0/rm=6 is a
#    plain disp16 (no RIP-relative form exists there).
# ---------------------------------------------------------------------------
anchor = b'''  //
  // Displacement.
  //
  if (Out->Mod != 3) {
    if (Out->HasSib && (Out->Base & 7) == 5 && Out->Mod == 0) {'''
if anchor not in d:
    raise SystemExit('disp anchor missing')
new = b'''  //
  // Displacement.
  //
  if (Out->Mod != 3 && Out->Addr16) {
    //
    // 16-bit addressing: mod=0 is either no displacement or (rm == 6) a
    // 16-bit absolute address; mod=1 is disp8, mod=2 is disp16.
    //
    if (Out->Mod == 0) {
      Out->DispSize = (UINT8)(((ModRm & 7) == 6) ? 2 : 0);
    } else if (Out->Mod == 1) {
      Out->DispSize = 1;
    } else {
      Out->DispSize = 2;
    }
    if (Out->DispSize == 1) {
      Out->Disp = (INT64)(INT8)*p++;
    } else if (Out->DispSize == 2) {
      Out->Disp = (INT64)(INT16)(UINT16)(p[0] | ((UINT16)p[1] << 8));
      p += 2;
    }
    Out->IsMem = TRUE;
  } else if (Out->Mod != 3) {
    if (Out->HasSib && (Out->Base & 7) == 5 && Out->Mod == 0) {'''
d = d.replace(anchor, new, 1)

# ---------------------------------------------------------------------------
# 5) effective address: 16-bit form + segment base helper.
# ---------------------------------------------------------------------------
anchor = b'''STATIC
UINT64
DecodeMemOperand (
  X86_DECODED_INSN  *In
  )
{
  UINT64  Base;'''
if anchor not in d:
    raise SystemExit('DecodeMemOperand anchor missing')
helper = b'''//
// Segment base for a memory operand in a 16-bit context.  The default segment
// is SS when the effective address is BP-based (SDM Vol. 1, 3.7.4.1) and DS
// otherwise; an explicit override wins.  In long mode every base except
// FS/GS is zero, which is why the long-mode path below only special-cases
// those two - here the bases are real (VM86: selector << 4).
//
STATIC
UINT64
SegBaseForMemOperand16 (
  IN X86_DECODED_INSN  *In,
  IN BOOLEAN            BaseIsBp
  )
{
  X86_SEGMENT_OVERRIDE  Seg = In->Legacy.Segment;
  UINTN                 Cpu = VmxGetCurrentCpuIndex ();
  UINTN                 Base = 0;

  if (Seg == X86_SEG_DEFAULT) {
    Seg = BaseIsBp ? X86_SEG_SS : X86_SEG_DS;
  }
  if ((Cpu < SSE42HV_MAX_VCPU) && gVmxContext[Cpu].VmxOn) {
    switch (Seg) {
      case X86_SEG_ES: (VOID)VmxRead (VMCS_GUEST_ES_BASE, &Base); break;
      case X86_SEG_CS: (VOID)VmxRead (VMCS_GUEST_CS_BASE, &Base); break;
      case X86_SEG_SS: (VOID)VmxRead (VMCS_GUEST_SS_BASE, &Base); break;
      case X86_SEG_DS: (VOID)VmxRead (VMCS_GUEST_DS_BASE, &Base); break;
      case X86_SEG_FS: (VOID)VmxRead (VMCS_GUEST_FS_BASE, &Base); break;
      case X86_SEG_GS: (VOID)VmxRead (VMCS_GUEST_GS_BASE, &Base); break;
      default: break;
    }
  } else {
    Base = (UINTN)mTestSegBase[(UINT32)Seg & 7];
  }
  return (UINT64)Base;
}

//
// 16-bit effective address: [bx+si] [bx+di] [bp+si] [bp+di] [si] [di]
// [bp] [bx], with a 16-bit absolute address for mod=0/rm=6.  The offset
// wraps at 64 KiB before the segment base is added.
//
STATIC
UINT64
DecodeMemOperand16 (
  X86_DECODED_INSN  *In
  )
{
  UINT32   Off;
  BOOLEAN  BaseIsBp = FALSE;
  UINT32   Bx = (UINT32)(X86GetGpr64 (REG_RBX) & 0xFFFF);
  UINT32   Bp = (UINT32)(X86GetGpr64 (REG_RBP) & 0xFFFF);
  UINT32   Si = (UINT32)(X86GetGpr64 (REG_RSI) & 0xFFFF);
  UINT32   Di = (UINT32)(X86GetGpr64 (REG_RDI) & 0xFFFF);

  switch (In->Rm & 7) {
    case 0:  Off = Bx + Si; break;
    case 1:  Off = Bx + Di; break;
    case 2:  Off = Bp + Si; BaseIsBp = TRUE; break;
    case 3:  Off = Bp + Di; BaseIsBp = TRUE; break;
    case 4:  Off = Si; break;
    case 5:  Off = Di; break;
    case 6:
      if (In->Mod == 0) {
        Off = 0;                        // disp16 absolute
      } else {
        Off = Bp;
        BaseIsBp = TRUE;
      }
      break;
    default: Off = Bx; break;
  }
  Off = (UINT32)((Off + (UINT32)In->Disp) & 0xFFFF);
  return (UINT64)Off + SegBaseForMemOperand16 (In, BaseIsBp);
}

STATIC
UINT64
DecodeMemOperand (
  X86_DECODED_INSN  *In
  )
{
  UINT64  Base;

  if (In->Addr16) {
    return DecodeMemOperand16 (In);
  }
'''
d = d.replace(anchor, helper, 1)

# ---------------------------------------------------------------------------
# 6) real path: derive the mode from the guest CS (L=bit13, D=bit14).
# ---------------------------------------------------------------------------
anchor = b'''  CopyMem (mInsn, Bytes, sizeof (mInsn));
  Status = Decode (&Decoded);'''
if anchor not in d:
    raise SystemExit('EmulatorEmulate anchor missing')
d = d.replace(anchor, b'''  CopyMem (mInsn, Bytes, sizeof (mInsn));

  //
  // Pick the decoder mode from the guest's CS.  L=1 is long mode; otherwise
  // D selects 32-bit (D=1) or 16-bit (D=0) default sizes.  A guest running
  // VM86 stubs (CloverEFI BIOS thunks, our SIPI park stubs) is in a 16-bit
  // context and must be decoded as such, or the operand width and the
  // effective address (segment base!) are wrong.
  //
  {
    UINTN    CsAr   = 0;
    BOOLEAN  Mode16 = FALSE;

    if (!EFI_ERROR (VmxRead (VMCS_GUEST_CS_ACCESS_RIGHTS, &CsAr))) {
      Mode16 = (BOOLEAN)(((CsAr & BIT13) == 0) && ((CsAr & BIT14) == 0));
    }
    EmulatorSetDecodeMode16 (Mode16);
  }

  Status = Decode (&Decoded);''', 1)

# ---------------------------------------------------------------------------
# 7) KAT/stream path keeps long mode (existing vectors unchanged).
# ---------------------------------------------------------------------------
anchor = b'''  CopyMem (mInsn, InsnBytes, sizeof (mInsn));

  Status = Decode (&Insn);'''
if anchor not in d:
    raise SystemExit('stream anchor missing')
d = d.replace(anchor, b'''  CopyMem (mInsn, InsnBytes, sizeof (mInsn));
  EmulatorSetDecodeMode16 (FALSE);

  Status = Decode (&Insn);''', 1)

# ---------------------------------------------------------------------------
# 8) scalar handlers: operand width from the resolved size, not from "Has66".
# ---------------------------------------------------------------------------
for old, new in ((b'  } else if (In->Legacy.Has66) {', b'  } else if (In->OpSize16) {'),):
    d = d.replace(old, new)

open(p, 'wb').write(d)
print('Emulator.c patched; OpSize16 uses:', d.count(b'In->OpSize16'))
