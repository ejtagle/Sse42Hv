"""Add VM86/16-bit support to the SSE4.x emulator.

Strictly additive: every new branch is gated on Addr16/OpSize16, so the
long-mode (Windows/Wolfdale) path is bit-identical when the new flags are
false.

  1. X86_DECODED_INSN gains Addr16 / OpSize16 / Mode16.
  2. Decode() computes them from a decoder mode (16-bit default) plus the
     66/67 prefixes, which *toggle* the default size instead of having a
     fixed meaning.
  3. 16-bit ModR/M addressing ([bx+si] .. [bx], disp16) and the segment
     base (DS/SS/ES/... from the VMCS, or a test value) are applied.
  4. EmulatorEmulate() derives the mode from the guest's CS (L/D bits);
     EmulatorEmulateStream() keeps long mode for the existing KATs.
  5. POPCNT/CRC32 use OpSize16 instead of "Has66 means 16-bit".
"""

# ---------------------------------------------------------------- X86.h
p = r'work\Sse42HvDxe\X86.h'
d = open(p, 'rb').read()
old = b'''  //
  // Effective linear address of the memory operand, if any.
  //
  BOOLEAN               IsMem;
  UINT64                MemAddr;'''
new = b'''  //
  // Effective linear address of the memory operand, if any.
  //
  BOOLEAN               IsMem;
  UINT64                MemAddr;

  //
  // Execution-mode size resolution (v0.25.11).  16-bit segments (VM86
  // stubs, BIOS real-mode thunks, 16-bit protected mode) default to 16-bit
  // operands and 16-bit addressing, and there the 66/67 prefixes *toggle*
  // to 32 bits - the opposite of their long-mode meaning.  Without this the
  // emulator decoded 16-bit code as 64-bit code: wrong instruction length,
  // wrong operand width and an effective address with no segment base.
  //
  BOOLEAN               Mode16;   // decoded in a 16-bit (non-long) context
  BOOLEAN               Addr16;   // 16-bit effective addressing
  BOOLEAN               OpSize16; // 16-bit operand size after prefix/Rex.W
'''
if old not in d:
    raise SystemExit('X86.h anchor missing')
open(p, 'wb').write(d.replace(old, new, 1))
print('X86.h patched')

# ---------------------------------------------------------- Emulator.h
p = r'work\Sse42HvDxe\Emulator.h'
d = open(p, 'rb').read()
old = b'''EFI_STATUS
EmulatorEmulateStream (
  CONST UINT8  *InsnBytes
  );'''
new = b'''EFI_STATUS
EmulatorEmulateStream (
  CONST UINT8  *InsnBytes
  );

//
// Select the execution mode used by subsequent Decode() calls.  Mode16 =
// TRUE means a 16-bit default operand/address size (VM86 or 16-bit protected
// mode): 66/67 then toggle to 32 bits, ModR/M uses the 16-bit addressing
// forms and the data-segment base is applied.  FALSE (the default) is long
// mode, i.e. everything the Windows/Wolfdale path does.
//
VOID
EmulatorSetDecodeMode16 (
  IN BOOLEAN  Mode16
  );

//
// Segment bases for the synthetic (KAT) path, where no VMCS can be read.
// Index with X86_SEG_* (1..6).  Only consulted while VMX is not on.
//
VOID
EmulatorSetTestSegmentBase (
  IN UINT32  Seg,
  IN UINT64  Base
  );'''
if old not in d:
    raise SystemExit('Emulator.h anchor missing')
open(p, 'wb').write(d.replace(old, new, 1))
print('Emulator.h patched')
