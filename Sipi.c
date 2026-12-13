/** @file
  AP real-mode SIPI emulation.

  WHY THIS MODULE EXISTS
  ----------------------

  When an OS brings up an application processor (AP) the legacy way, it
  issues INIT-SIPI-SIPI: the AP starts in REAL MODE at physical address
  (SIPI_vector << 12) executing 16-bit code.  VMX without Unrestricted
  Guest (which Wolfdale lacks - it was added in Westmere, 2010) cannot
  VM-entry a real-mode guest: the VMCS guest-state checks fail on
  CR0.PE = 0.

  So when the guest's INIT-SIPI-SIPI sequence arrives, we cannot just
  set CR0.PE = 0 in the guest VMCS and VMRESUME.  We must either:

    (a) emulate the real-mode blob in software until the AP itself
        switches to protected mode (the SIPI vector code always does
        this - it loads a GDT, sets CR0.PE, and does a far jump), and
        then VMX-launch the AP in protected mode; or

    (b) require the AP to already be in protected / long mode when we
        first VMX-launch it.

  We implement (a) here.

  IMPORTANT HONEST CAVEAT (corrected v0.24.1)
  -------------------------------------------

  An earlier revision of this comment claimed that on a UEFI system
  the firmware's MP Services protocol brings APs up to long mode
  before the OS loader runs, so Windows's own INIT-SIPI-SIPI path is
  "exercised only rarely".  THAT PREMISE IS WRONG FOR WINDOWS.

  Windows NT-family kernels (including Windows 11 25H2) bring APs up
  themselves: ntoskrnl's KeStartAllProcessors -> KiStartProcessorSequence
  sends INIT, then SIPI at a real-mode trampoline vector (the AP
  startup blob in the kernel's .data section, typically at physical
  0x...000), then a second SIPI as a belt-and-braces measure.  The
  AP starts in REAL MODE, runs the trampoline (which loads a GDT,
  enables paging, and far-jumps to 64-bit long mode), and only then
  enters the kernel's AP entry.  The UEFI MP Services APs the
  firmware started are explicitly parked / reset by the kernel
  before this sequence - the kernel does NOT trust the firmware's
  AP state.

  This means the real-mode interpreter below is on the CRITICAL PATH
  for every multicore Windows boot, not a rare edge case.  Any opcode
  the Windows AP trampoline issues that this interpreter does not
  handle will halt the AP (CpuDeadLoop with a diagnostic), which on
  Windows manifests as a missing logical processor or a stop error.

  The interpreter below covers the common opcodes a real-mode AP
  wakeup trampoline uses:
    - 0x88/0x89/0x8A/0x8B  mov r/m,r  / mov r,r/m  (8 and 16 bit)
    - 0x8C/0x8E            mov sreg,r16 / mov r16,sreg  (load/store seg)
    - 0x90                  nop
    - 0xB0..0xB7            mov r8, imm8
    - 0xB8..0xBF            mov r16, imm16
    - 0xC6/0xC7             mov r/m, imm
    - 0x0F 0x01 /2,/3       lgdt / lidt  (loads GdtrBase/Limit,
                                           IdtrBase/Limit into the state;
                                           the launch path writes them
                                           into VMCS_GUEST_GDTR/IDTR)
    - 0x0F 0x20             mov r, crN  (read CR - returns 0)
    - 0x0F 0x22             mov crN, r  (CR0 / CR3; paging is rejected
                                          during the software real-mode bridge)
    - 0x83 /r ib            ALU r/m, imm8 (sign-extended) - the real Win11
                                          25H2 stub uses "66 83 C8 11"
                                          (or eax, 0x11) for the PE-only
                                          enable; ReactOS used the longer
                                          "66 0D 11 00 00 00" form.
    - 0xE9 / 0xEA / 0xEB    jmp near / jmp far / jmp short
    - 0xFF /5               jmp far [m] (indirect) - the real Win11 25H2
                                          stub uses "66 67 FF 6F 60"
                                          (jmp far [edi+0x60]) as its
                                          protected-mode transition when
                                          CR0.PE is set but PG is not yet.
                                          This far jump is the Win11 exit
                                          boundary (ReactOS used 0xEA direct).
    - 0xF4                  hlt  (park point - stops the interpreter)
    - 0xF8/0xF9/0xFA/0xFB   clc/stc/cli/sti
    - 0xFC/0xFD             cld/std

  It is NOT a full 8086/386 emulator.  The narrow supported subset includes
  selected 16/32-bit MOV and ALU forms, CR0/CR3 moves, LGDT/LIDT, segment
  loads, and the direct/indirect far jumps used by the AP bridge.  Notable
  unsupported operations include:
    - IN/OUT (0xE4..0xEF), push/pop, call/ret, loop, string ops, FPU, SSE.
    - SIB addressing and arbitrary 32-bit effective-address forms.
    - Guest paging during the software real-mode bridge.  If CR0.PG is set
      before the protected-mode far jump, the AP is refused rather than
      fetching instructions as physical addresses.

  Earlier source documentation records a Bochs core2_penryn_t9600 / OVMF
  MP Services test, but that runtime test has NOT been independently rerun
  for this revision.  The in-tree Win11 byte-sequence witness is a host-side
  interpreter self-test, not an end-to-end Windows boot.  The full AP path
  still requires instruction-by-instruction validation against the target
  Windows 11 25H2 kernel and physical Wolfdale hardware.

  If a real-mode AP wakeup trampoline uses an opcode this interpreter
  does not handle, the AP will halt with a diagnostic log line and
  the maintainer can extend the table.

  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0

  Attribution: the author and copyright holder is named in AUTHORS at the
  repository root.  AI tools and human reviewers contributed assistance and
  review only; they are not authors and hold no copyright in this file (CREDITS).
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
//
// The IA32_VMX_CR0/CR4_FIXED0/1 MSR constants live in
// <Register/Intel/ArchitecturalMsr.h>, which <Register/Intel/Msr.h>
// pulls in transitively.  The host-side SIPI interpreter self-test
// (Scripts/sipi_test_stubs/Uefi.h) defines these constants itself and
// does not ship the EDK II header tree, so the include is gated on
// the absence of that stub's include-guard.
//
#ifndef SIPI_TEST_UEFI_H
#include <Register/Intel/Msr.h>
#endif
#include "Internal.h"
#include "Vmx.h"
#include "VmxExit.h"
#include "Sipi.h"

//
// Maximum number of 16-bit instructions we will emulate before giving
// up.  A real SIPI trampoline is small (typically <200 instructions);
// the cap is a safety net against a runaway loop.
//
#define SIPI_MAX_INSN  4096

//
// Emulated register state for the AP while it is in real mode.  We
// carry the full set of 32-bit GPRs (so the 0x66 operand-size prefix,
// which the Windows/ReactOS AP trampoline uses for 9 of its 13 real-mode
// instructions, can be emulated faithfully), the segment registers, and
// the FLAGS we need (CF, ZF, SF, OF, DF, IF).  The interpreter updates
// this in place; on transition to protected mode we hand the relevant
// pieces off to the VMCS via VmxSetupVmcsGuest.
//
// Eip is 32-bit so a 0x66-prefixed far jump (which encodes a 32-bit
// offset) can be loaded directly.  In pure 16-bit real mode only the
// low 16 bits are used (the high 16 stay 0).
//
typedef struct {
  UINT32  Eax, Ebx, Ecx, Edx;
  UINT32  Esi, Edi, Ebp, Esp;
  UINT16  Cs, Ds, Es, Ss, Fs, Gs;
  UINT32  Eip;
  UINT16  Flags;
  UINT64  Cr0;          // shadow - we watch for CR0.PE / CR0.PG being set
  UINT64  Cr3;          // shadow - set by "mov cr3, reg"; handed to VMCS
  UINT64  Cr4;          // shadow - CR4.PAE selects the PAE paging mode
  UINT64  Efer;         // shadow - EFER.LME selects long-mode 4-level paging
  UINT64  GdtrBase;     // from LGDT
  UINT16  GdtrLimit;
  UINT64  IdtrBase;     // from LIDT
  UINT16  IdtrLimit;
  //
  // H5 (v0.25.9): segment-override prefix in effect for the current
  // instruction.  0 = no override (use the default segment); nonzero
  // holds the override segment selector directly (the value that
  // would be loaded into the segment register).  Set by the prefix
  // loop, consulted by SipiMemAddr.  CS override (0x2E) is unusual
  // for memory operands but accepted.
  //
  UINT16  SegOverride;
} SIPI_REAL_MODE_STATE;

typedef struct {
  UINT32  AccessRights;
  UINT32  Limit;
  UINT64  Base;
} SIPI_SEGMENT_CACHE;

//
// FLAGS bit positions.
//
#define FLG_CF  BIT0
#define FLG_PF  BIT2
#define FLG_AF  BIT4
#define FLG_ZF  BIT6
#define FLG_SF  BIT7
#define FLG_DF  BIT10
#define FLG_OF  BIT11
#define FLG_IF  BIT9

//
// Read / write a byte / word / dword from "physical memory" - i.e. the
// real host memory at the given physical address.  In real mode the
// linear address = (segment << 4) + offset, so this is always a valid
// host physical address.  When paging is enabled, the caller must
// first translate the linear address through SipiTranslate; these
// helpers do NOT consult the page tables (the page-table walker itself
// uses these to read PML4E/PDPTE/PDE/PTE entries at physical
// addresses).
//
// The page-table walker (SipiTranslate) and the descriptor-decode
// helpers (SipiDecodeSegment, SipiReconstructTr) read GDT/TSS bytes
// at physical addresses and use these helpers directly.  The
// instruction-fetch and data-access paths in SipiRun go through
// SipiTranslate first (see SipiReadLinear* / SipiWriteLinear* below).
//
//
// H4 (v0.25.9): host-memory-map safety check.
//
// The SIPI interpreter dereferences guest-physical addresses directly
// as host pointers.  Without a map check, a malformed or malicious
// trampoline could point the interpreter at:
//   - VGA MMIO (0xA0000-0xBFFFF) - a write here can lock up the VGA
//     controller or corrupt the framebuffer.
//   - ROM expansion area (0xC0000-0xEFFFF) - a write here faults on
//     real ROM; a read returns option-ROM code, not RAM.
//   - Firmware-reserved / MMIO above 0xA0000 - a dereference here can
//     fault the host (the host IDT is the fatal sink) or corrupt
//     platform state.
//
// The legitimate range for a real-mode SIPI trampoline is:
//   - 0x00000-0x9FFFF  conventional low RAM (the SIPI vector page at
//                      0x00000-0x00FFF, the trampoline's code/data,
//                      the PROCESSOR_START_BLOCK, GDT/IDT pseudo-
//                      descriptors the firmware placed in low memory).
//   - 0xF0000-0xFFFFF  BIOS ROM area (read-safe; the trampoline may
//                      read BIOS data tables here but should not write).
//   - 0x100000-0x9FFFFF  extended low RAM (for trampolines that
//                      transition to protected mode and set up page
//                      tables here - the host-side paging-aware self-
//                      test allocates in this range).
//
// Anything outside these ranges is rejected.  The check is conservative:
// a trampoline that legitimately uses high memory (rare) would be
// blocked, but that is better than a host fault.
//
#define SIPI_HOST_RAM_LOW_END    0x000A0000u   // exclusive
#define SIPI_HOST_ROM_START      0x000F0000u
#define SIPI_HOST_ROM_END        0x00100000u   // exclusive
#define SIPI_HOST_RAM_HIGH_END   0x00A00000u   // exclusive (10 MB)
//
// v49 (audit 3.13): this 10 MiB cap is a deliberately conservative safety
// margin for the SOFTWARE interpreter, which is compiled out in the shipped
// configuration (SSE42HV_SIPI_VM86 = 1 below; the VM86 launch path does not
// interpret the trampoline in root).  It is not a claim about the platform's
// RAM: a future configuration that re-enables the interpreter and has to run a
// trampoline whose page tables live above 10 MiB must re-derive this predicate
// from the UEFI memory map (EfiConventionalMemory / EfiLoaderData ranges)
// instead of raising the constant, or it will either refuse valid frames or
// write into firmware/MMIO.
//
//
// Compute the linear address of (Seg:Off) in real mode.  Off is 32-bit
// so a 0x66-prefixed instruction's offset can be used directly; in pure
// 16-bit real mode only the low 16 bits are meaningful (and the high
// bits stay 0 because IP wraps at 0xFFFF in real mode).
//
// This helper is shared with the VM86 launch path (SipiEmulateAndLaunch
// logs the reset CS:IP), so it stays outside the interpreter guard.
//
STATIC
UINT32
SipiLinear (
  UINT16  Seg,
  UINT32  Off
  )
{
  return ((UINT32)Seg << 4) + Off;
}

//
// The SipiRun software interpreter (and every helper reachable only from
// it or from the protected-mode launch construction that consumes its
// result) is DEAD CODE in the shipped configuration: SSE42HV_SIPI_VM86
// is 1 and SipiEmulateAndLaunch() returns right after
// SipiSetupVm86Guest(), so the only callers of SipiRun are the
// PcdSse42HvVerbose self-tests (default FALSE) and a hypothetical
// VM86-off build.
//
// Everything from here down to the "#endif /* !SSE42HV_SIPI_VM86 */"
// before SipiSetupVm86Guest is therefore compiled only when the VM86
// launch path is disabled - i.e. exactly the configuration that would
// execute it.  This keeps the alternative-path implementation available
// without shipping it (or its defects) in the production binary or
// exposing it to review as live code.  The self-tests live inside the
// same guard because they are the only remaining callers of SipiRun, and
// the GDT/TSS descriptor decode helpers are inside it because only the
// protected-mode launch tail called them.
//
#if !SSE42HV_SIPI_VM86

//
// Forward declarations for the helpers defined later in this guarded
// region (the interpreter calls them before their definitions).  They
// live inside the guard so a VM86 launch build has no dangling static
// declarations.
//
STATIC
EFI_STATUS
SipiDecodeSegment (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT16                Selector,
  IN  BOOLEAN               IsCode,
  IN  BOOLEAN               IsStack,
  IN  BOOLEAN               AllowNull,
  OUT SIPI_SEGMENT_CACHE    *Cache
  );

STATIC
EFI_STATUS
SipiFindFlatStackSegment (
  IN  SIPI_REAL_MODE_STATE  *S,
  OUT UINT16                *Selector,
  OUT SIPI_SEGMENT_CACHE    *Cache
  );

//
// Translate a guest-linear address to a guest-physical address by
// walking the guest page tables, when CR0.PG is set.  (Forward
// declaration: the SipiReadLinear* / SipiWriteLinear* helpers below
// call SipiTranslate, so it must be declared before them.  The full
// walker is defined further down.)
//
STATIC
EFI_STATUS
SipiTranslate (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT64                *Physical
  );

STATIC
BOOLEAN
SipiIsHostAddrSafe (
  IN  UINT64  Physical,
  IN  UINT32  AccessSize,
  IN  BOOLEAN IsWrite
  )
{
  UINT64  End;

  //
  // Guard against 32-bit address wrap.
  //
  if (AccessSize == 0 || AccessSize > 8) {
    return FALSE;
  }
  if (Physical > 0xFFFFFFFFu - AccessSize + 1) {
    return FALSE;
  }
  End = Physical + AccessSize - 1u;

  //
  // Conventional low RAM: 0x00000-0x9FFFF (read-write safe).
  //
  if (Physical < SIPI_HOST_RAM_LOW_END && End < SIPI_HOST_RAM_LOW_END) {
    return TRUE;
  }
  //
  // BIOS ROM area: 0xF0000-0xFFFFF.  Reads are safe; writes to ROM are
  // silently dropped by hardware but we reject them to avoid masking a
  // trampoline bug.
  //
  if (Physical >= SIPI_HOST_ROM_START && End < SIPI_HOST_ROM_END) {
    return !IsWrite;
  }
  //
  // Extended low RAM: 0x100000-0x9FFFFF (read-write safe, for protected-
  // mode trampolines that use it for page tables etc.).
  //
  if (Physical >= SIPI_HOST_ROM_END && End < SIPI_HOST_RAM_HIGH_END) {
    return TRUE;
  }

  DEBUG ((DEBUG_WARN,
          "[Sse42Hv] SIPI: host-addr safety reject phys=0x%08lx size=%u %a\n",
          Physical, AccessSize, IsWrite ? "WRITE" : "READ"));
  return FALSE;
}

//
// SipiReadDword is the one physical accessor the launch path keeps:
// SipiDecodeSegment / SipiReconstructTr read GDT/TSS descriptors with it,
// and (in a VM86-off build) the page-table walker reads 32-bit page-table
// entries through it.
//
// These are PHYSICAL addresses, so reading four bytes that happen to cross
// a 4 KiB boundary is correct - physical memory is contiguous by
// definition.  The page-boundary problem only exists for LINEAR accesses,
// where the next page has its own translation; see SipiReadLinearBlock /
// SipiWriteLinearBlock below.  Every caller here reads a naturally aligned
// 4-byte unit (page-table entry, descriptor halves), so no user relies on
// a wider contiguous physical read either.
//
// H4 (v0.25.9): every dereference is guarded by SipiIsHostAddrSafe so a
// malformed trampoline cannot direct the interpreter at MMIO or
// firmware-reserved memory.
//
// B1 (v0.25.10): widened to UINT64 physical addresses so a long-mode
// page-table walk whose PML4/PDPT/PD/PT lives above 4 GiB (the common case
// for a Windows-class OS) translates correctly instead of truncating the
// 52-bit frame address to 32 bits.
//
STATIC
UINT32
SipiReadDword (
  UINT64  Physical
  )
{
  if (!SipiIsHostAddrSafe (Physical, 4, FALSE)) {
    return 0;
  }
  return *(volatile UINT32 *)(UINTN)Physical;
}

//
// 8-bit physical accessors.  The linear block helpers below are built
// from them (one byte at a time), so the page-splitting logic is a thin
// loop over the same guarded dereference the old code used - and the
// host-side harness, which redirects this exact dereference, exercises
// the real implementation rather than a port.
//
STATIC
UINT8
SipiReadByte (
  UINT64  Physical
  )
{
  if (!SipiIsHostAddrSafe (Physical, 1, FALSE)) {
    return 0;
  }
  return *(volatile UINT8 *)(UINTN)Physical;
}

STATIC
VOID
SipiWriteByte (
  UINT64  Physical,
  UINT8   Value
  )
{
  if (!SipiIsHostAddrSafe (Physical, 1, TRUE)) {
    return;
  }
  *(volatile UINT8 *)(UINTN)Physical = Value;
}

