import re

p = r'work\Sse42HvDxe\Emulator.c'
d = open(p, 'rb').read().decode('latin1')
eol = '\n'

# ---------------------------------------------------------------- 1) compute
start = d.find('STATIC\r\nVOID\r\nPcmpxstrCompute (')
if start < 0:
    raise SystemExit('PcmpxstrCompute not found')
end = d.find('\r\n}\r\n', start)
if end < 0:
    raise SystemExit('end not found')
end += len('\r\n}\r\n')

body = '''STATIC
VOID
PcmpxstrCompute (
  CONST UINT8  *A,
  CONST UINT8  *B,
  UINT8         Imm,
  BOOLEAN       ExplicitLength,
  UINT16       *IntRes1Out,
  UINT16       *ValidLanesOut
  )
{
  UINTN    Width    = (Imm & 0x1) ? 2 : 1;    // imm8[0] = 1 -> 16-bit lanes
  BOOLEAN  Signed   = (Imm & 0x2) == 0;       // imm8[1] = 0 -> signed data
  UINTN    MaxLanes = 16 / Width;             // 16 bytes of XMM register
  UINTN    LanesA;
  UINTN    LanesB;
  UINT16   IntRes1 = 0;
  UINT8    Op = (Imm >> 2) & 0x3;             // imm8[3:2] aggregation
  UINT8    Pol = (Imm >> 4) & 0x3;            // imm8[5:4] polarity

  //
  // A lane is a byte or a word depending on imm8[0]; comparisons are signed or
  // unsigned depending on imm8[1].  Keeping both in these two macros is what
  // makes the aggregation below width- and sign-agnostic.
  //
  #define LANE(P, K) \\
    ((Width == 1) ? (UINT16)(P)[(K)] : \\
     (UINT16)((UINT16)(P)[2 * (K)] | ((UINT16)(P)[2 * (K) + 1] << 8)))
  #define LANECMP(V) \\
    (Signed ? (INT16)((Width == 1) ? (INT8)(V) : (INT16)(V)) : \\
              (INT16)(UINT16)(V))

  if (ExplicitLength) {
    LanesA = X86GetGpr32 (REG_RAX);
    LanesB = X86GetGpr32 (REG_RDX);
  } else {
    LanesA = MaxLanes;
    LanesB = MaxLanes;
    for (UINTN i = 0; i < MaxLanes; i++) {
      if (LANE (A, i) == 0) { LanesA = i; break; }
    }
    for (UINTN i = 0; i < MaxLanes; i++) {
      if (LANE (B, i) == 0) { LanesB = i; break; }
    }
  }
  if (LanesA > MaxLanes) LanesA = MaxLanes;
  if (LanesB > MaxLanes) LanesB = MaxLanes;

  switch (Op) {
    case 0:   // equal any
      for (UINTN j = 0; j < LanesB; j++) {
        for (UINTN i = 0; i < LanesA; i++) {
          if (LANECMP (LANE (A, i)) == LANECMP (LANE (B, j))) {
            IntRes1 |= (UINT16)(1u << j);
            break;
          }
        }
      }
      break;
    case 1:   // ranges: B[j] within any [A[2k], A[2k+1]], signed when imm8[1]=0
      for (UINTN k = 0; k + 1 < LanesA; k += 2) {
        INT16  Lo = LANECMP (LANE (A, k));
        INT16  Hi = LANECMP (LANE (A, k + 1));
        for (UINTN j = 0; j < LanesB; j++) {
          INT16  Bj = LANECMP (LANE (B, j));
          if (Bj >= Lo && Bj <= Hi) {
            IntRes1 |= (UINT16)(1u << j);
          }
        }
      }
      break;
    case 2:   // equal each
      for (UINTN j = 0; j < LanesA && j < LanesB; j++) {
        if (LANECMP (LANE (A, j)) == LANECMP (LANE (B, j))) {
          IntRes1 |= (UINT16)(1u << j);
        }
      }
      break;
    case 3:   // equal ordered
      for (UINTN j = 0; j + LanesA <= LanesB; j++) {
        BOOLEAN  M = TRUE;
        for (UINTN i = 0; i < LanesA; i++) {
          if (LANECMP (LANE (A, i)) != LANECMP (LANE (B, j + i))) {
            M = FALSE;
            break;
          }
        }
        if (M) {
          IntRes1 |= (UINT16)(1u << j);
        }
      }
      break;
  }

  {
    UINT16  ValidMask = (UINT16)((1u << LanesB) - 1u);
    switch (Pol) {
      case 0: case 2: break;                                       // positive / masked positive
      case 1: IntRes1 = (UINT16)~IntRes1; break;                   // negative
      case 3: IntRes1 = (UINT16)((~IntRes1) & ValidMask); break;   // masked negative
    }
  }

  #undef LANE
  #undef LANECMP

  *IntRes1Out    = IntRes1;
  *ValidLanesOut = (UINT16)LanesB;
}
'''
d = d[:start] + body.replace('\n', eol) + d[end:]

# ---------------------------------------------------------------- 2) accept word form
old = '''  Imm = (UINT8)In->Imm;
  if ((Imm & 0x1) != 0) {
    //
    // Word form (imm8[0]=1) is not implemented: reject rather than silently
    // computing byte semantics on word data.
    //
    return EFI_UNSUPPORTED;
  }'''.replace('\n', eol)
new = '''  Imm = (UINT8)In->Imm;
  //
  // Both the byte and the word forms are implemented now (imm8[0]), as are the
  // signed and unsigned comparisons (imm8[1]); PcmpxstrCompute switches on them.
  //'''.replace('\n', eol)
if old not in d:
    raise SystemExit('word-form rejection block not found')
d = d.replace(old, new, 1)

# ---------------------------------------------------------------- 3) *M expansion per lane
old = '''    if ((Imm >> 6) & 1) {
      for (UINTN j = 0; j < 16; j++) {
        Out[j] = (IntRes1 & (1u << j)) ? 0xFF : 0x00;
      }
    } else {'''.replace('\n', eol)
new = '''    if ((Imm >> 6) & 1) {
      UINTN  Width = (Imm & 0x1) ? 2 : 1;

      for (UINTN j = 0; j < 16; j++) {
        Out[j] = 0x00;
      }
      //
      // Expanded mask: one lane-width field per element, 0xFF/0xFFFF for a set
      // bit and 0 otherwise (imm8[0] selects the element size).
      //
      for (UINTN j = 0; j < 16 / Width; j++) {
        UINT8  Fill = (IntRes1 & (1u << j)) ? 0xFF : 0x00;
        for (UINTN b = 0; b < Width; b++) {
          Out[j * Width + b] = Fill;
        }
      }
    } else {'''.replace('\n', eol)
if old not in d:
    raise SystemExit('*M expansion block not found')
d = d.replace(old, new, 1)

open(p, 'wb').write(d.encode('latin1'))
print('PCMPxSTRx: word form + signed ranges + per-lane *M expansion applied')
