#/// @file
#  VM-exit trampoline.
#/
#/  CALLING CONVENTION (audited): this file hardcodes the Microsoft x64
#/  convention for the one C function it calls -
#/
#/      VmxExitDispatch(GUEST_CPU_STATE *)     first arg in RCX
#/
#/  (VmxPrepareGuestEntryMode used to be called here as well; V30-D moved that
#/  to the C dispatcher so every exit does one entry-mode pass, not two.)
#/
#/  That is correct on *every* toolchain because both are declared EFIAPI,
#/  and EDK2 defines EFIAPI as __attribute__((ms_abi)) for GCC and clang
#/  alike.  It also reserves the 32-byte home area those calls require and
#/  preserves R11 (volatile in both ABIs) across them by pushing it.
#/
#/  This is why, unlike the VMX intrinsics in VmxAsm_ms.S / VmxAsm_sysv.S,
#/  this file needs NO per-ABI variant: it never calls a function whose
#/  convention follows the *compiler default*.
#/
#/  IMPORTANT: if either callee ever loses its EFIAPI annotation it becomes
#/  a default-convention function and this file becomes wrong on SysV
#/  toolchains.  Keep the EFIAPI on those two prototypes.
#/
#/
#/  ABI TABLE (the two conventions, for comparison):
#/
#/      argument     MS x64 (what this file uses)   System V (compiler default)
#/      ----------   ----------------------------   ---------------------------
#/      arg 1        %rcx                           %rdi
#/      arg 2        %rdx                           %rsi
#/      arg 3        %r8                            %rdx
#/      arg 4        %r9                            %rcx
#/      return       %rax                           %rax
#/
#/  This file uses the MS x64 column because every C function it calls is
#/  EFIAPI.  It is intentionally ABI-independent, not a per-ABI twin; the
#/  assertion below makes a toolchain whose EFIAPI is not ms_abi fail at
#/  assembly time instead of miscalling at run time.
#/
#include "VmxAsmAbi.h"

#if !SSE42HV_ASM_EFIAPI_IS_MS
#error "VmxExitAsm.S assumes EDK II EFIAPI is the Microsoft x64 convention, which is false for this toolchain."
#endif
#/  VmxAsmHostEntry is the value loaded into HOST_RIP.  When the CPU
#/  delivers a VM-exit it loads host CS/SS/RSP/RIP and jumps to our
#/  trampoline.  We:
#/
#/     1. spill GPRs (RAX..R15) and XMM0..XMM15 into this CPU's gGuest slot;
#/     2. call VmxExitDispatch(this CPU's GUEST_CPU_STATE pointer);
#/        the emulator fetches guest instructions through the page walker.
#/     4. depending on the returned EXIT_ACTION, either VMRESUME or
#/        CpuDeadLoop.
#/
#/  The guest GPR state at exit time is in the host registers, except
#/  RAX/RSP which the CPU replaced with host values.  We recover the
#/  guest RIP/RSP/RFLAGS by reading the VMCS fields directly.
#/
#  Copyright (c) 2026, Eduardo José Tagle <ejtagle@hotmail.com>. All rights reserved.
#  SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
#  SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
#/

.text

# ASM_PFX macro (matches EDK II convention).
#ifndef ASM_PFX
#define ASM_PFX(x) _##x
#endif

# -----------------------------------------------------------------------------
# externs into the C side.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(gGuest)
ASM_GLOBAL ASM_PFX(VmxExitDispatch)
ASM_GLOBAL ASM_PFX(gVmxHostGdtr)
ASM_GLOBAL ASM_PFX(gVmxHostIdtr)
ASM_GLOBAL ASM_PFX(gVmxRootNmiCount)
ASM_GLOBAL ASM_PFX(gVmxRootNmiLastRip)
ASM_GLOBAL ASM_PFX(gVmxRootNmiPending)
ASM_GLOBAL ASM_PFX(gVmxHaltPost)          # V23-2: POST code for the halt sink
ASM_GLOBAL ASM_PFX(mMsrWriteGpFault)      # V31/C-3: per-CPU pass-through WRMSR #GP flag

# offsets into gGuest (must match Emulator.h GUEST_CPU_STATE).
.set OFF_RAX,   7*8        # index 7 in the RAX..R15 array
.set OFF_RCX,   8*8
.set OFF_RDX,   9*8
.set OFF_RBX,   3*8
.set OFF_RSP,   0*8         # this slot holds OrigRsp
.set OFF_RBP,   5*8
.set OFF_RSI,   6*8
.set OFF_RDI,   7*8 + 0     # actually RDI is index 7 in our layout; see below
# For clarity we re-derive the offsets programmatically in the macro
# below; the comments above document intent.

#
# GUEST_CPU_STATE layout (from Emulator.h):
#   0:   R15
#   8:   R14
#  16:   R13
#  24:   R12
#  32:   R11
#  40:   R10
#  48:   R9
#  56:   R8
#  64:   Rdi
#  72:   Rsi
#  80:   Rbp
#  88:   Rbx
#  96:   Rdx
# 104:   Rcx
# 112:   Rax
# 120:   OrigRsp
# 128:   OrigRip
# 136:   OrigRflags
# 144:   Xmm[0..15][16]   -> 256 bytes
#
.set G_R15,   0
.set G_R14,   8
.set G_R13,   16
.set G_R12,   24
.set G_R11,   32
.set G_R10,   40
.set G_R9,    48
.set G_R8,    56
.set G_RDI,   64
.set G_RSI,   72
.set G_RBP,   80
.set G_RBX,   88
.set G_RDX,   96
.set G_RCX,   104
.set G_RAX,   112
.set G_ORIG_RSP, 120
.set G_ORIG_RIP, 128
.set G_ORIG_RFLAGS, 136
.set G_XMM0,  144