//
// Linear-address accessors: translate a guest-linear address through
// the guest page tables (when CR0.PG is set) and then read/write the
// resulting physical address.  These are what the SipiRun interpreter
// uses for every data access and for instruction fetch, so paging is
// honoured transparently.  When paging is disabled, SipiTranslate
// returns the linear address unchanged and these reduce to the
// physical accessors above.
//
// B1 (v0.25.10): Phys widened to UINT64 so a translated address
// above 4 GiB (a long-mode page table or 1 GB large page) reaches
// the accessors without truncation.
//
// PAGE-SPANNING ACCESSES: translating only the starting linear
// address and then copying Size bytes from the resulting physical
// address is wrong when the access crosses a 4 KiB page boundary -
// the second page is an independent translation and is not required
// to be physically contiguous with the first.  The block helpers
// below split every access at page boundaries, translate each page's
// base separately and copy only the in-page part, so a word, dword
// or 16-byte instruction fetch that straddles a page reads (or
// writes) the frames the guest page tables actually name.  This is
// reachable: nothing in the interpreter enforces SP/BP alignment (a
// guest may set SP=0x0FFF), so a 2- or 4-byte stack access at the top
// of a page can span two frames.
//
// Reads that translate to an address outside the host-safe memory map
// fail with EFI_DEVICE_ERROR.  Writes keep the physical accessor's
// long-standing behaviour of dropping bytes that are not host-safe
// (a write to ROM is dropped by hardware too), but a page-table walk
// failure on either side is a hard error.
//
STATIC
EFI_STATUS
SipiReadLinearBlock (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT8                 *Buffer,
  IN  UINT32                 Size
  )
{
  UINT32  Done;

  Done = 0;
  while (Done < Size) {
    UINT64  Phys;
    UINT32  InPage;
    UINT32  Chunk;
    UINT32  Index;

    //
    // Number of bytes left in the 4 KiB page that holds this linear
    // address; never copy more than that from one translation.
    //
    InPage = 0x1000u - (Linear & 0xFFFu);
    Chunk  = Size - Done;
    if (Chunk > InPage) {
      Chunk = InPage;
    }
    if (EFI_ERROR (SipiTranslate (S, Linear, &Phys))) {
      return EFI_DEVICE_ERROR;
    }
    //
    // SipiIsHostAddrSafe is written for a single architectural memory
    // operand (up to 8 bytes), and returns FALSE for anything wider.
    // A fetch chunk can be up to 4 KiB, so check it in <= 8-byte pieces.
    // (This is also why the old 16-byte fetch check always failed.)
    //
    for (Index = 0; Index < Chunk; ) {
      UINT32  Piece = Chunk - Index;
      if (Piece > 8) {
        Piece = 8;
      }
      if (!SipiIsHostAddrSafe (Phys + Index, Piece, FALSE)) {
        return EFI_DEVICE_ERROR;
      }
      Index += Piece;
    }
    for (Index = 0; Index < Chunk; Index++) {
      Buffer[Done + Index] = SipiReadByte (Phys + Index);
    }
    Linear += Chunk;
    Done   += Chunk;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiWriteLinearBlock (
  IN SIPI_REAL_MODE_STATE  *S,
  IN UINT32                 Linear,
  IN CONST UINT8           *Buffer,
  IN UINT32                 Size
  )
{
  UINT32  Done;
  UINT32  Start;

  Start = Linear;

  //
  // First pass: every page of the access must translate and be
  // host-write-safe.  Checking before writing means a failure cannot
  // leave half of a word/dword written into the first page, which is
  // the failure mode the old start-address-only check had for a
  // cross-page access.
  //
  Done = 0;
  while (Done < Size) {
    UINT64  Phys;
    UINT32  InPage;
    UINT32  Chunk;
    UINT32  Index;

    InPage = 0x1000u - (Linear & 0xFFFu);
    Chunk  = Size - Done;
    if (Chunk > InPage) {
      Chunk = InPage;
    }
    if (EFI_ERROR (SipiTranslate (S, Linear, &Phys))) {
      return EFI_DEVICE_ERROR;
    }
    for (Index = 0; Index < Chunk; ) {
      UINT32  Piece = Chunk - Index;
      if (Piece > 8) {
        Piece = 8;
      }
      if (!SipiIsHostAddrSafe (Phys + Index, Piece, TRUE)) {
        return EFI_DEVICE_ERROR;
      }
      Index += Piece;
    }
    Linear += Chunk;
    Done   += Chunk;
  }

  //
  // Second pass: write the bytes.  The addresses were validated above,
  // so SipiWriteByte cannot silently drop any of them.
  //
  Linear = Start;
  Done   = 0;
  while (Done < Size) {
    UINT64  Phys;
    UINT32  InPage;
    UINT32  Chunk;
    UINT32  Index;

    InPage = 0x1000u - (Linear & 0xFFFu);
    Chunk  = Size - Done;
    if (Chunk > InPage) {
      Chunk = InPage;
    }
    //
    // Translate can only fail if the page tables changed underneath us;
    // the first pass already proved every page present.
    //
    (void)SipiTranslate (S, Linear, &Phys);
    for (Index = 0; Index < Chunk; Index++) {
      SipiWriteByte (Phys + Index, Buffer[Done + Index]);
    }
    Linear += Chunk;
    Done   += Chunk;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiReadLinearByte (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT8                 *Value
  )
{
  UINT64  Phys;
  if (EFI_ERROR (SipiTranslate (S, Linear, &Phys))) return EFI_DEVICE_ERROR;
  *Value = SipiReadByte (Phys);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiReadLinearWord (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT16                *Value
  )
{
  UINT8  Bytes[2];

  if (EFI_ERROR (SipiReadLinearBlock (S, Linear, Bytes, sizeof (Bytes)))) {
    return EFI_DEVICE_ERROR;
  }
  *Value = (UINT16)((UINT16)Bytes[0] | ((UINT16)Bytes[1] << 8));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiReadLinearDword (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT32                *Value
  )
{
  UINT8  Bytes[4];

  if (EFI_ERROR (SipiReadLinearBlock (S, Linear, Bytes, sizeof (Bytes)))) {
    return EFI_DEVICE_ERROR;
  }
  *Value = (UINT32)Bytes[0] |
           ((UINT32)Bytes[1] << 8) |
           ((UINT32)Bytes[2] << 16) |
           ((UINT32)Bytes[3] << 24);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiWriteLinearByte (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  IN  UINT8                  Value
  )
{
  UINT64  Phys;
  if (EFI_ERROR (SipiTranslate (S, Linear, &Phys))) return EFI_DEVICE_ERROR;
  SipiWriteByte (Phys, Value);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiWriteLinearWord (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  IN  UINT16                 Value
  )
{
  UINT8  Bytes[2];

  Bytes[0] = (UINT8)Value;
  Bytes[1] = (UINT8)(Value >> 8);
  return SipiWriteLinearBlock (S, Linear, Bytes, sizeof (Bytes));
}

STATIC
EFI_STATUS
SipiWriteLinearDword (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  IN  UINT32                 Value
  )
{
  UINT8  Bytes[4];

  Bytes[0] = (UINT8)Value;
  Bytes[1] = (UINT8)(Value >> 8);
  Bytes[2] = (UINT8)(Value >> 16);
  Bytes[3] = (UINT8)(Value >> 24);
  return SipiWriteLinearBlock (S, Linear, Bytes, sizeof (Bytes));
}

//
// Batch H (v0.25.10): byte-register access + Rm/Reg store helpers for
// the F6/F7 and FE/FF groups.  The ModR/M `Rm`/`Reg` field (0-7)
// selects AL/CL/DL/BL/AH/CH/DH/BH in 8-bit form.  We read/write the
// right byte from the 32-bit GPR: indices 0-3 are the low byte of
// EAX/ECX/EDX/EBX; 4-7 are the high byte (AH/CH/DH/BH = bits 15:8).
//
STATIC
UINT32 *
SipiRegPtr (
  SIPI_REAL_MODE_STATE  *S,
  UINT8                  Index
  );   // forward - full definition below

STATIC
UINT8
SipiReadByteViaReg (
  SIPI_REAL_MODE_STATE  *S,
  UINT8                  Index
  )
{
  UINT32  V = *SipiRegPtr (S, Index & 7);
  return (Index < 4) ? (UINT8)V : (UINT8)(V >> 8);
}

STATIC
VOID
SipiStoreRmOrReg (
  SIPI_REAL_MODE_STATE  *S,
  UINT8                  Mod,
  UINT8                  Rm,
  BOOLEAN                IsByte,
  BOOLEAN                OpSize32,
  UINT32                 Value,
  UINT32                 Addr
  )
{
  if (Mod == 3) {
    if (IsByte) {
      UINT32  *P = SipiRegPtr (S, Rm & 7);
      if (Rm < 4) {
        *P = (*P & ~0x000000FFu) | (UINT32)(UINT8)Value;
      } else {
        *P = (*P & ~0x0000FF00u) | ((UINT32)(UINT8)Value << 8);
      }
    } else {
      UINT32  *P = SipiRegPtr (S, Rm & 7);
      //
      // A 16-bit operand write must preserve bits 31:16 of the register;
      // only a 32-bit write replaces the whole register (and a 64-bit
      // write zero-extends).  Assigning (UINT16)Value to *P zeroed the
      // upper half, so `inc ax` on 0x11110000 produced 0x00000001.
      //
      if (OpSize32) {
        *P = Value;
      } else {
        *P = (*P & 0xFFFF0000u) | (UINT32)(UINT16)Value;
      }
    }
  } else {
    if (IsByte) {
      SipiWriteLinearByte (S, Addr, (UINT8)Value);
    } else if (OpSize32) {
      SipiWriteLinearDword (S, Addr, Value);
    } else {
      SipiWriteLinearWord (S, Addr, (UINT16)Value);
    }
  }
}

// (SipiLinear lives above the interpreter guard because
// SipiEmulateAndLaunch uses it on the VM86 launch path too.)

//
// Resolve a (segment, offset, access-size) triple to a linear address,
// applying the real-mode segment-base and bounds-checking the access
// against the segment limit (0xFFFF for every real-mode segment).  The
// real-mode segment limit is always 64 KiB, but the SIPI vector and its
// data live well inside that range - a trampoline that runs IP or a
// data pointer past 0xFFFF is malformed and must not dereference host
// memory past the SIPI page.  AccessSize is the number of bytes the
// caller will read/write starting at the returned address; the bounds
// check verifies all AccessSize bytes fit within [Offset, Limit].
// Returns EFI_SUCCESS and *Linear on success, or an error status.
//
STATIC
EFI_STATUS
SipiResolveLinear (
  IN  UINT16  Seg,
  IN  UINT32  Offset,
  IN  UINT32  AccessSize,
  OUT UINT32  *Linear
  )
{
  UINT32  SegLimit;
  UINT32  Base;

  //
  // Real-mode segment limit is 0xFFFF (64 KiB) for every segment; the
  // interpreter does not model variable-limit real-mode segments.  An
  // access that crosses the 64 KiB boundary is undefined on real
  // hardware and is rejected here rather than dereferenced.
  //
  SegLimit = 0xFFFFu;
  Base = ((UINT32)Seg << 4);

  //
  // Bounds-check: Offset + AccessSize must not wrap and must fit in
  // [0, SegLimit].  The check is written as "Offset > SegLimit ||
  // AccessSize - 1 > SegLimit - Offset" so it holds even when
  // AccessSize is 0 (the subtraction would underflow; guard that).
  //
  if (AccessSize == 0) {
    return EFI_INVALID_PARAMETER;
  }
  if (Offset > SegLimit || (AccessSize - 1u) > (SegLimit - Offset)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] SIPI: segment-limit violation seg=0x%04x off=0x%08x size=%u\n",
            Seg, Offset, AccessSize));
    return EFI_DEVICE_ERROR;
  }

  *Linear = Base + Offset;
  return EFI_SUCCESS;
}

//
// Resolve a STACK reference (SS:SP/SS:BP) to a LINEAR address.
//
// This used to translate the start address here and return the
// resulting physical address for the caller to dereference directly.
// That is only correct while the whole access stays inside one 4 KiB
// page: the next page has its own translation and is not physically
// contiguous with the first.  Nothing in the interpreter requires
// SP/BP to be aligned (a guest may `mov sp, 0x0FFF`), so a 2- or
// 4-byte stack access at the top of a page can straddle two frames.
//
// Callers therefore take the LINEAR address from here and perform the
// access through SipiReadLinear* / SipiWriteLinear*, which split at
// page boundaries and translate each page separately.  This also
// removes the old start-address-only SipiTranslate + host-map check
// from this helper; the linear helpers now do that per page.
//
// SipiResolveLinear still enforces the real-mode 64 KiB segment limit
// for the whole access, so an out-of-segment stack reference is
// rejected before any memory is touched.
//
STATIC
EFI_STATUS
SipiStackLinear (
  IN  UINT16   Seg,
  IN  UINT32   Offset,
  IN  UINT32   AccessSize,
  OUT UINT32  *Linear
  )
{
  if (EFI_ERROR (SipiResolveLinear (Seg, Offset, AccessSize, Linear))) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

//
// Translate a guest-linear address to a guest-physical address by
// walking the guest page tables, when CR0.PG is set.  Returns the
// physical address (which the host-side interpreter dereferences
// directly, since the firmware mapped the SIPI vector page and the
// trampoline's page tables into low host-physical memory).  Supports
// the three paging modes a real-mode SIPI trampoline can transition
// through:
//
//   * 32-bit paging (CR0.PG=1, CR4.PAE=0): 2-level, 4 KiB pages,
//     32-bit physical addresses.  SDM Vol. 3A -4.3.
//   * 32-bit PAE paging (CR0.PG=1, CR4.PAE=1, EFER.LME=0): 3-level,
//     4 KiB / 2 MB pages, up to 36-bit physical.  SDM -4.4.
//   * 4-level long-mode paging (CR0.PG=1, CR4.PAE=1, EFER.LME=1):
//     4-level, 4 KiB / 2 MB / 1 GB pages, up to 52-bit physical.
//     SDM -4.5.
//
// Any fault (not-present PDPTE/PDE/PTE, reserved-bit set, misaligned
// table base) returns EFI_DEVICE_ERROR so the interpreter halts rather
// than dereferencing garbage.  When CR0.PG is clear, the linear
// address is the physical address and is returned unchanged.
//
STATIC
EFI_STATUS
SipiTranslate (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT32                 Linear,
  OUT UINT64                *Physical
  )
{
  UINT64  Cr3;
  UINT64  Cr3Pae;
  UINT64  Pae;
  UINT64  Lme;

  //
  // Paging disabled: linear == physical.  This is the real-mode /
  // protected-mode-no-paging case the interpreter was already built
  // for; the translation is the identity.
  //
  if ((S->Cr0 & BIT31) == 0) {
    *Physical = (UINT64)Linear;
    return EFI_SUCCESS;
  }

  Cr3    = (UINT64)S->Cr3 & 0x000FFFFFFFFFF000ull;   // B2: full 51:12 mask
  //
  // V41/A: a legacy-PAE CR3 is 32 bits and names a 32-byte-aligned PDPT with
  // bits 31:5.  It is NOT page aligned (0x1020/0x17E0/0x1FE0 are legal), so
  // the page-frame mask above must not be used for this path.
  //
  Cr3Pae = (UINT64)((UINT32)S->Cr3 & 0xFFFFFFE0u);
  Pae = (UINT64)S->Cr4 & BIT5;                    // CR4.PAE
  Lme = (UINT64)S->Efer & BIT8;                   // EFER.LME

  if (Lme != 0) {
    //
    // 4-level long-mode paging (SDM -4.5).  The linear address is
    // canonical 64-bit; the SIPI interpreter only ever produces
    // 32-bit linear addresses (the trampoline runs in 32-bit
    // protected mode before EFER.LME enables long mode), so the high
    // 32 bits are sign-extended from bit 47.  We treat the low 48
    // bits as the walkable address.
    //
    //   PML4 [47:39] -> PDPTE [38:30] -> PDE [29:21] -> PTE [20:12]
    //   -> page offset [11:0]
    //
    // The SIPI interpreter produces 32-bit linear addresses (the
    // trampoline runs in 32-bit protected mode before EFER.LME enables
    // full 64-bit mode), so bits 47:32 are zero - the PML4 index is
    // always 0 and the PDPT index uses only bits 31:30.  Cast to
    // UINT64 before shifting so the shifts are well-defined.
    //
    UINT64  Lin64     = (UINT64)Linear;
    UINT64  Pml4Addr  = Cr3 & 0x000FFFFFFFFFF000ull;   // B1/B2: full 51:12 mask
    UINT64  Pml4eAddr = Pml4Addr + ((Lin64 >> 39) & 0x1FFu) * 8;
    UINT64  Pml4e     = ((UINT64)SipiReadDword (Pml4eAddr + 4) << 32) |
                        (UINT64)SipiReadDword (Pml4eAddr);
    UINT64  PdptAddr  = Pml4e & 0x000FFFFFFFFFF000ull;
    UINT64  PdpteAddr = PdptAddr + ((Lin64 >> 30) & 0x1FFu) * 8;
    UINT64  Pdpte     = ((UINT64)SipiReadDword (PdpteAddr + 4) << 32) |
                        (UINT64)SipiReadDword (PdpteAddr);
    UINT64  PdeAddr;
    UINT64  Pde;
    UINT64  PteAddr;
    UINT64  Pte;

    if ((Pml4e & BIT0) == 0) return EFI_DEVICE_ERROR;  // not present
    if ((Pdpte & BIT0) == 0) return EFI_DEVICE_ERROR;
    if ((Pdpte & BIT7) != 0) {
      // 1 GB page: physical = PDPTE.frame[51:30] | Linear[29:0]
      *Physical = (Pdpte & 0x000FFFFFC0000000ull) | ((UINT64)Linear & 0x3FFFFFFFu);
      return EFI_SUCCESS;
    }
    PdeAddr = (Pdpte & 0x000FFFFFFFFFF000ull) + ((Lin64 >> 21) & 0x1FFu) * 8;
    Pde     = ((UINT64)SipiReadDword (PdeAddr + 4) << 32) |
              (UINT64)SipiReadDword (PdeAddr);
    if ((Pde & BIT0) == 0) return EFI_DEVICE_ERROR;
    if ((Pde & BIT7) != 0) {
      // 2 MB page: physical = PDE.frame[51:21] | Linear[20:0]
      *Physical = (Pde & 0x000FFFFFFFE00000ull) | ((UINT64)Linear & 0x001FFFFFu);
      return EFI_SUCCESS;
    }
    PteAddr = (Pde & 0x000FFFFFFFFFF000ull) + ((Lin64 >> 12) & 0x1FFu) * 8;
    Pte     = ((UINT64)SipiReadDword (PteAddr + 4) << 32) |
              (UINT64)SipiReadDword (PteAddr);
    if ((Pte & BIT0) == 0) return EFI_DEVICE_ERROR;
    // 4 KB page: physical = PTE.frame[51:12] | Linear[11:0]
    *Physical = (Pte & 0x000FFFFFFFFFF000ull) | ((UINT64)Linear & 0x00000FFFu);
    return EFI_SUCCESS;
  }

  if (Pae != 0) {
    //
    // 32-bit PAE paging (SDM -4.4).  CR3 points at a 32-byte PDPT
    // (4 entries - 8 bytes); Linear[31:30] selects a PDPTE, which
    // points at a page directory; Linear[29:21] selects a PDE, which
    // may be a 2 MB large page or points at a PT; Linear[20:12]
    // selects the PTE for a 4 KB page.
    //
    UINT64  PdptAddr  = Cr3Pae;
    UINT64  PdpteAddr = PdptAddr + ((UINT64)(Linear >> 30) & 0x3u) * 8;
    UINT64  Pdpte     = ((UINT64)SipiReadDword (PdpteAddr + 4) << 32) |
                        (UINT64)SipiReadDword (PdpteAddr);
    UINT64  PdeAddr;
    UINT64  Pde;
    UINT64  PteAddr;
    UINT64  Pte;

    if ((Pdpte & BIT0) == 0) return EFI_DEVICE_ERROR;
    PdeAddr = (Pdpte & 0x000FFFFFFFFFF000ull) + ((UINT64)(Linear >> 21) & 0x1FFu) * 8;
    Pde     = ((UINT64)SipiReadDword (PdeAddr + 4) << 32) |
              (UINT64)SipiReadDword (PdeAddr);
    if ((Pde & BIT0) == 0) return EFI_DEVICE_ERROR;
    if ((Pde & BIT7) != 0) {
      // 2 MB large page
      *Physical = (Pde & 0x000FFFFFFFE00000ull) | ((UINT64)Linear & 0x001FFFFFu);
      return EFI_SUCCESS;
    }
    PteAddr = (Pde & 0x000FFFFFFFFFF000ull) + ((UINT64)(Linear >> 12) & 0x1FFu) * 8;
    Pte     = ((UINT64)SipiReadDword (PteAddr + 4) << 32) |
              (UINT64)SipiReadDword (PteAddr);
    if ((Pte & BIT0) == 0) return EFI_DEVICE_ERROR;
    *Physical = (Pte & 0x000FFFFFFFFFF000ull) | ((UINT64)Linear & 0x00000FFFu);
    return EFI_SUCCESS;
  }

  //
  // 32-bit paging (SDM -4.3).  CR3 points at a page directory (1024
  // entries - 4 bytes); Linear[31:22] selects a PDE, which may be a
  // 4 MB large page or points at a PT; Linear[21:12] selects the PTE
  // for a 4 KB page.
  //
  {
    UINT64  PdeAddr = Cr3 + ((UINT64)(Linear >> 22) & 0x3FFu) * 4;
    UINT32  Pde     = SipiReadDword (PdeAddr);
    UINT64  PteAddr;
    UINT32  Pte;

    if ((Pde & BIT0) == 0) return EFI_DEVICE_ERROR;
    if ((Pde & BIT7) != 0) {
      // 4 MB large page (PS=1).  Supported on PSE-capable CPUs only;
      // the SIPI trampoline's page tables are usually 4 KB, but we
      // honour the large-page form if the trampoline uses it.
      *Physical = (UINT64)(Pde & 0xFFC00000u) | ((UINT64)Linear & 0x003FFFFFu);
      return EFI_SUCCESS;
    }
    PteAddr = (UINT64)(Pde & 0xFFFFF000u) + ((UINT64)(Linear >> 12) & 0x3FFu) * 4;
    Pte     = SipiReadDword (PteAddr);
    if ((Pte & BIT0) == 0) return EFI_DEVICE_ERROR;
    *Physical = (UINT64)(Pte & 0xFFFFF000u) | ((UINT64)Linear & 0x00000FFFu);
    return EFI_SUCCESS;
  }
}

//
// Read / write a 32-bit GPR by index (0=EAX, 1=ECX, 2=EDX, 3=EBX,
// 4=ESP, 5=EBP, 6=ESI, 7=EDI).  Matches the standard x86 ModR/M.rm
// encoding.  We carry the full 32-bit registers so the 0x66 operand-
// size prefix can be emulated; 16-bit-only accessors take the low
// 16 bits as needed.
//
STATIC
UINT32 *
SipiRegPtr (
  SIPI_REAL_MODE_STATE  *S,
  UINT8                  Index
  )
{
  switch (Index & 7) {
    case 0: return &S->Eax;
    case 1: return &S->Ecx;
    case 2: return &S->Edx;
    case 3: return &S->Ebx;
    case 4: return &S->Esp;
    case 5: return &S->Ebp;
    case 6: return &S->Esi;
    case 7: return &S->Edi;
  }
  return &S->Eax;
}

//
// The 16-bit ModR/M memory-operand decoding table (SDM Vol. 2,
// Table 2-1).  For mod=00, 01, 10 the rm field selects one of:
//
//   0: [BX+SI]   1: [BX+DI]   2: [BP+SI]   3: [BP+DI]
//   4: [SI]      5: [DI]      6: [BP]      7: [BX]
//
// (mod=00, rm=110 is a direct 16-bit displacement, NOT [BP].)
//
// When AddrSize32 is set (the 0x67 prefix is active) the 32-bit ModR/M
// table (SDM Vol. 2 Table 2-2) is used instead:
//
//   0: [EAX]   1: [ECX]   2: [EDX]   3: [EBX]
//   4: [SIB]   5: [disp32] (mod=00) or [EBP+disp32] (mod=01/10)
//   6: [ESI]   7: [EDI]
//
// The function returns the *segment offset* (NOT the linear address);
// the caller adds the segment base via SipiResolveLinear.  UseSs is
// set TRUE when the addressing form is [BP]/[EBP]-based (default
// segment SS); otherwise it is left FALSE (default segment DS).
//
STATIC
UINT32
SipiModRmAddr (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT8                  Mod,
  IN  UINT8                  Rm,
  IN  BOOLEAN                AddrSize32,
  IN  CONST UINT8            *Stream,
  OUT UINT8                  *Consumed,
  OUT BOOLEAN                *UseSs
  )
{
  UINT32  Base;
  UINT16  Disp = 0;

  *Consumed = 0;
  *UseSs = FALSE;

  if (AddrSize32) {
    //
    // 32-bit ModR/M (0x67 prefix).  mod=00 rm=101 is a direct disp32
    // (no base register); mod=01/10 rm=101 is [EBP+disp].  rm=100 would
    // be a SIB byte, which the interpreter does not model - the caller
    // sees a 0 from the Base switch and bounds-check fails closed.
    //
    if (Rm == 4) {
      //
      // SIB form: not modelled.  Return an offset that will fail the
      // subsequent segment-limit bounds check (the caller's
      // SipiResolveLinear rejects Offset > 0xFFFF).
      //
      *UseSs = FALSE;
      return 0xFFFFFFFFu;
    }
    switch (Rm) {
      case 0: Base = S->Eax; break;
      case 1: Base = S->Ecx; break;
      case 2: Base = S->Edx; break;
      case 3: Base = S->Ebx; break;
      case 5: Base = S->Ebp; *UseSs = (Mod != 0); break;
      case 6: Base = S->Esi; break;
      case 7: Base = S->Edi; break;
      default: Base = 0; break;
    }
    if (Mod == 0) {
      if (Rm == 5) {
        // mod=00 rm=101 -> disp32 absolute (no base reg, default DS)
        Base = (UINT32)Stream[0] | ((UINT32)Stream[1] << 8) |
               ((UINT32)Stream[2] << 16) | ((UINT32)Stream[3] << 24);
        *Consumed = 4;
        *UseSs = FALSE;
      } else {
        *Consumed = 0;
      }
    } else if (Mod == 1) {
      INT8 Disp8 = (INT8)Stream[0];
      Base += (UINT32)(INT32)Disp8;
      *Consumed = 1;
    } else {  // Mod == 2
      INT32 Disp32 = (INT32)((UINT32)Stream[0] | ((UINT32)Stream[1] << 8) |
                             ((UINT32)Stream[2] << 16) | ((UINT32)Stream[3] << 24));
      Base += (UINT32)Disp32;
      *Consumed = 4;
    }
    return Base;
  }

  //
  // 16-bit ModR/M (default, no 0x67 prefix).
  //
  // Special case: mod=00, rm=110 -> direct 16-bit address.
  //
  if (Mod == 0 && Rm == 6) {
    Disp = (UINT16)((Stream[0])) | ((UINT16)Stream[1] << 8);
    *Consumed = 2;
    *UseSs = FALSE;  // direct address, default DS
    return (UINT32)Disp;
  }

  switch (Rm) {
    case 0: Base = S->Ebx + S->Esi; break;
    case 1: Base = S->Ebx + S->Edi; break;
    case 2: Base = S->Ebp + S->Esi; *UseSs = TRUE; break;
    case 3: Base = S->Ebp + S->Edi; *UseSs = TRUE; break;
    case 4: Base = S->Esi; break;
    case 5: Base = S->Edi; break;
    case 6: Base = S->Ebp; *UseSs = TRUE; break;
    case 7: Base = S->Ebx; break;
    default: Base = 0; break;
  }

  if (Mod == 1) {
    Disp = (UINT16)(INT16)(INT8)Stream[0];
    *Consumed = 1;
  } else if (Mod == 2) {
    Disp = (UINT16)((UINT16)Stream[0] | ((UINT16)Stream[1] << 8));
    *Consumed = 2;
  }

  //
  // For [BP]-based addressing the default segment is SS (signalled via
  // *UseSs); the caller applies the appropriate segment base through
  // SipiResolveLinear.
  //
  return Base + (UINT32)Disp;
}

//
// Convenience wrapper: decode a ModR/M memory operand, pick the default
// segment (SS for [BP]/[EBP]-based forms when UseSs is set, DS
// otherwise), and bounds-check the (offset + AccessSize) against the
// 64 KiB real-mode segment limit.  Returns the linear address or
// EFI_DEVICE_ERROR on a segment-limit violation; the caller treats any
// error as a halt.
//
// This consolidates the segment-base + bounds-check pattern that every
// regular ModR/M memory access in the interpreter must follow, so the
// real-mode segment limits are enforced uniformly.
//
STATIC
EFI_STATUS
SipiMemAddr (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT8                  Mod,
  IN  UINT8                  Rm,
  IN  BOOLEAN                AddrSize32,
  IN  CONST UINT8            *Stream,
  OUT UINT8                  *Consumed,
  IN  UINT32                 AccessSize,
  OUT UINT32                *Linear
  )
{
  BOOLEAN  UseSs;
  UINT32   Offset;
  UINT16   Seg;

  Offset = SipiModRmAddr (S, Mod, Rm, AddrSize32, Stream, Consumed, &UseSs);

  //
  // H5 (v0.25.9): a segment-override prefix takes priority over the
  // default segment.  If no override is in effect, fall back to the
  // ModR/M-default rule (SS for [BP]/[EBP]-based forms when UseSs is
  // set, DS otherwise).
  //
  if (S->SegOverride != 0) {
    Seg = S->SegOverride;
  } else {
    Seg = UseSs ? S->Ss : S->Ds;
  }
  return SipiResolveLinear (Seg, Offset, AccessSize, Linear);
}

//
// ALU primitive - applies one of the 8 standard operations (ADD/OR/ADC/
// SBB/AND/SUB/XOR/CMP) to the 32-bit operands, sets the simple FLAGS
// (ZF, SF) the trampoline might read, and returns the result.  CF/OF/
// AF/PF are NOT modelled precisely - the AP trampoline does not branch
// on them after these instructions.  CMP discards its result (the
// caller checks AluOp==7 and skips the writeback).
//
// We model ADC/SBB as ADD/SUB-without-cry (no CF input) because the
// trampoline never chains them; the FLAGS result is still ZF/SF of the
// logical operation.
//
//
// Compute the six arithmetic flags for one ALU result.  Bits selects the
// operand width (8, 16 or 32), so the same helper serves all three
// variants.  AF is left untouched for the logical operations (undefined
// there); CF/OF are cleared for them.
//
STATIC
VOID
SipiSetAluFlags (
  IN  UINT8   Op,
  IN  UINT64  A,
  IN  UINT64  B,
  IN  UINT64  R,
  IN  UINT32  CfIn,
  IN  UINTN   Bits,
  OUT UINT16  *Flags
  )
{
  UINT64  Mask = (Bits >= 64) ? ~0ull : ((1ull << Bits) - 1ull);
  UINT64  Sign = 1ull << (Bits - 1);
  UINT32  CF = 0;
  UINT32  OF = 0;
  UINT8   P;

  A &= Mask;
  B &= Mask;
  R &= Mask;

  *Flags &= (UINT16)~(FLG_CF | FLG_PF | FLG_AF | FLG_ZF | FLG_SF | FLG_OF);
  switch (Op) {
    case 0:   // ADD
      CF = (UINT32)(((A + B) & ~Mask) != 0);
      OF = (UINT32)(((~((A ^ B)) & (A ^ R)) & Sign) != 0);
      *Flags |= (UINT16)((((A ^ B ^ R) & 0x10u) != 0) ? FLG_AF : 0);
      break;
    case 2:   // ADC
      CF = (UINT32)(((A + B + CfIn) & ~Mask) != 0);
      OF = (UINT32)(((~((A ^ B)) & (A ^ R)) & Sign) != 0);
      *Flags |= (UINT16)((((A ^ B ^ R) & 0x10u) != 0) ? FLG_AF : 0);
      break;
    case 3:   // SBB
      CF = (UINT32)(A < (B + CfIn));
      OF = (UINT32)((((A ^ B) & (A ^ R)) & Sign) != 0);
      *Flags |= (UINT16)((((A ^ B ^ R) & 0x10u) != 0) ? FLG_AF : 0);
      break;
    case 5:   // SUB
    case 7:   // CMP
      CF = (UINT32)(A < B);
      OF = (UINT32)((((A ^ B) & (A ^ R)) & Sign) != 0);
      *Flags |= (UINT16)((((A ^ B ^ R) & 0x10u) != 0) ? FLG_AF : 0);
      break;
    default:  // OR / AND / XOR: CF = OF = 0, AF undefined
      CF = 0;
      OF = 0;
      break;
  }
  if (R == 0) {
    *Flags |= FLG_ZF;
  }
  if ((R & Sign) != 0) {
    *Flags |= FLG_SF;
  }
  if (CF != 0) {
    *Flags |= FLG_CF;
  }
  if (OF != 0) {
    *Flags |= FLG_OF;
  }
  P = (UINT8)R;
  P ^= (UINT8)(P >> 4);
  P ^= (UINT8)(P >> 2);
  P ^= (UINT8)(P >> 1);
  if ((P & 1) == 0) {
    *Flags |= FLG_PF;
  }
}

STATIC
UINT32
SipiAlu (
  IN  UINT8    Op,
  IN  UINT32   A,
  IN  UINT32   B,
  OUT UINT16   *Flags,
  IN  BOOLEAN  SetFlags
  )
{
  UINT32  R = 0;
  UINT32  CfIn = (*Flags & FLG_CF) ? 1u : 0u;

  switch (Op) {
    case 0: R = A + B; break;                       // ADD
    case 1: R = A | B; break;                       // OR
    case 2: R = A + B + CfIn; break;                // ADC
    case 3: R = A - B - CfIn; break;                // SBB
    case 4: R = A & B; break;                       // AND
    case 5: R = A - B; break;                       // SUB
    case 6: R = A ^ B; break;                       // XOR
    case 7: R = A - B; break;                       // CMP (result discarded)
  }
  if (SetFlags) {
    SipiSetAluFlags (Op, A, B, R, CfIn, 32, Flags);
  }
  return R;
}

//
// 16- and 8-bit ALU variants - same operation set, narrower operands.
//
STATIC
UINT16
SipiAlu16 (
  IN  UINT8   Op,
  IN  UINT16  A,
  IN  UINT16  B,
  OUT UINT16  *Flags
  )
{
  UINT16  R = 0;
  UINT32  CfIn = (*Flags & FLG_CF) ? 1u : 0u;

  switch (Op) {
    case 0:         R = (UINT16)(A + B); break;
    case 2:         R = (UINT16)(A + B + CfIn); break;
    case 1:         R = (UINT16)(A | B); break;
    case 3:         R = (UINT16)(A - B - CfIn); break;
    case 5: case 7: R = (UINT16)(A - B); break;
    case 4:         R = (UINT16)(A & B); break;
    case 6:         R = (UINT16)(A ^ B); break;
  }
  SipiSetAluFlags (Op, A, B, R, CfIn, 16, Flags);
  return R;
}

STATIC
UINT8
SipiAlu8 (
  IN  UINT8   Op,
  IN  UINT8   A,
  IN  UINT8   B,
  OUT UINT16  *Flags
  )
{
  UINT8   R = 0;
  UINT32  CfIn = (*Flags & FLG_CF) ? 1u : 0u;

  switch (Op) {
    case 0:         R = (UINT8)(A + B); break;
    case 2:         R = (UINT8)(A + B + CfIn); break;
    case 1:         R = (UINT8)(A | B); break;
    case 3:         R = (UINT8)(A - B - CfIn); break;
    case 5: case 7: R = (UINT8)(A - B); break;
    case 4:         R = (UINT8)(A & B); break;
    case 6:         R = (UINT8)(A ^ B); break;
  }
  SipiSetAluFlags (Op, A, B, R, CfIn, 8, Flags);
  return R;
}

//
// The interpreter itself.  Returns EFI_SUCCESS only after a far
// control transfer with CR0.PE=1 within SIPI_MAX_INSN instructions; the
// caller then loads the protected-mode state into the VMCS and
// VMX-launches.  Returns EFI_DEVICE_ERROR on an unhandled opcode or
// emulator-detected fault.
//
//
// Perform one shift/rotate and update CF/OF/ZF/SF/PF per the SDM.
//
//   Op    0 ROL, 1 ROR, 4/6 SHL/SAL, 5 SHR, 7 SAR  (RCL/RCR not modelled)
//   Bits  8, 16 or 32
//
// The count is masked to 5 bits and then taken modulo the operand size, which
// is what the hardware does for 8- and 16-bit operands.  A count of zero
// changes neither the value nor the flags.  CF is the last bit shifted out,
// OF is only defined for a count of 1, the rotates leave ZF/SF/PF untouched,
// and AF is undefined for every form.
//
STATIC
UINT32
SipiShiftValue (
  IN  UINT8   Op,
  IN  UINT32  V,
  IN  UINT8   Count8,
  IN  UINTN   Bits,
  OUT UINT16  *Flags
  )
{
  UINT32  Mask = (Bits >= 32) ? 0xFFFFFFFFu : ((1u << Bits) - 1u);
  UINT32  Sign = (Bits >= 32) ? 0x80000000u : (1u << (Bits - 1));
  UINT8   n    = (UINT8)(Count8 & (UINT8)(Bits - 1));
  UINT32  R    = V & Mask;
  UINT32  CF   = 0;
  UINT32  OF   = 0;
  UINT8   P;

  if (Count8 == 0) {
    return R;
  }
  switch (Op) {
    case 4: case 6:                       /* SHL / SAL */
      if (n == 0) { return R; }
      CF = (UINT32)(((R >> (Bits - n)) & 1) != 0);
      R  = (UINT32)((R << n) & Mask);
      if (Count8 == 1) OF = (UINT32)(((R & Sign) != 0) != (CF != 0));
      break;
    case 5:                               /* SHR */
      if (n == 0) { return R; }
      CF = (UINT32)(((R >> (n - 1)) & 1) != 0);
      R  = (R >> n) & Mask;
      if (Count8 == 1) OF = (UINT32)((V & Sign) != 0);
      break;
    case 7:                               /* SAR */
      if (n == 0) { return R; }
      CF = (UINT32)(((R >> (n - 1)) & 1) != 0);
      R  = (UINT32)(((INT32)(R | ~Mask)) >> n) & Mask;
      if (Count8 == 1) OF = 0;
      break;
    case 0:                               /* ROL */
      if (n == 0) {
        CF = (UINT32)(R & 1);
      } else {
        R  = (UINT32)(((R << n) | (R >> (Bits - n))) & Mask);
        CF = (UINT32)(R & 1);
      }
      if (Count8 == 1) OF = (UINT32)(((R & Sign) != 0) != (CF != 0));
      break;
    case 1:                               /* ROR */
      if (n == 0) {
        CF = (UINT32)((R & Sign) != 0);
      } else {
        R  = (UINT32)(((R >> n) | (R << (Bits - n))) & Mask);
        CF = (UINT32)((R & Sign) != 0);
      }
      if (Count8 == 1) OF = (UINT32)(((R & Sign) != 0) != (((R << 1) & Sign) != 0));
      break;
    default:
      return R;                           /* RCL/RCR not modelled */
  }
  *Flags &= (UINT16)~(FLG_CF | FLG_OF);
  if (CF) { *Flags |= FLG_CF; }
  if (OF) { *Flags |= FLG_OF; }
  if (Op != 0 && Op != 1) {               /* ZF/SF/PF defined for shifts only */
    *Flags &= (UINT16)~(FLG_ZF | FLG_SF | FLG_PF);
    if (R == 0)       { *Flags |= FLG_ZF; }
    if ((R & Sign) != 0) { *Flags |= FLG_SF; }
    P = (UINT8)R;
    P ^= (UINT8)(P >> 4);
    P ^= (UINT8)(P >> 2);
    P ^= (UINT8)(P >> 1);
    if ((P & 1) == 0) { *Flags |= FLG_PF; }
  }
  return R;
}

//
// Read-modify-write one shift/rotate on a register or memory operand.
// Sz is 1, 2 or 4 bytes; Reg selects the operation (group 2 encoding).
//
STATIC
EFI_STATUS
SipiShiftRm (
  IN OUT SIPI_REAL_MODE_STATE  *S,
  IN     BOOLEAN                IsMem,
  IN     UINT8                  Rm,
  IN     UINT8                  Reg,
  IN     UINT32                 Addr,
  IN     UINTN                  Sz,
  IN     UINT8                  Count
  )
{
  if (!IsMem) {
    UINT32 *R = SipiRegPtr (S, Rm);
    UINT32  Wide = *R;
    if (Sz == 4) {
      *R = SipiShiftValue (Reg, Wide, Count, 32, &S->Flags);
    } else if (Sz == 2) {
      *R = (Wide & 0xFFFF0000u) |
           (UINT32)(UINT16)SipiShiftValue (Reg, (UINT16)Wide, Count, 16, &S->Flags);
    } else {
      *R = (Wide & 0xFFFFFF00u) |
           (UINT32)(UINT8)SipiShiftValue (Reg, (UINT8)Wide, Count, 8, &S->Flags);
    }
    return EFI_SUCCESS;
  }
  if (Sz == 4) {
    UINT32 V;
    if (EFI_ERROR (SipiReadLinearDword (S, Addr, &V))) return EFI_DEVICE_ERROR;
    V = SipiShiftValue (Reg, V, Count, 32, &S->Flags);
    return SipiWriteLinearDword (S, Addr, V);
  }
  if (Sz == 2) {
    UINT16 V;
    if (EFI_ERROR (SipiReadLinearWord (S, Addr, &V))) return EFI_DEVICE_ERROR;
    V = (UINT16)SipiShiftValue (Reg, (UINT32)V, Count, 16, &S->Flags);
    return SipiWriteLinearWord (S, Addr, V);
  }
  {
    UINT8 V;
    if (EFI_ERROR (SipiReadLinearByte (S, Addr, &V))) return EFI_DEVICE_ERROR;
    V = (UINT8)SipiShiftValue (Reg, (UINT32)V, Count, 8, &S->Flags);
    return SipiWriteLinearByte (S, Addr, V);
  }
}

STATIC
EFI_STATUS
SipiRun (
  IN OUT SIPI_REAL_MODE_STATE  *S
  )
{
  UINTN  Count;

  for (Count = 0; Count < SIPI_MAX_INSN; Count++) {
    UINT32  Pc;
    UINT8   Fetch[16];
    UINT8   *B;
    UINT8   *OpB;          // points at the opcode byte (after prefixes)
    UINTN   PfxLen;        // number of prefix bytes consumed
    BOOLEAN OpSize32;      // 0x66 operand-size prefix seen
    BOOLEAN AddrSize32;    // 0x67 address-size prefix seen
    BOOLEAN RepPrefix;      // F2/F3 present (string ops)
    BOOLEAN Repne;          // F2 (REPNE) rather than F3 (REPE)
    UINT8   Op;
    UINT8   Next;
    UINT8   ModRm;
    UINT8   Mod;
    UINT8   Reg;
    UINT8   Rm;
    UINT8   Consumed;
    UINT32  Addr;
    UINT16  T16;
    UINT32  T32;

    //
    // Consume legacy prefixes.  The Windows/ReactOS AP trampoline's
    // real-mode portion uses 0x66 (operand-size) on 9 of 13 instructions;
    // 0x67 (address-size) is not currently used by that witness but we
    // accept it for forward-compatibility.  Segment-override (2E/36/3E/
    // 26/64/65), LOCK (F0), and REP (F2/F3) prefixes are not used by the
    // trampoline and are rejected.
    //
    OpSize32  = FALSE;
    AddrSize32 = FALSE;
    RepPrefix = FALSE;
    Repne     = FALSE;
    PfxLen    = 0;
    //
    // Bounds-check the instruction fetch against the real-mode CS
    // segment limit (0xFFFF).  The longest instruction we decode is
    // 7 bytes (66 EA off32 sel16) plus up to 4 legacy prefixes; a
    // 16-byte fetch window covers every supported opcode with margin.
    // A trampoline that runs IP past 0xFFFF is malformed and must not
    // dereference host memory past the SIPI vector page.
    //
    // The fetch window may cross a 4 KiB page boundary (nothing keeps
    // CS:IP aligned), so it cannot be translated once and read
    // contiguously: SipiReadLinearBlock splits it at the boundary and
    // translates each page separately.  A page-table walk failure or an
    // unsafe host address in either page aborts the interpreter.
    //
    if (EFI_ERROR (SipiResolveLinear (S->Cs, S->Eip, 16, &Pc))) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] SIPI: CS:IP fetch out of bounds at %04x:%08x\n",
              S->Cs, S->Eip));
      return EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR (SipiReadLinearBlock (S, Pc, Fetch, sizeof (Fetch)))) {
      DEBUG ((DEBUG_WARN,
              "[Sse42Hv] SIPI: CS:IP fetch failed at %04x:%08x (linear 0x%08x)\n",
              S->Cs, S->Eip, Pc));
      return EFI_DEVICE_ERROR;
    }
    B = Fetch;
    S->SegOverride = 0;   // H5 (v0.25.9): reset per-instruction
    while (PfxLen < 4) {
      UINT8  Pb = B[PfxLen];
      if (Pb == 0x66) { OpSize32 = TRUE;  PfxLen++; continue; }
      if (Pb == 0x67) { AddrSize32 = TRUE; PfxLen++; continue; }
      //
      // H5 (v0.25.9): segment-override prefixes.  Record the override
      // segment selector in S->SegOverride; SipiMemAddr consults it to
      // pick the segment base for the memory operand.  A segment
      // override takes priority over the default (SS for [BP] forms,
      // DS otherwise).
      //
      if (Pb == 0xF3) { RepPrefix = TRUE; Repne = FALSE; PfxLen++; continue; }
      if (Pb == 0xF2) { RepPrefix = TRUE; Repne = TRUE;  PfxLen++; continue; }
      if (Pb == 0x2E) { S->SegOverride = S->Cs; PfxLen++; continue; }
      if (Pb == 0x36) { S->SegOverride = S->Ss; PfxLen++; continue; }
      if (Pb == 0x3E) { S->SegOverride = S->Ds; PfxLen++; continue; }
      if (Pb == 0x26) { S->SegOverride = S->Es; PfxLen++; continue; }
      if (Pb == 0x64) { S->SegOverride = S->Fs; PfxLen++; continue; }
      if (Pb == 0x65) { S->SegOverride = S->Gs; PfxLen++; continue; }
      break;
    }
    OpB = B + PfxLen;
    Op  = OpB[0];

    //
    // Dispatch on the opcode byte (after prefixes).  We cover the
    // subset that real-mode AP wakeup trampolines use; anything else
    // returns EFI_DEVICE_ERROR so the caller can halt with a
    // diagnostic.  Where the 0x66 prefix selects a 32-bit operand
    // form, the handler branches on OpSize32.
    //
    //
    // Dispatch on the opcode byte (after prefixes).  We cover the
    // subset that real-mode AP wakeup trampolines use; anything else
    // returns EFI_DEVICE_ERROR so the caller can halt with a
    // diagnostic.  Where the 0x66 prefix selects a 32-bit operand
    // form, the handler branches on OpSize32; the 0x67 prefix selects
    // the 32-bit ModR/M decode path (SipiModRmAddr / SipiMemAddr).
    //
    switch (Op) {
      //
      // 0x88 /r  mov r/m8, r8   (no 0x66 effect - always 8-bit)
      // 0x89 /r  mov r/m, r     (16-bit by default, 32-bit with 0x66)
      // 0x8A /r  mov r8, r/m8
      // 0x8B /r  mov r, r/m
      //
      case 0x88:
      case 0x89:
      case 0x8A:
      case 0x8B: {
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          //
          // Register-to-register form.
          //
          UINT32 *Src = SipiRegPtr (S, Reg);
          UINT32 *Dst = SipiRegPtr (S, Rm);
          if (Op == 0x88) {
            *(UINT8 *)Dst = (UINT8)*Src;
          } else if (Op == 0x89) {
            if (OpSize32) { *Dst = *Src; }
            else          { *(UINT16 *)Dst = (UINT16)*Src; }
          } else if (Op == 0x8A) {
            *(UINT8 *)Src = (UINT8)*Dst;
          } else { // 0x8B
            if (OpSize32) { *Src = *Dst; }
            else          { *(UINT16 *)Src = (UINT16)*Dst; }
          }
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          UINT32  AccessSize;
          if (Op == 0x88 || Op == 0x8A) {
            AccessSize = 1;
          } else if (OpSize32) {
            AccessSize = 4;
          } else {
            AccessSize = 2;
          }
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, AccessSize, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (Op == 0x88) {
            if (EFI_ERROR (SipiWriteLinearByte (S, Addr, (UINT8)*SipiRegPtr (S, Reg)))) return EFI_DEVICE_ERROR;
          } else if (Op == 0x89) {
            if (OpSize32) { if (EFI_ERROR (SipiWriteLinearDword (S, Addr, *SipiRegPtr (S, Reg)))) return EFI_DEVICE_ERROR; }
            else          { if (EFI_ERROR (SipiWriteLinearWord  (S, Addr, (UINT16)*SipiRegPtr (S, Reg)))) return EFI_DEVICE_ERROR; }
          } else if (Op == 0x8A) {
            UINT8 B8;
            if (EFI_ERROR (SipiReadLinearByte (S, Addr, &B8))) return EFI_DEVICE_ERROR;
            *SipiRegPtr (S, Reg) = (*SipiRegPtr (S, Reg) & 0xFFFFFF00) | B8;
          } else { // 0x8B
            if (OpSize32) {
              UINT32 D32;
              if (EFI_ERROR (SipiReadLinearDword (S, Addr, &D32))) return EFI_DEVICE_ERROR;
              *SipiRegPtr (S, Reg) = D32;
            } else {
              UINT16 W16;
              UINT32 *Dst;
              if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W16))) return EFI_DEVICE_ERROR;
              /* 16-bit load into a register: preserve bits 31:16. */
              Dst  = SipiRegPtr (S, Reg);
              *Dst = (*Dst & 0xFFFF0000u) | (UINT32)W16;
            }
          }
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        break;
      }

      //
      // 0xB8..0xBF  mov r, imm   (16-bit by default, 32-bit with 0x66).
      // The trampoline's "mov eax, imm32" form (0x66 B8 imm32) reads
      // the page-table root etc.  Imm32 follows the opcode byte.
      //
      case 0xB8: case 0xB9: case 0xBA: case 0xBB:
      case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
        UINT8  Index = Op - 0xB8;
        if (OpSize32) {
          T32 = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          *SipiRegPtr (S, Index) = T32;
          S->Eip += (UINT32)(5 + PfxLen);
        } else {
          UINT32 *R16 = SipiRegPtr (S, Index);
          T16 = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          //
          // A 16-bit operand write must preserve bits 31:16 of the
          // register (only a 32-bit write zero-extends into the upper
          // half).  Assigning the full register zeroed them, so a
          // subsequent 32-bit use of the register saw a truncated value.
          //
          *R16 = (*R16 & 0xFFFF0000u) | T16;
          S->Eip += (UINT32)(3 + PfxLen);
        }
        break;
      }

      //
      // 0xB0..0xB7  mov r8, imm8   (0x66 has no effect on the 8-bit form)
      //
      case 0xB0: case 0xB1: case 0xB2: case 0xB3:
      case 0xB4: case 0xB5: case 0xB6: case 0xB7: {
        UINT8   Index = Op - 0xB0;
        UINT32 *R     = SipiRegPtr (S, Index);
        *R = (*R & 0xFFFFFF00) | (UINT8)OpB[1];
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }

      //
      // 0xA0/0xA1/0xA2/0xA3  mov AL/eAX/eAX/eAX, moffs (and the store
      // forms).  moffs is a direct memory offset whose width follows the
      // ADDRESS size, not the operand size: 16-bit by default, 32-bit with
      // the 0x67 prefix.  The 0x66 prefix changes only the register width
      // (A0/A2 are always 8-bit; A1/A3 are 16- or 32-bit).  Sizing the
      // offset from 0x66 consumed two bytes too many and left the
      // interpreter decoding from the middle of the instruction.
      //
      case 0xA0:
      case 0xA1:
      case 0xA2:
      case 0xA3: {
        UINT32  Moffs;
        UINTN   ImmLen;
        if (AddrSize32) {
          Moffs = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                  ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          ImmLen = 4;
        } else {
          Moffs = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          ImmLen = 2;
        }
        //
        // In real mode the moffs address is DS:off (we use the flat
        // physical DS<<4 + off).  moffs8 uses AL; moffs16/32 uses eAX.
        // When paging is enabled the linear DS:off is translated by
        // SipiRead/WriteLinear*.
        //
        Moffs = ((UINT32)S->Ds << 4) + Moffs;
        if (Op == 0xA0) {
          UINT8 B8;
          if (EFI_ERROR (SipiReadLinearByte (S, Moffs, &B8))) return EFI_DEVICE_ERROR;
          S->Eax = (S->Eax & 0xFFFFFF00) | B8;
        } else if (Op == 0xA1) {
          if (OpSize32) {
            UINT32 D32;
            if (EFI_ERROR (SipiReadLinearDword (S, Moffs, &D32))) return EFI_DEVICE_ERROR;
            S->Eax = D32;
          } else {
            UINT16 W16;
            if (EFI_ERROR (SipiReadLinearWord (S, Moffs, &W16))) return EFI_DEVICE_ERROR;
            S->Eax = (S->Eax & 0xFFFF0000) | W16;
          }
        } else if (Op == 0xA2) {
          if (EFI_ERROR (SipiWriteLinearByte (S, Moffs, (UINT8)S->Eax))) return EFI_DEVICE_ERROR;
        } else { // 0xA3
          if (OpSize32) { if (EFI_ERROR (SipiWriteLinearDword (S, Moffs, S->Eax))) return EFI_DEVICE_ERROR; }
          else          { if (EFI_ERROR (SipiWriteLinearWord  (S, Moffs, (UINT16)S->Eax))) return EFI_DEVICE_ERROR; }
        }
        S->Eip += (UINT32)(1 + PfxLen + ImmLen);
        break;
      }

      //
      // 0xC6 /0  mov r/m8, imm8   (mod=11 form is invalid for us here)
      // 0xC7 /0  mov r/m, imm     (16/32 bit)
      //
      case 0xC6:
      case 0xC7: {
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          if (Op == 0xC6) {
            *(UINT8 *)SipiRegPtr (S, Rm) = OpB[2];
            S->Eip += (UINT32)(3 + PfxLen);
          } else {
            if (OpSize32) {
              T32 = (UINT32)OpB[2] | ((UINT32)OpB[3] << 8) |
                    ((UINT32)OpB[4] << 16) | ((UINT32)OpB[5] << 24);
              *SipiRegPtr (S, Rm) = T32;
              S->Eip += (UINT32)(6 + PfxLen);
            } else {
              UINT32 *R16 = SipiRegPtr (S, Rm);
              T16 = (UINT16)((UINT16)OpB[2] | ((UINT16)OpB[3] << 8));
              /* 16-bit write: preserve bits 31:16 (see the 0xB8 case). */
              *R16 = (*R16 & 0xFFFF0000u) | T16;
              S->Eip += (UINT32)(4 + PfxLen);
            }
          }
        } else {
          UINT32  ImmSize = (Op == 0xC6) ? 1 : (OpSize32 ? 4 : 2);
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, ImmSize, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (Op == 0xC6) {
            if (EFI_ERROR (SipiWriteLinearByte (S, Addr, OpB[2 + Consumed]))) return EFI_DEVICE_ERROR;
            S->Eip += (UINT32)(3 + PfxLen + Consumed);
          } else {
            if (OpSize32) {
              T32 = (UINT32)OpB[2 + Consumed] | ((UINT32)OpB[3 + Consumed] << 8) |
                    ((UINT32)OpB[4 + Consumed] << 16) | ((UINT32)OpB[5 + Consumed] << 24);
              if (EFI_ERROR (SipiWriteLinearDword (S, Addr, T32))) return EFI_DEVICE_ERROR;
              S->Eip += (UINT32)(6 + PfxLen + Consumed);
            } else {
              T16 = (UINT16)((UINT16)OpB[2 + Consumed] | ((UINT16)OpB[3 + Consumed] << 8));
              if (EFI_ERROR (SipiWriteLinearWord (S, Addr, T16))) return EFI_DEVICE_ERROR;
              S->Eip += (UINT32)(4 + PfxLen + Consumed);
            }
          }
        }
        break;
      }

      //
      // 0xC1 /r ib  shift/rotate r/m, imm8  (16/32 bit).
      //   /0 ROL, /1 ROR, /2 RCL, /3 RCR, /4/6 SHL/SAL, /5 SHR, /7 SAR.
      // The trampoline's "shl ebp, 4" (66 C1 E5 04) computes the flat
      // real-mode base ebp = cs<<4.  We implement the SHL/SHR/SAR
      // logical shifts (the only ones the trampoline uses); ROL/ROR/
      // RCL/RCR are stubbed to a plain rotate of the low bits (enough
      // for the wakeup blob, which never uses the carry forms).
      //
      case 0xC1: {
        UINT8  Count8;
        UINT32 *R;
        ModRm  = OpB[1];
        Mod    = (ModRm >> 6) & 3;
        Reg    = (ModRm >> 3) & 7;
        Rm     = ModRm & 7;
        Count8 = OpB[2] & 0x1F;  // x86 masks the count to 5 bits
        if (Mod == 3) {
          R = SipiRegPtr (S, Rm);
          S->Eip += (UINT32)(3 + PfxLen);
        } else {
          UINT32  MemAddr;
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, OpSize32 ? 4 : 2, &MemAddr))) {
            return EFI_DEVICE_ERROR;
          }
          Count8 = OpB[2 + Consumed] & 0x1F;
          S->Eip += (UINT32)(3 + PfxLen + Consumed);
          //
          // Memory form: read-modify-write.  Returning an error here used
          // to halt the AP on a perfectly legal instruction.
          //
          if (OpSize32) {
            UINT32 V;
            if (EFI_ERROR (SipiReadLinearDword (S, MemAddr, &V))) return EFI_DEVICE_ERROR;
            V = SipiShiftValue ((UINT8)Reg, V, Count8, 32, &S->Flags);
            if (EFI_ERROR (SipiWriteLinearDword (S, MemAddr, V))) return EFI_DEVICE_ERROR;
          } else {
            UINT16 W;
            if (EFI_ERROR (SipiReadLinearWord (S, MemAddr, &W))) return EFI_DEVICE_ERROR;
            W = (UINT16)SipiShiftValue ((UINT8)Reg, (UINT32)W, Count8, 16, &S->Flags);
            if (EFI_ERROR (SipiWriteLinearWord (S, MemAddr, W))) return EFI_DEVICE_ERROR;
          }
          break;
        }
        if (OpSize32) {
          *R = SipiShiftValue ((UINT8)Reg, *R, Count8, 32, &S->Flags);
        } else {
          UINT32  Wide = *R;
          UINT16  R16  = (UINT16)SipiShiftValue ((UINT8)Reg, (UINT16)Wide,
                                                 Count8, 16, &S->Flags);
          *R = (Wide & 0xFFFF0000u) | (UINT32)R16;
        }
        break;
      }

      //
      // 0xD1 /r  shift r/m, 1  - same group as 0xC1 but count is fixed 1.
      //  (Count is always 1 here, so the shift-by-0 UB guard is not
      //  needed; the rotate expressions are safe.)
      //
      case 0xD1: {
        UINT32 *R;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          R = SipiRegPtr (S, Rm);
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          UINT32  MemAddr;
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, OpSize32 ? 4 : 2, &MemAddr))) {
            return EFI_DEVICE_ERROR;
          }
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
          R = NULL;
          if (OpSize32) {
            UINT32  V;
            if (EFI_ERROR (SipiReadLinearDword (S, MemAddr, &V))) return EFI_DEVICE_ERROR;
            V = SipiShiftValue ((UINT8)Reg, V, 1, 32, &S->Flags);
            if (EFI_ERROR (SipiWriteLinearDword (S, MemAddr, V))) return EFI_DEVICE_ERROR;
          } else {
            UINT16  W;
            if (EFI_ERROR (SipiReadLinearWord (S, MemAddr, &W))) return EFI_DEVICE_ERROR;
            W = (UINT16)SipiShiftValue ((UINT8)Reg, (UINT32)W, 1, 16, &S->Flags);
            if (EFI_ERROR (SipiWriteLinearWord (S, MemAddr, W))) return EFI_DEVICE_ERROR;
          }
          break;
        }
        if (OpSize32) {
          *R = SipiShiftValue ((UINT8)Reg, *R, 1, 32, &S->Flags);
        } else {
          UINT32  Wide = *R;
          UINT16  R16  = (UINT16)SipiShiftValue ((UINT8)Reg, (UINT16)Wide, 1, 16,
                                                 &S->Flags);
          *R = (Wide & 0xFFFF0000u) | (UINT32)R16;
        }
        break;
      }

      //
      // 0xEA  jmp far ptr16:16 (or ptr16:32 with 0x66).
      // The classic "jump to protected mode" after setting CR0.PE.
      // With 0x66 the offset is 4 bytes and the selector is still 2,
      // giving a 7-byte instruction (66 EA off32 sel16).
      //
      case 0xEA: {
        UINT32  NewIp;
        UINT16  NewCs;
        if (OpSize32) {
          NewIp = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                  ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          NewCs = (UINT16)((UINT16)OpB[5] | ((UINT16)OpB[6] << 8));
          S->Eip += (UINT32)(7 + PfxLen);
        } else {
          NewIp = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          NewCs = (UINT16)((UINT16)OpB[3] | ((UINT16)OpB[4] << 8));
          S->Eip += (UINT32)(5 + PfxLen);
        }
        S->Eip = NewIp;   // the far jump's new offset (16 or 32 bit)
        S->Cs = NewCs;
        if ((S->Cr0 & BIT0) != 0) {
          return EFI_SUCCESS;
        }
        break;
      }

      //
      // 0xFF /r  - group opcode.  The real Win11 25H2 HalpRMStub uses
      // /5 (jmp far [m]) as its protected-mode transition: after
      // "or eax, 0x11; mov cr0, eax" (PE-only, PG still clear) it does
      // "mov ax, 0x20; mov ds, ax" (load readable flat DS) and then "jmp far
      // [edi+0x60]" - an indirect far jump through a planted dword
      // pair (offset, selector) that targets the HalpPMStub.  This is
      // the real Win11 transition boundary (ReactOS used a direct
      // 66 EA far jmp instead).
      //
      // We model /5 only (the only /reg the trampoline uses).  The
      // memory operand is a 4- or 6-byte far pointer (16:16 without
      // 0x66, 16:32 with 0x66).  We read the target offset+selector,
      // set Eip/Cs, and - if CR0.PE is set - return EFI_SUCCESS,
      // because the CPU has now left real mode and the HalpPMStub
      // continuation runs on the real CPU after VMCS launch.  If PE
      // is not set, we just update Cs/Eip and continue (the rare
      // real-mode indirect jmp case).
      //
      case 0xFF: {
        UINT8   Sub = (OpB[1] >> 3) & 7;
        //
        // Batch H (v0.25.10): the near forms /0 INC, /1 DEC, /2 CALL
        // near, /4 JMP near, /6 PUSH.  The existing /5 (jmp far [m])
        // below is unchanged.  /3 (CALL far) is not modelled.
        //
        if (Sub == 0 || Sub == 1 || Sub == 2 || Sub == 4 || Sub == 6) {
          UINT32  V;
          UINTN   NearConsumed = 0;
          ModRm = OpB[1];
          Mod   = (ModRm >> 6) & 3;
          Rm    = ModRm & 7;
          if (Mod == 3) { V = *SipiRegPtr (S, Rm); }
          else {
            if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                         &Consumed, OpSize32 ? 4 : 2, &Addr))) return EFI_DEVICE_ERROR;
            if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &V))) return EFI_DEVICE_ERROR; }
            else { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; V = W; }
            NearConsumed = Consumed;
          }
          switch (Sub) {
            case 0:   // INC (flags except CF)
            case 1: { // DEC
              UINT16 SavedCf = (UINT16)(S->Flags & FLG_CF);
              if (OpSize32) {
                SipiAlu (Sub == 0 ? 0 : 5, V, 1, &S->Flags, TRUE);
              } else {
                SipiAlu16 (Sub == 0 ? 0 : 5, (UINT16)V, 1, &S->Flags);
              }
              S->Flags = (UINT16)((S->Flags & (UINT16)~FLG_CF) | SavedCf);
              SipiStoreRmOrReg (S, Mod, Rm, FALSE, OpSize32, (Sub == 0) ? V + 1 : V - 1, Addr);
              break;
            }
            case 2: { // CALL near r/m
              UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
              UINT32  Lin;
              UINT32  Ret = S->Eip + (UINT32)(2 + PfxLen + NearConsumed);
              Sp -= (UINT16)(OpSize32 ? 4 : 2);
              S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
              if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, OpSize32?4u:2u, &Lin))) return EFI_DEVICE_ERROR;
              if (OpSize32) {
                if (EFI_ERROR (SipiWriteLinearDword (S, Lin, Ret))) return EFI_DEVICE_ERROR;
              } else {
                if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)Ret))) return EFI_DEVICE_ERROR;
              }
              S->Eip = V;
              break;
            }
            case 4: S->Eip = V; break;  // JMP near r/m (no return pushed)
            case 6: { // PUSH r/m
              UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
              UINT32  Lin;
              Sp -= (UINT16)(OpSize32 ? 4 : 2);
              S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
              if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, OpSize32?4u:2u, &Lin))) return EFI_DEVICE_ERROR;
              if (OpSize32) {
                if (EFI_ERROR (SipiWriteLinearDword (S, Lin, V))) return EFI_DEVICE_ERROR;
              } else {
                if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)V))) return EFI_DEVICE_ERROR;
              }
              break;
            }
          }
          if (Sub == 0 || Sub == 1 || Sub == 6) {
            S->Eip += (UINT32)(2 + PfxLen + NearConsumed);
          }
          break;
        }
        if (Sub == 5) {
          //
          // jmp far [m]  - read the far pointer (16:16 or 16:32).
          // The address-size prefix (0x67) selects the explicit 32-bit
          // [base+disp] path below.  Segment base is then applied from
          // real-mode state or the protected-mode GDT descriptor.
          //
          UINT32             FpAddr;
          UINT32             EffectiveOffset;
          UINT64             SegmentBase;
          UINT64             FpAddr64;
          UINT32             SegmentLimit;
          UINT32             PointerSize;
          UINT16             SegmentSelector;
          SIPI_SEGMENT_CACHE SegmentCache;
          BOOLEAN            UseSs;
          UINT32             NewIp;
          UINT16             NewCs;
          ModRm = OpB[1];
          Mod   = (ModRm >> 6) & 3;
          Reg   = (ModRm >> 3) & 7;
          Rm    = ModRm & 7;
          (void)Reg;  // /5 already selected
          if (Mod == 3) {
            return EFI_DEVICE_ERROR; // far-indirect form requires memory
          }
          if (AddrSize32) {
            //
            // 32-bit addressing form (0x67 prefix): [base+disp8/disp32]
            // in long form.  The real stub uses mod=01 rm=7 ([edi+disp8])
            // -> bytes "FF 6F 60" (ModR/M 0x6F = mod=01 reg=5(/5) rm=7(EDI)).
            //
            UINT32  Base;
            if (Rm == 4) {
              //
              // v49 (audit 3.12): SIB addressing on the far-indirect jump is
              // not decoded.  This is fail-closed (EFI_UNSUPPORTED, the
              // launch refuses rather than executing from a guessed address)
              // and it is unreachable in the shipped configuration, where the
              // whole software interpreter is compiled out
              // (SSE42HV_SIPI_VM86 = 1).  No known trampoline uses SIB for
              // `jmp far [m]` (the Windows stub uses [edi+disp8]); a future
              // configuration that re-enables this path and meets a SIB-using
              // trampoline must decode the SIB byte here, not fall through.
              //
              return EFI_UNSUPPORTED; // SIB addressing is not implemented
            }
            switch (Rm) {
              case 0: Base = S->Eax; break;
              case 1: Base = S->Ecx; break;
              case 2: Base = S->Edx; break;
              case 3: Base = S->Ebx; break;
              case 5: Base = S->Ebp; break;
              case 6: Base = S->Esi; break;
              case 7: Base = S->Edi; break;
              default: return EFI_UNSUPPORTED;
            }
            if (Mod == 0) {
              if (Rm == 5) {
                // mod=00 rm=101 -> disp32 absolute (no base reg)
                EffectiveOffset = (UINT32)OpB[2] | ((UINT32)OpB[3] << 8) |
                                  ((UINT32)OpB[4] << 16) | ((UINT32)OpB[5] << 24);
                Consumed = 4;
              } else {
                EffectiveOffset = Base;
                Consumed = 0;
              }
            } else if (Mod == 1) {
              INT8 Disp8 = (INT8)OpB[2];
              EffectiveOffset = Base + (UINT32)(INT32)Disp8;
              Consumed = 1;
            } else {  // Mod == 2
              INT32 Disp32 = (INT32)((UINT32)OpB[2] | ((UINT32)OpB[3] << 8) |
                                     ((UINT32)OpB[4] << 16) | ((UINT32)OpB[5] << 24));
              EffectiveOffset = Base + (UINT32)Disp32;
              Consumed = 4;
            }
            UseSs = (Mod != 0 && Rm == 5);
            S->Eip += (UINT32)(2 + PfxLen + Consumed);
          } else {
            // 16-bit addressing: BP-based forms default to SS; all
            // other supported forms default to DS.  (The 0x67 prefix
            // is handled by the AddrSize32 branch above; this is the
            // legacy 16-bit path.)
            BOOLEAN SsTmp;
            EffectiveOffset = SipiModRmAddr (S, Mod, Rm, FALSE, &OpB[2],
                                              &Consumed, &SsTmp) & 0xFFFF;
            UseSs = SsTmp;
            S->Eip += (UINT32)(2 + PfxLen + Consumed);
          }

          SegmentSelector = UseSs ? S->Ss : S->Ds;
          if ((S->Cr0 & BIT0) != 0) {
            if (EFI_ERROR (SipiDecodeSegment (S, SegmentSelector, FALSE,
                                              UseSs, FALSE, &SegmentCache))) {
              return EFI_DEVICE_ERROR;
            }
            SegmentBase = SegmentCache.Base;
            SegmentLimit = SegmentCache.Limit;
          } else {
            SegmentBase = (UINT64)SegmentSelector << 4;
            SegmentLimit = 0xFFFF;
          }
          PointerSize = OpSize32 ? 6 : 4;
          if (EffectiveOffset > SegmentLimit ||
              PointerSize - 1 > SegmentLimit - EffectiveOffset) {
            return EFI_DEVICE_ERROR; // segment-limit violation
          }
          FpAddr64 = SegmentBase + EffectiveOffset;
          if (FpAddr64 > 0xFFFFFFF9ull) {
            return EFI_DEVICE_ERROR;
          }
          FpAddr = (UINT32)FpAddr64;

          // Read the far pointer: 16:16 (4 bytes) or 16:32 (6 bytes).
          // Translate the linear FpAddr through the guest page tables
          // when paging is enabled (the trampoline may enable PG before
          // the indirect far jump to the HalpPMStub).
          if (OpSize32) {
            UINT32 Dip;
            UINT16 Csel;
            if (EFI_ERROR (SipiReadLinearDword (S, FpAddr, &Dip)) ||
                EFI_ERROR (SipiReadLinearWord  (S, FpAddr + 4, &Csel))) {
              return EFI_DEVICE_ERROR;
            }
            NewIp = Dip;
            NewCs = Csel;
          } else {
            UINT16 Ipo, Csel;
            if (EFI_ERROR (SipiReadLinearWord (S, FpAddr, &Ipo)) ||
                EFI_ERROR (SipiReadLinearWord (S, FpAddr + 2, &Csel))) {
              return EFI_DEVICE_ERROR;
            }
            NewIp = Ipo;
            NewCs = Csel;
          }
          S->Eip = NewIp;
          S->Cs  = NewCs;
          //
          // If PE is set, the CPU has just left real mode via this
          // far jump - that is the Win11 transition boundary.  The
          // 32-bit HalpPMStub continuation (which sets CR3, EFER.LME,
          // CR0.PG, and jmps to the HalpLMIdentityStub) runs on the
          // real CPU after the VMCS is launched, so we stop here.
          //
          if (S->Cr0 & BIT0) {
            return EFI_SUCCESS;
          }
        } else {
          DEBUG ((DEBUG_WARN,
                  "[Sse42Hv] SIPI: 0xFF /%d at %04x:%08x not supported\n",
                  Sub, S->Cs, S->Eip));
          return EFI_DEVICE_ERROR;
        }
        break;
      }

      //
      // 0xEB  jmp rel8 (short)   - rel8 is sign-extended to the operand size.
      //
      case 0xEB: {
        INT8  Disp = (INT8)OpB[1];
        S->Eip += (UINT32)(2 + PfxLen + (INT32)Disp);
        break;
      }

      //
      // 0xE9  jmp rel16 (or rel32 with 0x66).
      //
      case 0xE9: {
        if (OpSize32) {
          INT32  Disp = (INT32)((UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                               ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24));
          S->Eip += (UINT32)(5 + PfxLen + Disp);
        } else {
          INT16  Disp = (INT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          S->Eip += (UINT32)(3 + PfxLen + (INT32)Disp);
        }
        break;
      }

      //
      // H5 (v0.25.9): PUSH/POP r16/r32, PUSHF/POPF, RET/RETF, Jcc.
      //
      // These are common in real-mode SIPI trampolines that were
      // previously unmodelled: a Windows-class AP trampoline that
      // uses CALL/RET to structure its init, or a Linux-class one
      // that saves/restores flags around a sensitive sequence.
      // Without these opcodes the interpreter would halt on the
      // first one, and the AP would never reach protected mode.
      //
      // The stack lives at SS:SP in 16-bit real mode.  SP is the low
      // 16 bits of S->Esp; the linear address is (S->Ss << 4) + SP.
      // PUSH decrements SP by 2 (16-bit operand) before writing;
      // POP reads then increments SP by 2.
      //

      //
      // 0x50-0x57  PUSH r16/r32  (reg field in low 3 bits of opcode)
      //
      case 0x50: case 0x51: case 0x52: case 0x53:
      case 0x54: case 0x55: case 0x56: case 0x57: {
        UINT8   Reg = (UINT8)(OpB[0] - 0x50);
        UINT32  Val = *SipiRegPtr (S, Reg);
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        Sp -= (UINT16)(OpSize32 ? 4 : 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp,
                                        OpSize32 ? 4u : 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          if (EFI_ERROR (SipiWriteLinearDword (S, Lin, Val))) return EFI_DEVICE_ERROR;
        } else {
          if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)Val))) return EFI_DEVICE_ERROR;
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x58-0x5F  POP r16/r32
      //
      case 0x58: case 0x59: case 0x5A: case 0x5B:
      case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        UINT8   Reg = (UINT8)(OpB[0] - 0x58);
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        UINT32  Val;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp,
                                        OpSize32 ? 4u : 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          if (EFI_ERROR (SipiReadLinearDword (S, Lin, &Val))) return EFI_DEVICE_ERROR;
          Sp += 4;
        } else {
          UINT16 W16;
          if (EFI_ERROR (SipiReadLinearWord (S, Lin, &W16))) return EFI_DEVICE_ERROR;
          Val = (UINT32)W16;
          Sp += 2;
        }
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        *SipiRegPtr (S, Reg) = Val;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x9C  PUSHF   (push 16-bit FLAGS; 0x66 pushes 32-bit with the
      //       high 16 bits zero, but we are in real mode so 16-bit is
      //       the default)
      // 0x9D  POPF
      //
      case 0x9C: {
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        Sp -= 2;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, S->Flags))) return EFI_DEVICE_ERROR;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x9D: {
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        UINT16  V;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (EFI_ERROR (SipiReadLinearWord (S, Lin, &V))) return EFI_DEVICE_ERROR;
        S->Flags = V;
        Sp += 2;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xC3  RET   (near return: pop IP)
      // 0xCB  RETF  (far return: pop IP, then CS)
      //
      case 0xC3: {
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        UINT16  Ip;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (EFI_ERROR (SipiReadLinearWord (S, Lin, &Ip))) {
          return EFI_DEVICE_ERROR;
        }
        S->Eip = (UINT32)Ip;
        Sp += 2;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        break;   // Eip was set from the stack; do NOT advance
      }
      case 0xCB: {
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  LinIp, LinCs;
        UINT16  Ip, Cs;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &LinIp))) {
          return EFI_DEVICE_ERROR;
        }
        if (EFI_ERROR (SipiReadLinearWord (S, LinIp, &Ip))) {
          return EFI_DEVICE_ERROR;
        }
        Sp += 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &LinCs))) {
          return EFI_DEVICE_ERROR;
        }
        if (EFI_ERROR (SipiReadLinearWord (S, LinCs, &Cs))) {
          return EFI_DEVICE_ERROR;
        }
        S->Eip = (UINT32)Ip;
        S->Cs  = Cs;
        Sp += 2;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        break;
      }

      //
      // 0x70-0x7F  Jcc rel8  (short conditional jump).
      //   0x70 JO, 0x71 JNO, 0x72 JB/JC, 0x73 JAE/JNC,
      //   0x74 JE/JZ, 0x75 JNE/JNZ, 0x76 JBE, 0x77 JA,
      //   0x78 JS, 0x79 JNS, 0x7A JP, 0x7B JNP,
      //   0x7C JL, 0x7D JGE, 0x7E JLE, 0x7F JG
      // We model ZF/SF/CF/OF/PF (the ALU ops above set ZF/SF; the
      // interpreter does not model PF/AF precisely but Jcc on PF is
      // vanishingly rare in an AP trampoline).  OF is not set by any
      // emulated op currently, so JO/JNO always falls through.
      //
      case 0x70: case 0x71: case 0x72: case 0x73:
      case 0x74: case 0x75: case 0x76: case 0x77:
      case 0x78: case 0x79: case 0x7A: case 0x7B:
      case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        UINT8   Cond = (UINT8)(OpB[0] - 0x70);
        INT8    Disp = (INT8)OpB[1];
        UINT16  F = S->Flags;
        BOOLEAN Take = FALSE;
        BOOLEAN Zf = (F & FLG_ZF) != 0;
        BOOLEAN Sf = (F & FLG_SF) != 0;
        BOOLEAN Cf = (F & FLG_CF) != 0;
        BOOLEAN Of = (F & FLG_OF) != 0;
        BOOLEAN Pf = (F & FLG_PF) != 0;
        switch (Cond) {
          case 0x0: Take = Of; break;                           // JO
          case 0x1: Take = !Of; break;                          // JNO
          case 0x2: Take = Cf; break;                           // JB/JC
          case 0x3: Take = !Cf; break;                          // JAE/JNC
          case 0x4: Take = Zf; break;                          // JE/JZ
          case 0x5: Take = !Zf; break;                          // JNE/JNZ
          case 0x6: Take = Cf || Zf; break;                     // JBE
          case 0x7: Take = !Cf && !Zf; break;                   // JA
          case 0x8: Take = Sf; break;                           // JS
          case 0x9: Take = !Sf; break;                          // JNS
          case 0xA: Take = Pf; break;                           // JP
          case 0xB: Take = !Pf; break;                          // JNP
          case 0xC: Take = Sf != Of; break;                     // JL
          case 0xD: Take = Sf == Of; break;                     // JGE
          case 0xE: Take = Zf || (Sf != Of); break;             // JLE
          case 0xF: Take = !Zf && (Sf == Of); break;            // JG
        }
        if (Take) {
          S->Eip += (UINT32)(2 + PfxLen + (INT32)Disp);
        } else {
          S->Eip += (UINT32)(2 + PfxLen);
        }
        break;
      }

      //
      // ALU group - the standard 8-opcode pattern.  Each base opcode
      // 0x00..0x3D covers one operation (ADD/OR/ADC/SBB/AND/SUB/XOR/
      // CMP) in four forms (r/m8,r8 ; r/m,r ; r8,r/m8 ; r,r/m).  The
      // Windows 25H2 uses "or eax, 0x11" (0x66 0x83 C8 11) to set
      // PE while leaving paging disabled.  We implement ADD/OR/
      // AND/SUB/XOR and their immediate forms (0x04/0x0C/0x24/0x2C/
      // 0x34/0x3C for imm8->AL, 0x05/0x0D/0x25/0x2D/0x35/0x3D for
      // imm16/32->eAX) plus the r/m,r and r,r/m forms (0x01/0x09/
      // 0x21/0x29/0x31/0x39 for r/m,r ; 0x03/0x0B/0x23/0x2B/0x33/
      // 0x3B for r,r/m).  ADC/SBB/CMP are covered as a bonus since
      // they share the decode path.
      //
      // We model the FLAGS result (ZF/SF) the trampoline might read
      // later, but do NOT model CF/OF precisely (the trampoline does
      // not branch on carry after these).
      //
      case 0x01: case 0x03:   // ADD  r/m,r  /  r,r/m
      case 0x11: case 0x13:   // ADC  r/m,r  /  r,r/m
      case 0x09: case 0x0B:   // OR   r/m,r  /  r,r/m
      case 0x19: case 0x1B:   // SBB  r/m,r  /  r,r/m  (modelled as SUB)
      case 0x21: case 0x23:   // AND  r/m,r  /  r,r/m
      case 0x29: case 0x2B:   // SUB  r/m,r  /  r,r/m
      case 0x31: case 0x33:   // XOR  r/m,r  /  r,r/m
      case 0x39: case 0x3B: { // CMP  r/m,r  /  r,r/m  (CMP discards result)
        UINT8   AluOp = (Op >> 3) & 7;  // 0=ADD 1=OR 2=ADC 3=SBB 4=AND 5=SUB 6=XOR 7=CMP
        //
        // Direction is encoded by opcode bit 1 (D), not bit 0 (W).
        // D=0 -> destination=r/m; D=1 -> destination=reg.
        BOOLEAN DstIsRm = (Op & 0x02) == 0;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        {
          UINT32  SrcVal = *SipiRegPtr (S, Reg);
          UINT32  DstVal;
          UINT32  Res;
          if (Mod == 3) {
            if (DstIsRm) { DstVal = *SipiRegPtr (S, Rm); }
            else         { DstVal = *SipiRegPtr (S, Reg); SrcVal = *SipiRegPtr (S, Rm); }
            S->Eip += (UINT32)(2 + PfxLen);
          } else {
            UINT32  AccessSize = OpSize32 ? 4 : 2;
            if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                         &Consumed, AccessSize, &Addr))) {
              return EFI_DEVICE_ERROR;
            }
            if (DstIsRm) {
              if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &DstVal))) return EFI_DEVICE_ERROR; }
              else          { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; DstVal = W; }
            } else {
              DstVal = *SipiRegPtr (S, Reg);
              if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &SrcVal))) return EFI_DEVICE_ERROR; }
              else          { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; SrcVal = W; }
            }
            S->Eip += (UINT32)(2 + PfxLen + Consumed);
          }
          //
          // Apply the operation.  Only the low 16 or full 32 bits
          // participate depending on OpSize32.
          //
          if (OpSize32) {
            Res = SipiAlu (AluOp, DstVal, SrcVal, &S->Flags, TRUE);
          } else {
            UINT16 R16 = SipiAlu16 (AluOp, (UINT16)DstVal, (UINT16)SrcVal, &S->Flags);
            Res = (DstVal & 0xFFFF0000) | R16;
          }
          //
          // Write back (CMP discards).  For the register form we
          // write to the dst register; for the memory form we write
          // to memory.
          //
          if (AluOp != 7) {  // not CMP
            if (Mod == 3) {
              if (DstIsRm) { *SipiRegPtr (S, Rm) = Res; }
              else         { *SipiRegPtr (S, Reg) = Res; }
            } else if (DstIsRm) {
              if (OpSize32) { if (EFI_ERROR (SipiWriteLinearDword (S, Addr, Res))) return EFI_DEVICE_ERROR; }
              else          { if (EFI_ERROR (SipiWriteLinearWord  (S, Addr, (UINT16)Res))) return EFI_DEVICE_ERROR; }
            } else {
              *SipiRegPtr (S, Reg) = Res;
            }
          }
        }
        break;
      }

      //
      // 0x83 /r ib  - ALU r/m, imm8 (sign-extended to operand size).
      //   /0 ADD, /1 OR, /2 ADC, /3 SBB, /4 AND, /5 SUB, /6 XOR, /7 CMP.
      // The real Win11 25H2 HalpRMStub uses this for "or eax, 0x11"
      // (encoded as 66 83 C8 11) - the PE|NE enable that precedes the
      // far jump to the protected-mode stub.  (ReactOS used the longer
      // 66 0D 11 00 00 00 form instead, which is why the older
      // SipiRunSelfTest did not exercise 0x83.)  The imm8 is sign-
      // extended to 16 or 32 bits per the operand size.
      //
      case 0x83: {
        UINT8   AluOp;
        UINT32  Imm;
        UINT32  DstVal;
        UINT32  Res;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;   // the /reg field selects the ALU op
        Rm    = ModRm & 7;
        AluOp = Reg;
        if (Mod == 3) {
          INT8  SImm = (INT8)OpB[2];
          Imm = OpSize32 ? (UINT32)(INT32)SImm : (UINT32)(UINT16)(INT16)SImm;
          DstVal = *SipiRegPtr (S, Rm);
          S->Eip += (UINT32)(3 + PfxLen);
        } else {
          UINT32  AccessSize = OpSize32 ? 4 : 2;
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, AccessSize, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          INT8  SImm = (INT8)OpB[2 + Consumed];
          Imm = OpSize32 ? (UINT32)(INT32)SImm : (UINT32)(UINT16)(INT16)SImm;
          if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &DstVal))) return EFI_DEVICE_ERROR; }
          else          { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; DstVal = W; }
          S->Eip += (UINT32)(3 + PfxLen + Consumed);
        }
        if (OpSize32) {
          Res = SipiAlu (AluOp, DstVal, Imm, &S->Flags, TRUE);
        } else {
          UINT16 R16 = SipiAlu16 (AluOp, (UINT16)DstVal, (UINT16)Imm, &S->Flags);
          Res = (DstVal & 0xFFFF0000) | R16;
        }
        if (AluOp != 7) {  // not CMP
          if (Mod == 3) {
            *SipiRegPtr (S, Rm) = Res;
          } else {
            if (OpSize32) { if (EFI_ERROR (SipiWriteLinearDword (S, Addr, Res))) return EFI_DEVICE_ERROR; }
            else          { if (EFI_ERROR (SipiWriteLinearWord  (S, Addr, (UINT16)Res))) return EFI_DEVICE_ERROR; }
          }
        }
        break;
      }

      //
      // ALU imm forms: 0x05/0x0D/0x25/0x2D/0x35 = ADD/OR/AND/SUB/XOR
      // eAX, imm16/32.  (0x15/0x1D/0x2D/0x35 ADC/SBB covered.)
      // imm8 forms 0x04/0x0C/0x24/0x2C/0x34/0x3C -> AL.
      //
      case 0x05: case 0x0D: case 0x15: case 0x1D:
      case 0x25: case 0x2D: case 0x35: case 0x3D: {
        UINT8   AluOp = (Op >> 3) & 7;
        UINT32  Imm;
        UINT32  Res;
        if (OpSize32) {
          Imm = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          Res = SipiAlu (AluOp, S->Eax, Imm, &S->Flags, TRUE);
          if (AluOp != 7) S->Eax = Res;   // CMP discards
          S->Eip += (UINT32)(5 + PfxLen);
        } else {
          Imm = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          {
            UINT16 R16 = SipiAlu16 (AluOp, (UINT16)S->Eax, (UINT16)Imm, &S->Flags);
            if (AluOp != 7) S->Eax = (S->Eax & 0xFFFF0000) | R16;
          }
          S->Eip += (UINT32)(3 + PfxLen);
        }
        break;
      }
      case 0x04: case 0x0C: case 0x14: case 0x1C:
      case 0x24: case 0x2C: case 0x34: case 0x3C: {
        UINT8   AluOp = (Op >> 3) & 7;
        UINT8   Imm8  = OpB[1];
        UINT8   A     = (UINT8)S->Eax;
        UINT8   R8    = SipiAlu8 (AluOp, A, Imm8, &S->Flags);
        if (AluOp != 7) S->Eax = (S->Eax & 0xFFFFFF00) | R8;
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }

      //
      // 0x0F  two-byte opcode prefix.  We handle only 0F 22 (mov crN,
      // reg) - the transition-to-protected-mode instruction.  Other
      // two-byte opcodes return EFI_DEVICE_ERROR.
      //
      case 0x0F: {
        Next = OpB[1];
        if (Next == 0x22) {
          //
          // mov crN, reg  (0F 22 /r).  We model CR0, CR3, and CR4.
          //
          // Control-register moves use 32-bit GPR operands in this
          // real-mode/legacy-protected-mode bridge; 0x66 does not turn
          // them into 16-bit CR transfers.  Continue interpreting until
          // the far control transfer establishes the target CS cache.
          //
          // CR0.PG is now supported (v0.25.7): when the trampoline
          // enables paging, SipiTranslate walks the guest page tables
          // (32-bit / PAE / long-mode) for subsequent instruction fetch
          // and data access.  CR4 is needed for PAE paging; EFER.LME
          // (set via WRMSR) selects long-mode 4-level paging.
          //
          ModRm = OpB[2];
          if ((ModRm >> 6) != 3) {
            return EFI_DEVICE_ERROR; // MOV CR requires register ModR/M form
          }
          Reg   = (ModRm >> 3) & 7;
          Rm    = ModRm & 7;
          {
            UINT8   CrNum = Reg;
            UINT32 *Src    = SipiRegPtr (S, Rm);
            UINT64  Val    = (UINT64)*Src; // MOV CR operands are 32-bit here
            if (CrNum == 0) {
              S->Cr0 = (S->Cr0 & 0xFFFFFFFF00000000ull) | Val;
              //
              // Keep interpreting until the far control transfer.
              // CR0.PE|PG alone does not establish the target CS cache;
              // the far jump is the boundary at which protected-mode
              // descriptor state can be validated and installed.
              //
              // If PG was just enabled, subsequent fetches/data accesses
              // go through SipiTranslate -> guest page-table walk.
              //
              if ((Val & BIT31) != 0 && (S->Cr3 & 0xFFFFF000u) == 0) {
                // PG enabled but CR3 is zero - the page tables are not
                // installed yet.  Refuse rather than dereferencing null.
                DEBUG ((DEBUG_WARN,
                        "[Sse42Hv] SIPI: CR0.PG set with CR3=0 - no page tables\n"));
                return EFI_UNSUPPORTED;
              }
            } else if (CrNum == 3) {
              //
              // mov cr3, reg - the trampoline is loading its page-
              // table pointer.  We store it so SipiTranslate can walk
              // the guest page tables and so the VMCS launch can write
              // it as GUEST_CR3 (see SipiEmulateAndLaunch).
              //
              S->Cr3 = Val;
            } else if (CrNum == 4) {
              //
              // mov cr4, reg - CR4.PAE enables 32-bit PAE paging (and
              // is required for long-mode paging).  Track it so the
              // walker selects the right paging mode.
              //
              S->Cr4 = Val;
            } else {
              return EFI_UNSUPPORTED;
            }
            S->Eip += (UINT32)(3 + PfxLen);
          }
        } else if (Next == 0x20) {
          //
          // mov reg, crN (0F 20 /r).  CR0, CR3, and CR4 are exposed as
          // 32-bit operands regardless of the legacy operand-size prefix.
          //
          ModRm = OpB[2];
          if ((ModRm >> 6) != 3) {
            return EFI_DEVICE_ERROR; // MOV CR requires register ModR/M form
          }
          Reg = (ModRm >> 3) & 7;
          Rm  = ModRm & 7;
          if (Reg == 0) {
            *SipiRegPtr (S, Rm) = (UINT32)S->Cr0;
          } else if (Reg == 3) {
            *SipiRegPtr (S, Rm) = (UINT32)S->Cr3;
          } else if (Reg == 4) {
            *SipiRegPtr (S, Rm) = (UINT32)S->Cr4;
          } else {
            return EFI_UNSUPPORTED;
          }
          S->Eip += (UINT32)(3 + PfxLen);
        } else if (Next == 0x30) {
          //
          // WRMSR (0F 30).  The trampoline uses this to set EFER.LME
          // (MSR 0xC0000080) before enabling CR0.PG for the long-mode
          // transition.  We model only EFER; other MSRs are refused.
          // EFER.LME (bit 8) selects long-mode 4-level paging in
          // SipiTranslate; EFER.LMA (bit 10) is derived from LME|PG.
          //
          UINT32 Msr = S->Eax | (S->Edx << 16) | ((S->Ecx & 0xFFFF) << 0);
          (void)Msr;
          if (S->Ecx == 0xC0000080) {
            S->Efer = ((UINT64)S->Edx << 32) | (UINT64)S->Eax;
            S->Eip += (UINT32)(2 + PfxLen);
          } else {
            DEBUG ((DEBUG_WARN,
                    "[Sse42Hv] SIPI: WRMSR unsupported MSR 0x%x at %04x:%08x\n",
                    S->Ecx, S->Cs, S->Eip));
            return EFI_UNSUPPORTED;
          }
        } else if (Next == 0x32) {
          //
          // RDMSR (0F 32).  Expose EFER only.
          //
          if (S->Ecx == 0xC0000080) {
            S->Eax = (UINT32)S->Efer;
            S->Edx = (UINT32)(S->Efer >> 32);
            S->Eip += (UINT32)(2 + PfxLen);
          } else {
            DEBUG ((DEBUG_WARN,
                    "[Sse42Hv] SIPI: RDMSR unsupported MSR 0x%x at %04x:%08x\n",
                    S->Ecx, S->Cs, S->Eip));
            return EFI_UNSUPPORTED;
          }
        } else if (Next == 0x01) {
          //
          // 0F 01 /reg  - LGDT / LIDT / SGDT / SIDT / etc.  We model
          // LGDT (reg=2) and LIDT (reg=3), the only ones the trampoline
          // uses.
          //
          // The pseudo-descriptor is m16&32 (6 bytes): 16-bit Limit
          // followed by a 32-bit Base.  This is the form BOTH the
          // 0x66-prefixed (80386+) and the unprefixed 16-bit real-mode
          // instructions use for LGDT/LIDT - the 24-bit-base m16&24
          // form only existed on the 80286 and the SDM documents that
          // the 386+ LGDT always reads a 32-bit base.  So OpSize32
          // does not change the operand layout here; we always read
          // 2 (limit) + 4 (base) = 6 bytes.
          //
          ModRm = OpB[2];
          Reg   = (ModRm >> 3) & 7;
          Mod   = (ModRm >> 6) & 3;
          Rm    = ModRm & 7;
          if (Mod != 3) {
            //
            // SipiModRmAddr returns the segment-offset portion; in real
            // mode the linear address is DS<<4 + offset (DS is the
            // default segment for these ModR/M forms unless BP-based,
            // in which case SS - but we don't model segments, so DS is
            // always the default here).
            //
            // With the 0x67 address-size prefix (AddrSize32), the
            // ModR/M is decoded in 32-bit form - the real Win11 25H2
            // stub uses "66 67 0f 01 15 0c 00 00 00" (lgdt [disp32=0xC])
            // where ModR/M 0x15 = mod=00 rm=5 = [disp32].  We compute
            // the 32-bit address inline so the planted GDT pseudo-
            // descriptor at offset 0xC resolves correctly.
            //
            if (AddrSize32) {
              UINT32  Base32;
              switch (Rm) {
                case 0: Base32 = S->Eax; break;
                case 1: Base32 = S->Ecx; break;
                case 2: Base32 = S->Edx; break;
                case 3: Base32 = S->Ebx; break;
                case 4: Base32 = S->Esp; break;  // SIB would follow; not modelled
                case 5: Base32 = S->Ebp; break;
                case 6: Base32 = S->Esi; break;
                case 7: Base32 = S->Edi; break;
                default: Base32 = 0; break;
              }
              if (Mod == 0) {
                if (Rm == 5) {
                  // mod=00 rm=101 -> disp32 absolute (no base reg)
                  Addr = (UINT32)OpB[3] | ((UINT32)OpB[4] << 8) |
                         ((UINT32)OpB[5] << 16) | ((UINT32)OpB[6] << 24);
                  Consumed = 4;
                } else {
                  Addr = Base32;
                  Consumed = 0;
                }
              } else if (Mod == 1) {
                INT8  Disp8 = (INT8)OpB[3];
                Addr = Base32 + (UINT32)(INT32)Disp8;
                Consumed = 1;
              } else {  // Mod == 2
                INT32 Disp32 = (INT32)((UINT32)OpB[3] | ((UINT32)OpB[4] << 8) |
                                        ((UINT32)OpB[5] << 16) | ((UINT32)OpB[6] << 24));
                Addr = Base32 + (UINT32)Disp32;
                Consumed = 4;
              }
              Addr += ((UINT32)S->Ds << 4);
            } else {
              if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, FALSE, &OpB[3],
                                           &Consumed, 6, &Addr))) {
                return EFI_DEVICE_ERROR;
              }
            }
            if (Reg == 2) {
              //
              // LGDT m16:32 - 16-bit Limit, 32-bit Base.
              //
              if (EFI_ERROR (SipiReadLinearWord  (S, Addr, &T16)) ||
                  EFI_ERROR (SipiReadLinearDword (S, Addr + 2, &T32))) {
                return EFI_DEVICE_ERROR;
              }
              S->GdtrLimit = T16;
              S->GdtrBase  = T32;
            } else if (Reg == 3) {
              //
              // LIDT m16:32 - same layout.
              //
              if (EFI_ERROR (SipiReadLinearWord  (S, Addr, &T16)) ||
                  EFI_ERROR (SipiReadLinearDword (S, Addr + 2, &T32))) {
                return EFI_DEVICE_ERROR;
              }
              S->IdtrLimit = T16;
              S->IdtrBase  = T32;
            }
            S->Eip += (UINT32)(3 + PfxLen + Consumed);
          } else {
            return EFI_DEVICE_ERROR;
          }
        } else {
          DEBUG ((DEBUG_WARN,
                  "[Sse42Hv] SIPI: unhandled 2-byte opcode 0F %02x at %04x:%08x\n",
                  Next, S->Cs, S->Eip));
          return EFI_DEVICE_ERROR;
        }
        break;
      }

      //
      // 0x90  nop  (0x66 0x90 = xchg eax,eax = nop too)
      //
      case 0x90:
        S->Eip += (UINT32)(1 + PfxLen);
        break;

      //
      // 0xF4  hlt  - the trampoline is parking.  Stop.
      //
      case 0xF4:
        return EFI_DEVICE_ERROR;

      //
      // 0xF8  clc / 0xF9  stc / 0xFC  cld / 0xFD  std
      //
      case 0xF8: S->Flags &= ~FLG_CF; S->Eip += (UINT32)(1 + PfxLen); break;
      case 0xF9: S->Flags |=  FLG_CF; S->Eip += (UINT32)(1 + PfxLen); break;
      case 0xFC: S->Flags &= ~FLG_DF; S->Eip += (UINT32)(1 + PfxLen); break;
      case 0xFD: S->Flags |=  FLG_DF; S->Eip += (UINT32)(1 + PfxLen); break;

      //
      // 0xFA  cli / 0xFB  sti  - the trampoline masks interrupts.
      //
      case 0xFA: S->Flags &= ~FLG_IF; S->Eip += (UINT32)(1 + PfxLen); break;
      case 0xFB: S->Flags |=  FLG_IF; S->Eip += (UINT32)(1 + PfxLen); break;

      //
      // 0x8E /r  mov sreg, r/m16  - load a segment register.
      //   reg field selects the segment: 0=ES, 1=CS, 2=SS, 3=DS, 4=FS, 5=GS
      // (0x66 has no effect on segment-register loads - they're always 16-bit)
      //
      case 0x8E: {
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          T16 = (UINT16)*SipiRegPtr (S, Rm);
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 2, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (EFI_ERROR (SipiReadLinearWord (S, Addr, &T16))) return EFI_DEVICE_ERROR;
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        switch (Reg) {
          case 0: S->Es = T16; break;
          case 1: S->Cs = T16; break;
          case 2: S->Ss = T16; break;
          case 3: S->Ds = T16; break;
          case 4: S->Fs = T16; break;
          case 5: S->Gs = T16; break;
          default: return EFI_DEVICE_ERROR;
        }
        break;
      }

      //
      // 0x8C /r  mov r/m16, sreg  - read a segment register.
      //
      case 0x8C: {
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        //
        // reg field 6 and 7 are reserved for `mov r/m, Sreg` and must
        // not be accepted (0x8E already rejects them below; match that
        // fail-closed behaviour here rather than silently returning 0).
        //
        if (Reg >= 6) {
          DEBUG ((DEBUG_WARN,
                  "[Sse42Hv] SIPI: 0x8C reg=%d (reserved segment register) at %04x:%08x\n",
                  Reg, S->Cs, S->Eip));
          return EFI_DEVICE_ERROR;
        }
        switch (Reg) {
          case 0: T16 = S->Es; break;
          case 1: T16 = S->Cs; break;
          case 2: T16 = S->Ss; break;
          case 3: T16 = S->Ds; break;
          case 4: T16 = S->Fs; break;
          case 5: T16 = S->Gs; break;
          default: return EFI_DEVICE_ERROR;  // unreachable (guarded above)
        }
        if (Mod == 3) {
          if (OpSize32) { *SipiRegPtr (S, Rm) = T16; }
          else          { *(UINT16 *)SipiRegPtr (S, Rm) = T16; }
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 2, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (EFI_ERROR (SipiWriteLinearWord (S, Addr, T16))) return EFI_DEVICE_ERROR;
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        break;
      }

      //
      // Batch H (v0.25.10): missing real-mode opcodes that AP
      // trampolines routinely use.  A1: CALL rel16/32 (0xE8), IRET
      // (0xCF), INT imm8 (0xCD).  A4: LEA (0x8D).  A6: TEST r/m,r
      // (0x85), TEST AL/eAX,imm (0xA8/0xA9).  A7: F6/F7 group
      // (TEST/NOT/NEG/INC/DEC/MUL/IMUL/DIV/IDIV).  A8: FE group
      // (INC/DEC m8) and FF group /0 /1 /2 /4 /6.
      //
      case 0xE8: {   // CALL rel16/rel32 - push return IP, jump
        //
        // OpB points at the opcode byte, so the displacement starts at
        // OpB[1].  Reading it from OpB[2] skipped a byte and sent the call
        // to a target derived from the following instruction.
        //
        INT32   Rel = (INT32)(INT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
        UINT32  Ret;
        UINT16  Sp;
        UINT32  Lin;
        UINTN   InsnLen;
        if (OpSize32) {
          Rel = (INT32)((UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                          ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24));
          InsnLen = 5;
        } else {
          InsnLen = 3;
        }
        Ret = S->Eip + (UINT32)(InsnLen + PfxLen);
        Sp = (UINT16)(S->Esp & 0xFFFFu);
        Sp -= (UINT16)(OpSize32 ? 4 : 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp,
                                        OpSize32 ? 4u : 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          if (EFI_ERROR (SipiWriteLinearDword (S, Lin, Ret))) return EFI_DEVICE_ERROR;
        } else {
          if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)Ret))) return EFI_DEVICE_ERROR;
        }
        S->Eip = (UINT32)((INT64)S->Eip + (INT64)(InsnLen + PfxLen) + Rel);
        //
        // v21 audit: in real mode IP is 16 bits and wraps inside the 64 KiB
        // segment.  The INT64 sum above is wide enough to carry a borrow
        // below bit 15 and the cast to UINT32 keeps those bits, so a backward
        // `call rel16` from e.g. 0x0010 to 0xFFF0 used to leave 0xFFFFFFF0 in
        // Eip; the next fetch then failed SipiResolveLinear's 0xFFFF segment-
        // limit check instead of wrapping.  Mask to the 16-bit IP here (the
        // return address pushed above is already stored as a word).  Only the
        // !OpSize32 form wraps: `call rel32` is the 32-bit-offset form.
        //
        if (!OpSize32) {
          S->Eip &= 0xFFFFu;
        }
        break;
      }

      case 0xCF: {   // IRET - pop IP, CS, FLAGS (real-mode 16-bit form)
        UINT16  Sp   = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        UINT16  NewIp, NewCs, NewFlags;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, Lin, &NewIp))) return EFI_DEVICE_ERROR;
        Sp += 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, Lin, &NewCs))) return EFI_DEVICE_ERROR;
        Sp += 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, Lin, &NewFlags))) return EFI_DEVICE_ERROR;
        Sp += 2;
        S->Esp   = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip   = NewIp;
        S->Cs    = NewCs;
        S->Flags = NewFlags;
        break;
      }

      case 0xCD: {   // INT imm8 - push FLAGS, CS, IP; load from IVT
        UINT8   Vec = OpB[1];
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Lin;
        UINT32  Iv;
        UINT16  NewIp, NewCs;
        UINT32  RetIp;
        // IVT entry at 0:vec*4 (4 bytes: IP16, CS16).  An IVT entry is
        // 4-byte aligned and each half is read as a separate word, so a
        // page-spanning read is impossible here (physical memory is
        // contiguous anyway).
        Iv = (UINT32)Vec * 4u;
        if (!SipiIsHostAddrSafe (Iv, 4, FALSE)) return EFI_DEVICE_ERROR;
        NewIp = *(UINT16 *)(UINTN)Iv;
        NewCs = *(UINT16 *)((UINTN)Iv + 2);
        // K4 (v0.25.10 fix): the return IP is the address AFTER the
        // INT instruction (2 bytes: CD nn, plus any prefix bytes).
        // The prior code pushed S->Eip itself, which is the address of
        // INT - on IRET the trampoline would re-execute INT in an
        // infinite loop.  Push Eip + 2 + PfxLen.
        RetIp = S->Eip + (UINT32)(2 + PfxLen);
        // Push FLAGS, CS, IP
        Sp -= 2; S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, S->Flags))) return EFI_DEVICE_ERROR;
        Sp -= 2; S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, S->Cs))) return EFI_DEVICE_ERROR;
        Sp -= 2; S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2u, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)RetIp))) return EFI_DEVICE_ERROR;
        S->Flags &= ~FLG_IF;     // INT clears IF (real-mode int gate)
        S->Eip = NewIp;
        S->Cs  = NewCs;
        break;
      }

      case 0x8D: {   // LEA r16/r32, m - compute effective address (offset) only
        BOOLEAN UseSs;
        UINT32  Offset;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          // LEA with register source is undefined; treat as no-op.
          S->Eip += (UINT32)(2 + PfxLen);
          break;
        }
        //
        // K7 (v0.25.10 fix): LEA computes the EFFECTIVE ADDRESS OFFSET
        // (the ModR/M displacement, without the segment base).  The
        // prior code called SipiMemAddr which returns segment_base +
        // offset (a linear address), and passed AccessSize to a bounds
        // check that LEA does not need.  Use SipiModRmAddr directly to
        // get just the offset.  Store the offset (zero-extended to
        // 32-bit; masked to 16-bit if 0x66 not present) into the GPR.
        //
        Offset = SipiModRmAddr (S, Mod, Rm, AddrSize32, &OpB[2], &Consumed, &UseSs);
        *SipiRegPtr (S, Reg) = OpSize32 ? Offset : (UINT16)Offset;
        S->Eip += (UINT32)(2 + PfxLen + Consumed);
        break;
      }

      case 0x85: {   // TEST r/m, r - set ZF/SF, discard result
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        {
          UINT32  A = *SipiRegPtr (S, Reg);
          UINT32  B;
          if (Mod == 3) {
            B = *SipiRegPtr (S, Rm);
            S->Eip += (UINT32)(2 + PfxLen);
          } else {
            if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                         &Consumed, OpSize32 ? 4 : 2, &Addr))) {
              return EFI_DEVICE_ERROR;
            }
            if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &B))) return EFI_DEVICE_ERROR; }
            else          { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; B = W; }
            S->Eip += (UINT32)(2 + PfxLen + Consumed);
          }
          //
          // TEST must operate at the *operand* size: using the 32-bit
          // ALU on a 16-bit TEST looked at bits 31:16 that the guest does
          // not see, so `test ax,ax` on AX = 0 reported ZF = 0.
          //
          if (OpSize32) {
            SipiAlu (4, A, B, &S->Flags, TRUE);        // op 4 = AND
          } else {
            SipiAlu16 (4, (UINT16)A, (UINT16)B, &S->Flags);
          }
        }
        break;
      }

      case 0xA8: {   // TEST AL, imm8
        UINT8  Imm8 = OpB[1];
        SipiAlu8 (4, (UINT8)S->Eax, Imm8, &S->Flags);
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }
      case 0xA9: {   // TEST eAX, imm16/32
        if (OpSize32) {
          UINT32 Imm = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                       ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          SipiAlu (4, S->Eax, Imm, &S->Flags, TRUE);
          S->Eip += (UINT32)(5 + PfxLen);
        } else {
          UINT16 Imm = (UINT16)OpB[1] | ((UINT16)OpB[2] << 8);
          SipiAlu16 (4, (UINT16)S->Eax, Imm, &S->Flags);
          S->Eip += (UINT32)(3 + PfxLen);
        }
        break;
      }

      //
      // F6/F7 group: /0 TEST r/m, imm ; /2 NOT ; /3 NEG ; /4 MUL ;
      // /5 IMUL ; /6 DIV ; /7 IDIV.  (/1 is undefined on most CPUs.)
      //
      case 0xF6:
      case 0xF7: {
        UINT8   SubOp;
        UINT32  Operand;
        UINTN   InsnLen;
        BOOLEAN IsByte = (Op == 0xF6);
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        SubOp = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          Operand = IsByte ? (SipiReadByteViaReg (S, Rm)) : *SipiRegPtr (S, Rm);
          InsnLen = 2 + PfxLen;
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, IsByte ? 1 : (OpSize32 ? 4 : 2), &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (IsByte) { UINT8 V; if (EFI_ERROR (SipiReadLinearByte (S, Addr, &V))) return EFI_DEVICE_ERROR; Operand = V; }
          else if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, Addr, &Operand))) return EFI_DEVICE_ERROR; }
          else { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR; Operand = W; }
          InsnLen = 2 + PfxLen + Consumed;
        }
        switch (SubOp) {
          case 0: { // TEST r/m, imm
            UINT32 Imm;
            if (IsByte) { Imm = OpB[2 + (Mod==3?0:Consumed)]; InsnLen += 1; }
            else if (OpSize32) { Imm = (UINT32)OpB[2+(Mod==3?0:Consumed)] | ((UINT32)OpB[3+(Mod==3?0:Consumed)]<<8) | ((UINT32)OpB[4+(Mod==3?0:Consumed)]<<16) | ((UINT32)OpB[5+(Mod==3?0:Consumed)]<<24); InsnLen += 4; }
            else { Imm = (UINT16)OpB[2+(Mod==3?0:Consumed)] | ((UINT16)OpB[3+(Mod==3?0:Consumed)]<<8); InsnLen += 2; }
            if (IsByte) SipiAlu8 (4, (UINT8)Operand, (UINT8)Imm, &S->Flags);
            else if (OpSize32) SipiAlu (4, Operand, Imm, &S->Flags, TRUE);
            else SipiAlu16 (4, (UINT16)Operand, (UINT16)Imm, &S->Flags);
            break;
          }
          case 2: { // NOT r/m (no flags)
            UINT32 R = ~Operand;
            SipiStoreRmOrReg (S, Mod, Rm, IsByte, OpSize32, R, Addr);
            break;
          }
          case 3: { // NEG r/m (sets CF/SF/ZF)
            UINT32 R = (UINT32)(0 - Operand);
            S->Flags &= ~(FLG_CF | FLG_ZF | FLG_SF);
            if (Operand != 0) S->Flags |= FLG_CF;
            if (R == 0)       S->Flags |= FLG_ZF;
            if (R & (IsByte ? 0x80 : (OpSize32 ? 0x80000000 : 0x8000))) S->Flags |= FLG_SF;
            SipiStoreRmOrReg (S, Mod, Rm, IsByte, OpSize32, R, Addr);
            break;
          }
          case 4: { // MUL - AX = AL * r/m8 ; DX:AX = AX * r/m16 ; EDX:EAX = EAX * r/m32
            // K7 (v0.25.10 fix): set CF/OF per SDM (both set iff the
            // upper half of the result is nonzero).  A trampoline that
            // does `mul reg; jnc fits` depends on this.
            UINT32 Upper = 0;
            if (IsByte) { UINT16 P = (UINT16)((UINT8)S->Eax * (UINT8)Operand); S->Eax = (S->Eax & ~0xFFFFu) | P; Upper = (P >> 8) & 0xFF; }
            else if (OpSize32) { UINT64 P = (UINT64)S->Eax * (UINT64)Operand; S->Eax = (UINT32)P; S->Edx = (UINT32)(P >> 32); Upper = (UINT32)S->Edx; }
            else { UINT32 P = (UINT32)(UINT16)S->Eax * (UINT32)(UINT16)Operand; S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)P; S->Edx = (S->Edx & ~0xFFFFu) | (UINT16)(P >> 16); Upper = (UINT16)(P >> 16); }
            S->Flags &= ~(FLG_CF | FLG_OF);
            if (Upper != 0) { S->Flags |= FLG_CF | FLG_OF; }
            break;
          }
          case 5: { // IMUL (signed) - set CF/OF iff result doesn't fit in low half
            UINT32 Upper = 0;
            if (IsByte) { INT16 P = (INT8)S->Eax * (INT8)Operand; S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)P; Upper = ((INT8)(P >> 8) != (INT8)P) ? 1 : 0; }
            else if (OpSize32) { INT64 P = (INT32)S->Eax * (INT32)Operand; S->Eax = (UINT32)P; S->Edx = (UINT32)((UINT64)P >> 32); Upper = ((INT32)S->Edx != (INT32)P) ? 1 : 0; }
            else { INT32 P = (INT16)S->Eax * (INT16)Operand; S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)P; S->Edx = (S->Edx & ~0xFFFFu) | (UINT16)(P >> 16); Upper = ((INT16)(P >> 16) != (INT16)P) ? 1 : 0; }
            S->Flags &= ~(FLG_CF | FLG_OF);
            if (Upper != 0) { S->Flags |= FLG_CF | FLG_OF; }
            break;
          }
          case 6: { // DIV (unsigned)
            if (IsByte) { if (Operand == 0) return EFI_DEVICE_ERROR; UINT16 A = (UINT16)S->Eax; S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)((A / (UINT8)Operand) | ((A % (UINT8)Operand) << 8)); }
            else if (OpSize32) { if (Operand == 0) return EFI_DEVICE_ERROR; UINT64 D = ((UINT64)S->Edx << 32) | S->Eax; S->Eax = (UINT32)(D / Operand); S->Edx = (UINT32)(D % Operand); }
            else { if (Operand == 0) return EFI_DEVICE_ERROR; UINT32 D = (S->Edx << 16) | (S->Eax & 0xFFFFu); UINT16 Q = (UINT16)(D / (UINT16)Operand); S->Eax = (S->Eax & ~0xFFFFu) | Q; S->Edx = (S->Edx & ~0xFFFFu) | (UINT16)(D % (UINT16)Operand); }
            break;
          }
          case 7: { // IDIV (signed, simplified)
            if (IsByte) { if (Operand == 0) return EFI_DEVICE_ERROR; INT16 A = (INT16)(S->Eax & 0xFFFFu); INT8 Q = (INT8)(A / (INT8)Operand); INT8 Rm2 = (INT8)(A % (INT8)Operand); S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)(((UINT8)Q) | ((UINT16)(UINT8)Rm2 << 8)); }
            else if (OpSize32) { if (Operand == 0) return EFI_DEVICE_ERROR; INT64 D = (INT64)(((UINT64)S->Edx << 32) | S->Eax); S->Eax = (UINT32)(D / (INT32)Operand); S->Edx = (UINT32)(D % (INT32)Operand); }
            else { if (Operand == 0) return EFI_DEVICE_ERROR; INT32 D = (INT32)((S->Edx << 16) | (S->Eax & 0xFFFFu)); S->Eax = (S->Eax & ~0xFFFFu) | (UINT16)(D / (INT16)Operand); S->Edx = (S->Edx & ~0xFFFFu) | (UINT16)(D % (INT16)Operand); }
            break;
          }
          default: return EFI_DEVICE_ERROR;
        }
        S->Eip += (UINT32)InsnLen;
        break;
      }

      //
      // FE group: /0 INC m8 ; /1 DEC m8
      //
      //
      // 0x00/0x02 .. 0x38/0x3A  the 8-bit ALU register/memory forms.
      //
      // Only the word/dword forms (+1/+3) existed, so `add al, bl` or
      // `cmp byte [..], al` halted the AP.  Same decode as the word forms
      // with a byte operand and no immediate.
      //
      case 0x00: case 0x02:
      case 0x08: case 0x0A:
      case 0x10: case 0x12:
      case 0x18: case 0x1A:
      case 0x20: case 0x22:
      case 0x28: case 0x2A:
      case 0x30: case 0x32:
      case 0x38: case 0x3A: {
        UINT8   AluOp   = (UINT8)((Op >> 3) & 7);
        BOOLEAN DstIsRm = (Op & 0x02) == 0;
        UINT32  DstVal;
        UINT32  SrcVal;
        UINT8   R8;

        ModRm  = OpB[1];
        Mod    = (ModRm >> 6) & 3;
        Reg    = (ModRm >> 3) & 7;
        Rm     = ModRm & 7;
        SrcVal = *SipiRegPtr (S, Reg);
        if (Mod == 3) {
          if (DstIsRm) {
            DstVal = *SipiRegPtr (S, Rm);
          } else {
            DstVal = *SipiRegPtr (S, Reg);
            SrcVal = *SipiRegPtr (S, Rm);
          }
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 1, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (DstIsRm) {
            UINT8 B8;
            if (EFI_ERROR (SipiReadLinearByte (S, Addr, &B8))) return EFI_DEVICE_ERROR;
            DstVal = B8;
          } else {
            UINT8 B8;
            DstVal = *SipiRegPtr (S, Reg);
            if (EFI_ERROR (SipiReadLinearByte (S, Addr, &B8))) return EFI_DEVICE_ERROR;
            SrcVal = B8;
          }
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        R8 = SipiAlu8 (AluOp, (UINT8)DstVal, (UINT8)SrcVal, &S->Flags);
        if (AluOp != 7) {                       /* CMP discards */
          //
          // The destination is memory only when the opcode selects the
          // r/m operand as destination *and* the ModR/M form is memory.
          // Testing Mod alone sent the result of `adc al,[mem]` to memory
          // and left the register untouched.
          //
          if (DstIsRm && Mod != 3) {
            if (EFI_ERROR (SipiWriteLinearByte (S, Addr, R8))) return EFI_DEVICE_ERROR;
          } else {
            UINT32 *P = SipiRegPtr (S, DstIsRm ? Rm : Reg);
            *P = (*P & 0xFFFFFF00u) | (UINT32)R8;
          }
        }
        break;
      }

      //
      // 0x84 TEST r/m8, r8
      //
      case 0x84: {
        UINT8  A8;
        UINT8  B8;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        A8    = (UINT8)*SipiRegPtr (S, Rm);
        B8    = (UINT8)*SipiRegPtr (S, Reg);
        if (Mod == 3) {
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 1, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (EFI_ERROR (SipiReadLinearByte (S, Addr, &A8))) return EFI_DEVICE_ERROR;
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        SipiAlu8 (4, A8, B8, &S->Flags);
        break;
      }

      //
      // 0x40..0x4F  inc r16/r32 / dec r16/r32
      //
      // One-byte forms used constantly by hand-written trampolines, and
      // previously unhandled - which halts the AP rather than degrading.
      // Flags: everything except CF, which is preserved.
      //
      case 0x40: case 0x41: case 0x42: case 0x43:
      case 0x44: case 0x45: case 0x46: case 0x47:
      case 0x48: case 0x49: case 0x4A: case 0x4B:
      case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        UINT8   Index   = Op & 7;
        BOOLEAN Dec     = (Op & 8) != 0;
        UINT16  SavedCf = (UINT16)(S->Flags & FLG_CF);
        UINT32 *R       = SipiRegPtr (S, Index);

        if (OpSize32) {
          *R = SipiAlu (Dec ? 5 : 0, *R, 1, &S->Flags, TRUE);
        } else {
          UINT32  Wide = *R;
          UINT16  R16  = SipiAlu16 (Dec ? 5 : 0, (UINT16)Wide, 1, &S->Flags);
          *R = (Wide & 0xFFFF0000u) | (UINT32)R16;
        }
        S->Flags = (UINT16)((S->Flags & (UINT16)~FLG_CF) | SavedCf);
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x80 / 0x82  group 1, r/m8, imm8.  Same operation set as 0x83 but
      // the destination is a byte and the immediate is NOT sign-extended
      // (it is already the operand).  Only the word form 0x83 existed, so
      // `or byte ptr [...], imm8` halted the AP.
      //
      case 0x80:
      case 0x82: {
        UINT8   AluOp;
        UINT8   Imm8;
        UINT32  DstVal;
        UINT8   R8;
        ModRm  = OpB[1];
        Mod    = (ModRm >> 6) & 3;
        AluOp  = (ModRm >> 3) & 7;
        Rm     = ModRm & 7;
        if (Mod == 3) {
          Imm8   = OpB[2];
          DstVal = *SipiRegPtr (S, Rm) & 0xFF;
          S->Eip += (UINT32)(3 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 1, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          Imm8 = OpB[2 + Consumed];
          {
            UINT8 B8;
            if (EFI_ERROR (SipiReadLinearByte (S, Addr, &B8))) return EFI_DEVICE_ERROR;
            DstVal = B8;
          }
          S->Eip += (UINT32)(3 + PfxLen + Consumed);
        }
        R8 = SipiAlu8 (AluOp, (UINT8)DstVal, Imm8, &S->Flags);
        if (AluOp != 7) {                      /* CMP discards */
          if (Mod == 3) {
            UINT32 *P = SipiRegPtr (S, Rm);
            *P = (*P & 0xFFFFFF00u) | (UINT32)R8;
          } else {
            if (EFI_ERROR (SipiWriteLinearByte (S, Addr, R8))) return EFI_DEVICE_ERROR;
          }
        }
        break;
      }

      //
      // 0x68 push imm16/imm32, 0x6A push imm8 (sign-extended to the operand
      // size).  Common in trampolines that build a far-call frame.
      //
      case 0x68:
      case 0x6A: {
        UINT32  Val;
        UINT16  Sp;
        UINT32  Lin;
        if (Op == 0x6A) {
          Val = (UINT32)(INT32)(INT8)OpB[1];
          S->Eip += (UINT32)(2 + PfxLen);
        } else if (OpSize32) {
          Val = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          S->Eip += (UINT32)(5 + PfxLen);
        } else {
          Val = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          S->Eip += (UINT32)(3 + PfxLen);
        }
        Sp  = (UINT16)(S->Esp & 0xFFFFu);
        Sp -= (UINT16)(OpSize32 ? 4 : 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp,
                                        OpSize32 ? 4u : 2u, &Lin))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          if (EFI_ERROR (SipiWriteLinearDword (S, Lin, Val))) return EFI_DEVICE_ERROR;
        } else {
          if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)Val))) return EFI_DEVICE_ERROR;
        }
        break;
      }

      //
      // 0x8F /0  pop r/m16/32.
      //
      case 0x8F: {
        UINT16  Sp;
        UINT32  Val;
        UINT32  Linear;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Rm    = ModRm & 7;
        if (((ModRm >> 3) & 7) != 0) {
          return EFI_DEVICE_ERROR;
        }
        Sp = (UINT16)(S->Esp & 0xFFFFu);
        if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp,
                                          OpSize32 ? 4u : 2u, &Linear))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          UINT32 D32;
          if (EFI_ERROR (SipiReadLinearDword (S, Linear, &D32))) return EFI_DEVICE_ERROR;
          Val = D32;
        } else {
          UINT16 W16;
          if (EFI_ERROR (SipiReadLinearWord (S, Linear, &W16))) return EFI_DEVICE_ERROR;
          Val = W16;
        }
        Sp += (UINT16)(OpSize32 ? 4 : 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (Mod == 3) {
          UINT32 *P = SipiRegPtr (S, Rm);
          if (OpSize32) { *P = Val; }
          else          { *P = (*P & 0xFFFF0000u) | (UINT32)(UINT16)Val; }
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, OpSize32 ? 4 : 2, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (OpSize32) {
            if (EFI_ERROR (SipiWriteLinearDword (S, Addr, Val))) return EFI_DEVICE_ERROR;
          } else {
            if (EFI_ERROR (SipiWriteLinearWord (S, Addr, (UINT16)Val))) return EFI_DEVICE_ERROR;
          }
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        break;
      }

      //
      // 0x98 CBW/CWDE, 0x99 CWD/CDQ, 0x9E SAHF, 0x9F LAHF
      //
      case 0x98: {   /* CBW: AL -> AX;  CWDE: AX -> EAX */
        if (OpSize32) {
          S->Eax = (UINT32)(INT32)(INT16)(UINT16)S->Eax;
        } else {
          S->Eax = (S->Eax & 0xFFFF0000u) |
                   (UINT32)(UINT16)(INT16)(INT8)(UINT8)S->Eax;
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x99: {   /* CWD: AX -> DX:AX;  CDQ: EAX -> EDX:EAX */
        if (OpSize32) {
          S->Edx = ((INT32)S->Eax < 0) ? 0xFFFFFFFFu : 0u;
        } else {
          UINT16 Fill = ((INT16)(UINT16)S->Eax < 0) ? 0xFFFFu : 0x0000u;
          S->Edx = (S->Edx & 0xFFFF0000u) | (UINT32)Fill;
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x9E: {   /* SAHF */
        UINT8 Ah = (UINT8)((S->Eax >> 8) & 0xFF);
        S->Flags &= (UINT16)~(FLG_CF | FLG_PF | FLG_AF | FLG_ZF | FLG_SF);
        if (Ah & 0x01) S->Flags |= FLG_CF;
        if (Ah & 0x04) S->Flags |= FLG_PF;
        if (Ah & 0x10) S->Flags |= FLG_AF;
        if (Ah & 0x40) S->Flags |= FLG_ZF;
        if (Ah & 0x80) S->Flags |= FLG_SF;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x9F: {   /* LAHF */
        UINT8 Ah = 0x02;                 /* bit 1 is always set */
        if (S->Flags & FLG_CF) Ah |= 0x01;
        if (S->Flags & FLG_PF) Ah |= 0x04;
        if (S->Flags & FLG_AF) Ah |= 0x10;
        if (S->Flags & FLG_ZF) Ah |= 0x40;
        if (S->Flags & FLG_SF) Ah |= 0x80;
        S->Eax = (S->Eax & 0xFFFF00FFu) | ((UINT32)Ah << 8);
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x81  group 1, r/m16/32, imm16/imm32 (not sign-extended)
      //
      case 0x81: {
        UINT8   AluOp;
        UINT32  Imm;
        UINT32  DstVal;
        UINT32  Res;
        ModRm  = OpB[1];
        Mod    = (ModRm >> 6) & 3;
        AluOp  = (ModRm >> 3) & 7;
        Rm     = ModRm & 7;
        if (Mod == 3) {
          Imm    = OpSize32
                     ? ((UINT32)OpB[2] | ((UINT32)OpB[3] << 8) |
                        ((UINT32)OpB[4] << 16) | ((UINT32)OpB[5] << 24))
                     : (UINT32)((UINT16)OpB[2] | ((UINT16)OpB[3] << 8));
          DstVal = *SipiRegPtr (S, Rm);
          S->Eip += (UINT32)((OpSize32 ? 6 : 4) + PfxLen);
        } else {
          UINT32  AccessSize = OpSize32 ? 4 : 2;
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, AccessSize, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (OpSize32) {
            Imm = (UINT32)OpB[2 + Consumed] | ((UINT32)OpB[3 + Consumed] << 8) |
                  ((UINT32)OpB[4 + Consumed] << 16) | ((UINT32)OpB[5 + Consumed] << 24);
            if (EFI_ERROR (SipiReadLinearDword (S, Addr, &DstVal))) return EFI_DEVICE_ERROR;
          } else {
            Imm = (UINT32)((UINT16)OpB[2 + Consumed] |
                           ((UINT16)OpB[3 + Consumed] << 8));
            {
              UINT16 W;
              if (EFI_ERROR (SipiReadLinearWord (S, Addr, &W))) return EFI_DEVICE_ERROR;
              DstVal = W;
            }
          }
          S->Eip += (UINT32)((OpSize32 ? 6 : 4) + PfxLen + Consumed);
        }
        if (OpSize32) {
          Res = SipiAlu (AluOp, DstVal, Imm, &S->Flags, TRUE);
        } else {
          Res = (DstVal & 0xFFFF0000u) |
                (UINT32)SipiAlu16 (AluOp, (UINT16)DstVal, (UINT16)Imm, &S->Flags);
        }
        if (AluOp != 7) {
          if (Mod == 3) {
            if (OpSize32) {
              *SipiRegPtr (S, Rm) = Res;
            } else {
              UINT32 *P = SipiRegPtr (S, Rm);
              *P = (*P & 0xFFFF0000u) | (Res & 0xFFFFu);
            }
          } else {
            if (OpSize32) {
              if (EFI_ERROR (SipiWriteLinearDword (S, Addr, Res))) return EFI_DEVICE_ERROR;
            } else {
              if (EFI_ERROR (SipiWriteLinearWord (S, Addr, (UINT16)Res))) return EFI_DEVICE_ERROR;
            }
          }
        }
        break;
      }

      //
      // 0xC0 (byte, imm8) / 0xD0 (byte, 1) / 0xD2 (byte, CL) / 0xD3 (CL)
      // The 0xC1 / 0xD1 16- and 32-bit forms are handled separately.
      //
      case 0xC0: case 0xD0: case 0xD2: case 0xD3: {
        UINT8   Count8;
        UINTN   Sz;
        BOOLEAN IsMem;

        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        Sz    = (Op == 0xC0 || Op == 0xD0 || Op == 0xD2)
                  ? 1
                  : (OpSize32 ? 4 : 2);
        IsMem = (Mod != 3);
        Addr  = 0;   // only meaningful for the memory form
        if (IsMem) {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, (UINT32)Sz, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
        } else {
          Consumed = 0;
        }
        if (Op == 0xC0) {
          Count8 = OpB[2 + Consumed] & 0x1F;
          S->Eip += (UINT32)(3 + PfxLen + Consumed);
        } else if (Op == 0xD0) {
          Count8 = 1;
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        } else if (Op == 0xD2) {
          Count8 = (UINT8)(S->Ecx & 0xFF);
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        } else {
          Count8 = (UINT8)(S->Ecx & 0xFF);
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        if (EFI_ERROR (SipiShiftRm (S, IsMem, Rm, (UINT8)Reg, Addr, Sz, Count8))) {
          return EFI_DEVICE_ERROR;
        }
        break;
      }

      //
      // 0xCC INT3, 0xCE INTO: no debugger and no OF trap in the guest.
      // Treat both as one-byte NOPs rather than halting the AP.
      //
      case 0xCC:
      case 0xCE: {
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xC2 ret imm16, 0xCA retf imm16, 0xC8 enter,
      // 0x9A call far ptr16:16/32, 0x60 pusha/pushad, 0x61 popa/popad,
      // 0xD6 salc, 0xE4-0xE7 in/out imm8.
      //
      case 0xC2: {   /* ret imm16: pop IP, then SP += imm16 */
        UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  L;
        UINT16  Imm = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
        if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp, 2, &L))) return EFI_DEVICE_ERROR;
        {
          UINT16 Ip;
          if (EFI_ERROR (SipiReadLinearWord (S, L, &Ip))) return EFI_DEVICE_ERROR;
          //
          // G (Windows-critical): RET imm16 pops IP and then adds imm16 to
          // SP.  The prior code added Imm to EIP as well, so every return
          // from a stack frame with arguments landed Imm bytes past the
          // return address.
          //
          S->Eip = (UINT32)Ip;
        }
        Sp = (UINT16)(Sp + 2 + Imm);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        break;
      }
      case 0xCA: {   /* retf imm16: pop IP, pop CS, then SP += imm16 */
        UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  L;
        UINT16  Ip;
        UINT16  Cs;
        UINT16  Imm = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
        if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp, 4, &L))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, L, &Ip))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, L + 2, &Cs))) return EFI_DEVICE_ERROR;
        S->Eip = (UINT32)Ip;
        S->Cs  = Cs;
        Sp = (UINT16)(Sp + 4 + Imm);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        break;
      }
      case 0xC8: {   /* enter imm16, imm8 (nesting level 0) */
        UINT16  Sp  = (UINT16)(S->Esp & 0xFFFFu);
        UINT16  Alloc = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
        UINT32  Lin;
        Sp -= 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)S->Ebp))) return EFI_DEVICE_ERROR;
        S->Ebp = (S->Ebp & 0xFFFF0000u) | (UINT32)Sp;
        Sp = (UINT16)(Sp - Alloc);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(4 + PfxLen);
        break;
      }
      case 0x9A: {   /* call far: push CS, push return IP, jump */
        UINT32  NewIp;
        UINT16  NewCs;
        UINT16  Sp;
        UINT32  Lin;
        if (OpSize32) {
          NewIp = (UINT32)OpB[1] | ((UINT32)OpB[2] << 8) |
                  ((UINT32)OpB[3] << 16) | ((UINT32)OpB[4] << 24);
          NewCs = (UINT16)((UINT16)OpB[5] | ((UINT16)OpB[6] << 8));
          S->Eip += (UINT32)(7 + PfxLen);
        } else {
          NewIp = (UINT16)((UINT16)OpB[1] | ((UINT16)OpB[2] << 8));
          NewCs = (UINT16)((UINT16)OpB[3] | ((UINT16)OpB[4] << 8));
          S->Eip += (UINT32)(5 + PfxLen);
        }
        Sp = (UINT16)(S->Esp & 0xFFFFu);
        Sp -= 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, S->Cs))) return EFI_DEVICE_ERROR;
        Sp -= 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)S->Eip))) return EFI_DEVICE_ERROR;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Cs  = NewCs;
        S->Eip = NewIp;
        if ((S->Cr0 & BIT0) != 0) {
          return EFI_SUCCESS;          /* far call crossed into protected mode */
        }
        break;
      }
      case 0x60: {   /* pusha/pushad */
        UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  Regs[8];
        UINTN   i;
        UINT32  OrigSp = S->Esp;
        Regs[0] = S->Eax; Regs[1] = S->Ecx; Regs[2] = S->Edx; Regs[3] = S->Ebx;
        Regs[4] = OrigSp; Regs[5] = S->Ebp; Regs[6] = S->Esi; Regs[7] = S->Edi;
        for (i = 0; i < 8; i++) {
          UINT32 Lin;
          Sp -= (UINT16)(OpSize32 ? 4 : 2);
          if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp,
                                          OpSize32 ? 4u : 2u, &Lin))) {
            return EFI_DEVICE_ERROR;
          }
          if (OpSize32) {
            if (EFI_ERROR (SipiWriteLinearDword (S, Lin, Regs[i]))) return EFI_DEVICE_ERROR;
          } else {
            if (EFI_ERROR (SipiWriteLinearWord (S, Lin, (UINT16)Regs[i]))) return EFI_DEVICE_ERROR;
          }
        }
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x61: {   /* popa/popad (the SP slot is discarded) */
        UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  V;
        UINTN   i;
        static const UINT8 kOrder[8] = { 7, 6, 5, 3, 2, 1, 0, 4 }; /* DI SI BP BX DX CX AX - */
        for (i = 0; i < 8; i++) {
          UINT32 L;
          if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp,
                                            OpSize32 ? 4u : 2u, &L))) {
            return EFI_DEVICE_ERROR;
          }
          if (OpSize32) { if (EFI_ERROR (SipiReadLinearDword (S, L, &V))) return EFI_DEVICE_ERROR; }
          else { UINT16 W; if (EFI_ERROR (SipiReadLinearWord (S, L, &W))) return EFI_DEVICE_ERROR; V = W; }
          Sp = (UINT16)(Sp + (OpSize32 ? 4 : 2));
          if (i == 7) break;                    /* position 7 is SP: skip */
          switch (kOrder[i]) {
            case 0: S->Eax = OpSize32 ? V : ((S->Eax & 0xFFFF0000u) | (V & 0xFFFF)); break;
            case 1: S->Ecx = OpSize32 ? V : ((S->Ecx & 0xFFFF0000u) | (V & 0xFFFF)); break;
            case 2: S->Edx = OpSize32 ? V : ((S->Edx & 0xFFFF0000u) | (V & 0xFFFF)); break;
            case 3: S->Ebx = OpSize32 ? V : ((S->Ebx & 0xFFFF0000u) | (V & 0xFFFF)); break;
            case 5: S->Ebp = OpSize32 ? V : ((S->Ebp & 0xFFFF0000u) | (V & 0xFFFF)); break;
            case 6: S->Esi = OpSize32 ? V : ((S->Esi & 0xFFFF0000u) | (V & 0xFFFF)); break;
            default: S->Edi = OpSize32 ? V : ((S->Edi & 0xFFFF0000u) | (V & 0xFFFF)); break;
          }
        }
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0xD6: {   /* SALC: AL = CF ? 0xFF : 0x00 */
        S->Eax = (S->Eax & 0xFFFFFF00u) |
                 ((S->Flags & FLG_CF) ? 0xFFu : 0x00u);
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0xE4: case 0xE5: {   /* in al/eax, imm8 */
        UINT32 Val = 0xFFu;       /* no port model: reads as all-ones */
        if (Op == 0xE4) {
          S->Eax = (S->Eax & 0xFFFFFF00u) | (Val & 0xFFu);
        } else if (OpSize32) {
          S->Eax = Val;
        } else {
          S->Eax = (S->Eax & 0xFFFF0000u) | (Val & 0xFFFFu);
        }
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }
      case 0xE6: case 0xE7: {   /* out imm8, al/eax: discarded */
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }

      //
      // String instructions: A4/A5 MOVS, A6/A7 CMPS, AA/AB STOS,
      // AC/AD LODS, AE/AF SCAS.  With F2/F3 the operation repeats and the
      // count/direction/termination rules follow the SDM.
      //
      case 0xA4: case 0xA5: case 0xA6: case 0xA7:
      case 0xAA: case 0xAB: case 0xAC: case 0xAD:
      case 0xAE: case 0xAF: {
        UINTN   Sz    = ((Op & 1) == 0) ? 1u : (OpSize32 ? 4u : 2u);
        UINT32  Count = 1;
        UINT16  Step  = (UINT16)((S->Flags & FLG_DF) ? (0u - (UINT32)Sz) : (UINT32)Sz);
        UINT32  Si    = S->Esi;
        UINT32  Di    = S->Edi;
        UINT32  Cx    = S->Ecx & 0xFFFF;

        if (RepPrefix) {
          Count = Cx;
          if (Count == 0) {
            S->Eip += (UINT32)(1 + PfxLen);
            break;
          }
        }
        while (Count-- != 0) {
          UINT32 LinS, LinD;
          UINT32 Val;
          if (EFI_ERROR (SipiResolveLinear (S->Ds, Si & 0xFFFF, (UINT32)Sz, &LinS))) {
            return EFI_DEVICE_ERROR;
          }
          if (EFI_ERROR (SipiResolveLinear (S->Es, Di & 0xFFFF, (UINT32)Sz, &LinD))) {
            return EFI_DEVICE_ERROR;
          }
          switch (Op) {
            case 0xA4: case 0xA5: {          /* MOVS */
              if (Sz == 1) { UINT8 V; SipiReadLinearByte (S, LinS, &V); SipiWriteLinearByte (S, LinD, V); }
              else if (Sz == 2) { UINT16 V; SipiReadLinearWord (S, LinS, &V); SipiWriteLinearWord (S, LinD, V); }
              else { UINT32 V; SipiReadLinearDword (S, LinS, &V); SipiWriteLinearDword (S, LinD, V); }
              Si = (Si + Step) & 0xFFFF;
              Di = (Di + Step) & 0xFFFF;
              break;
            }
            case 0xA6: case 0xA7: {          /* CMPS */
              UINT32 A, B;
              if (Sz == 1) { UINT8 a, b; SipiReadLinearByte (S, LinS, &a); SipiReadLinearByte (S, LinD, &b); A = a; B = b; }
              else if (Sz == 2) { UINT16 a, b; SipiReadLinearWord (S, LinS, &a); SipiReadLinearWord (S, LinD, &b); A = a; B = b; }
              else { UINT32 a, b; SipiReadLinearDword (S, LinS, &a); SipiReadLinearDword (S, LinD, &b); A = a; B = b; }
              if (Sz == 1) { SipiAlu8 (7, (UINT8)A, (UINT8)B, &S->Flags); }
              else if (Sz == 2) { SipiAlu16 (7, (UINT16)A, (UINT16)B, &S->Flags); }
              else { SipiAlu (7, A, B, &S->Flags, TRUE); }
              Si = (Si + Step) & 0xFFFF;
              Di = (Di + Step) & 0xFFFF;
              break;
            }
            case 0xAA: case 0xAB: {          /* STOS */
              if (Sz == 1) { SipiWriteLinearByte (S, LinD, (UINT8)S->Eax); }
              else if (Sz == 2) { SipiWriteLinearWord (S, LinD, (UINT16)S->Eax); }
              else { SipiWriteLinearDword (S, LinD, S->Eax); }
              Di = (Di + Step) & 0xFFFF;
              break;
            }
            case 0xAC: case 0xAD: {          /* LODS */
              if (Sz == 1) { UINT8 V; SipiReadLinearByte (S, LinS, &V); S->Eax = (S->Eax & 0xFFFFFF00u) | V; }
              else if (Sz == 2) { UINT16 V; SipiReadLinearWord (S, LinS, &V); S->Eax = (S->Eax & 0xFFFF0000u) | V; }
              else { UINT32 V; SipiReadLinearDword (S, LinS, &V); S->Eax = V; }
              Si = (Si + Step) & 0xFFFF;
              break;
            }
            default: {                       /* SCAS */
              UINT32 A, B;
              if (Sz == 1) { UINT8 b; SipiReadLinearByte (S, LinD, &b); A = (UINT8)S->Eax; B = b; SipiAlu8 (7, (UINT8)A, (UINT8)B, &S->Flags); }
              else if (Sz == 2) { UINT16 b; SipiReadLinearWord (S, LinD, &b); A = (UINT16)S->Eax; B = b; SipiAlu16 (7, (UINT16)A, (UINT16)B, &S->Flags); }
              else { UINT32 b; SipiReadLinearDword (S, LinD, &b); A = S->Eax; B = b; SipiAlu (7, A, B, &S->Flags, TRUE); }
              Di = (Di + Step) & 0xFFFF;
              (void)Val;
              break;
            }
          }
          if (RepPrefix) {
            Cx = (Cx - 1) & 0xFFFF;
            if ((Op == 0xA6 || Op == 0xA7 || Op == 0xAE || Op == 0xAF)) {
              BOOLEAN Zf = (S->Flags & FLG_ZF) != 0;
              if (Repne ? Zf : !Zf) {
                Cx = 0;                       /* terminate the comparison loop */
              }
            }
          }
        }
        S->Esi = (S->Esi & 0xFFFF0000u) | (Si & 0xFFFF);
        S->Edi = (S->Edi & 0xFFFF0000u) | (Di & 0xFFFF);
        if (RepPrefix) {
          S->Ecx = (S->Ecx & 0xFFFF0000u) | (Cx & 0xFFFF);
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x69/0x6B  imul r16/32, r/m, imm16/32 (0x6B: sign-extended imm8)
      //
      case 0x69:
      case 0x6B: {
        INT32   A32;
        INT32   Imm;
        INT32   Prod;
        UINTN   Sz = OpSize32 ? 4 : 2;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          A32 = OpSize32 ? (INT32)*SipiRegPtr (S, Rm)
                         : (INT32)(INT16)(UINT16)*SipiRegPtr (S, Rm);
          if (Op == 0x6B) {
            Imm = (INT32)(INT8)OpB[2];
            S->Eip += (UINT32)(3 + PfxLen);
          } else if (OpSize32) {
            Imm = (INT32)((UINT32)OpB[2] | ((UINT32)OpB[3] << 8) |
                          ((UINT32)OpB[4] << 16) | ((UINT32)OpB[5] << 24));
            S->Eip += (UINT32)(6 + PfxLen);
          } else {
            Imm = (INT32)(INT16)((UINT16)OpB[2] | ((UINT16)OpB[3] << 8));
            S->Eip += (UINT32)(4 + PfxLen);
          }
        } else {
          UINT32  AccessSize = OpSize32 ? 4 : 2;
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, AccessSize, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (OpSize32) {
            UINT32 V;
            if (EFI_ERROR (SipiReadLinearDword (S, Addr, &V))) return EFI_DEVICE_ERROR;
            A32 = (INT32)V;
          } else {
            UINT16 V;
            if (EFI_ERROR (SipiReadLinearWord (S, Addr, &V))) return EFI_DEVICE_ERROR;
            A32 = (INT32)(INT16)V;
          }
          if (Op == 0x6B) {
            Imm = (INT32)(INT8)OpB[2 + Consumed];
            S->Eip += (UINT32)(3 + PfxLen + Consumed);
          } else if (OpSize32) {
            Imm = (INT32)((UINT32)OpB[2 + Consumed] | ((UINT32)OpB[3 + Consumed] << 8) |
                          ((UINT32)OpB[4 + Consumed] << 16) | ((UINT32)OpB[5 + Consumed] << 24));
            S->Eip += (UINT32)(6 + PfxLen + Consumed);
          } else {
            Imm = (INT32)(INT16)((UINT16)OpB[2 + Consumed] | ((UINT16)OpB[3 + Consumed] << 8));
            S->Eip += (UINT32)(4 + PfxLen + Consumed);
          }
        }
        Prod = (INT32)((INT64)A32 * (INT64)Imm);
        {
          UINT32 Cf = 0;
          UINT32 Of = 0;
          if (Sz == 2) {
            INT16 P16 = (INT16)Prod;
            Cf = Of = (P16 != Prod);
            {
              UINT32 *P = SipiRegPtr (S, Reg);
              *P = (*P & 0xFFFF0000u) | (UINT32)(UINT16)P16;
            }
          } else {
            *SipiRegPtr (S, Reg) = (UINT32)Prod;
            Cf = Of = ((INT64)A32 * (INT64)Imm != (INT64)Prod);
          }
          S->Flags &= (UINT16)~(FLG_CF | FLG_OF);
          if (Cf) S->Flags |= FLG_CF;
          if (Of) S->Flags |= FLG_OF;
        }
        break;
      }

      //
      // 0x6C-0x6F ins/outs (port I/O): no port model, discard/0xFF.
      // 0x62 BOUND, 0x63 ARPL, 0xC4 LES, 0xC5 LDS: obsolete; treated as
      // NOPs so a trampoline using them does not halt the AP.
      //
      case 0x6C: case 0x6D: case 0x6E: case 0x6F:
      case 0x62: case 0x63:
      case 0xC4: case 0xC5: {
        UINT32  Len = 1;
        if (Op == 0x62 || Op == 0x63 || Op == 0xC4 || Op == 0xC5) {
          ModRm = OpB[1];
          Mod   = (ModRm >> 6) & 3;
          Rm    = ModRm & 7;
          Len   = 2;
          if (Mod != 3) {
            if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                         &Consumed, 2, &Addr))) {
              return EFI_DEVICE_ERROR;
            }
            Len += Consumed;
          }
        }
        S->Eip += (UINT32)(Len + PfxLen);
        break;
      }

      //
      // 0x06/0x07/0x0E/0x16/0x17/0x1E/0x1F  push/pop segment registers
      //
      case 0x06: case 0x0E: case 0x16: case 0x1E: {
        UINT16  Sel;
        UINT16  Sp;
        UINT32  Lin;
        switch (Op) {
          case 0x06: Sel = S->Es; break;
          case 0x0E: Sel = S->Cs; break;
          case 0x16: Sel = S->Ss; break;
          default:   Sel = S->Ds; break;
        }
        Sp = (UINT16)(S->Esp & 0xFFFFu);
        Sp -= 2;
        if (EFI_ERROR (SipiStackLinear (S->Ss, (UINT32)Sp, 2, &Lin))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiWriteLinearWord (S, Lin, Sel))) return EFI_DEVICE_ERROR;
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x07: case 0x17: case 0x1F: {
        UINT16  Sp = (UINT16)(S->Esp & 0xFFFFu);
        UINT32  L;
        UINT16  V;
        if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp, 2, &L))) return EFI_DEVICE_ERROR;
        if (EFI_ERROR (SipiReadLinearWord (S, L, &V))) return EFI_DEVICE_ERROR;
        Sp = (UINT16)(Sp + 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (Op == 0x07)      { S->Es = V; }
        else if (Op == 0x17) { S->Ss = V; }
        else                 { S->Ds = V; }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xEC-0xEF  in/out dx, al/eax  (no port model: reads all-ones)
      // 0x9B WAIT  (no coprocessor: treated as a NOP)
      //
      case 0xEC: case 0xED: {
        UINT32 Val = 0xFFu;
        if (Op == 0xEC) {
          S->Eax = (S->Eax & 0xFFFFFF00u) | (Val & 0xFFu);
        } else if (OpSize32) {
          S->Eax = Val;
        } else {
          S->Eax = (S->Eax & 0xFFFF0000u) | (Val & 0xFFFFu);
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0xEE: case 0xEF: {
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x9B: {
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x27 DAA, 0x2F DAS, 0x37 AAA, 0x3F AAS  (BCD adjust)
      //
      case 0x27: case 0x2F: {   /* DAA / DAS */
        UINT8  Al = (UINT8)S->Eax;
        UINT8  Old = Al;
        UINT16 F   = S->Flags;
        BOOLEAN Dec = (Op == 0x2F);
        UINT32 Cf  = (F & FLG_CF) ? 1u : 0u;
        UINT32 Af  = (F & FLG_AF) ? 1u : 0u;
        if (((Al & 0x0F) > 9) || Af) {
          if (Dec) { Al = (UINT8)(Al - 6); } else { Al = (UINT8)(Al + 6); }
          F |= FLG_AF;
          Af = 1;
        } else {
          F &= (UINT16)~FLG_AF;
        }
        if ((Old > 0x99) || Cf) {
          if (Dec) { Al = (UINT8)(Al - 0x60); } else { Al = (UINT8)(Al + 0x60); }
          F |= FLG_CF;
        } else {
          F &= (UINT16)~FLG_CF;
        }
        S->Eax   = (S->Eax & 0xFFFFFF00u) | (UINT32)Al;
        S->Flags = F;
        SipiAlu8 (4, Al, (UINT8)0xFF, &S->Flags);   /* refresh PF/ZF/SF */
        S->Flags = (UINT16)((S->Flags & ~(FLG_CF | FLG_AF)) | (F & (FLG_CF | FLG_AF)));
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0x37: case 0x3F: {   /* AAA / AAS */
        UINT8  Al = (UINT8)S->Eax;
        UINT8  Ah = (UINT8)((S->Eax >> 8) & 0xFF);
        BOOLEAN Dec = (Op == 0x3F);
        if (((Al & 0x0F) > 9) || (S->Flags & FLG_AF)) {
          if (Dec) { Al = (UINT8)(Al - 6); Ah = (UINT8)(Ah - 1); }
          else     { Al = (UINT8)(Al + 6); Ah = (UINT8)(Ah + 1); }
          S->Flags |= (UINT16)(FLG_AF | FLG_CF);
        } else {
          S->Flags &= (UINT16)~(FLG_AF | FLG_CF);
        }
        Al &= 0x0F;
        S->Eax = (S->Eax & 0xFFFF0000u) | ((UINT32)Ah << 8) | (UINT32)Al;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0x86/0x87  xchg r/m8,r8 / xchg r/m,r16/r32
      // 0x91..0x97  xchg eAX, r16/r32
      //
      case 0x86: case 0x87: {
        UINT32  Mask = (Op == 0x86) ? 0xFFu : (OpSize32 ? 0xFFFFFFFFu : 0xFFFFu);
        UINT32  Sz   = (Op == 0x86) ? 1u  : (OpSize32 ? 4u : 2u);
        UINT32  A;
        UINT32  B;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        Reg   = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        if (Mod == 3) {
          UINT32 *PR = SipiRegPtr (S, Reg);
          UINT32 *PM = SipiRegPtr (S, Rm);
          A  = *PR;
          B  = *PM;
          *PR = (*PR & ~Mask) | (B & Mask);
          *PM = (*PM & ~Mask) | (A & Mask);
          S->Eip += (UINT32)(2 + PfxLen);
        } else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, Sz, &Addr))) {
            return EFI_DEVICE_ERROR;
          }
          if (Sz == 1) {
            UINT8 M8;
            if (EFI_ERROR (SipiReadLinearByte (S, Addr, &M8))) return EFI_DEVICE_ERROR;
            A = (UINT8)*SipiRegPtr (S, Reg);
            if (EFI_ERROR (SipiWriteLinearByte (S, Addr, (UINT8)A))) return EFI_DEVICE_ERROR;
            {
              UINT32 *PR = SipiRegPtr (S, Reg);
              *PR = (*PR & 0xFFFFFF00u) | (UINT32)M8;
            }
          } else if (Sz == 2) {
            UINT16 M16;
            if (EFI_ERROR (SipiReadLinearWord (S, Addr, &M16))) return EFI_DEVICE_ERROR;
            A = (UINT16)*SipiRegPtr (S, Reg);
            if (EFI_ERROR (SipiWriteLinearWord (S, Addr, (UINT16)A))) return EFI_DEVICE_ERROR;
            {
              UINT32 *PR = SipiRegPtr (S, Reg);
              *PR = (*PR & 0xFFFF0000u) | (UINT32)M16;
            }
          } else {
            UINT32 M32;
            if (EFI_ERROR (SipiReadLinearDword (S, Addr, &M32))) return EFI_DEVICE_ERROR;
            A = *SipiRegPtr (S, Reg);
            if (EFI_ERROR (SipiWriteLinearDword (S, Addr, A))) return EFI_DEVICE_ERROR;
            *SipiRegPtr (S, Reg) = M32;
          }
          S->Eip += (UINT32)(2 + PfxLen + Consumed);
        }
        break;
      }

      case 0x91: case 0x92: case 0x93: case 0x94:
      case 0x95: case 0x96: case 0x97: {
        UINT32 *PA = SipiRegPtr (S, 0);
        UINT32 *PR = SipiRegPtr (S, (UINT8)(Op - 0x90));
        UINT32  A  = *PA;
        if (OpSize32) {
          *PA = *PR;
          *PR = A;
        } else {
          UINT32 A16 = A & 0xFFFF;
          UINT32 B16 = *PR & 0xFFFF;
          *PA = (A & 0xFFFF0000u) | B16;
          *PR = (*PR & 0xFFFF0000u) | A16;
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xC9  leave: mov eSP,eBP ; pop eBP
      //
      case 0xC9: {
        UINT16  Sp;
        UINT32  Linear;
        Sp = (UINT16)(S->Ebp & 0xFFFFu);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        if (EFI_ERROR (SipiResolveLinear (S->Ss, (UINT32)Sp,
                                          OpSize32 ? 4u : 2u, &Linear))) {
          return EFI_DEVICE_ERROR;
        }
        if (OpSize32) {
          UINT32 V;
          if (EFI_ERROR (SipiReadLinearDword (S, Linear, &V))) return EFI_DEVICE_ERROR;
          S->Ebp = V;
        } else {
          UINT16 V;
          if (EFI_ERROR (SipiReadLinearWord (S, Linear, &V))) return EFI_DEVICE_ERROR;
          S->Ebp = (S->Ebp & 0xFFFF0000u) | (UINT32)V;
        }
        Sp += (UINT16)(OpSize32 ? 4 : 2);
        S->Esp = (S->Esp & ~0xFFFFu) | (UINT32)Sp;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xD4 AAM, 0xD5 AAD, 0xD7 XLAT
      //
      case 0xD4: {   /* AAM imm8: AH = AL / imm, AL = AL % imm */
        UINT8 Base = OpB[1];
        UINT8 Al   = (UINT8)S->Eax;
        if (Base == 0) return EFI_DEVICE_ERROR;      /* #DE */
        S->Eax = (S->Eax & 0xFFFF0000u) |
                 ((UINT32)(Al / Base) << 8) | (UINT32)(Al % Base);
        SipiAlu8 (4, (UINT8)(Al / Base), 0, &S->Flags);   /* ZF/SF/PF from AL */
        S->Flags = (UINT16)(S->Flags | (((Al % Base) == 0) ? FLG_ZF : 0));
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }
      case 0xD5: {   /* AAD imm8: AL = AL + AH*imm, AH = 0 */
        UINT8 Base = OpB[1];
        UINT8 Ah   = (UINT8)((S->Eax >> 8) & 0xFF);
        UINT8 Al   = (UINT8)S->Eax;
        UINT8 Res  = (UINT8)((UINT32)Al + (UINT32)Ah * (UINT32)Base);
        S->Eax   = (S->Eax & 0xFFFF0000u) | (UINT32)Res;
        SipiAlu8 (4, Res, 0, &S->Flags);
        S->Eip += (UINT32)(2 + PfxLen);
        break;
      }
      case 0xD7: {   /* XLAT: AL = [eBX + AL] */
        UINT32 Off = (UINT32)(((S->Ebx & 0xFFFF) + (S->Eax & 0xFF)) & 0xFFFF);
        UINT32 Linear;
        if (EFI_ERROR (SipiResolveLinear (S->Ds, Off, 1, &Linear))) {
          return EFI_DEVICE_ERROR;
        }
        {
          UINT8 V;
          if (EFI_ERROR (SipiReadLinearByte (S, Linear, &V))) return EFI_DEVICE_ERROR;
          S->Eax = (S->Eax & 0xFFFFFF00u) | (UINT32)V;
        }
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xF1 INT1 (no debugger in the guest): treat as a one-byte NOP.
      // 0xF5 CMC: complement the carry flag.
      //
      case 0xF1: {
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }
      case 0xF5: {
        S->Flags ^= (UINT16)FLG_CF;
        S->Eip += (UINT32)(1 + PfxLen);
        break;
      }

      //
      // 0xE0 LOOPNE, 0xE1 LOOPE, 0xE2 LOOP, 0xE3 JCXZ/JECXZ
      //
      // Delay loops in hand-written trampolines use these.  The count
      // register is CX and IP wraps at 0xFFFF in real mode.
      //
      case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
        INT8    Rel   = (INT8)OpB[1];
        UINT16  Cx    = (UINT16)(S->Ecx & 0xFFFF);
        BOOLEAN Taken = FALSE;

        S->Eip += (UINT32)(2 + PfxLen);
        if (Op == 0xE3) {
          Taken = (Cx == 0);
        } else {
          Cx = (UINT16)(Cx - 1);
          S->Ecx = (S->Ecx & 0xFFFF0000u) | (UINT32)Cx;
          if (Op == 0xE2) {
            Taken = (Cx != 0);
          } else if (Op == 0xE0) {
            Taken = (Cx != 0) && ((S->Flags & FLG_ZF) == 0);
          } else {
            Taken = (Cx != 0) && ((S->Flags & FLG_ZF) != 0);
          }
        }
        if (Taken) {
          S->Eip = (UINT32)((S->Eip + (UINT32)(INT32)Rel) & 0xFFFFu);
        }
        break;
      }

      case 0xFE: {
        UINT8   SubOp;
        UINT8   V;
        ModRm = OpB[1];
        Mod   = (ModRm >> 6) & 3;
        SubOp = (ModRm >> 3) & 7;
        Rm    = ModRm & 7;
        //
        // Addr is only meaningful for the memory form; initialise it so the
        // register path does not pass an indeterminate value to
        // SipiStoreRmOrReg (harmless today, but -Werror rejects it, and a
        // future change could make it matter).
        //
        Addr = 0;
        if (Mod == 3) { V = SipiReadByteViaReg (S, Rm); }
        else {
          if (EFI_ERROR (SipiMemAddr (S, Mod, Rm, AddrSize32, &OpB[2],
                                       &Consumed, 1, &Addr))) return EFI_DEVICE_ERROR;
          if (EFI_ERROR (SipiReadLinearByte (S, Addr, &V))) return EFI_DEVICE_ERROR;
        }
        V = (SubOp == 0) ? (UINT8)(V + 1) : (UINT8)(V - 1);
        //
        // INC/DEC set all arithmetic flags except CF, which they preserve.
        //
        {
          UINT16 SavedCf = (UINT16)(S->Flags & FLG_CF);
          SipiAlu8 (SubOp == 0 ? 0 : 5, (UINT8)((SubOp == 0) ? V - 1 : V + 1), 1, &S->Flags);
          S->Flags = (UINT16)((S->Flags & (UINT16)~FLG_CF) | SavedCf);
        }
        SipiStoreRmOrReg (S, Mod, Rm, TRUE, FALSE, V, Addr);
        S->Eip += (UINT32)(2 + PfxLen + (Mod==3 ? 0 : Consumed));
        break;
      }

      //
      // (The FF group /0 /1 /2 /4 /6 near forms are handled at the
      // top of the 0xFF case above; /5 jmp far [m] is the legacy
      // protected-mode-transition form handled in the same case.)
      //

      default:
        DEBUG ((DEBUG_WARN,
                "[Sse42Hv] SIPI: unhandled opcode %02x (pfx66=%d) at %04x:%08x\n",
                Op, (int)OpSize32, S->Cs, S->Eip));
        return EFI_DEVICE_ERROR;
    }

    //
    // Re-validate the program counter.  In real mode IP wraps at 0xFFFF
    // within a 64 KiB segment; with 0x66 a 32-bit offset can legitimately
    // exceed 0xFFFF only after the far jump to protected mode (which we
    // already returned from), so a wrap to 0 in pure real mode is a loop.
    //
    if ((S->Eip & 0xFFFF) == 0 && Count > 0 && (S->Eip >> 16) == 0) {
      DEBUG ((DEBUG_WARN, "[Sse42Hv] SIPI: IP wrapped, stopping\n"));
      return EFI_DEVICE_ERROR;
    }
  }

  DEBUG ((DEBUG_WARN,
          "[Sse42Hv] SIPI: exceeded %u instructions without reaching protected mode\n",
          (unsigned)SIPI_MAX_INSN));
  return EFI_DEVICE_ERROR;
}

//
// ===========================================================================
//  Self-test - exercises the new v0.24.1 opcode groups against a
//  synthetic trampoline built in low memory, without going through
//  the full VMCS launch.  Called from the DXE entry's self-test list
//  alongside the POPCNT / CRC32 / AESENC checks.
//
//  The trampoline mirrors the opcode sequence the ReactOS/Windows AP
//  wakeup stub uses (see CHANGES_v0.24.1.md -9.4):
//
//    cli                              FA
//    66 89 CD    mov ebp, cs          (0x66 + mov r/m16, sreg)
//    66 C1 E5 04 shl ebp, 4           (0x66 + 0xC1 /4)
//    66 31 C0    xor eax, eax         (0x66 + 0x31)
//    8E D8       mov ds, eax          (existing 0x8E)
//    66 0F 01 16 <moffs16>  lgdt      (0x66 + lgdt m16:32)
//    66 A1 <moffs32>  mov eax, [PT]   (0x66 + mov eAX, moffs)
//    0F 22 D8    mov cr3, eax          (existing mov crN, reg)
//    0F 20 C0    mov eax, cr0
//    66 0D 01... or eax, 1            (sets PE only)
//    0F 22 C0    mov cr0, eax
//    66 EA ...   far jump to a 32-bit protected-mode selector
//
//  On return we verify: Ebp == original CS<<4, Cr3 == the planted
//  page-table-root value, CR0 retains reset bits with PE=1/PG=0, and
//  GDTR matches the planted pseudo-descriptor.
//
EFI_STATUS
SipiRunSelfTest (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_PHYSICAL_ADDRESS   Page = 0x000A0000;   // below 640 KiB (selector fits in 16 bits; avoids the firmware-low-page reservation)
  UINT8                 *Code;
  UINT8                 *Data;
  SIPI_REAL_MODE_STATE   S;
  UINTN                  Off;
  UINT32                 PlantedCr3 = 0x00123000;
  UINT32                 PlantedGdtBase = 0x00080000;
  UINT16                 PlantedGdtLimit = 0x003F;

  //
  // Allocate one page below 64 KiB for the code + data.  The
  // trampoline's moffs and lgdt operands reference addresses in
  // this same page (we place the GDT pseudo-descriptor and the
  // PageTableRoot value right after the code).
  //
  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiBootServicesData,
                  1,
                  &Page
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[Sse42Hv] SIPI self-test: alloc low page: %r\n", Status));
    return Status;
  }
  SetMem ((VOID *)(UINTN)Page, 4096, 0);
  Code = (UINT8 *)(UINTN)Page;
  Data = Code;  // code and data share the page (real-mode layout)

  //
  // Build the trampoline.  Off tracks the code cursor; the data
  // area (GDT pseudo-desc + PageTableRoot) starts at offset 0x100.
  //
  Off = 0;
  Code[Off++] = 0xFA;                              // cli

  //
  // mov ebp, cs - 0x66 8C /r (mov r/m, Sreg).  ModR/M 0xCD =
  // mod=11 reg=1(CS) rm=5(BP).  (Note: this is opcode 0x8C, NOT 0x89 -
  // 0x89 is mov r/m, GPR and would read ECX, not CS.  And 0xED would
  // be reg=5(GS); 0xCD is reg=1(CS).)
  //
  Code[Off++] = 0x66; Code[Off++] = 0x8C; Code[Off++] = 0xCD;
  Code[Off++] = 0x66; Code[Off++] = 0xC1; Code[Off++] = 0xE5; Code[Off++] = 0x04;  // shl ebp, 4 (0x66 C1 /4 ib) - ebp = cs<<4 (linear base)
  //
  // mov eax, cs; mov ds, eax - set DS = CS selector so the moffs/lgdt
  // addresses below resolve to the same page as the code.  Two insns:
  //   66 8C C8   mov eax, cs   (8C /r mod=11 reg=1(cs) rm=0(ax))
  //   66 8E D8   mov ds, eax   (8E /r mod=11 reg=3(ds) rm=0(ax))
  // (Both 0x66-prefixed so the full 32-bit register participates,
  // though only the low 16 are the selector.)
  //
  Code[Off++] = 0x66; Code[Off++] = 0x8C; Code[Off++] = 0xC8;   // mov eax, cs
  Code[Off++] = 0x66; Code[Off++] = 0x8E; Code[Off++] = 0xD8;   // mov ds, eax

  //
  // lgdt m16:32 at [ds:0x100]  - 0x66 0F 01 /2 mod=00 rm=110(disp16)
  // The 0x66 prefix is what real Windows uses; the operand is 6 bytes
  // (2 limit + 4 base) regardless.  moffs16 = 0x0100.
  //
  Code[Off++] = 0x66; Code[Off++] = 0x0F; Code[Off++] = 0x01;
  Code[Off++] = 0x16;                              // mod=00 reg=2(lgdt) rm=110(disp16)
  Code[Off++] = 0x00; Code[Off++] = 0x01;          // disp16 = 0x0100

  //
  // mov eax, [ds:0x108]  - 0x66 A1 moffs32.  Reads the PageTableRoot.
  //
  Code[Off++] = 0x66; Code[Off++] = 0xA1;
  Code[Off++] = 0x08; Code[Off++] = 0x01;          // moffs32 = 0x00000108
  Code[Off++] = 0x00; Code[Off++] = 0x00;

  //
  // mov cr3, eax - MOV CR uses a 32-bit GPR operand in this mode.
  //
  Code[Off++] = 0x66; Code[Off++] = 0x0F; Code[Off++] = 0x22; Code[Off++] = 0xD8;

  //
  // mov eax, cr0; or eax, 1 - preserve reset bits and set PE only.
  // Paging is deliberately deferred until after this real-mode bridge.
  Code[Off++] = 0x0F; Code[Off++] = 0x20; Code[Off++] = 0xC0;
  Code[Off++] = 0x66; Code[Off++] = 0x0D;
  Code[Off++] = 0x01; Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x00;

  //
  // mov cr0, eax - MOV CR uses a 32-bit GPR operand in this mode.
  // SipiRun returns only after the far jump, not merely on CR0.PE.
  //
  Code[Off++] = 0x66; Code[Off++] = 0x0F; Code[Off++] = 0x22; Code[Off++] = 0xC0;
  // 66 EA ptr16:32 - protected-mode far jump is the transition boundary.
  Code[Off++] = 0x66; Code[Off++] = 0xEA;
  Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x01; Code[Off++] = 0x00;
  Code[Off++] = 0x08; Code[Off++] = 0x00;  // offset=0x10000, selector=0x0008

  //
  // Plant the data: GDT pseudo-descriptor at 0x100, PageTableRoot at 0x108.
  // (The page is zeroed, so the gap between code-end and 0x100 is fine.)
  //
  Data[0x100] = (UINT8)PlantedGdtLimit;             // limit low
  Data[0x101] = (UINT8)(PlantedGdtLimit >> 8);       // limit high
  Data[0x102] = (UINT8)PlantedGdtBase;               // base low
  Data[0x103] = (UINT8)(PlantedGdtBase >> 8);
  Data[0x104] = (UINT8)(PlantedGdtBase >> 16);
  Data[0x105] = (UINT8)(PlantedGdtBase >> 24);

  Data[0x108] = (UINT8)PlantedCr3;
  Data[0x109] = (UINT8)(PlantedCr3 >> 8);
  Data[0x10A] = (UINT8)(PlantedCr3 >> 16);
  Data[0x10B] = (UINT8)(PlantedCr3 >> 24);

  //
  // Set up the SIPI state: CS = page>>4 (so CS<<4 = page), IP = 0.
  // This matches how a real SIPI vector maps to a physical base.
  //
  SetMem (&S, sizeof (S), 0);
  S.Cs   = (UINT16)(Page >> 4);
  S.Eip  = 0;
  S.Eax  = 0;
  S.Ebx  = 0;
  S.Ecx  = 0;
  S.Edx  = 0x0600;
  S.Esi  = 0;
  S.Edi  = 0;
  S.Ebp  = 0;
  S.Esp  = 0;
  S.Ds   = 0;        // mov ds, eax will set this to 0 explicitly
  S.Es   = 0;
  S.Ss   = 0;
  S.Fs   = 0;
  S.Gs   = 0;
  S.Flags = FLG_IF;
  S.Cr0  = 0x60000010;   // PE=0 ET=1 NE=1 PG=0
  S.Cr3  = 0;
  S.GdtrBase  = 0;
  S.GdtrLimit = 0xFFFF;
  S.IdtrBase  = 0;
  S.IdtrLimit = 0xFFFF;

  Status = SipiRun (&S);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI self-test: SipiRun returned %r (expected SUCCESS)\n",
            Status));
    gBS->FreePages (Page, 1);
    return Status;
  }

  //
  // Verify the register state.
  //
  //  - shl ebp, 4 of cs gives Ebp == Cs<<4 == Page.
  //  - mov eax, [0x108] gives Eax == PlantedCr3.
  //  - mov cr3, eax gives S.Cr3 == PlantedCr3.
  //  - mov eax,cr0; or eax,1; mov cr0,eax preserves reset CR0 bits
  //    and sets PE while leaving PG clear; the far jump is the boundary.
  //  - lgdt gives GdtrBase == PlantedGdtBase, GdtrLimit == PlantedGdtLimit.
  //
  {
    UINT32  EbpExpected = (UINT32)(Page >> 4) << 4;
    BOOLEAN Ok = TRUE;
    if (S.Ebp != EbpExpected) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: ebp=0x%x expected 0x%x (shl ebp,4 of cs)\n",
              S.Ebp, EbpExpected));
      Ok = FALSE;
    }
    if (S.Eax != 0x60000011) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: eax=0x%x expected 0x60000011 (mov eax,cr0; or eax,1)\n",
              S.Eax));
      Ok = FALSE;
    }
    if (S.Cr3 != PlantedCr3) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: cr3=0x%lx expected 0x%x (mov cr3,eax)\n",
              S.Cr3, PlantedCr3));
      Ok = FALSE;
    }
    if ((S.Cr0 & BIT0) == 0 || (S.Cr0 & BIT31) != 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: cr0=0x%lx expected PE=1 PG=0\n",
              S.Cr0));
      Ok = FALSE;
    }
    if (S.GdtrBase != PlantedGdtBase || S.GdtrLimit != PlantedGdtLimit) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: gdtr base=0x%lx limit=0x%x expected 0x%x/0x%x (66 lgdt m16:32)\n",
              S.GdtrBase, S.GdtrLimit, PlantedGdtBase, PlantedGdtLimit));
      Ok = FALSE;
    }
    if (S.Ds != (UINT16)(Page >> 4)) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI self-test FAIL: ds=0x%x expected 0x%x (mov ds,eax after mov eax,cs)\n",
              S.Ds, (UINT16)(Page >> 4)));
      Ok = FALSE;
    }
    gBS->FreePages (Page, 1);
    if (!Ok) {
      return EFI_DEVICE_ERROR;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SIPI self-test OK: ebp=0x%x (cs<<4), eax=0x%x (mov moffs), "
          "cr3=0x%lx, cr0=0x%lx (PE set, PG clear), gdt=0x%lx/0x%x\n",
          S.Ebp, S.Eax, S.Cr3, S.Cr0, S.GdtrBase, S.GdtrLimit));
  return EFI_SUCCESS;
}

