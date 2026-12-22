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
// v49 (audit 3.13): this 10 MiB cap was the conservative safety margin of the
// software interpreter that used to read guest memory in root (now deleted).
// It is not a claim about the platform's RAM.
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
EXIT_ACTION
SipiEmulateAndLaunch (
  IN UINT8   SipiVector,
  IN UINTN   CpuIndex
  )
{
  SIPI_REAL_MODE_STATE  S;
  UINT32                StartPc;
  UINTN                 EntryControls, ExitControls;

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
}