# -----------------------------------------------------------------------------
# VOID VmxAsmHostEntry(VOID)
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(VmxAsmHostEntry)
ASM_PFX(VmxAsmHostEntry):
    # VMCS host state does not restore GDTR/IDTR limits. Restore the private
    # runtime descriptor tables before any C code or exception can run.
    lgdt   ASM_PFX(gVmxHostGdtr)(%rip)
    lidt   ASM_PFX(gVmxHostIdtr)(%rip)
    #
    # We arrive here with host RSP already pointing at HOST_RSP.  We
    # allocate a frame and later provide the Microsoft x64 ABI's 32-byte
    # shadow space and 16-byte call-site alignment for EFIAPI C code.
    #
    # Prologue frame layout (from low to high addresses):
    #   [caller-ABI scratch]      0x00  (unused; we keep RSP 16-aligned)
    #   [saved %r15]            -0x08
    #   [saved %r14]            -0x10
    #   [saved %r13]            -0x18
    #   [saved %r12]            -0x20
    #   [saved %rsi]            -0x28
    #   [saved %rdi]            -0x30
    #   [saved %rbx]            -0x38
    #   [saved %rbp]            -0x40  (guest RBP; %rbp itself is NOT reused)
    #   ... return address of the caller - but there is none: we got
    #       here via VM-exit, not a CALL.  So the prologue just needs
    #       to keep RSP 16-byte aligned for the C call.
    #
    # Total to discard on the resume path: 0x40 bytes (8 pushes).
    #
    push   %rbp
    push   %rbx
    push   %rdi
    push   %rsi
    push   %r12
    push   %r13
    push   %r14
    push   %r15
    #
    # RSP is now 16-byte aligned modulo 8 (8 pushes = 64 bytes; if
    # entry RSP was 16-aligned, RSP is now 8 mod 16).  Re-align for
    # the C call by subtracting 8 more.
    #
    sub    $0x8, %rsp
    #
    # NOTE: do NOT repurpose %rbp as a frame pointer here.  %rbp still
    # holds the GUEST's RBP at this point (the push above only saved a
    # copy), and the spill below stores %rbp into gGuest->Rbp, which the
    # resume path loads back into the guest.  Overwriting it with RSP
    # destroyed a nonvolatile guest register on every VM exit - silent
    # corruption of the interrupted function's frame.  Nothing in this
    # stub needs a frame pointer; %r11 is the per-CPU slot pointer.
    #

    #
    # The CPU has already clobbered RAX and RSP with host values.  We
    # need to recover guest RAX from the VMCS so the emulator sees the
    # guest's actual RAX.  Same for RSP.  RIP/RFLAGS we read into the
    # gGuest slots directly.
    #
    # VMREAD field -> rcx.  We use the field IDs from Vmx.h directly.
    #
    # guest RIP = VMCS_GUEST_RIP   (encode: 0x681E)
    # guest RSP = VMCS_GUEST_RSP   (encode: 0x681C)
    # guest RFLAGS = VMCS_GUEST_RFLAGS  (encode: 0x6820)
    # guest RAX  = read from GPR spill in VMCS: there is no such VMCS
    #             field.  Instead we trust the trampoline flow: when the
    #             guest entered VMX non-root, RAX was whatever the OS
    #             loader had set.  The CPU does NOT change RAX on
    #             VM-exit.  Wait - actually it DOES, because the host
    #             RAX is loaded with the value from before VM-entry by
    #             the architecture... no: the VMCS host-state area does
    #             NOT contain RAX.  The host RAX is whatever was in RAX
    #             when VM-entry happened, which IS the guest RAX at exit
    #             time.
    #
    # So at entry to VmxAsmHostEntry, RAX holds the guest's RAX.  Same
    # for RCX, RDX, R8..R11, RBX, RBP, RDI, RSI, R12..R15.  Only RSP is
    # replaced (host RSP).
    #
    # Therefore: spill everything we have to gGuest, then read RSP/RIP/
    # RFLAGS from the VMCS.
    #
    #
    # IMPORTANT: at VM-exit the CPU preserves all GPRs *except* RSP,
    # which is loaded with the host RSP from the VMCS host-state area.
    # So at entry to this trampoline, every register we see here (RAX,
    # RBX, RCX, ..., R15) holds the guest's value at the moment of
    # exit.  Only RSP has been swapped.
    #
    # Therefore: spill every GPR to gGuest BEFORE we touch any scratch
    # register we plan to reuse.  We use R11 as our scratch pointer
    # into gGuest because R11 is caller-saved in the System V x86-64
    # ABI - we will restore it from gGuest on the way out anyway.
    #
    # (Previous version used RBX as the scratch pointer, which
    # clobbered the guest's RBX before it could be spilled.  That was
    # fine for SSE4.2 emulation but is fatal for CPUID, which writes
    # the vendor-string low 4 bytes into EBX.)
    #
    #------------------------------------------------------------------
    # Multi-CPU: resolve the current CPU index so we spill into THIS
    # CPU's slot in gGuest[], not the BSP's.  CPUID leaf 0xB sub-leaf 1
    # returns the x2APIC ID in EDX; we look it up in mApicIdToCpuIndex[]
    # (a 256-byte table) to get a dense 0-based index, then scale by
    # sizeof(GUEST_CPU_STATE) = 0x190 and add to the gGuest base.
    #
    # CPUID clobbers RAX, RBX, RCX, RDX.  RBX is saved by the prologue
    # but the prologue's saved value is not what we want to spill - we
    # want the guest's RBX, which is currently IN RBX at exit entry.
    # So we push RAX/RBX/RCX/RDX here, run CPUID + lookup + pointer
    # math (clobbering them freely), then pop them back so the spill
    # below sees the original guest values.
    #
    # We also push R11 (guest R11) - R11 is reused as the slot-pointer
    # scratch, so its original guest value must come from the stack at
    # spill time.
    #
    # Push order matters: we push R11 *first* (so it ends up at the
    # bottom of our 5-push block) and RAX/RBX/RCX/RDX on top.  That
    # way the pop order is RDX, RCX, RBX, RAX (restoring guest values
    # in LIFO), with R11 left on the stack for the spill-time pop.
    #------------------------------------------------------------------
    push   %r11                  # guest R11 - bottom of the 5-push block
    push   %rax
    push   %rbx                  # guest RBX - pop back after CPUID
    push   %rcx
    push   %rdx                  # top of the 5-push block

    #------------------------------------------------------------------
    # Resolve this CPU's gGuest slot.
    #
    # FAST PATH: HOST_RSP.  VMX loads HOST_RSP from the VMCS on every exit, and
    # VmxSetupVmcsHost places every CPU's host stack in ONE contiguous pool
    # with a fixed VMX_HOST_STACK_SIZE stride, so the index is
    # ((RSP - pool base) >> shift) - six instructions, no serialising
    # instruction, no memory dependency beyond one load of the pool base.
    #
    # This used to be two CPUID instructions per exit (leaf 1 to test x2APIC,
    # then either leaf 0xB or leaf 1 again): on the Bochs rigs CPUID(1) alone
    # measures 0.55 us of host time, so the pair cost ~1.1 us on every single
    # VM exit, and this trampoline is on all of them.
    #
    # The CPUID path is kept as the fallback for the case the pool does not
    # exist (allocation failure, or a future launch that does not use
    # VmxSetupVmcsHost).  It is dead code on a healthy boot; the pool base is
    # written before the first VMLAUNCH.
    #
    # The shift must equal VMX_HOST_STACK_SHIFT and the stride
    # VMX_HOST_STACK_SIZE in Internal.h, and the pool layout is asserted at
    # run time by VmxSetupVmcsHost's callers (see Vmx.c).
    #------------------------------------------------------------------
    .set HOST_STACK_SHIFT, 15

    leaq ASM_PFX(mVmxHostStackPoolBase)(%rip), %rdx
    mov    (%rdx), %rdx              # RDX = pool base (0 = no pool)
    test   %rdx, %rdx
    jz     .Lcpuidx_cpuid
    mov    %rsp, %rax
    sub    %rdx, %rax
    #
    # v48 (audit M-07): HOST_RSP starts at slot_base + 0x7F00 and only
    # decreases, so an offset at or above 0x7F00 inside the computed slot is
    # impossible for that slot's own frame: it is the NEXT slot's stack that
    # overflowed into this one.  Reject it and let CPUID name the real vCPU
    # (fail closed onto the always-correct path); the old >= 0x200 check only
    # caught a frame that had already wrapped below its own slot base, which is
    # exactly the aliasing case it could not distinguish from a deep frame.
    #
    mov    %rax, %rcx
    and    $0x7FFF, %ecx
    cmp    $0x7F00, %ecx
    jae    .Lcpuidx_cpuid
    shr    $HOST_STACK_SHIFT, %rax
    #
    # L-01: bound the derived index by the PUBLISHED slot count, not by 0x100.
    # The pool has mVmxHostStackPoolSlots slots (2 on a 2-vCPU platform), and
    # gGuest[] has only SSE42HV_MAX_VCPU (64) entries: the old 0x100 bound let a
    # stack that was not in the pool produce an index up to 255 and spill the
    # guest state into gGuest[255], far past the array.  Slots is published in
    # both image copies exactly like the base, and the trampoline runs from the
    # relocated copy.
    #
    leaq ASM_PFX(mVmxHostStackPoolSlots)(%rip), %rcx
    mov    (%rcx), %ecx              # ECX = slot count (zero-extends RCX)
    cmp    %rcx, %rax                # index >= slots -> use CPUID
    jae    .Lcpuidx_cpuid
    leaq ASM_PFX(gGuest)(%rip), %r11
    imul   $0x190, %rax, %rax
    add    %rax, %r11                # R11 = &gGuest[index]
    jmp    .Lcpuidx_have