//
// SipiRunSelfTestWin11 - a SECOND self-test that uses the actual
// Win11 25H2 HalpRMStub real-mode byte sequence (extracted from the
// real ntoskrnl.exe via dumpbin /rawdata).  This exercises the two
// opcodes the ReactOS-form test does not:
//
//   - 0x83 /1 ib  (or r/m, imm8)  - "66 83 C8 11" (or eax, 0x11)
//   - 0xFF /5     (jmp far [m])   - "66 67 FF 6F 60" (jmp far [edi+0x60])
//
// and the Win11-specific exit condition: the interpreter returns
// SUCCESS on the indirect far jump (CR0.PE set, PG still clear - PG
// is set later in the 32-bit HalpPMStub continuation, outside the
// SIPI emulator's scope).
//
// The real stub is 0x67C bytes: bytes 0x000..0x64F are data (with the
// GDT pseudo-descriptor at offset 0xC), code starts at 0x650.  For the
// test we plant a minimal stub: the real code bytes at 0x650 + the
// two pieces of data the code reads (GDT pseudo-desc at 0xC, far-jmp
// target dword-pair at [edi+0x60] = offset 0x60).
//
// Real Win11 25H2 HalpRMStub code (capstone 16-bit disassembly):
//
//   +0651: 66 2b c0            sub  eax, eax
//   +0654: 8c c8               mov  ax, cs
//   +0656: 8e d8               mov  ds, ax
//   +0658: 66 c1 e0 04         shl  eax, 4
//   +065C: 66 8b f8            mov  edi, eax        ; edi = cs<<4 (linear base)
//   +065F: 66 67 0f 01 15 0c 00 00 00  lgdt [0xc]    ; GDT pseudo-desc at offset 0xC
//   +0668: 0f 20 c0            mov  eax, cr0
//   +066B: 66 83 c8 11         or   eax, 0x11       ; PE|NE (NOT PG)
//   +066F: 0f 22 c0            mov  cr0, eax       ; enter protected mode
//   +0672: b8 20 00            mov  ax, 0x20       ; selector 0x20
//   +0675: 8e d8               mov  ds, ax         ; load readable flat DS descriptor
//   +0677: 66 67 ff 6f 60      jmp  far [edi+0x60] ; - HalpPMStub (PE set - exit)
//
// (The +0650 byte 0xFA "cli" is the very first instruction of the real
// stub; the test plants its code at offset 0x650 and starts IP at 0x650
// - the synthetic witness below does not emit the cli, so the first
// executed instruction is "66 2b c0  sub eax,eax".)
//
EFI_STATUS
SipiRunSelfTestWin11 (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_PHYSICAL_ADDRESS   Page = 0x000A0000;
  UINT8                 *Code;
  UINT8                 *Data;
  SIPI_REAL_MODE_STATE   S;
  UINTN                  Off;
  UINT32                 PlantedGdtBase = 0;
  UINT16                 PlantedGdtLimit = 0x003F;
  UINT32                 PlantedPmStubOff = 0x00010000;  // arbitrary far-jmp target offset
  UINT16                 PlantedPmStubSel = 0x0020;      // flat 32-bit code, readable as DS
  UINT16                 OrigCs;  // Cs BEFORE the far jmp (the stub reads cs to compute edi=cs<<4)

  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiBootServicesData,
                  1,
                  &Page
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test: alloc low page 0x%lx: %r\n", (UINT64)Page, Status));
    return Status;
  }
  SetMem ((VOID *)(UINTN)Page, 4096, 0);
  Code = (UINT8 *)(UINTN)Page;
  Data = Code;
  PlantedGdtBase = (UINT32)Page + 0x200;

  //
  // Plant a minimal GDT for the protected-mode descriptor-cache checks:
  // selector 0x08 code, 0x10/0x18 writable data, 0x20 code+readable DS,
  // and 0x28 busy TSS.  The GDT is inside the test page.
  //
  {
    volatile UINT64 *Gdt = (volatile UINT64 *)(UINTN)PlantedGdtBase;
    Gdt[0] = 0;
    Gdt[1] = 0x00CF9A000000FFFFull;
    Gdt[2] = 0x00CF92000000FFFFull;
    Gdt[3] = 0x00CF92000000FFFFull;
    Gdt[4] = 0x00CF9A000000FFFFull;
    Gdt[5] = 0x00008B0000000067ull;
    Gdt[6] = 0;
    Gdt[7] = 0;
  }

  //
  // Plant the data the real stub reads:
  //   - GDT pseudo-descriptor at offset 0xC (limit:base = 6 bytes)
  //   - far-jmp target dword-pair at offset 0x60 (offset32, selector16)
  //
  Data[0x0C] = (UINT8)PlantedGdtLimit;
  Data[0x0D] = (UINT8)(PlantedGdtLimit >> 8);
  Data[0x0E] = (UINT8)PlantedGdtBase;
  Data[0x0F] = (UINT8)(PlantedGdtBase >> 8);
  Data[0x10] = (UINT8)(PlantedGdtBase >> 16);
  Data[0x11] = (UINT8)(PlantedGdtBase >> 24);

  Data[0x60] = (UINT8)PlantedPmStubOff;
  Data[0x61] = (UINT8)(PlantedPmStubOff >> 8);
  Data[0x62] = (UINT8)(PlantedPmStubOff >> 16);
  Data[0x63] = (UINT8)(PlantedPmStubOff >> 24);
  Data[0x64] = (UINT8)PlantedPmStubSel;
  Data[0x65] = (UINT8)(PlantedPmStubSel >> 8);

  //
  // Emit the real Win11 25H2 HalpRMStub code bytes at offset 0x650.
  // (We start the test IP at 0x650 rather than 0x000 because the real
  // stub's first instruction "jmp 0x650" assumes the data area below
  // is already populated - which it is, above.)
  //
  Off = 0x650;
  // 66 2b c0            sub  eax, eax
  Code[Off++] = 0x66; Code[Off++] = 0x2B; Code[Off++] = 0xC0;
  // 8c c8               mov  ax, cs
  Code[Off++] = 0x8C; Code[Off++] = 0xC8;
  // 8e d8               mov  ds, ax
  Code[Off++] = 0x8E; Code[Off++] = 0xD8;
  // 66 c1 e0 04         shl  eax, 4
  Code[Off++] = 0x66; Code[Off++] = 0xC1; Code[Off++] = 0xE0; Code[Off++] = 0x04;
  // 66 8b f8            mov  edi, eax
  Code[Off++] = 0x66; Code[Off++] = 0x8B; Code[Off++] = 0xF8;
  // 66 67 0f 01 15 0c 00 00 00  lgdt [0xc]
  Code[Off++] = 0x66; Code[Off++] = 0x67; Code[Off++] = 0x0F; Code[Off++] = 0x01;
  Code[Off++] = 0x15; Code[Off++] = 0x0C; Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x00;
  // 0f 20 c0            mov  eax, cr0
  Code[Off++] = 0x0F; Code[Off++] = 0x20; Code[Off++] = 0xC0;
  // 66 83 c8 11         or   eax, 0x11    (0x83 /1 ib - the new opcode)
  Code[Off++] = 0x66; Code[Off++] = 0x83; Code[Off++] = 0xC8; Code[Off++] = 0x11;
  // 0f 22 c0            mov  cr0, eax    (PE-only, no PG)
  Code[Off++] = 0x0F; Code[Off++] = 0x22; Code[Off++] = 0xC0;
  // b8 20 00            mov  ax, 0x20
  Code[Off++] = 0xB8; Code[Off++] = 0x20; Code[Off++] = 0x00;
  // 8e d8               mov  ds, ax
  Code[Off++] = 0x8E; Code[Off++] = 0xD8;
  // 66 67 ff 6f 60      jmp  far [edi+0x60]  (0xFF /5 - the new opcode)
  Code[Off++] = 0x66; Code[Off++] = 0x67; Code[Off++] = 0xFF; Code[Off++] = 0x6F; Code[Off++] = 0x60;

  //
  // Set up the SIPI state: CS = page>>4, IP = 0x650 (where the code is).
  // The real stub computes edi = cs<<4 (= Page) so [edi+0x60] reads the
  // planted far-jmp target pair we wrote at offset 0x60.
  //
  SetMem (&S, sizeof (S), 0);
  S.Cs   = (UINT16)(Page >> 4);
  OrigCs = S.Cs;   // capture before the far jmp changes Cs
  S.Eip  = 0x650;
  S.Eax  = 0;
  S.Ebx  = 0;
  S.Ecx  = 0;
  S.Edx  = 0x0600;
  S.Esi  = 0;
  S.Edi  = 0;
  S.Ebp  = 0;
  S.Esp  = 0;
  S.Ds   = 0;
  S.Es   = 0;
  S.Ss   = 0;
  S.Fs   = 0;
  S.Gs   = 0;
  S.Flags = FLG_IF;
  S.Cr0  = 0x60000010;   // PE=0 ET=1 NE=1 PG=0
  S.Cr3  = 0;
  S.GdtrBase  = 0;
  S.GdtrLimit = 0xFFFF;
  S.IdtrBase  = 0;
  S.IdtrLimit = 0xFFFF;

  Status = SipiRun (&S);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI Win11 self-test: SipiRun returned %r (expected SUCCESS on far jmp)\n",
            Status));
    gBS->FreePages (Page, 1);
    return Status;
  }

  // Validate the protected-mode segment caches that the real launch path
  // will install.  DS and CS both use selector 0x20; that descriptor is
  // readable code, while the SS scan must find the separate data selector.
  {
    SIPI_SEGMENT_CACHE CsCache, DsCache, SsCache;
    UINT16 SsSelector = 0;
    if (EFI_ERROR (SipiDecodeSegment (&S, S.Cs, TRUE, FALSE, FALSE, &CsCache)) ||
        EFI_ERROR (SipiDecodeSegment (&S, S.Ds, FALSE, FALSE, FALSE, &DsCache)) ||
        CsCache.Base != 0 || CsCache.Limit != 0xFFFFFFFFu ||
        DsCache.Base != 0 || DsCache.Limit != 0xFFFFFFFFu ||
        EFI_ERROR (SipiFindFlatStackSegment (&S, &SsSelector, &SsCache)) ||
        SsSelector != 0x10) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: GDT descriptor-cache validation\n"));
      gBS->FreePages (Page, 1);
      return EFI_DEVICE_ERROR;
    }
  }

  //
  // Verify the Win11-path register state.
  //
  //  - shl eax, 4 of cs gives Edi == Cs<<4 == Page (the linear base).
  //  - lgdt [0xc] gives GdtrBase == PlantedGdtBase, GdtrLimit == PlantedGdtLimit.
  //  - or eax, 0x11; mov cr0, eax gives Cr0.PE set, PG clear (Win11 defers PG).
  //  - mov ax, 0x20; mov ds, ax gives Ds == 0x20.
  //  - jmp far [edi+0x60] gives Cs == 0x20, Eip == PlantedPmStubOff.
  //
  {
    UINT32  EdiExpected = (UINT32)OrigCs << 4;
    BOOLEAN Ok = TRUE;
    if (S.Edi != EdiExpected) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: edi=0x%x expected 0x%x (shl eax,4 of cs; mov edi,eax)\n",
              S.Edi, EdiExpected));
      Ok = FALSE;
    }
    if (S.GdtrBase != PlantedGdtBase || S.GdtrLimit != PlantedGdtLimit) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: gdtr base=0x%lx limit=0x%x expected 0x%x/0x%x (66 67 lgdt [0xc])\n",
              S.GdtrBase, S.GdtrLimit, PlantedGdtBase, PlantedGdtLimit));
      Ok = FALSE;
    }
    if ((S.Cr0 & BIT0) == 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: cr0=0x%lx PE not set (66 83 C8 11; 0F 22 C0)\n",
              S.Cr0));
      Ok = FALSE;
    }
    if (S.Cr0 & BIT31) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: cr0=0x%lx PG unexpectedly set (Win11 defers PG to HalpPMStub)\n",
              S.Cr0));
      Ok = FALSE;
    }
    if (S.Ds != 0x20) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: ds=0x%x expected 0x20 (b8 20 00; 8e d8)\n",
              S.Ds));
      Ok = FALSE;
    }
    if (S.Cs != PlantedPmStubSel || S.Eip != PlantedPmStubOff) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI Win11 self-test FAIL: cs:eip=0x%04x:0x%08x expected 0x%04x:0x%08x (66 67 FF 6F 60 far jmp [edi+0x60])\n",
              S.Cs, S.Eip, PlantedPmStubSel, PlantedPmStubOff));
      Ok = FALSE;
    }
    gBS->FreePages (Page, 1);
    if (!Ok) {
      return EFI_DEVICE_ERROR;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SIPI Win11 self-test OK: edi=0x%x (cs<<4), gdt=0x%lx/0x%x, "
          "cr0=0x%lx (PE set, PG deferred), ds=0x20, cs:eip=0x%04x:0x%08x (far jmp [edi+0x60])\n",
          S.Edi, S.GdtrBase, S.GdtrLimit, S.Cr0, S.Cs, S.Eip));
  return EFI_SUCCESS;
}


//
// SipiRunSelfTestPaging - v0.25.7: exercises the paging-aware SIPI
// interpreter (SipiTranslate) with a trampoline that enables CR0.PG
// before the far protected-mode jump.  The trampoline:
//
//   cli
//   mov  eax, cr0          ; read reset CR0
//   or   eax, 0x80000001   ; set PE + PG
//   mov  cr3, eax          ; (planted page-table root - see below)
//   mov  cr0, eax          ; enable paging
//   jmp  far 0x0008:0x00010000   ; protected-mode far jump (transition)
//
// Before the trampoline runs, the test plants a 32-bit page directory
// + page table at known low physical addresses that identity-map the
// first 4 MiB (the trampoline's CS:IP and the far-jump target page).
// The interpreter must:
//
//   1. Accept CR0.PG (no EFI_UNSUPPORTED).
//   2. Walk the 32-bit page tables for the post-PG instruction fetch
//      (so the `jmp far` byte stream is read via translation, not
//      direct physical access).
//   3. Reach the far-jump transition boundary and return EFI_SUCCESS
//      with CR0.PE|PG set.
//
// Returns EFI_SUCCESS if the paging-aware interpreter walks the page
// tables and reaches the far-jump transition; EFI_DEVICE_ERROR on any
// failure.
//
EFI_STATUS
SipiRunSelfTestPaging (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_PHYSICAL_ADDRESS   Page = 0x000A0000;
  UINT8                 *Code;
  UINT8                 *Data;
  SIPI_REAL_MODE_STATE   S;
  UINTN                  Off;
  UINT32                 PlantedPd;   // page directory (low physical)
  UINT32                 PlantedPt;   // page table (low physical)
  UINT32                 PlantedCr3;
  EFI_PHYSICAL_ADDRESS   PdPage = 0x00080000;   // below 640 KiB, avoids OVMF BIOS region
  EFI_PHYSICAL_ADDRESS   PtPage = 0x00081000;

  Status = gBS->AllocatePages (
                  AllocateMaxAddress,
                  EfiBootServicesData,
                  1,
                  &Page
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test: alloc low page: %r\n", Status));
    return Status;
  }
  SetMem ((VOID *)(UINTN)Page, 4096, 0);
  Code = (UINT8 *)(UINTN)Page;
  Data = Code;

  //
  // Plant a 32-bit page directory + page table that identity-map the
  // trampoline's 4 KiB page (so the interpreter can fetch the post-PG
  // far-jump instruction through the page tables).  The PD and PT are
  // allocated at low physical addresses (below 640 KiB, avoiding OVMF's
  // BIOS-reserved region and keeping the 32-bit CR3 constraint).
  //
  // PDE[index_of_Page] -> PT (present, writable, user); the single
  // PTE that maps the trampoline's 4 KiB page is identity (present,
  // writable, user).  All other PDE/PTE entries are 0 (not present),
  // so any access outside the trampoline page faults closed.
  //
  {
    Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, 1, &PdPage);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test: alloc PD: %r\n", Status));
      gBS->FreePages (Page, 1);
      return Status;
    }
    Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, 1, &PtPage);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test: alloc PT: %r\n", Status));
      gBS->FreePages (PdPage, 1);
      gBS->FreePages (Page, 1);
      return Status;
    }
    PlantedPd  = (UINT32)PdPage;
    PlantedPt  = (UINT32)PtPage;
    PlantedCr3 = PlantedPd & 0xFFFFF000u;
    {
      volatile UINT32 *Pd = (volatile UINT32 *)(UINTN)PdPage;
      volatile UINT32 *Pt = (volatile UINT32 *)(UINTN)PtPage;
      UINT32  PdeIndex = ((UINT32)Page >> 22) & 0x3FFu;
      UINT32  PteIndex = ((UINT32)Page >> 12) & 0x3FFu;
      SetMem ((VOID *)Pd, 4096, 0);
      SetMem ((VOID *)Pt, 4096, 0);
      Pd[PdeIndex] = PlantedPt | 0x003u;   // present + writable + user
      Pt[PteIndex] = ((UINT32)Page & 0xFFFFF000u) | 0x003u;  // identity 4 KiB page
    }
  }

  //
  // Build the trampoline.  The page directory + table are at fixed
  // physical addresses; the trampoline reads CR3 from a planted
  // dword at offset 0x100 in the code page.
  //
  Off = 0;
  Code[Off++] = 0xFA;                              // cli
  //
  // mov eax, cr0   (0F 20 C0) - read reset CR0 (0x60000010: PE=0 PG=0 ET=1 NE=1)
  //
  Code[Off++] = 0x0F; Code[Off++] = 0x20; Code[Off++] = 0xC0;
  //
  // or eax, 0x80000001   (66 0D 01 00 00 80) - set PE + PG
  //
  Code[Off++] = 0x66; Code[Off++] = 0x0D;
  Code[Off++] = 0x01; Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x80;
  //
  // mov eax, [ds:0x100]  (66 A1 00 01 00 00) - load planted CR3
  //
  Code[Off++] = 0x66; Code[Off++] = 0xA1;
  Code[Off++] = 0x00; Code[Off++] = 0x01; Code[Off++] = 0x00; Code[Off++] = 0x00;
  //
  // mov cr3, eax   (0F 22 D8)
  //
  Code[Off++] = 0x0F; Code[Off++] = 0x22; Code[Off++] = 0xD8;
  //
  // mov eax, cr0; or eax, 0x80000001 again - the prior `or` was clobbered
  // by the `mov eax, [0x100]` for CR3.  Re-read CR0 and re-set PE|PG.
  //
  Code[Off++] = 0x0F; Code[Off++] = 0x20; Code[Off++] = 0xC0;
  Code[Off++] = 0x66; Code[Off++] = 0x0D;
  Code[Off++] = 0x01; Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x80;
  //
  // mov cr0, eax   (0F 22 C0) - enable PE + PG
  //
  Code[Off++] = 0x66; Code[Off++] = 0x0F; Code[Off++] = 0x22; Code[Off++] = 0xC0;
  //
  // 66 EA ptr16:32 - far jump to 0x0008:0x00010000 (the transition).
  // This instruction is fetched via the page-table walk (PG is on).
  //
  Code[Off++] = 0x66; Code[Off++] = 0xEA;
  Code[Off++] = 0x00; Code[Off++] = 0x00; Code[Off++] = 0x01; Code[Off++] = 0x00;
  Code[Off++] = 0x08; Code[Off++] = 0x00;  // selector 0x0008

  //
  // Plant CR3 at offset 0x100.
  //
  Data[0x100] = (UINT8)PlantedCr3;
  Data[0x101] = (UINT8)(PlantedCr3 >> 8);
  Data[0x102] = (UINT8)(PlantedCr3 >> 16);
  Data[0x103] = (UINT8)(PlantedCr3 >> 24);

  //
  // Set up the SIPI state.  CS = page>>4 so CS<<4 = Page; IP = 0.
  //
  SetMem (&S, sizeof (S), 0);
  S.Cs   = (UINT16)(Page >> 4);
  S.Eip  = 0;
  S.Eax  = 0;
  S.Ebx  = 0;
  S.Ecx  = 0;
  S.Edx  = 0x0600;
  S.Esi  = 0;
  S.Edi  = 0;
  S.Ebp  = 0;
  S.Esp  = 0;
  S.Ds   = (UINT16)(Page >> 4);  // DS = CS so moffs [ds:0x100] reads the planted CR3 from this page
  S.Es   = 0;
  S.Ss   = 0;
  S.Fs   = 0;
  S.Gs   = 0;
  S.Flags = FLG_IF;
  S.Cr0  = 0x60000010;   // PE=0 ET=1 NE=1 PG=0
  S.Cr3  = 0;
  S.Cr4  = 0;            // 32-bit paging (no PAE)
  S.Efer = 0;            // not long mode
  S.GdtrBase  = 0;
  S.GdtrLimit = 0xFFFF;
  S.IdtrBase  = 0;
  S.IdtrLimit = 0xFFFF;

  Status = SipiRun (&S);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI paging self-test: SipiRun returned %r (expected SUCCESS after paged far jmp)\n",
            Status));
    gBS->FreePages (PlantedPt, 1);
    gBS->FreePages (PlantedPd, 1);
    gBS->FreePages (Page, 1);
    return Status;
  }

  //
  // Verify the register state: CR0.PE and CR0.PG must both be set,
  // CR3 must hold the planted page-directory address, and the far
  // jump must have landed at cs=0x0008, eip=0x00010000.
  //
  {
    BOOLEAN Ok = TRUE;
    if ((S.Cr0 & BIT0) == 0 || (S.Cr0 & BIT31) == 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test FAIL: cr0=0x%lx expected PE|PG set\n",
              S.Cr0));
      Ok = FALSE;
    }
    if ((UINT32)S.Cr3 != PlantedCr3) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test FAIL: cr3=0x%lx expected 0x%x\n",
              S.Cr3, PlantedCr3));
      Ok = FALSE;
    }
    if (S.Cs != 0x0008 || S.Eip != 0x00010000) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] SIPI paging self-test FAIL: cs:eip=0x%04x:0x%08x expected 0x0008:0x00010000 (paged far jmp)\n",
              S.Cs, S.Eip));
      Ok = FALSE;
    }
    gBS->FreePages (PlantedPt, 1);
    gBS->FreePages (PlantedPd, 1);
    gBS->FreePages (Page, 1);
    if (!Ok) {
      return EFI_DEVICE_ERROR;
    }
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] SIPI paging self-test OK: cr0=0x%lx (PE|PG set), cr3=0x%lx, cs:eip=0x%04x:0x%08x (paged far jmp via 32-bit page tables)\n",
          S.Cr0, S.Cr3, S.Cs, S.Eip));
  return EFI_SUCCESS;
}