.Lcpuidx_cpuid:
    # Resolve current CPU index.  CRITICAL: Wolfdale (Penryn-45nm) and
    # every other pre-Nehalem Core 2 do NOT enumerate CPUID leaf 0xB
    # (it was added in Nehalem).  Without a fallback, every AP exit on
    # a Wolfdale resolves to index 0 (BSP) and spills into gGuest[0],
    # corrupting the BSP's saved state.  So: try leaf 0xB first; if
    # the host max leaf < 0xB, fall back to CPUID(1) EBX[31:24] = the
    # 8-bit initial APIC ID.  Both lookups hit the same
    # mApicIdToCpuIndex[] table the C side built at driver entry.
    # FIX (audit #1): select x2APIC path from CPUID.1:ECX[21], not from
    # the max leaf.  Penryn has max leaf 0xD but leaf 0xB is all zeros.
    mov    $0x1, %eax
    cpuid                         # clobbers RAX, RBX, RCX, RDX
    bt     $21, %ecx
    jnc    .Lcpuidx_fallback      # no x2APIC -> 8-bit initial APIC ID

    # CPUID.0BH sub-leaf 1: x2APIC ID is in EDX (EBX is the
    # logical-processor count, not the APIC ID).
    mov    $0xB, %eax
    mov    $0x1, %ecx
    cpuid                         # EDX = x2APIC ID
    mov    %edx, %eax             # EAX = APIC ID
    cmp    $0x100, %eax           # table is 256 entries
    jae    .Lcpuidx_fallback

    # Look up mApicIdToCpuIndex[APIC_ID] -> 0..63 or 0xFF (invalid).
    leaq ASM_PFX(mApicIdToCpuIndex)(%rip), %rdx
    movzbl (%rdx, %rax), %eax     # EAX = CPU index (or 0xFF)
    cmp    $0xFF, %al
    je     .Lcpuidx_fallback
    cmp    $64, %al
    jae    .Lhalt                 # corrupt/out-of-range CPU map: fail closed
    jmp    .Lcpuidx_mkptr

.Lcpuidx_fallback:
    # Wolfdale path: CPUID(1) EBX[31:24] = 8-bit initial APIC ID.
    mov    $0x1, %eax
    cpuid                         # EBX = ... APIC_ID[31:24] ...
    shr    $24, %ebx
    mov    %ebx, %eax             # EAX = 8-bit APIC ID
    cmp    $0x100, %eax
    jae    .Lhalt                 # invalid APIC ID: never fall back to BSP
    leaq ASM_PFX(mApicIdToCpuIndex)(%rip), %rdx
    movzbl (%rdx, %rax), %eax     # EAX = CPU index (or 0xFF)
    cmp    $0xFF, %al
    je     .Lhalt                 # never alias an unknown AP to BSP state
    cmp    $64, %al
    jae    .Lhalt
    jmp    .Lcpuidx_mkptr

.Lcpuidx_mkptr:
    # CPUID path: EAX = CPU index (0..63), compute R11 = &gGuest[index] =
    # gGuest + index * 0x190.  R11 is safe to clobber (guest R11 is on
    # the host stack).
    leaq ASM_PFX(gGuest)(%rip), %r11
    imul   $0x190, %rax, %rax
    add    %rax, %r11             # R11 = &gGuest[index]