//
// ===========================================================================
//  Public API
// ===========================================================================
//

//
// Top-level entry: emulate the SIPI real-mode blob for an AP, then
// load the resulting protected-mode state into the AP's VMCS and
// VMRESUME.
//
// Protected-mode segment-cache data decoded from the AP's GDT.
STATIC
EFI_STATUS
SipiDecodeSegment (
  IN  SIPI_REAL_MODE_STATE  *S,
  IN  UINT16                Selector,
  IN  BOOLEAN               IsCode,
  IN  BOOLEAN               IsStack,
  IN  BOOLEAN               AllowNull,
  OUT SIPI_SEGMENT_CACHE    *Cache
  )
{
  UINT32  Offset;
  UINT64  Descriptor;
  UINT32  Access;
  UINT32  Type;
  UINT32  Dpl;
  UINT32  Limit;

  if (S == NULL || Cache == NULL) return EFI_INVALID_PARAMETER;
  SetMem (Cache, sizeof (*Cache), 0);

  if ((Selector & 0xFFF8) == 0) {
    if (!AllowNull || IsCode || IsStack) return EFI_COMPROMISED_DATA;
    Cache->AccessRights = BIT16; // VMCS unusable bit (bit 16)
    return EFI_SUCCESS;
  }

  Offset = (UINT32)(Selector & 0xFFF8);
  if ((Selector & BIT2) != 0 || (Selector & 3) != 0 ||
      Offset > S->GdtrLimit || S->GdtrLimit - Offset < 7 ||
      S->GdtrBase > 0xFFFFFFFFull ||
      S->GdtrBase + Offset > 0xFFFFFFF8ull) {
    return EFI_COMPROMISED_DATA;
  }

  Descriptor = ((UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset + 4) << 32) |
               (UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset);
  Access = (UINT32)((Descriptor >> 40) & 0xFF) |
           (UINT32)(((Descriptor >> 52) & 0x0F) << 12);
  Type = Access & 0x0F;
  Dpl = (Access >> 5) & 3;

  if ((Access & BIT4) == 0 || (Access & BIT7) == 0 || Dpl != 0) {
    return EFI_COMPROMISED_DATA;
  }
  if (IsCode) {
    // Require readable 32-bit code; long-mode and 16-bit code are not
    // valid entry targets for this software real-mode transition.
    if ((Type & BIT3) == 0 || (Type & BIT1) == 0 ||
        (Access & BIT13) != 0 || (Access & BIT14) == 0) {
      return EFI_COMPROMISED_DATA;
    }
  } else if (IsStack) {
    if ((Type & BIT3) != 0 || (Type & BIT1) == 0 || (Access & BIT13) != 0) {
      return EFI_COMPROMISED_DATA;
    }
  } else {
    if ((Access & BIT13) != 0 ||
        ((Type & BIT3) != 0 && (Type & BIT1) == 0)) {
      return EFI_COMPROMISED_DATA; // no L-bit data descriptors or unreadable code
    }
  }

  Limit = (UINT32)(Descriptor & 0xFFFF) |
          (UINT32)(((Descriptor >> 48) & 0x0F) << 16);
  if ((Access & BIT15) != 0) Limit = (Limit << 12) | 0xFFF;

  Cache->AccessRights = Access;
  Cache->Limit = Limit;
  Cache->Base = ((Descriptor >> 16) & 0xFFFFFF) |
                (((Descriptor >> 56) & 0xFF) << 24);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SipiFindFlatStackSegment (
  IN  SIPI_REAL_MODE_STATE  *S,
  OUT UINT16                *Selector,
  OUT SIPI_SEGMENT_CACHE    *Cache
  )
{
  UINT32 Offset;

  if (S == NULL || Selector == NULL || Cache == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  // Scan GDT entries for a present, ring-0, writable, flat data
  // descriptor.  Some Windows AP trampolines reload DS but leave SS
  // at its reset selector; a code descriptor can legally be used for
  // DS but cannot be reused for SS.
  for (Offset = 8; Offset <= S->GdtrLimit && S->GdtrLimit - Offset >= 7;
       Offset += 8) {
    if (!EFI_ERROR (SipiDecodeSegment (S, (UINT16)Offset,
                                       FALSE, TRUE, FALSE, Cache)) &&
        Cache->Base == 0 && Cache->Limit == 0xFFFFFFFFu) {
      *Selector = (UINT16)Offset;
      return EFI_SUCCESS;
    }
  }
  return EFI_COMPROMISED_DATA;
}

STATIC
EFI_STATUS
SipiWriteSegment (
  IN UINT16              Selector,
  IN SIPI_SEGMENT_CACHE  *Cache,
  IN UINTN               VmcsSelector,
  IN UINTN               VmcsBase,
  IN UINTN               VmcsLimit,
  IN UINTN               VmcsAccessRights
  )
{
  EFI_STATUS Status;
  Status = VmxWrite (VmcsSelector, Selector);
  if (EFI_ERROR (Status)) return Status;
  Status = VmxWrite (VmcsBase, Cache->Base);
  if (EFI_ERROR (Status)) return Status;
  Status = VmxWrite (VmcsLimit, Cache->Limit);
  if (EFI_ERROR (Status)) return Status;
  return VmxWrite (VmcsAccessRights, Cache->AccessRights);
}

STATIC
EFI_STATUS
__attribute__((unused))
SipiValidateRetainedTr (
  IN SIPI_REAL_MODE_STATE  *S
  )
{
  UINTN Selector;
  UINTN Access;
  UINTN Limit;

  if (VmxRead (VMCS_GUEST_TR_SELECTOR, &Selector) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_TR_ACCESS_RIGHTS, &Access) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_TR_LIMIT, &Limit) != EFI_SUCCESS) {
    return EFI_DEVICE_ERROR;
  }
  if ((Selector & 0xFFF8) == 0 || (Selector & 7) != 0 ||
      (Selector & 0xFFF8) > S->GdtrLimit ||
      S->GdtrLimit - (Selector & 0xFFF8) < 7 ||
      (Access & BIT4) != 0 || (Access & BIT7) == 0 ||
      (Access & 0x0F) != 0x0B || Limit < 0x67) {
    return EFI_COMPROMISED_DATA;
  }
  return EFI_SUCCESS;
}