.Lcpuidx_have:
    # R11 = &gGuest[index] (from either the HOST_RSP fast path or the CPUID
    # path above).  Pop the saved guest RDX/RCX/RBX/RAX.  Guest R11 stays on the
    # host stack - the R11 spill below pops it from there into a temp.
    pop    %rdx
    pop    %rcx
    pop    %rbx
    pop    %rax

    # R11 = &gGuest[index].  Guest RAX/RBX/RCX/RDX/RBP/RDI/RSI/R8-R10/
    # R12-R15 are all back in their registers.  Guest R11 is still on
    # the host stack; the spill of R11 below pops it from there.

    mov    %rax,  G_RAX(%r11)
    mov    %rbx,  G_RBX(%r11)
    mov    %rcx,  G_RCX(%r11)
    mov    %rdx,  G_RDX(%r11)
    mov    %rbp,  G_RBP(%r11)
    mov    %rsi,  G_RSI(%r11)
    mov    %rdi,  G_RDI(%r11)
    mov    %r8,   G_R8(%r11)
    mov    %r9,   G_R9(%r11)
    mov    %r10,  G_R10(%r11)
    pop    %rax                  # pop the saved guest R11 into a temp
    mov    %rax,  G_R11(%r11)    # spill guest R11 (from stack, not reg)
    mov    %r12,  G_R12(%r11)
    mov    %r13,  G_R13(%r11)
    mov    %r14,  G_R14(%r11)
    mov    %r15,  G_R15(%r11)

    #
    # VMREAD guest RIP / RSP / RFLAGS into the gGuest slots.
    #
    mov    $0x681E, %rax               # VMCS_GUEST_RIP
    vmread %rax, %rcx
    mov    %rcx, G_ORIG_RIP(%r11)

    mov    $0x681C, %rax               # VMCS_GUEST_RSP
    vmread %rax, %rcx
    mov    %rcx, G_ORIG_RSP(%r11)

    mov    $0x6820, %rax               # VMCS_GUEST_RFLAGS
    vmread %rax, %rcx
    mov    %rcx, G_ORIG_RFLAGS(%r11)

    #
    # FXSAVE the XMM state.  We need 512 bytes for FXSAVE but only the
    # first 16 XMM registers are interesting.  We spill directly into
    # gGuest.Xmm[0..7] (8 registers * 16 bytes = 128 bytes) using
    # individual MOVDQU because FXSAVE wants 16-byte alignment of its
    # 512-byte target and we may not have it.
    #
    movdqu %xmm0,  G_XMM0 + 0*16(%r11)
    movdqu %xmm1,  G_XMM0 + 1*16(%r11)
    movdqu %xmm2,  G_XMM0 + 2*16(%r11)
    movdqu %xmm3,  G_XMM0 + 3*16(%r11)
    movdqu %xmm4,  G_XMM0 + 4*16(%r11)
    movdqu %xmm5,  G_XMM0 + 5*16(%r11)
    movdqu %xmm6,  G_XMM0 + 6*16(%r11)
    movdqu %xmm7,  G_XMM0 + 7*16(%r11)
    movdqu %xmm8,  G_XMM0 + 8*16(%r11)
    movdqu %xmm9,  G_XMM0 + 9*16(%r11)
    movdqu %xmm10, G_XMM0 + 10*16(%r11)
    movdqu %xmm11, G_XMM0 + 11*16(%r11)
    movdqu %xmm12, G_XMM0 + 12*16(%r11)
    movdqu %xmm13, G_XMM0 + 13*16(%r11)
    movdqu %xmm14, G_XMM0 + 14*16(%r11)
    movdqu %xmm15, G_XMM0 + 15*16(%r11)

    # Instruction bytes are fetched by EmulatorEmulate() through the
    # guest page-table walker.  Never dereference guest RIP in VMX-root
    # assembly: guest linear addresses are not host virtual addresses.

    #
    # Call the C dispatcher.  Returns EXIT_ACTION in EAX (0 = resume,
    # non-zero = halt).  Test it BEFORE restoring any guest register,
    # because the restore will clobber EAX with the guest's RAX.
    #
    # R11 still holds &gGuest[index] from the entry CPUID block - pass
    # it as the dispatcher argument (the per-CPU slot).
    #
    #
    # Call the C dispatcher.  Returns EXIT_ACTION in EAX (0 = resume,
    # non-zero = halt).  Test it BEFORE restoring any guest register,
    # because the restore will clobber EAX with the guest's RAX.
    #
    # R11 still holds &gGuest[index] from the entry CPUID block - pass
    # it as the dispatcher argument (the per-CPU slot).
    #
    # CALLING CONVENTION: VmxExitDispatch is declared EFIAPI, which on
    # GCC/Linux expands to __attribute__((ms_abi)).  The MS x64 ABI
    # passes the first integer arg in RCX (NOT RDI as in SysV).  The
    # previous code did `mov %r11, %rdi` - a SysV call - so the
    # dispatcher read its `Guest` parameter from RCX (garbage), the
    # NULL check fired, and the dispatcher returned ExitActionHalt
    # immediately.  This was the v0.23.1 "guest halts after banner"
    # bug.  Pass the slot pointer in RCX to match EFIAPI.
    #
    # Keep the per-CPU slot pointer local across EFIAPI.  A global
    # current-state pointer races when two vCPUs exit concurrently.
    # The 32-byte home area is required by the Microsoft x64 ABI.
    push   %r11
    sub    $0x20, %rsp
    mov    %r11, %rcx
    call   ASM_PFX(VmxExitDispatch)
    add    $0x20, %rsp
    pop    %r11
    test   %eax, %eax
    jnz    .Lhalt

    # EFER / IA-32e-mode entry control preparation is done by
    # VmxExitDispatch (V30-D): it used to be repeated here after the C
    # dispatcher returned, which was a second full VMREAD/VMWRITE pass on
    # every exit with no change in between.  Only the dispatcher's return
    # value matters: EAX == 0 means resume.

    #
    # Resume path.  R11 still holds this CPU's state slot.  Restore all
    # sixteen XMM registers before VMRESUME.
    #
    movdqu G_XMM0 + 0*16(%r11), %xmm0
    movdqu G_XMM0 + 1*16(%r11), %xmm1
    movdqu G_XMM0 + 2*16(%r11), %xmm2
    movdqu G_XMM0 + 3*16(%r11), %xmm3
    movdqu G_XMM0 + 4*16(%r11), %xmm4
    movdqu G_XMM0 + 5*16(%r11), %xmm5
    movdqu G_XMM0 + 6*16(%r11), %xmm6
    movdqu G_XMM0 + 7*16(%r11), %xmm7
    movdqu G_XMM0 + 8*16(%r11), %xmm8
    movdqu G_XMM0 + 9*16(%r11), %xmm9
    movdqu G_XMM0 + 10*16(%r11), %xmm10
    movdqu G_XMM0 + 11*16(%r11), %xmm11
    movdqu G_XMM0 + 12*16(%r11), %xmm12
    movdqu G_XMM0 + 13*16(%r11), %xmm13
    movdqu G_XMM0 + 14*16(%r11), %xmm14
    movdqu G_XMM0 + 15*16(%r11), %xmm15

    #
    # Restore guest GPRs from gGuest.  We restore ALL of them -
    # including the callee-saved set (RBX, RBP, R12..R15) - because the
    # emulator may have written new values into gGuest (e.g. CPUID
    # writes EBX with the vendor-string low bytes, POPCNT writes its
    # destination).  Restoring from gGuest ensures VMRESUME sees the
    # emulator-updated state.
    #
    # R11 is our pointer; we restore it last.
    #
    mov    G_RAX(%r11), %rax
    mov    G_RBX(%r11), %rbx
    mov    G_RCX(%r11), %rcx
    mov    G_RDX(%r11), %rdx
    mov    G_RSI(%r11), %rsi
    mov    G_RDI(%r11), %rdi
    mov    G_RBP(%r11), %rbp
    mov    G_R8(%r11),  %r8
    mov    G_R9(%r11),  %r9
    mov    G_R10(%r11), %r10
    mov    G_R12(%r11), %r12
    mov    G_R13(%r11), %r13
    mov    G_R14(%r11), %r14
    mov    G_R15(%r11), %r15
    mov    G_R11(%r11), %r11

    #
    # Discard the prologue's frame.  We just overwrote all the saved
    # registers with the guest's values, so the prologue's pushes are
    # stale and we cannot `pop` them (that would overwrite the guest
    # values).  Just advance RSP past them.
    #
    # Frame size: 8 pushes (64 bytes) + 8 bytes alignment = 0x48.
    #
    lea    0x48(%rsp), %rsp

    vmresume
    #
    # If VMRESUME returns, it failed.  Report why (the C function reads the
    # VM-instruction-error and dumps the VMCS guest state) and then halt.
    #
    # #B: VmxResumeFailure is EFIAPI (MS x64 ABI), so the caller must provide
    # the 32-byte shadow space and 16-byte stack alignment.  The guest's RSP is
    # not a usable root stack here, but the CPU is about to halt for good, so
    # align/allocate on whatever RSP we hold rather than returning to a guest
    # that cannot be resumed.
    #
    and    $-16, %rsp
    sub    $0x20, %rsp
    mov    $1, %rax
    call   ASM_PFX(VmxResumeFailure)