//
// Reconstruct the VMCS TR fields from the TSS descriptor the AP's
// trampoline installed in its new GDT.  v0.25.6 only *validated* the
// retained TR cache (SipiValidateRetainedTr above); this function
// actually rebuilds TR_BASE / TR_LIMIT / TR_ACCESS_RIGHTS from the
// 16-byte 64-bit TSS descriptor at GdtrBase + (TR_selector & 0xFFF8).
//
// The 64-bit TSS descriptor is 16 bytes: the lower 8 bytes use the
// classic segment-descriptor layout (SDM -3.5.2: limit_low in bits
// 0-15, base_low:mid in bits 16-39, type/S/DPL/P in bits 40-47, limit
// high + flags in bits 48-55, base_high bits 56-63).  The upper 8
// bytes (SDM -7.2.3) hold base_high bits 32-63 in their low 32 bits
// and reserved-zero bits above.  This is the long-mode TSS descriptor
// form.
//
// Returns EFI_SUCCESS and writes the reconstructed TR fields into the
// VMCS via VmxWrite, or an error status if the new GDT has no usable
// TSS descriptor at the retained selector.
//
STATIC
EFI_STATUS
SipiReconstructTr (
  IN SIPI_REAL_MODE_STATE  *S
  )
{
  UINTN   Selector;
  UINTN   OldAccess;
  UINTN   OldLimit;
  UINT32  Offset;
  UINT64  LoDesc;
  UINT64  HiDesc;
  UINT64  FullBase;
  UINT32  FullLimit;
  UINT32  Access;
  UINT32  Type;

  //
  // Read the retained TR selector from the VMCS.  If the selector is
  // null or out of the new GDT bounds, the retained TR cannot be
  // reconstructed and the launch must refuse.
  //
  if (VmxRead (VMCS_GUEST_TR_SELECTOR, &Selector) != EFI_SUCCESS) {
    return EFI_DEVICE_ERROR;
  }
  if ((Selector & 0xFFF8) == 0 || (Selector & 7) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI: TR selector 0x%lx invalid (null or RPL/TI set)\n",
            (UINT64)Selector));
    return EFI_COMPROMISED_DATA;
  }
  Offset = (UINT32)(Selector & 0xFFF8);
  if (Offset > S->GdtrLimit ||
      S->GdtrLimit - Offset < 15 ||
      S->GdtrBase > 0xFFFFFFFFull ||
      S->GdtrBase + Offset > 0xFFFFFFF0ull) {
    //
    // A 64-bit TSS descriptor is 16 bytes; the new GDT must contain
    // all 16.  If it only contains the lower 8 (a 32-bit TSS), the
    // upper-8 read below would go out of bounds; we require the full
    // 16-byte long-mode TSS descriptor here.
    //
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI: TR selector 0x%lx does not fit a 16-byte TSS descriptor in GDT@0x%lx/0x%x\n",
            (UINT64)Selector, (UINT64)S->GdtrBase, (UINT32)S->GdtrLimit));
    return EFI_COMPROMISED_DATA;
  }

  LoDesc = ((UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset + 4) << 32) |
           (UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset);
  HiDesc = ((UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset + 12) << 32) |
           (UINT64)SipiReadDword ((UINT32)S->GdtrBase + Offset + 8);

  Access = (UINT32)((LoDesc >> 40) & 0xFF) |
           (UINT32)(((LoDesc >> 52) & 0x0F) << 12);
  Type = Access & 0x0F;

  //
  // SDM -3.5.2 / VMCS -24.4.1: TR must be a present (P=1) busy 64-bit
  // TSS (system segment: S=0; type 0xB = busy 64-bit TSS).  The limit
  // must be at least 104 bytes (0x68) for a 64-bit TSS.
  //
  if ((Access & BIT4) != 0 || (Access & BIT7) == 0 ||
      Type != 0x0B) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI: TR descriptor at GDT+0x%x not present busy 64-bit TSS (access=0x%08x)\n",
            Offset, Access));
    return EFI_COMPROMISED_DATA;
  }

  //
  // Reconstruct the limit (granularity-aware) and the full 64-bit base.
  // Lower 8 bytes: base_low:mid in bits 16-39, base_high bits 56-63
  // (the legacy 32-bit base).  Upper 8 bytes: base_high bits 32-63 in
  // the low 32 bits.
  //
  FullLimit = (UINT32)(LoDesc & 0xFFFF) |
              (UINT32)(((LoDesc >> 48) & 0x0F) << 16);
  if ((Access & BIT15) != 0) {
    FullLimit = (FullLimit << 12) | 0xFFF;
  }
  if (FullLimit < 0x67) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI: TR descriptor limit 0x%x below minimum 0x67\n",
            FullLimit));
    return EFI_COMPROMISED_DATA;
  }

  FullBase = ((LoDesc >> 16) & 0xFFFFFF) |
             (((LoDesc >> 56) & 0xFF) << 24) |
             ((HiDesc & 0xFFFFFFFFull) << 32);

  //
  // Write the reconstructed TR fields into the VMCS.  The selector is
  // retained (it already indexes the new GDT correctly); only base,
  // limit, and access-rights are rebuilt from the descriptor.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_TR_BASE, FullBase)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_LIMIT, FullLimit)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_ACCESS_RIGHTS, Access))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] SIPI: TR VMCS field write failed (sel=0x%lx base=0x%lx limit=0x%x access=0x%x)\n",
            (UINT64)Selector, (UINT64)FullBase, FullLimit, Access));
    return EFI_DEVICE_ERROR;
  }

  //
  // Silence the unused-OldAccess/OldLimit reads (the retained values
  // are superseded by the reconstruction; they are read only to
  // confirm the VMCS field is accessible on this CPU).
  //
  if (VmxRead (VMCS_GUEST_TR_ACCESS_RIGHTS, &OldAccess) != EFI_SUCCESS ||
      VmxRead (VMCS_GUEST_TR_LIMIT, &OldLimit) != EFI_SUCCESS) {
    return EFI_DEVICE_ERROR;
  }
  (void)OldAccess;
  (void)OldLimit;

  return EFI_SUCCESS;
}

#endif /* !SSE42HV_SIPI_VM86 - end of the software interpreter path */

//
// On success, the AP is now in VMX non-root running protected-mode
// code; return ExitActionResume so the trampoline VMRESUMEs.  On
// failure, halt the AP.
//------------------------------------------------------------------------------
// VM86 guest state for a SIPI-launched AP.
//
// A SIPI delivers an 8086 environment: CS:IP = vector<<12 : 0, 64 KiB segments,
// privilege level 3.  That is virtual-8086 mode, and VT-x can enter a guest in
// it natively - so the CPU runs the stub's 16-bit code itself and we only have
// to handle the privileged transitions (lgdt/lidt/mov cr0/int) as exceptions.
//
// This must run with paging ON (CR0_FIXED0 requires PG, and there is no
// Unrestricted Guest here), so CR3 points at the host identity tables: the
// 20-bit VM86 addresses then translate 1:1 and the stub sees the memory it
// expects.
//
//
// v56 (audit H-3): the VM86 SIPI launch is only safe while #GP interception is
// armed on that AP's VMCS.  Every VM86 privileged opcode (LGDT, `mov cr0`,
// `INT n` without VME) is delivered as a #GP; with the bitmap bit clear the
// processor vectors it to the host IDT's fatal #GP sink and the AP dies in VMX
// root.  The old code discarded both the VMWRITE and its readback status and
// still set SipiVm86Guest, which suppresses the dispatcher's RIP/RFLAGS/RSP
// write-back - so a silently-dropped bitmap write was the worst possible
// failure.  The launch now requires the bit to be present in the VMCS after
// the write; this pure predicate is what both the launch and the KAT use.
//
BOOLEAN
EFIAPI
SipiVm86GpInterceptArmed (
  IN UINTN  ExceptionBitmap
  )
{
  return (BOOLEAN)((ExceptionBitmap & (UINTN)EXCEPTION_BITMAP_GP) != 0);
}