.Lhalt:
    #
    # V23-2: the halt must be observable with no serial console.  Latch the
    # failure class (set by C, default 0xEE) on the architectural POST port
    # 0x80 before the CPU stops; a POST card / chipset POST latch is the one
    # sink a headless field machine always has.  Every halt path in this file
    # funnels through this label, including the VMRESUME-failure path above
    # and the APIC-map failure paths in the prologue.
    #
    # HARDWARE-PROFILE PANIC PATH (2026-12-05): before freezing, call the C
    # panic halt.  It paints the panic screen if no handler already did, then
    # freezes.  The platform reset is inside the C function and is PCD-gated
    # (default OFF); the old unconditional outb 0x64/0xFE is gone.
    #
    movb   ASM_PFX(gVmxHaltPost)(%rip), %al
    outb   %al, $0x80
    movzbl %al, %ecx
    and    $-16, %rsp
    sub    $0x20, %rsp
    call   ASM_PFX(Sse42HvPanicHalt)
.Lhalt_forever:
    cli
    hlt
    jmp    .Lhalt_forever


# VMX-root exception sink. Any unexpected exception in root mode is fatal; do
# not attempt to return through a potentially corrupted root stack.
#
# HARDWARE-PROFILE PANIC PATH (2026-12-05): call the C sink with the
# interrupted RIP and an error code of 0 (the generic IDT gate does not tell us
# the vector, and an error-code vector's frame is not distinguishable here).
# The C sink paints the panic screen and halts.  The in-progress byte prevents
# a fault inside the painter from recursing into this handler forever.
ASM_GLOBAL ASM_PFX(VmxHostFatalException)
ASM_PFX(VmxHostFatalException):
    cli
    movb   ASM_PFX(gSse42HvPanicInProgress)(%rip), %al
    testb  %al, %al
    jnz    .Lroot_fatal_halt
    xorl   %ecx, %ecx
    xorl   %edx, %edx
    movl   $0xFF, %r8d
    and    $-16, %rsp
    sub    $0x20, %rsp
    call   ASM_PFX(VmxRootFatalException)
.Lroot_fatal_halt:
    hlt
    jmp    .Lroot_fatal_halt


# -----------------------------------------------------------------------------
# Guest-indexed MSR pass-through instructions (H2, v0.25.8; hardened in v29).
#
# HandleMsrRead/HandleMsrWrite pre-validate the guest's MSR index
# (MsrIsPlausiblyPresent) and then execute the real instruction in VMX root.
# If the CPU disagrees with that list, the instruction raises #GP - and these
# are the ONLY two instructions from which VmxHostGpHandler recovers.  The
# handler below compares the faulting RIP against the EXACT range of the
# rdmsr/wrmsr here; any other root #GP is a genuine hypervisor defect and halts
# with POST 0xEF instead of skipping two bytes into whatever follows.
#
# The ranges are exact on purpose: VmxMsrPassThroughRead starts at the rdmsr
# and .LVmxMsrReadEnd is the byte after it, likewise for the wrmsr.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(VmxMsrPassThroughRead)
ASM_PFX(VmxMsrPassThroughRead):
    #
    # v48 (audit M-05): second EFIAPI argument = this vCPU's index, in EDX.
    # RDMSR clobbers EDX:EAX even on the faulting path, so save the index in
    # R10 before the instruction.  Nothing between here and the #GP recovery
    # touches R10 (the exception handler only uses RAX/RCX/RDX), so the
    # recovery can attribute the fault to the right CPU.
    #
    movl   %edx, %r10d
    rdmsr                          # ECX = MSR -> EDX:EAX
.LVmxMsrReadEnd:
    shlq   $32, %rdx
    orq    %rdx, %rax              # on the recovery path the rdmsr was skipped:
    ret                            #  RAX/RDX were zeroed, so this returns 0

ASM_GLOBAL ASM_PFX(VmxMsrPassThroughWrite)
ASM_PFX(VmxMsrPassThroughWrite):
    # V31 (C-3): third EFIAPI argument = this vCPU's index, in R8D.  It is
    # callee-saved-by-construction here (the wrapper never touches R8), so the
    # #GP recovery below can attribute the fault to the right CPU without any
    # shared state or CPUID/APIC lookup on the fault path.
    movq   %rdx, %rax              # EDX:EAX = 64-bit value
    shrq   $32, %rdx
.LVmxMsrWriteInsn:
    wrmsr                          # ECX = MSR, EDX:EAX = value
.LVmxMsrWriteEnd:
    ret

# H2 (v0.25.8): VMX-root #GP handler (IDT vector 13).
#
# A pass-through RDMSR/WRMSR in HandleMsrRead/HandleMsrWrite executes a
# dedicated wrapper (VmxMsrPassThroughRead/Write, above) with the
# guest-supplied MSR index.  If the index is non-existent on this CPU model,
# the instruction raises #GP.  Because every other IDT vector routes to
# VmxHostFatalException, that #GP used to halt the machine.
#
# This handler recovers instead.  It is installed ONLY at vector 13; all
# other vectors remain fatal.  Recovery policy:
#   - The faulting RIP is advanced by 2 (RDMSR and WRMSR are 0F 32 / 0F 30,
#     exactly 2 bytes, no legacy prefixes).
#   - RDMSR: RAX and RDX are zeroed, i.e. a rejected read returns 0.
#   - WRMSR: RAX and RDX are zeroed and this CPU's mMsrWriteGpFault[] byte is
#     set.  The write did NOT happen, so C must not report success: it turns
#     the flag into a guest #GP(0) with RIP unadvanced, which is what real
#     silicon raises for a non-existent MSR (V31/C-3).
#   - All other GPRs are preserved (R8D carries the caller's vCPU index for the
#     write path; the wrapper never modifies it, so it is intact at the fault).
#   - IF stays cleared (interrupt gate semantics); the caller re-enables
#     IF as part of VMRESUME.
#
# V29: the handler DOES distinguish a #GP from the pass-through wrapper from a
# #GP from anything else.  It compares the faulting RIP against the exact
# ranges of VmxMsrPassThroughRead/VmxMsrPassThroughWrite (above) and recovers
# only there; every other root #GP latches POST 0xEF and halts.  Skipping two
# bytes on an arbitrary root fault resumed execution in the middle of an
# unknown instruction with corrupted state, which is silent corruption: a
# genuine hypervisor bug must stop the machine instead.
#
# Stack frame on entry (no error code for #GP via interrupt gate? NO -
# #GP DOES push an error code, which is always 0 for non-IRET #GP).
# The CPU pushes: SS, RSP, RFLAGS, CS, RIP [, ErrorCode].  We IRET.
ASM_GLOBAL ASM_PFX(VmxHostGpHandler)
ASM_PFX(VmxHostGpHandler):
    # ErrorCode is on top of stack (pushed by CPU, always 0 for #GP).
    # The saved RIP is at [RSP+8].
    movq   8(%rsp), %rax          # saved RIP (above ErrorCode)

    #
    # Recover ONLY if the faulting instruction is the known pass-through
    # wrapper above.  The old handler skipped two bytes for ANY root #GP, which
    # turned a genuine root defect into "resume in the middle of an arbitrary
    # instruction" - silent corruption by construction.  Validate the exact
    # ranges instead: [VmxMsrPassThroughRead, .LVmxMsrReadEnd) and
    # [.LVmxMsrWriteInsn, .LVmxMsrWriteEnd).
    #
    leaq   ASM_PFX(VmxMsrPassThroughRead)(%rip), %rcx
    cmpq   %rcx, %rax
    jb     .Lgp_try_write
    leaq   .LVmxMsrReadEnd(%rip), %rcx
    cmpq   %rcx, %rax
    jb     .Lgp_recover_read
.Lgp_try_write:
    leaq   .LVmxMsrWriteInsn(%rip), %rcx
    cmpq   %rcx, %rax
    jb     .Lgp_unexpected
    leaq   .LVmxMsrWriteEnd(%rip), %rcx
    cmpq   %rcx, %rax
    jb     .Lgp_recover_write

.Lgp_unexpected:
    #
    # V29: an unrecognised root #GP is FATAL.  Use the POST code the driver's
    # other root-mode fatal sinks use (0xEF) so a POST card records it, and
    # stop.  No DEBUG() and no unwinding here: the interrupted root state is
    # unknown (this may not even be a VM-exit context).
    #
    # HARDWARE-PROFILE PANIC PATH (2026-12-05): call the C sink with the saved
    # RIP (above the error code) and the error code.  It paints the panic
    # screen and freezes; the in-progress byte prevents recursion if the
    # painter itself faults.
    #
    movb   ASM_PFX(gSse42HvPanicInProgress)(%rip), %al
    testb  %al, %al
    jnz    .Lgp_halt
    movq   8(%rsp), %rcx          # saved RIP (above ErrorCode)
    movq   (%rsp), %rdx           # #GP error code (always 0 here in practice)
    movl   $13, %r8d
    and    $-16, %rsp
    sub    $0x20, %rsp
    call   ASM_PFX(VmxRootFatalException)
.Lgp_halt:
    cli
    hlt
    jmp    .Lgp_halt

.Lgp_recover_read:
    # Known pass-through RDMSR: skip its two bytes, return zero, and record
    # that the CPU rejected the read (v48 audit M-05) so HandleMsrRead can
    # deliver a real guest #GP(0) with RIP unadvanced instead of reporting a
    # successful read of 0.
    #
    # R10D = the vCPU index the caller passed as the second EFIAPI argument
    # (the wrapper saved it before RDMSR clobbered EDX).  Zero-extend it and
    # bounds-check before using it as an array index; the C caller clamps the
    # index to a valid CPU, so an out-of-range value means corruption.
    #
    movl   %r10d, %r10d
    cmpq   $64, %r10                 # SSE42HV_MAX_VCPU
    jae    .Lgp_recover_read_nostore
    #
    # PIE-safe addressing: an indexed absolute displacement is an
    # R_X86_64_32S relocation, which the ELF/PIE link rejects.  Form the base
    # with a RIP-relative LEA in RAX (dead here: the recovery path zeroes it
    # for the return value) and index off that.
    #
    leaq   ASM_PFX(mMsrReadGpFault)(%rip), %rax
    movb   $1, (%rax,%r10)
.Lgp_recover_read_nostore:
    addq   $2, %rax
    movq   %rax, 8(%rsp)          # write back advanced RIP
    xorl   %eax, %eax             # RAX = 0
    movl   %eax, %edx             # RDX = 0  (high 32 bits; safe, we zeroed eax)
    addq   $8, %rsp               # discard ErrorCode
    iretq

.Lgp_recover_write:
    # Known pass-through WRMSR: the write did NOT happen.  Record that on this
    # CPU (R8D = the vCPU index the caller passed as the third EFIAPI argument)
    # so HandleMsrWrite can deliver a real guest #GP(0) with RIP unadvanced
    # instead of reporting success.  RAX/RDX are dead for WRMSR; zero them.
    #
    # L-02: the parameter is a UINT32.  The x86-64 ABI leaves the upper 32 bits
    # of an argument register unspecified, and the C caller does not promise to
    # clear them, so R8 must be zero-extended before it is used as an array
    # index (the old code stored to mMsrWriteGpFault[R8] with whatever garbage
    # the caller left above bit 31 - a wild write on the fault path).  The
    # bounds check is defence in depth: Msr.c clamps the index to a valid CPU
    # before calling, so a value outside gVmxContext[] means memory corruption.
    #
    # The byte store is to this CPU's own slot of a per-CPU array, so no lock
    # and no shared flag is needed: two CPUs faulting at the same instant write
    # different bytes.
    #
    movl   %r8d, %r8d              # zero-extend the UINT32 CPU index
    cmpq   $64, %r8                 # SSE42HV_MAX_VCPU
    jae    .Lgp_recover_write_nostore
    # Same PIE-safe form as the read path; RAX is zeroed below.
    leaq   ASM_PFX(mMsrWriteGpFault)(%rip), %rax
    movb   $1, (%rax,%r8)