#if SSE42HV_SIPI_VM86
STATIC
EFI_STATUS
SipiSetupVm86Guest (
  IN SIPI_REAL_MODE_STATE  *S,
  IN UINT8                  Vector,
  IN UINTN                  CpuIndex
  )
{
  UINT64  Cr0Fixed0;
  UINT64  Cr0Fixed1;
  UINT64  Cr4Fixed0;
  UINT64  Cr4Fixed1;
  UINT64  GuestCr0;
  UINT64  GuestCr0View;
  UINT64  GuestCr4;
  UINT64  SegBase = (UINT64)Vector << 12;
  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  //
  // Every CR0_FIXED0 bit must be set in the guest CR0 or VM entry fails the
  // guest-state check (Bochs: "VMENTER FAIL: VMCS guest invalid CR0"; SDM
  // Vol. 3C 26.3.1.1).  PE and PG are the obvious ones, but the fixed-0 set
  // also contains NE - and the SIPI reset value in S is zeroed by the caller,
  // so OR-ING only PE|PG left NE clear and the first VM86 entry after the
  // INIT kick was rejected with InvalidGuestState.  OR the whole fixed-0 set
  // in, then re-apply fixed-1, exactly like the protected-mode launch does.
  //
  GuestCr0 = (S->Cr0 | CR0_PE | BIT31 | Cr0Fixed0) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(CR0_CD | CR0_NW));
  //
  // The guest's own view of CR0 while it runs in VM86 must be the REAL-MODE
  // value: PE=0 and PG=0.  The real CR0 above carries PE|PG only because a
  // UG-less CPU cannot enter a PE=0/PG=0 guest (CR0_FIXED0); publishing that
  // value into the read shadow is a lie the guest can act on, and it is the
  // root cause of the 2-CPU `ExitBootServices` hang:
  //
  //   the firmware's MpFuncs 16-bit stub does `mov eax, cr0 / or eax, 3 /
  //   mov cr0, eax` to enter protected mode.  With PG=1 in the shadow the
  //   value it writes has PG=1, so the VM86 leave took the "no paging
  //   illusion" branch, the stub's `mov cr3, <PML4>` below 4 GiB was
  //   installed LIVE while the CPU was still in 32-bit PAE with LME=0, the
  //   next fetch (0xBF5E4046) had no translation and the resulting #PF
  //   (IDTR=0) triple-faulted the AP - so the firmware's park handshake
  //   never completed and `MpInitChangeApLoopCallback` spun in
  //   `while (mNumberToFinish > 0)` inside ExitBootServices for ever.
  //
  // With PE|PG cleared the stub reads 0x30-ish (ET|NE|MP), ORs in PE and
  // writes PG=0, which arms shadow paging exactly as the architectural
  // sequence requires: the CR3 load is deferred into ShadowCr3 and the
  // stub's own later `bts eax,31 / mov cr0` commits it atomically with
  // LME/LMA.  This is also what the OS trampolines need - they read CR0 and
  // OR in PE the same way (see HandleVm86Privileged's `or eax, 0x11` note).
  // The S3 wake VM86 entry already publishes the architectural real-mode
  // value (SSE42HV_S3_WAKE_REAL_CR0); this makes the SIPI path consistent.
  //
  GuestCr0View = GuestCr0 & ~((UINT64)(CR0_PE | BIT31));
  //
  // VME lets the CPU handle VM86 int n through the V86 IVT and virtualise
  // cli/sti via VIF, so the stub's real-mode interrupt path works without us
  // emulating it.  Only set it if the CPU allows it.
  //
  GuestCr4 = (S->Cr4 | Cr4Fixed0 | BIT5 | BIT0) & Cr4Fixed1;   // PAE + VME
  if ((GuestCr0 & ~Cr0Fixed1) != 0 || (GuestCr4 & ~Cr4Fixed1) != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI/VM86 refused: CR0/CR4 fixed-bit violation\n",
            CpuIndex));
    return EFI_COMPROMISED_DATA;
  }
  //
  // CR3 + paging: identity tables, so VM86's 20-bit addresses are physical.
  //
  {
    //
    // IA-32e mode guest must be OFF: RFLAGS.VM and that entry control cannot
    // coexist, and with IA-32e off the CPU reads CR3 as a 4-entry PDPT - so CR3
    // must point at the PDPT, not at the PML4 (which also avoids its reserved
    // bits).
    //
    UINTN   EntryCtls = 0;
    if (VmxRead (VMCS_CTRL_ENTRY, &EntryCtls) == EFI_SUCCESS) {
      (VOID)VmxWrite (VMCS_CTRL_ENTRY, (UINT32)EntryCtls & ~VM_ENTRY_LONG_MODE);
    }
    //
    // v56 (audit M-5): refuse when the legacy-PAE PDPT is missing.  The old
    // code fell back to PML4[0] & ~0xFFF as the guest CR3; with IA-32e entry
    // off the CPU then walks a PML4E as a PDPTE.  That is not a translation
    // the architecture describes - it only "worked" because the first PML4E
    // happens to point at the host PDPT.  Pdpt32Phys is allocated by
    // VmxHostPrepare from the arena and a failure there already means the
    // platform is unusable for a non-IA-32e guest, so fail closed here.
    //
    if (gVmxHostBlock.Pdpt32Phys == 0) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 refused: no legacy-PAE PDPT "
              "(Pdpt32Phys=0) - a 32-bit CR3 cannot be built\n",
              (UINT64)CpuIndex));
      return EFI_DEVICE_ERROR;
    }
  }

  //
  // Guest/host masks: the SIPI/VM86 launch depends on the guest's own
  // `mov cr0` being TRAPPED - that write is the architectural exit from the
  // PG=0 illusion (it installs the deferred CR3 and lets VmxSyncGuestLma derive
  // LMA=1).  A VMCS that arrives here from VmxSetupVmcsParkGuest() has CR0
  // guest/host mask = 0 (the park guest must not take CR0 exits), so without
  // this the AP that S3 woke runs the whole trampoline with PE/PG unowned:
  // measured on the 2-CPU Clover S3 rig (docs), the `mov cr0,0x80050033` at
  // rip=0x90062 produced NO exit, the deferred CR3 (0x92000) was never
  // installed and EFER.LMA stayed 0, so the guest's 64-bit far jump
  // (ljmp 0x10:0x900F0) ran the 64-bit entry stub in a CS.L=1/LMA=0 state and
  // the CPU ended up executing BIOS-shadow data at 0xFF65 (triple fault, CPU1
  // lost: "CPU1 failed to report alive state").
  //
  // The boot-time launch already installs exactly this pair through
  // VmxSetupVmcsControls(); every path that re-launches an existing VMCS (the
  // S3 park -> SIPI wake in particular) has to restore it.  Defined once in
  // Internal.h so the three sites cannot drift apart, and pinned by the
  // VM86_LAUNCH_MASKS KAT.
  //
  if (EFI_ERROR (VmxWrite (VMCS_CR0_GUEST_HOST_MASK,
                           (UINTN)SSE42HV_GUEST_CR0_HOST_MASK)) ||
      EFI_ERROR (VmxWrite (VMCS_CR4_GUEST_HOST_MASK,
                           (UINTN)SSE42HV_GUEST_CR4_HOST_MASK))) {
    return EFI_DEVICE_ERROR;
  }
  //
  // Read them back: a silently-dropped VMWRITE here is the difference between
  // an AP that commits its page tables at `mov cr0` and one that triple-faults
  // inside BIOS-shadow data, so the failure must be loud at the launch.
  //
  {
    UINTN  Cr0MaskBack = 0;

    if (VmxRead (VMCS_CR0_GUEST_HOST_MASK, &Cr0MaskBack) != EFI_SUCCESS ||
        !VmxCr0MaskOwnsPaging ((UINT64)Cr0MaskBack)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 refused: CR0 guest/host mask 0x%lx "
              "does not own PE|PG - the guest's PG=1 write would not exit and "
              "the deferred CR3/LMA commit could never happen\n",
              (UINT64)CpuIndex, (UINT64)Cr0MaskBack));
      return EFI_DEVICE_ERROR;
    }
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR3, (UINTN)gVmxHostBlock.Pdpt32Phys)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, GuestCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR4, GuestCr4)) ||
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, GuestCr0View)) ||
      //
      // Read shadow: the AP's CR4 as the stub wrote it.  OSXSAVE cannot live
      // in the real field (CR4_FIXED1[18]=0 on this host), so a value the
      // trampoline asked for has to be carried here or the AP would read back
      // a CR4 that contradicts its own write.
      //
      // CR4.VMXE is the exception in the other direction: CR4_FIXED0 forces it
      // into the *real* field (VMXON requires it), but it is hypervisor state,
      // not guest state - the guest must never see that VMX is enabled.  The
      // BSP's own read shadow strips it in VmxSetupVmcsGuest; the AP launch
      // paths have to do the same or the AP reports a different CR4 from the
      // BSP it just booted on.
      //
      EFI_ERROR (VmxWrite (VMCS_CR4_READ_SHADOW,
                           VmxGuestCr4Shadow (GuestCr4, S->Cr4)))) {
    return EFI_DEVICE_ERROR;
  }
  //
  // Read CR4 back: "| BIT0 (VME) then & CR4_FIXED1" hides a lost VME
  // completely, and with VME gone every VM86 INT n is a #GP instead of being
  // vectorised through the V86 IVT.  The #GP handler needs to know which of
  // the two worlds this CPU is in.  (The BSP thunk path does the same in
  // VmxEnterVm86RealMode.)
  //
  {
    UINTN  Cr4Back = 0;

    if (!EFI_ERROR (VmxRead (VMCS_GUEST_CR4, &Cr4Back)) && (Cr4Back & BIT0) != 0) {
      gVmxContext[CpuIndex].Vm86Vme = TRUE;
    } else {
      gVmxContext[CpuIndex].Vm86Vme = FALSE;
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: VM86 CR4.VME lost in the CR4_FIXED1 mask "
              "(requested 0x%lx, CR4 0x%lx, Fixed1 0x%lx) - INT n needs the "
              "software fallback\n",
              CpuIndex, GuestCr4, (UINT64)Cr4Back, Cr4Fixed1));
    }
  }
  //
  // TR for the VM86 guest: program it instead of inheriting whatever the
  // firmware left.  A busy-TSS image the hypervisor owns, with base 0x... and
  // limit 0x67, also carries the VME interrupt redirection bitmap (32 zero
  // bytes at TSS+0x48..0x67 when the I/O map base is 0x68) - all zero means
  // "redirect every vector through the V86 IVT", which is what the stub wants.
  // Same selector VmxSetupVmcsGuest installs, so the AP's post-VM86 TR is
  // already correct and needs no restore on this path.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_TR_SELECTOR, (UINTN)gVmxHostBlock.GuestTrSelector)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_BASE,
                           (UINTN)VmxHostTssForCpu (CpuIndex, TRUE))) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_LIMIT, 0x67)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_TR_ACCESS_RIGHTS, 0x8B))) {
    return EFI_DEVICE_ERROR;
  }
  //
  // Segments: base = selector << 4, limit 0xFFFF, DPL 3, 16-bit types,
  // present, G=0, D/B=0, L=0.
  //
  // v53 (audit F-10): match the ARCHITECTURAL SIPI reset state, not the CS
  // value.  After INIT-SIPI the processor starts with CS = vector<<8 (base
  // vector<<12) and DS/ES/SS = 0 (base 0, limit 0xFFFF); only CS points at the
  // trampoline page.  The old code copied the CS selector/base into SS/DS/ES,
  // so early data and stack accesses resolved into the trampoline page instead
  // of low memory.  Real trampolines reload these segments themselves; the
  // reset state is what a trampoline that does not is entitled to see.
  //
  {
    UINTN  CsSel = ((UINTN)Vector << 8) & 0xFFFF;
    UINT32  CodeAr = 0x0000F3;  // VM86 requires exactly 0xF3: P=1 DPL=3 S=1 type=3
    UINT32  DataAr = 0x0000F3;  // VM86 requires exactly 0xF3 for CS/SS/DS/ES/FS/GS
    if (EFI_ERROR (VmxWrite (VMCS_GUEST_CS_SELECTOR, CsSel)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_BASE, SegBase)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_CS_ACCESS_RIGHTS, CodeAr)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_SS_SELECTOR, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_SS_BASE, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_SS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_SS_ACCESS_RIGHTS, DataAr)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_DS_SELECTOR, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_DS_BASE, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_DS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_DS_ACCESS_RIGHTS, DataAr)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_ES_SELECTOR, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_ES_BASE, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_ES_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_ES_ACCESS_RIGHTS, DataAr)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_FS_SELECTOR, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_FS_BASE, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_FS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_FS_ACCESS_RIGHTS, 0x0000F3)) ||   // VM86 needs 0xF3
        EFI_ERROR (VmxWrite (VMCS_GUEST_GS_SELECTOR, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_GS_BASE, 0)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_GS_LIMIT, 0xFFFF)) ||
        EFI_ERROR (VmxWrite (VMCS_GUEST_GS_ACCESS_RIGHTS, 0x0000F3))) {    // VM86 needs 0xF3
      return EFI_DEVICE_ERROR;
    }
  }
  //
  // RFLAGS.VM = 1 and RFLAGS[1] = 1; RIP = 0, RSP at the top of the segment.
  //
  // GUEST_ACTIVITY_STATE must become ACTIVE here: the AP is launched from an
  // INIT exit, i.e. right after HandleInit put it into the HLT activity state.
  // Without this write the VM entry is legal but the CPU stops at the HLT
  // state and the trampoline never executes.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_LIMIT, 0xFFFF)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_LIMIT, 0xFFFF)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS, 0x20002)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RIP, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RSP, 0xFFFE)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_CTRL_ENTRY_INSTR_LENGTH, 0))) {
    return EFI_DEVICE_ERROR;
  }
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU%lu: AP launched in VM86 at 0x%lx:0 (identity paging, "
          "CR0.real=0x%lx view=0x%lx CR4=0x%lx VM86Vme=%u TR=0x%lx)\n",
          CpuIndex, (UINT64)((UINTN)Vector << 12), GuestCr0, GuestCr0View,
          GuestCr4, (UINT32)(gVmxContext[CpuIndex].Vm86Vme ? 1 : 0),
          (UINT64)gVmxHostBlock.GuestTrSelector));
//
  //
  // #GP interception is per-VMCS, so enable it only on this AP's VMCS while it
  // runs in VM86.  Every other CPU keeps the #UD-only bitmap.
  //
  {
    UINTN  Bitmap = 0;
    UINTN  BitmapBack = 0;

    if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &Bitmap) != EFI_SUCCESS) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 refused: cannot read the exception "
              "bitmap (cannot prove #GP interception is off)\n",
              (UINT64)CpuIndex));
      return EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR (VmxWrite (VMCS_CTRL_EXCEPTION_BITMAP,
                             (UINT32)(Bitmap | EXCEPTION_BITMAP_GP)))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 refused: failed to arm #GP "
              "interception (bitmap 0x%lx) - a VM86 privileged opcode would "
              "vector to the host's fatal #GP sink\n",
              (UINT64)CpuIndex, (UINT64)Bitmap));
      return EFI_DEVICE_ERROR;
    }
    //
    // Read it back, exactly like the CR0/CR4 mask check above: the VMWRITE
    // returning success is not proof the field holds the bit.
    //
    if (VmxRead (VMCS_CTRL_EXCEPTION_BITMAP, &BitmapBack) != EFI_SUCCESS ||
        !SipiVm86GpInterceptArmed (BitmapBack)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 refused: #GP interception not armed "
              "after the write (bitmap 0x%lx) - the AP would die in VMX root\n",
              (UINT64)CpuIndex, (UINT64)BitmapBack));
      return EFI_DEVICE_ERROR;
    }
  }
  //
  // From here until the guest's `mov cr0` sets PE, every #GP handler writes
  // the VMCS directly; tell the dispatcher not to overwrite RIP/RFLAGS/RSP from
  // the C-side shadow on resume (see the SipiVm86Guest comment in Internal.h).
  //
  gVmxContext[CpuIndex].SipiVm86Guest = TRUE;
  return EFI_SUCCESS;
}
#endif
EXIT_ACTION
SipiEmulateAndLaunch (
  IN UINT8   SipiVector,
  IN UINTN   CpuIndex
  )
{
  SIPI_REAL_MODE_STATE  S;
  UINT32                StartPc;
  UINTN                 EntryControls, ExitControls;
#if !SSE42HV_SIPI_VM86
  EFI_STATUS            Status;
  SIPI_SEGMENT_CACHE    CsCache, DsCache, EsCache, SsCache, FsCache, GsCache;
  UINT64                GuestCr0, GuestCr4;
  UINT64                Cr0Fixed0, Cr0Fixed1, Cr4Fixed0, Cr4Fixed1;
#endif

  if (CpuIndex >= SSE42HV_MAX_VCPU) {
    return ExitActionHalt;
  }

  //
  // EFER no longer gates the AP launch.  This used to refuse unless the VMCS
  // had the "load IA32_EFER" VM-entry control and the EFER save/load VM-exit
  // controls - none of which exist on Penryn/Wolfdale, so AP bring-up could
  // never succeed on the actual target.  The guest's EFER is now carried by
  // the VM-entry MSR-load list (and the host's restored by the VM-exit list),
  // which is baseline VMX and works on this hardware.
  //
  if (VmxRead (VMCS_CTRL_ENTRY, &EntryControls) != EFI_SUCCESS ||
      VmxRead (VMCS_CTRL_EX, &ExitControls) != EFI_SUCCESS) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI refused: cannot read VMCS controls\n",
            CpuIndex));
    return ExitActionHalt;
  }

  //
  // Point the VM-entry MSR-load list at this AP's EFER before the launch.
  //
  //
  // The AP starts in 32-bit protected mode with EFER = 0 (no LME/LMA).  S has
  // not been initialised yet at this point - it is zeroed a few lines below -
  // so reading S.Efer here put stack garbage into the VM-entry MSR-load list.
  //
  VmxSetGuestEfer (&gVmxContext[CpuIndex], 0);

  SetMem (&S, sizeof (S), 0);

  //
  // Real-mode startup state per the SDM (-8.4.2 "Multiple-Processor
  // (MP) Initialisation", Table 8-2):
  //
  //   CS.selector = SIPI_vector << 8
  //   CS.base    = SIPI_vector << 12   (real mode: base = selector << 4)
  //   IP         = SIPI_vector << 12    ... no, IP = 0
  //
  // Actually the SIPI sets CS.selector = vector << 8, CS.base =
  // vector << 12, IP = 0.  (The vector occupies bits 7:0 of the
  // SIPI command; CS.selector = vector << 8 gives the right segment
  // base = selector << 4 = vector << 12.)
  //
  S.Cs = (UINT16)((UINT16)SipiVector << 8);
  S.Eip = 0;

  //
  // Standard real-mode register reset values.  These match the
  // SDM and what real firmware emulates for the AP.
  //
  S.Eax = 0;
  S.Ebx = 0;
  S.Ecx = 0;
  S.Edx = 0;           // AP reset register state; CPU identity comes from CPUID
  S.Esi = 0;
  S.Edi = 0;
  S.Ebp = 0;
  S.Esp = 0;           // caller will set up SS:SP before launch
  S.Ds = 0;
  S.Es = 0;
  S.Ss = 0;
  S.Fs = 0;
  S.Gs = 0;
  // INIT/SIPI reset state: RFLAGS bit 1 is fixed, IF is clear.
  // The trampoline must explicitly STI before maskable interrupts run.
  S.Flags = BIT1;
  S.Cr0 = 0x60000010;  // PE=0, ET=1, NE=1, PG=0  (SDM reset value)
  S.Cr3 = 0;            // trampoline's "mov cr3, reg" sets this if present
  S.GdtrBase  = 0;
  S.GdtrLimit = 0xFFFF;
  S.IdtrBase  = 0;
  S.IdtrLimit = 0xFFFF;

  StartPc = SipiLinear (S.Cs, S.Eip);
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU%lu: SIPI real-mode emulation at phys 0x%08x (vec=0x%02x)\n",
          CpuIndex, StartPc, SipiVector));

  //
  // Run the interpreter.  It returns EFI_SUCCESS only after the far
  // jump with CR0.PE set; S then contains the protected-mode
  // register state at the point of the far jump.
#if SSE42HV_SIPI_VM86
  //
  // VM86 path: hand the AP to the CPU as a virtual-8086 task at the SIPI
  // vector and let hardware execute the 16-bit stub.  The protected-mode
  // construction below is skipped entirely - the stub's selectors are real-
  // mode values and decoding them as protected-mode descriptors is exactly
  // what used to fail before the launch.
  //
  {
      //
      // The interpreter has not run yet, so S holds nothing: the VM86 state
      // is built entirely from the SIPI vector and the CPU capabilities.
      //
      SetMem (&S, sizeof (S), 0);
      //
      // Seed the architectural reset CR0 (ET|NE, PE=0, PG=0).  The fixed-0
      // bits are OR-ed in by SipiSetupVm86Guest; this keeps ET as well, so the
      // launched guest matches the BSP's VM86 thunk state (CR0=0x80000031)
      // instead of a hand-built 0x80000001 that VM entry rejected.
      //
      S.Cr0 = 0x60000010;

    EFI_STATUS  Vm86Status = SipiSetupVm86Guest (&S, SipiVector, CpuIndex);
    if (EFI_ERROR (Vm86Status)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] CPU%lu: SIPI/VM86 setup failed: %r\n",
              CpuIndex, Vm86Status));
      return ExitActionHalt;
    }

    //
    // Keep the C-side shadow authoritative (same as the protected-mode path).
    // SipiSetupVm86Guest programmed RIP=0/RSP=0xFFFE/RFLAGS=0x20002 into the
    // VMCS; the dispatcher's universal write-back would otherwise overwrite
    // them with the AP's stale pre-INIT shadow (RFLAGS.VM would be cleared).
    // Clear WaitForSipi so a second SIPI is the architectural no-op.
    //
    gVmxContext[CpuIndex].WaitForSipi = FALSE;
    gVmxContext[CpuIndex].SipiVector  = SipiVector;
    gGuestCurrent->OrigRip    = 0;
    gGuestCurrent->OrigRsp    = 0xFFFE;
    gGuestCurrent->OrigRflags = 0x20002;
    //
    // V24-2: this CPU was just started by a SIPI that arrived while it was in
    // the WAIT_FOR_SIPI park.  Arm the "just launched" window so a latched INIT
    // that was blocked in wait-for-SIPI (and is delivered as the first exit
    // after this launch) is not mistaken for a live INIT to a running AP by
    // HandleInit.  The dispatcher clears the flag on any other exit.
    //
    //
    // V34 (audit 2.1): the launch is complete - this CPU now executes guest
    // code, so for an OS launch the OS owns it.  Retire the firmware AP
    // HLT-park watch before the first guest instruction: otherwise HLT
    // exiting stays armed for the process lifetime and the OS's first
    // `cli; hlt` on this AP is converted into a WAIT_FOR_SIPI park, i.e. the
    // CPU silently disappears.  Runs on this CPU, whose VMCS is loaded.
    //
    // S3 PI (docs/S3_PI_16BIT_TRANSFER.md section 7.5): the exception is a
    // launch the FIRMWARE performs for its own S3 resume, recognised by the
    // BSP's S3WakeTransferArmed window (S3VmxReArm arms it, the wake-vector
    // transfer consumes it).  That AP is not OS-owned yet: it has to run the
    // firmware's relocated loop and have its `cli; hlt` / `cli; mwait`
    // become the WAIT_FOR_SIPI park, so the trap is kept and widened instead
    // of retired (VmxArmS3FirmwareApHalt / VmxParkS3FirmwareAp).
    //
    if (gVmxContext[0].S3WakeTransferArmed) {
      VmxArmS3FirmwareApHalt (CpuIndex);
    } else {
      gVmxContext[CpuIndex].S3FirmwareAp = FALSE;
      VmxDisarmApHltWatch (CpuIndex, TRUE);
    }
    gVmxContext[CpuIndex].ApFreshLaunch = TRUE;
    return ExitActionResume;
  }
#endif
#if !SSE42HV_SIPI_VM86
  //
  // Software-interpreter path: only this configuration calls SipiRun.
  // With SSE42HV_SIPI_VM86 == 1 the block above always returns, so none
  // of the protected-mode construction below is reachable (and SipiRun
  // is not even compiled).
  //
  Status = SipiRun (&S);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI emulation failed: %r\n",
            CpuIndex, Status));
    return ExitActionHalt;
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU%lu: SIPI reached protected mode  CS=0x%04x EIP=0x%08x "
          "CR0=0x%016lx GDTbase=0x%016lx\n",
          CpuIndex, S.Cs, S.Eip, S.Cr0, S.GdtrBase));

  // Rebuild hidden segment caches from the GDT loaded by the trampoline.
  // Merely changing VMCS selectors leaves the old long-mode cache state.
  if (EFI_ERROR (SipiDecodeSegment (&S, S.Cs, TRUE, FALSE, FALSE, &CsCache)) ||
      EFI_ERROR (SipiDecodeSegment (&S, S.Ds, FALSE, FALSE, FALSE, &DsCache)) ||
      EFI_ERROR (SipiDecodeSegment (&S, S.Es, FALSE, FALSE, TRUE, &EsCache)) ||
      EFI_ERROR (SipiDecodeSegment (&S, S.Fs, FALSE, FALSE, TRUE, &FsCache)) ||
      EFI_ERROR (SipiDecodeSegment (&S, S.Gs, FALSE, FALSE, TRUE, &GsCache))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI refused: unsupported CS/data descriptor in AP GDT\n",
            CpuIndex));
    return ExitActionHalt;
  }

  if (CsCache.Base != 0 || CsCache.Limit != 0xFFFFFFFFu ||
      DsCache.Base != 0 || DsCache.Limit != 0xFFFFFFFFu) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI refused: Windows AP bridge requires flat CS/DS descriptors\n",
            CpuIndex));
    return ExitActionHalt;
  }

  // A null SS is not a valid protected-mode stack cache.  Find a
  // writable flat data descriptor independently of DS: Windows may
  // legally load a readable code descriptor into DS before the far jump.
  if ((S.Ss & 0xFFF8) == 0) {
    if (EFI_ERROR (SipiFindFlatStackSegment (&S, &S.Ss, &SsCache))) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: AP GDT has no flat writable SS descriptor\n", CpuIndex));
      return ExitActionHalt;
    }
  } else if (EFI_ERROR (SipiDecodeSegment (&S, S.Ss, FALSE, TRUE, FALSE, &SsCache))) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: invalid SS descriptor\n", CpuIndex));
    return ExitActionHalt;
  }

  //
  // Advisory only.  The pre-INIT VMCS TR fields already point at the
  // synthesized TSS in runtime memory, and INIT does not disturb them, so the
  // launch does not depend on the AP having installed a 64-bit TSS descriptor in
  // its own GDT.  Windows' real-mode stub does not: it loads a minimal
  // code/data GDT and programs TR much later.  Requiring the descriptor here
  // made every Windows AP launch refuse, i.e. the second core never started.
  //
  if (EFI_ERROR (SipiReconstructTr (&S))) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] CPU%lu: TR kept from the pre-INIT VMCS (AP GDT has no "
            "busy 64-bit TSS descriptor)\n",
            CpuIndex));
  }

  Cr0Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED0);
  Cr0Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR0_FIXED1);
  Cr4Fixed0 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED0);
  Cr4Fixed1 = AsmReadMsr64 (MSR_IA32_VMX_CR4_FIXED1);
  //
  // CR0_FIXED0 applies to the GUEST CR0 too.  Without Unrestricted Guest
  // (which Wolfdale lacks) the VM-entry guest-state check requires every
  // FIXED0 bit to be 1 - Bochs enforces it as "~guest.cr0 & CR0_FIXED0" and
  // SDM Vol. 3C 26.3.1.1 states it for CR0.PE/CR0.PG.  A trampoline that
  // reaches the far jump with PG still 0 (a 32-bit-only stub) therefore used
  // to pass the local `& Cr0Fixed1` mask and then fail VM entry with invalid
  // guest state.  OR the fixed-0 bits in (then re-apply fixed-1), exactly as
  // SipiSetupVm86Guest does for the VM86 launch.  With PG forced on, CR3 must
  // be a page directory the trampoline set up; the interpreter only reaches
  // this point after a far jump, i.e. after the stub's protected-mode setup.
  //
  // CR0.CD/NW are seeded from the reset value (0x60000010) and are host-owned in
  // the mov-to-CR0 handler, so the guest can never clear them afterwards.  Clear
  // them here or the AP runs with caches disabled for the rest of its life.
  //
  GuestCr0 = (S.Cr0 | CR0_PE | CR0_PG | Cr0Fixed0) & Cr0Fixed1;
  GuestCr0 &= ~((UINT64)(CR0_CD | CR0_NW));
  //
  // Preserve the trampoline's CR4 (it may have set PAE for the long-
  // mode transition), constrained by the VMX fixed-bit MSRs.  This
  // replaces the v0.25.6 GuestCr4 = Cr4Fixed0 only path, which would
  // have cleared PAE on a long-mode-bound AP.
  //
  GuestCr4 = (S.Cr4 | Cr4Fixed0) & Cr4Fixed1;
  if ((GuestCr0 & ~Cr0Fixed1) != 0 || (GuestCr4 & ~Cr4Fixed1) != 0) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: CR0/CR4 fixed-bit violation\n", CpuIndex));
    return ExitActionHalt;
  }

  if (EFI_ERROR (VmxWrite (VMCS_GUEST_CR0, GuestCr0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR3, S.Cr3)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_CR4, GuestCr4)) ||
      EFI_ERROR (VmxWrite (VMCS_CR0_READ_SHADOW, GuestCr0)) ||
      //
      // Same read-shadow rule as the VM86 AP launch: the trampoline's
      // OSXSAVE request survives only here, because the real CR4 cannot
      // carry it on this host.  And, like the BSP's shadow
      // (VmxSetupVmcsGuest), CR4.VMXE - forced into the real field by
      // CR4_FIXED0 - is never visible to the guest.
      //
      EFI_ERROR (VmxWrite (VMCS_CR4_READ_SHADOW,
                           VmxGuestCr4Shadow (GuestCr4, S.Cr4))) ||
      //
      // Carry the trampoline's EFER (it may have set LME for the long-
      // mode transition).  v0.25.6 hard-zeroed this, which would have
      // dropped the guest out of long mode at VM-entry.  The fixed-bit
      // constraints on EFER.LMA (must equal CR0.PG & EFER.LME) are
      // enforced by the processor at VM-entry; the trampoline must have
      // set LME before PG, which the interpreter now permits.
      //
      // EFER is loaded by the VM-entry MSR list (VmxSetGuestEfer above),
      // not by the VMCS field - Penryn has no "load IA32_EFER" control.
      EFI_ERROR (VmxWrite (VMCS_GUEST_DR7, 0x400)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IA32_DEBUGCTL, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_INTERRUPTIBILITY, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_CS, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_ESP, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_SYSENTER_EIP, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RIP, (UINTN)S.Eip)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RSP, (UINTN)S.Esp)) ||
      EFI_ERROR (VmxWrite (VMCS_CTRL_ENTRY,
                           (UINT32)EntryControls & ~VM_ENTRY_LONG_MODE))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] CPU%lu: SIPI refused: failed to program protected-mode CR/EFER state\n",
            CpuIndex));
    return ExitActionHalt;
  }

  if (EFI_ERROR (SipiWriteSegment (S.Cs, &CsCache, VMCS_GUEST_CS_SELECTOR,
                                   VMCS_GUEST_CS_BASE, VMCS_GUEST_CS_LIMIT,
                                   VMCS_GUEST_CS_ACCESS_RIGHTS)) ||
      EFI_ERROR (SipiWriteSegment (S.Ds, &DsCache, VMCS_GUEST_DS_SELECTOR,
                                   VMCS_GUEST_DS_BASE, VMCS_GUEST_DS_LIMIT,
                                   VMCS_GUEST_DS_ACCESS_RIGHTS)) ||
      EFI_ERROR (SipiWriteSegment (S.Es, &EsCache, VMCS_GUEST_ES_SELECTOR,
                                   VMCS_GUEST_ES_BASE, VMCS_GUEST_ES_LIMIT,
                                   VMCS_GUEST_ES_ACCESS_RIGHTS)) ||
      EFI_ERROR (SipiWriteSegment (S.Ss, &SsCache, VMCS_GUEST_SS_SELECTOR,
                                   VMCS_GUEST_SS_BASE, VMCS_GUEST_SS_LIMIT,
                                   VMCS_GUEST_SS_ACCESS_RIGHTS)) ||
      EFI_ERROR (SipiWriteSegment (S.Fs, &FsCache, VMCS_GUEST_FS_SELECTOR,
                                   VMCS_GUEST_FS_BASE, VMCS_GUEST_FS_LIMIT,
                                   VMCS_GUEST_FS_ACCESS_RIGHTS)) ||
      EFI_ERROR (SipiWriteSegment (S.Gs, &GsCache, VMCS_GUEST_GS_SELECTOR,
                                   VMCS_GUEST_GS_BASE, VMCS_GUEST_GS_LIMIT,
                                   VMCS_GUEST_GS_ACCESS_RIGHTS))) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: VMCS segment write failed\n", CpuIndex));
    return ExitActionHalt;
  }

  // The AP starts without an LDT.  VMCS unusable is access-rights bit 16.
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_LDTR_SELECTOR, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_LDTR_BASE, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_LDTR_LIMIT, 0)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_LDTR_ACCESS_RIGHTS, BIT16))) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: LDTR unusable-state write failed\n", CpuIndex));
    return ExitActionHalt;
  }

  //
  // GDTR / IDTR from the LGDT / LIDT the trampoline executed.
  //
  if (EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_BASE, S.GdtrBase)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_GDTR_LIMIT, S.GdtrLimit)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_BASE, S.IdtrBase)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_IDTR_LIMIT, S.IdtrLimit)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE)) ||
      EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS, (UINTN)(S.Flags | BIT1)))) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] CPU%lu: SIPI refused: VMCS descriptor/entry-state write failed\n", CpuIndex));
    return ExitActionHalt;
  }

  //
  // The VMCS activity state is now ACTIVE; clear the software gate.
  //
  // Clear the per-CPU WAIT-FOR-SIPI flag so the dispatcher's
  // HandleInit path (which checks it) treats subsequent INIT-SIPI
  // sequences correctly.
  //
  gVmxContext[CpuIndex].WaitForSipi = FALSE;
  gVmxContext[CpuIndex].SipiVector  = SipiVector;

  //
  // Keep the C-side shadow authoritative.
  //
  // The dispatcher now writes RIP/RFLAGS/RSP back to the VMCS on every Resume,
  // treating gGuestCurrent as the single source of truth.  The launch state
  // programmed just above comes from S, not from the shadow, so without this
  // sync that write-back would overwrite the AP's fresh launch state with the
  // stale values it held before the INIT/SIPI - the AP would resume somewhere
  // else entirely.
  //
  gGuestCurrent->OrigRip    = (UINTN)S.Eip;
  gGuestCurrent->OrigRsp    = (UINTN)S.Esp;
  gGuestCurrent->OrigRflags = (UINTN)(S.Flags | BIT1);

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] CPU%lu: AP launched in protected mode\n",
          CpuIndex));

  //
  // Same V24-2 window as the VM86 launch above: this CPU left the
  // WAIT_FOR_SIPI park on this SIPI, so an INIT that was latched while it was
  // parked is delivered as the first exit after the launch and must not reset
  // it.
  //
  //
  // V34 (audit 2.1): see the VM86 launch above - the CPU is now executing
  // guest code, so retire the firmware HLT-park watch on this CPU's VMCS.
  //
  VmxDisarmApHltWatch (CpuIndex, TRUE);
  gVmxContext[CpuIndex].ApFreshLaunch = TRUE;
  return ExitActionResume;
#endif /* !SSE42HV_SIPI_VM86 */
}