.Lgp_recover_write_nostore:
    addq   $2, %rax
    movq   %rax, 8(%rsp)          # write back advanced RIP
    xorl   %eax, %eax             # RAX = 0
    movl   %eax, %edx             # RDX = 0
    addq   $8, %rsp               # discard ErrorCode
    iretq

# 5b (V32): UINT64 VmxRootRflags (VOID)
#
# Return the ROOT-mode RFLAGS.  V32's external-interrupt strategy assumes the
# root context always runs with IF=0: a VM exit loads RFLAGS with 0x2 and no
# root path executes STI.  The dispatcher samples this once per exit in
# diagnostic builds to prove the assumption (PcdSse42HvExitStats) instead of
# trusting the SDM argument alone.  Trivial and ABI-neutral: no stack frame, no
# GPR clobber other than RAX.
ASM_GLOBAL ASM_PFX(VmxRootRflags)
ASM_PFX(VmxRootRflags):
    pushfq
    popq    %rax
    ret

# -----------------------------------------------------------------------------
# UINT64 VmxAsmPcmpistriStorm(UINTN Count, UINTN Mode)
#
# Measurement instrument (VmxBench.c).  Executes `Count` PCMPISTRI instructions
# in the GUEST, i.e. the exact architectural storm the Windows boot runs:
# every one of them is a #UD, a VM exit, an EmulatorEmulate() of the same bytes
# and a VMRESUME.  It is deliberately not a C loop: the instruction has to be
# the compiler's bytes on the wire, and the loop must not itself dominate.
#
#   Mode 0: 66 0F 3A 63 C8 41   pcmpistri xmm1, xmm0, 0x41
#           -- the exact bytes ntoskrnl executes (measured at
#              rip=0xFFFFF806DD47DE49); register operand, so the only guest
#              memory access is the instruction fetch through the page walker.
#   Mode 1: 66 0F 3A 63 0A 41   pcmpistri xmm1, [rdx], 0x41
#           -- adds the data-operand page walk, so (mode 1 - mode 0) isolates
#              the walker's data path from its instruction-fetch path.
#
# Returns the number of iterations issued.  XMM0/XMM1 are set here (a guest
# may not assume they survive a call, and the trampoline restores them from
# gGuest on every resume, so the pattern survives the exits).
#
# PCMPISTRI writes ECX and the flags, so the counter is R8, not ECX.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(VmxAsmPcmpistriStorm)
ASM_PFX(VmxAsmPcmpistriStorm):
    xor    %eax, %eax
    test   %rcx, %rcx
    jz     .Lstorm_ret
    mov    %rcx, %r8
    mov    %rcx, %rax
    pxor   %xmm0, %xmm0
    pcmpeqb %xmm1, %xmm1
    cmp    $1, %rdx
    je     .Lstorm_mem
.Lstorm_reg:
    .byte  0x66,0x0F,0x3A,0x63,0xC8,0x41
    dec    %r8
    jnz    .Lstorm_reg
    jmp    .Lstorm_ret
.Lstorm_mem:
    leaq ASM_PFX(mVmxBenchStormBuf)(%rip), %rdx
.Lstorm_mem_loop:
    .byte  0x66,0x0F,0x3A,0x63,0x0A,0x41
    dec    %r8
    jnz    .Lstorm_mem_loop
.Lstorm_ret:
    ret

# -----------------------------------------------------------------------------
# UINT64 VmxAsmPcmpistriStorm4(UINTN Count)
#
# V38 measurement instrument: the batching counterpart of the storm above.
# Each iteration executes FOUR back-to-back PCMPISTRI instructions (register
# form, the exact bytes ntoskrnl executes) and then the native loop control.
# With exit batching disabled that is four #UD exits per iteration; with it
# enabled the exit handler should fold all four into ONE exit, because nothing
# native sits between them.  That makes the measured exits/instruction the
# direct proof that the mechanism works, on a synthetic run length the real
# Windows code does not contain (see docs/V38_EXIT_BATCH.md).
#
# Count is the number of ITERATIONS, so Count*4 instructions are issued.
# ECX (PCMPISTRI's index result) and the flags are written by every
# instruction; R8 carries the counter because PCMPISTRI owns ECX.
# -----------------------------------------------------------------------------
ASM_GLOBAL ASM_PFX(VmxAsmPcmpistriStorm4)
ASM_PFX(VmxAsmPcmpistriStorm4):
    xor    %eax, %eax
    test   %rcx, %rcx
    jz     .Lstorm4_ret
    mov    %rcx, %r8
    mov    %rcx, %rax
    pxor   %xmm0, %xmm0
    pcmpeqb %xmm1, %xmm1
.Lstorm4_loop:
    .byte  0x66,0x0F,0x3A,0x63,0xC8,0x41
    .byte  0x66,0x0F,0x3A,0x63,0xC8,0x41
    .byte  0x66,0x0F,0x3A,0x63,0xC8,0x41
    .byte  0x66,0x0F,0x3A,0x63,0xC8,0x41
    dec    %r8
    jnz    .Lstorm4_loop
.Lstorm4_ret:
    ret

# 5b2 (V32/B4): FXSAVE64 / FXRSTOR64.
#
# EDK II's AsmFxSave/AsmFxRestore are the legacy 32-bit forms even on x64:
# they save/restore only the 32-bit FIP/FDP image (MdePkg/Library/BaseLib/X64/
# FxSave.nasm is `fxsave [rcx]`).  VMX does not switch x87 state, so the live
# x87 registers are the guest's: saving them with the 32-bit form and restoring
# that image at VMRESUME silently truncates FIP/FDP to 32 bits on *every* VM
# exit.  These wrappers use the 64-bit form, which also carries XMM8..XMM15.
#
# EFIAPI on x64 is the Microsoft ABI throughout EDK II (the same reason the
# trampoline passes the dispatcher's argument in RCX), so the buffer is in RCX.
# The buffer must be 16-byte aligned, as FXSAVE requires.
ASM_GLOBAL ASM_PFX(VmxFxSave64)
ASM_PFX(VmxFxSave64):
    fxsave64 (%rcx)
    ret

ASM_GLOBAL ASM_PFX(VmxFxRestore64)
ASM_PFX(VmxFxRestore64):
    fxrstor64 (%rcx)
    ret

# 5c (batch F): VMX-root NMI handler (root IDT vector 2).
#
# NMI_EXITING only covers an NMI delivered to the guest in VMX non-root: that
# becomes exit reason 0 with vector 2 in the exit-interrupt-information field
# and HandleException() re-injects it.  An NMI that arrives while the CPU is
# already in VMX root - during any exit handler, or in the root code between
# VMLAUNCH's return and the next entry - is delivered through this IDT, and
# used to land on VmxHostFatalException's cli/hlt sink and stop the machine.
#
# No NMI source exists on the Bochs rigs (the guest itself logs "NMI not
# connected to LINT 1!"), but on real hardware a perf/NMI watchdog, a platform
# hardware-error/watchdog NMI, a guest-injected NMI (ICR delivery mode 4) or the
# firmware's LINT1-NMI routing of SMM/ME/IOCHK can land in root.  Dropping such
# an event loses a WHEA hardware-error report (NMI-class bugcheck / hung NMI
# handler), so v33 FORWARDS it:
#
#   * the handler only records the event - gVmxRootNmiCount,
#     gVmxRootNmiLastRip and this CPU's gVmxRootNmiPending[] byte.  No stack
#     switch, no C call, no DEBUG, so it is safe at any interrupted
#     instruction, including in the middle of the exit trampoline's
#     spill/restore code;
#   * every GPR it touches (RAX/RBX/RCX/RDX, because CPUID resolves the CPU
#     index) and RFLAGS are saved/restored, so the interrupted code - including
#     the trampoline between its spill and VMRESUME - sees no change;
#   * VmxExitDispatch calls VmxDeliverPendingRootNmi() before the next VM
#     entry: if the guest is not NMI-blocked the NMI is injected through
#     VM-entry interruption information (type 2).  If it is blocked (or the
#     exit already injected a different event, or the guest is in VM86) the
#     flag stays set and the next exit retries - the event is never dropped.
#
# Stack on entry (64-bit interrupt gate, no error code, same privilege level):
#   [RSP+0x00] saved RIP   [RSP+0x08] saved CS   [RSP+0x10] RFLAGS
#   [RSP+0x18] saved RSP   [RSP+0x20] saved SS
# We push RAX, RBX, RCX, RDX and RFLAGS (40 bytes), so the saved RIP is then at
# [RSP+0x28].
ASM_GLOBAL ASM_PFX(VmxHostNmiHandler)
ASM_PFX(VmxHostNmiHandler):
    pushq   %rax
    pushq   %rbx
    pushq   %rcx
    pushq   %rdx
    pushfq
    lock incq ASM_PFX(gVmxRootNmiCount)(%rip)
    movq    0x28(%rsp), %rax
    movq    %rax, ASM_PFX(gVmxRootNmiLastRip)(%rip)
    #
    # Resolve this CPU's logical index with the same CPUID + table scheme the
    # exit trampoline uses (CPUID leaf 0xB when CPUID.1:ECX[21] says x2APIC is
    # enumerated, else CPUID(1).EBX[31:24]).  Unknown/out-of-range CPU: leave
    # the event counted but unflagged - there is no guest slot to deliver it
    # to, and the count keeps it visible.
    #
    movl    $0x1, %eax
    cpuid
    bt      $21, %ecx
    jnc     .Lnmi_fallback
    movl    $0xB, %eax
    movl    $0x1, %ecx
    cpuid
    movl    %edx, %eax
    cmpl    $0x100, %eax
    jae     .Lnmi_done
    jmp     .Lnmi_lookup
.Lnmi_fallback:
    movl    $0x1, %eax
    cpuid
    movl    %ebx, %eax
    shrl    $24, %eax
    cmpl    $0x100, %eax
    jae     .Lnmi_done
.Lnmi_lookup:
    leaq  ASM_PFX(mApicIdToCpuIndex)(%rip), %rdx
    movzbl  (%rdx,%rax), %eax
    cmpb    $0xFF, %al
    je      .Lnmi_done
    cmpb    $64, %al
    jae     .Lnmi_done
    leaq  ASM_PFX(gVmxRootNmiPending)(%rip), %rdx
    movb    $1, (%rdx,%rax)
.Lnmi_done:
    popfq
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax
    iretq

#
# V34 (audit 2.8): VMX-root #PF handler (root IDT vector 14).
#
# Every vector except #GP (13) and NMI (2) routes to VmxHostFatalException,
# which is `cli; outb 0xEF; hlt` - a dead vCPU that says nothing.  A page fault
# in root mode is entirely possible (the exit path touches guest memory, the
# VM86 emulator reads the IVT and descriptor tables, the host identity map
# deliberately leaves device windows alone), and "which address, from where"
# is the whole diagnosis.  This handler records CR2 and the interrupted RIP
# through VmxHostPageFaultFatal() and does not return: the interrupted root
# stack cannot be trusted after a fault in arbitrary code.
#
# Stack on entry (#PF pushes an error code):
#   [RSP+0x00] error code   [RSP+0x08] saved RIP   [RSP+0x10] CS
#   [RSP+0x18] RFLAGS       [RSP+0x20] saved RSP  [RSP+0x28] SS
# The two values are read BEFORE the stack is realigned; RCX/RDX are free to
# clobber because this path never returns.
#
# v48 (audit M-08 / F-09): VmxHostPageFaultFatal is EFIAPI (MS x64 ABI), like
# every other C function this file calls.  Arguments therefore go in RCX/RDX,
# NOT RDI/RSI: the old code passed SysV registers while the CLANGPDB build read
# MS registers, so the last-gasp diagnostic printed garbage.  The callee is
# also entitled to the 32-byte shadow space, so reserve it (and keep RSP
# 16-byte aligned at the CALL, as the ABI requires).
#
ASM_GLOBAL ASM_PFX(VmxHostPfHandler)
ASM_PFX(VmxHostPfHandler):
    movq    %cr2, %rcx
    movq    8(%rsp), %rdx
    andq    $-16, %rsp
    subq    $32, %rsp
    call    ASM_PFX(VmxHostPageFaultFatal)
.LPf_halt:
    cli
    hlt
    jmp     .LPf_halt

#
# Valid only for ELF targets; the COFF/PE assembler rejects it.
#
#if defined(__ELF__)
.section .note.GNU-stack,"",@progbits
#endif
