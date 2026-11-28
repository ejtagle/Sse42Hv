/** @file
  S3 resume support: restart the hypervisor BEFORE control returns to
  the OS (v0.19.0).

  The OS must never resume execution without the hypervisor running
  (its saved image depends on emulated instructions), but S3 - suspend
  to RAM - is a valuable power feature.  This module makes S3 SAFE
  instead of refused.

  Mechanism (PI S3 boot-script dispatch):

    At driver entry S3ResumeInit() registers a DISPATCH entry in the
    firmware's S3 boot script via EFI_S3_SAVE_STATE_PROTOCOL.  The
    entry points at the RELOCATED IMAGE COPY's S3VmxReArm() (reserved
    memory: RAM self-refresh preserves it through S3 and the OS never
    reclaims it).  During S3 resume, OVMF's standalone boot-script
    executor (64-bit long mode, dedicated stack, S3Nvs identity page
    tables) replays the script and calls us BEFORE the wake-vector
    transfer.  S3VmxReArm() then:

      1. re-enables VMX on the BSP (IA32_FEATURE_CONTROL is re-locked
         if the S3 reset cleared it, CR4.VMXE, VMXON with the
         preserved VMXON region),
      2. VMCLEARs + VMPTRLDs the BSP's preserved VMCS and re-launches
         the executor's own context as a VMX guest via the standard
         capture-and-launch trampoline - the rest of the boot script
         and the wake-vector jump then happen INSIDE non-root, so the
         OS wakes under the hypervisor,
      3. INIT-SIPI-SIPIs every AP to a real-mode park stub in a
         reserved page below 64KB.  The stub VMXONs the AP and
         VMLAUNCHes its park VMCS - a 16-bit compatibility-mode guest
         whose only code is "set flag; hlt".  The OS's own later
         INIT-SIPI-SIPI therefore exits into the existing
         HandleInit/HandleSipi machinery exactly like a cold boot.

  S3 entry path (HandleIoInstruction): when armed, an S3-typed sleep
  write performs the clean VMX teardown and then the real OUT - the
  machine genuinely suspends.  When NOT armed (no save-state protocol,
  low-page allocation failed, ...), the v0.18.0 refusal stands.

  Why the park stub lives below 64KB: a SIPI vector V starts the AP in
  real mode at CS.base = V*0x100, so with an 8-bit vector the stub
  must live below 0x10000.  The page is allocated at driver entry as
  EfiReservedMemoryType (the OS can never use or move it) and its
  content survives S3 via self-refresh.

  Copyright (c) 2024, Z.ai. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/SerialPortLib.h>
#include <Library/CpuLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/MpService.h>
#include <Protocol/S3SaveState.h>
#include <Pi/PiS3BootScript.h>
#include <Register/Intel/Msr.h>

#include "Internal.h"

//
// Forward declaration.  S3VmxReArm is defined further down in this
// file (around line 535), but S3ResumeInit registers it with the
// firmware's S3 boot-script dispatch table (around line 491) before
// the compiler has seen its definition.
//
VOID
S3VmxReArm (
  VOID
  );

//
// ---------------------------------------------------------------------------
// Park-slot layout (256 bytes per AP, inside one reserved page <64KB).
// The stub code is position-independent: it addresses its parameters at
// fixed offsets within its own 256-byte slot (real mode, DS=CS), so the
// same template is copied into every slot with only the two physical
// pointers patched.
// ---------------------------------------------------------------------------
//
#define PARK_SLOT_SIZE         0x100
#define PARK_SLOT_CODE_OFF     0x00    // real-mode stub (template copy)
#define PARK_SLOT_VMXON_OFF    0x40    // qword: VMXON region physical address
#define PARK_SLOT_VMCS_OFF     0x48    // qword: park VMCS physical address
#define PARK_SLOT_FLAG_OFF     0x50    // byte: set to 1 by the park guest
#define PARK_SLOT_GUEST_OFF    0x60    // 16-bit protected-mode park code
#define PARK_SLOT_RSP_OFF      0xE0    // guest RSP (park code uses no stack)

//
// The park guest code, hand-assembled (it runs as a 16-bit
// compatibility-mode VMX guest; a .code16 blob here would be executed
// in protected mode where the assembler's real-mode assumptions do not
// apply, so the bytes are explicit):
//
//   2E C6 06 50 00 01   mov byte cs:[0x50], 1     ; park flag
//   F4                  hlt                        ; IF=0: park until
//   EB FD               jmp $-2                    ;   INIT/SIPI/NMI
//
// The AP is (re)started by the OS's INIT-SIPI-SIPI later; INIT/SIPI to
// a VMX non-root CPU always VM-exits, so the hypervisor stays in
// control of the wake exactly like on a cold boot.
//
STATIC CONST UINT8  mParkGuestCode[] = {
  0x2E, 0xC6, 0x06, 0x50, 0x00, 0x01,
  0xF4,
  0xEB, 0xFD,
};

//
// ---------------------------------------------------------------------------
// Park stub: real-mode template copied to slot+0x00.  Runs on an AP
// right after our SIPI (CS.base = slot address, DS = CS).  VMXON and
// VMLAUNCH are legal in real mode at CPL 0.
//
// VMX instruction error reporting: success clears CF and ZF; VMfailValid
// sets ZF, VMfailInvalid sets CF - so 'jz'/'jc' branch to the failure
// halt on any failure.
// ---------------------------------------------------------------------------
//

__asm__ (
  ".code16\n"
  ".align 4\n"
  ".globl S3ParkStubTemplate\n"
  "S3ParkStubTemplate:\n"
  "  cli\n"
  "  movw %cs, %ax\n"
  "  movw %ax, %ds\n"
  //
  // Fast A20 first.  The VMXON region and the park VMCS are arena pages above
  // 1 MiB; ACPI requires the platform to hand us A20 on, but we do not assume
  // it (a masked A20 would alias every one of those accesses into the first
  // MiB).  Same fast-A20 sequence as the AP self-start stub.
  //
  "  inb  $0x92, %al\n"
  "  orb  $0x02, %al\n"
  "  outb %al, $0x92\n"
  "  movl %cr4, %eax\n"
  "  orl  $0x2000, %eax\n"
  "  movl %eax, %cr4\n"
  "  vmxon 0x40\n"             // DS:0x40 = VMXON region phys (64-bit)
  "  jz   1f\n"
  "  jc   1f\n"
  "  vmptrld 0x48\n"           // DS:0x48 = park VMCS phys (64-bit)
  "  jz   1f\n"
  "  jc   1f\n"
  "  vmlaunch\n"               // -> park guest (flag + hlt).  On VM-entry
  "1:\n"                       //    failure returns here with ZF/CF set.
  "  hlt\n"
  "  jmp 1b\n"
  ".globl S3ParkStubTemplateEnd\n"
  "S3ParkStubTemplateEnd:\n"
  ".code64\n"
  );

extern UINT8  S3ParkStubTemplate[];
extern UINT8  S3ParkStubTemplateEnd[];

//
// ---------------------------------------------------------------------------
// AP self-start stub (cold boot on firmware whose MP services never starts the
// APs - Clover/SeaBIOS reports one logical CPU on a two-vCPU machine).
//
// The AP is started with the same INIT-SIPI-SIPI sequence the S3 park path
// uses, but the payload is not the park guest: the stub enters long mode on
// the BSP's current page tables and calls ApVmxEntry, so the AP runs the
// normal MP bring-up (VmxInitializeForCpu -> VMXON -> VMLAUNCH into VMX
// non-root at the captured long-mode RIP) instead of a hand-built VMCS.
//
// The stub runs in real mode at CS.base = SIPI_vector << 12 with a 16-bit IP
// of 0, so it must live at the START of a page below 1 MiB: the 8-bit SIPI
// vector addresses a 4 KiB page, i.e. vectors 0x00-0xFF reach 0x00000-0xFF000.
// (It is NOT limited to the first 64 KiB - that is only the legacy
// selector<<4 mental model; CS.base = vector<<12 reaches the whole first MiB.)
// It is position-independent: the only absolute addresses it uses are the data
// fields below, patched by Sse42HvApSelfStart at fixed offsets (pinned by the
// '. = ... + 0xE0' expression so the C side and the assembly never drift).
//
//   cli; ds = cs
//   lgdt [0x140]; lidt [0x148]      ; own GDT, private VMX-root IDT
//   cr4 |= PAE; cr3 = BSP CR3       ; the BSP's current page tables
//   efer |= LME
//   cr0 = BSP CR0                   ; PE|PG|NE|... (paging ON)
//   ljmp far 0xF0                   ; 16:16 far pointer -> 64-bit entry
//   -> 64-bit: load SS/DS/ES, rsp = stack top, rcx = context,
//              call ApEntry; then hlt loop.
//
// Using the BSP's CR3 (rather than the host-block identity map) gives the AP
// exactly the address space the BSP is running in, which is the environment
// EFI_MP_SERVICES would have handed ApVmxEntry on a firmware that did expose
// the AP.  If anything faults before VMXON the private IDT's #GP/#UD sink
// halts this AP; it cannot reset the platform.
//
// Data layout inside the 4 KiB stub page (fixed offsets):
//   0x0E0 qword  CR3
//   0x0E8 qword  CR0
//   0x0F0 16:32  far pointer to the 64-bit entry
//   0x0F8 qword  stack top
//   0x100 qword  C entry point (ApVmxEntry wrapper)
//   0x108 qword  context pointer (AP_SELF_START_CONTEXT, at 0x150)
//   0x110 0x28B  guest GDT copy (selectors 0x08/0x10/0x18)
//   0x140 6B     GDTR
//   0x148 6B     IDTR
//   0x150 8B     AP_SELF_START_CONTEXT { UINT32 Flag; UINT32 CpuIndex; }
// ---------------------------------------------------------------------------
//
__asm__ (
  ".code16\n"
  ".align 4\n"
  ".globl S3ApStartStubTemplate\n"
  "S3ApStartStubTemplate:\n"
  "  cli\n"
  "  movw %cs, %ax\n"
  "  movw %ax, %ds\n"
  //
  // Fast A20 first: the BSP CR3 we are about to load points at page tables
  // above 1 MiB, and the long-mode stack this stub hands to ApVmxEntry is a
  // reserved allocation that may be above 1 MiB too.  ACPI requires the
  // platform to leave A20 on; we verify it ourselves instead of trusting it.
  //
  "  inb  $0x92, %al\n"
  "  orb  $0x02, %al\n"
  "  outb %al, $0x92\n"
  "  lgdtl 0x140\n"
  "  lidtl 0x148\n"
  "  movl %cr4, %eax\n"
  "  orl  $0x20, %eax\n"       // PAE
  "  movl %eax, %cr4\n"
  "  movl 0xE0, %eax\n"        // BSP CR3
  "  movl %eax, %cr3\n"
  "  movl $0xC0000080, %ecx\n"
  "  rdmsr\n"
  "  orl  $0x100, %eax\n"      // EFER.LME
  "  wrmsr\n"
  "  movl 0xE8, %eax\n"        // BSP CR0 (PE|PG|NE|...)
  "  movl %eax, %cr0\n"
  "  data32 ljmp *0xF0\n"      // 16:32 far pointer -> 64-bit entry
  ".globl S3ApStartEntry64\n"
  "S3ApStartEntry64:\n"
  ".code64\n"
  "  movw $0x10, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movw %ax, %ss\n"
  "  movq S3ApStartStack(%rip), %rsp\n"
  "  movq S3ApStartEntry(%rip), %rax\n"
  "  movq S3ApStartCtx(%rip), %rcx\n"
  "  call *%rax\n"
  "9:\n"
  "  hlt\n"
  "  jmp 9b\n"
  ". = S3ApStartStubTemplate + 0xE0\n"
  ".globl S3ApStartCr3\n"
  "S3ApStartCr3: .quad 0\n"
  ".globl S3ApStartCr0\n"
  "S3ApStartCr0: .quad 0\n"
  ".globl S3ApStartFarPtr\n"
  "S3ApStartFarPtr: .space 8\n"
  ".globl S3ApStartStack\n"
  "S3ApStartStack: .quad 0\n"
  ".globl S3ApStartEntry\n"
  "S3ApStartEntry: .quad 0\n"
  ".globl S3ApStartCtx\n"
  "S3ApStartCtx: .quad 0\n"
  ".globl S3ApStartGdt\n"
  "S3ApStartGdt: .space 0x28\n"
  ".globl S3ApStartGdtr\n"
  "S3ApStartGdtr: .space 6\n"
  ".globl S3ApStartIdtr\n"
  "S3ApStartIdtr: .space 6\n"
  ".globl S3ApStartStubTemplateEnd\n"
  "S3ApStartStubTemplateEnd:\n"
  ".code64\n"
  );

extern UINT8  S3ApStartStubTemplate[];
extern UINT8  S3ApStartStubTemplateEnd[];
extern UINT8  S3ApStartEntry64[];


//
// ---------------------------------------------------------------------------
// Park VMCS guest state: a 16-bit compatibility-mode guest (EFER.LMA is
// shared with the BSP and stays 1 through the resume, so CS.L=0/D=0 is
// compatibility mode) whose CR3 points at the HOST BLOCK's identity page
// tables - reserved memory, valid through S3, unlike the DXE page tables
// the OS may have reused.  CR0/CR4 keep PG/PE/PAE set (PG is fixed-1 in
// IA32_VMX_CR0_FIXED0 on Core 2, which has no unrestricted guest), so
// the guest runs 16-bit code under identity paging.
// ---------------------------------------------------------------------------
//

STATIC
EFI_STATUS
VmxSetupVmcsParkGuest (
  IN VMX_CPU_CONTEXT  *Ctx,
  IN UINTN             SlotAddr
  )
{
  UINT64  Cr0;
  UINT64  Cr4;

  Cr0 = AsmReadCr0 ();           // PE|PG|NE stay (fixed-1 bits honoured)
  Cr4 = AsmReadCr4 () & ~(UINT64)CR4_VMXE;

  VMX_WRITE_OR_FAIL (VMCS_CR0_GUEST_HOST_MASK, 0);
  VMX_WRITE_OR_FAIL (VMCS_CR4_GUEST_HOST_MASK, CR4_VMXE | CR4_OSXSAVE);
  VMX_WRITE_OR_FAIL (VMCS_CR0_READ_SHADOW, Cr0);
  VMX_WRITE_OR_FAIL (VMCS_CR4_READ_SHADOW, (Cr4 & ~(UINT64)CR4_VMXE) | CR4_OSXSAVE);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR0, Cr0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR3, gVmxHostBlock.Pml4Phys);   // host-block identity tables
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CR4, Cr4);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DR7, 0x400);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_RIP, SlotAddr + PARK_SLOT_GUEST_OFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_RSP, SlotAddr + PARK_SLOT_RSP_OFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_RFLAGS, 0x2);                   // IF=0

  //
  // CS: 16-bit code, base = the park slot, limit = the slot.
  // SS/DS/ES: flat data, usable (VM-entry requires them with PE=1).
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_SELECTOR, (UINT16)(SlotAddr >> 4));
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_BASE, SlotAddr);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_LIMIT, PARK_SLOT_SIZE - 1);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_CS_ACCESS_RIGHTS, 0x09B);       // P|S|code16|A

  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SS_ACCESS_RIGHTS, 0x093);       // P|S|data RW|A

  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_DS_ACCESS_RIGHTS, 0x093);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ES_ACCESS_RIGHTS, 0x093);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_FS_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_LIMIT, 0xFFFF);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GS_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);

  //
  // TR + GDTR: the private guest TSS / merged GDT from the host block
  // (reserved memory - valid at S3 resume; same choice the normal
  // launch makes when the firmware TR is unusable).
  //
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_SELECTOR, gVmxHostBlock.GuestTrSelector);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_BASE, (UINTN)gVmxHostBlock.Tss);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_LIMIT, 0x67);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_TR_ACCESS_RIGHTS, 0x8B);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_SELECTOR, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_LIMIT, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_LDTR_ACCESS_RIGHTS, VMX_SEG_UNUSABLE);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_GDTR_BASE, (UINTN)gVmxHostBlock.GuestGdt);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_GDTR_LIMIT, gVmxHostBlock.GuestGdtLimit);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_IDTR_BASE, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_IDTR_LIMIT, 0xFFFF);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_IA32_DEBUGCTL, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SYSENTER_CS, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SYSENTER_ESP, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_SYSENTER_EIP, 0);

  VMX_WRITE_OR_FAIL (VMCS_GUEST_LINK_POINTER, 0xFFFFFFFFFFFFFFFFull);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_INTERRUPTIBILITY, 0);
  VMX_WRITE_OR_FAIL (VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);

  //
  // The bitmaps / controls were wired by VmxSetupVmcsControls(Ctx): the
  // park VMCS shares the AP's I/O + MSR bitmaps, so only the PM1a_CNT
  // port traps and MSR exits behave exactly like on a cold boot.
  //
  return EFI_SUCCESS;
}

//
// ---------------------------------------------------------------------------
// xAPIC IPI helpers (the dispatch callback runs before any UEFI timer,
// so the delivery-status poll is a bounded busy loop).
// ---------------------------------------------------------------------------
//

#define LAPIC_ICR_LOW_OFF   0x300
#define LAPIC_ICR_HIGH_OFF  0x310
#define LAPIC_SVR_OFF       0x0F0
#define LAPIC_DELIVERY_BUSY BIT12

#define IPI_INIT            0x00004500              // INIT (mode 5<<8) | assert
#define IPI_SIPI(Vector)    ((Vector) | 0x00004600) // SIPI (mode 6<<8) | assert

STATIC
BOOLEAN
LapicSendIpi (
  IN UINTN   ApicBase,
  IN UINT32  DestApicId,
  IN UINT32  IcrLow
  )
{
  volatile UINT32  *IcrHiReg;
  volatile UINT32  *IcrLoReg;
  UINTN             Spin;

  IcrHiReg = (volatile UINT32 *)(ApicBase + LAPIC_ICR_HIGH_OFF);
  IcrLoReg = (volatile UINT32 *)(ApicBase + LAPIC_ICR_LOW_OFF);

  *IcrHiReg = DestApicId << 24;
  *IcrLoReg = IcrLow;

  for (Spin = 0; Spin < 20000000; Spin++) {
    if ((*IcrLoReg & LAPIC_DELIVERY_BUSY) == 0) {
      return TRUE;
    }
  }

  return FALSE;
}

//
// ---------------------------------------------------------------------------
// Cold-boot AP self-start (Sse42HvApSelfStart).
//
// The firmware's EFI_MP_SERVICES is the only AP bring-up mechanism on a normal
// boot, and on Clover/SeaBIOS it exposes just the BSP: "detected 1 logical
// CPU(s)" on a two-vCPU machine, so StartupAllAPs starts nothing and the
// second CPU is never VMXON'd.  The platform itself still enumerates both CPUs
// in its ACPI MADT, so the driver can start the missing AP itself with the same
// INIT-SIPI-SIPI sequence S3 uses to park APs.
//
// The AP is not left in a park guest: the SIPI lands in S3ApStartStubTemplate,
// which enters long mode on the BSP's own page tables and calls the normal
// ApVmxEntry.  The AP therefore runs the exact MP bring-up path OVMF's
// StartupAllAPs uses (VmxInitializeForCpu -> VMXON -> VMLAUNCH into VMX
// non-root), records itself in ApState/Present, and is later woken by the OS
// through the existing INIT/SIPI machinery.
//
// Fixed offsets inside the stub page (see the template's layout comment).
// ---------------------------------------------------------------------------
//
#define AP_SELF_START_OFF_CR3        0x0E0
#define AP_SELF_START_OFF_CR0        0x0E8
#define AP_SELF_START_OFF_FARPTR     0x0F0
#define AP_SELF_START_OFF_STACK      0x0F8
#define AP_SELF_START_OFF_ENTRY      0x100
#define AP_SELF_START_OFF_CTX        0x108
#define AP_SELF_START_OFF_GDT        0x110
#define AP_SELF_START_OFF_GDTR       0x140
#define AP_SELF_START_OFF_IDTR       0x148
#define AP_SELF_START_OFF_CONTEXT    0x150
#define AP_SELF_START_STACK_PAGES    4

STATIC UINTN  mApSelfStartPage[SSE42HV_MAX_VCPU];   ///< 4 KiB stub page per self-started AP

/**
  Start one AP the firmware never brought up.

  Sends INIT-SIPI-SIPI to ApicId; the stub runs on the AP and calls
  EntryPoint (the ApVmxEntry wrapper) in 64-bit mode.  The wrapper sets
  Context->Flag after VMLAUNCH returns: 1 = the AP is running in VMX
  non-root, 2 = the launch failed.  This function waits (bounded) for a
  non-zero flag.

  Every failure is benign: the AP is left parked by the stub, the caller
  keeps it out of the MP map and the MADT, and the boot continues on the
  BSP.

  @param[in] CpuIndex    Dense driver CPU index the AP will report.
  @param[in] ApicId      Its initial APIC ID (from the firmware MADT).
  @param[in] EntryPoint  C entry point to run on the AP in 64-bit mode.

  @retval EFI_SUCCESS  The AP reached VMX non-root.
  @retval others       The AP was not started; the platform stays single-CPU.
**/
EFI_STATUS
Sse42HvApSelfStart (
  IN UINTN   CpuIndex,
  IN UINT32  ApicId,
  IN UINTN   EntryPoint
  )
{
  EFI_STATUS              Status;
  EFI_PHYSICAL_ADDRESS    LowPage;
  EFI_PHYSICAL_ADDRESS    StackBase;
  UINT8                  *Slot;
  UINTN                   Entry64Off;
  UINTN                   ApicBase;
  UINTN                   Spin;
  UINTN                   i;
  AP_SELF_START_CONTEXT  *Context;
  UINT64                  Cr3;
  UINT64                  Cr0;

  if (CpuIndex < 1 || CpuIndex >= SSE42HV_MAX_VCPU || EntryPoint == 0) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // One page per AP: a SIPI vector addresses a 4 KiB page, so every AP's stub
  // must be at the start of its own page.  The 8-bit vector reaches any page
  // in the first MiB (CS.base = vector << 12), so ask for the highest free
  // page below 1 MiB - Clover/SeaBIOS has nothing left below 64 KiB.
  // EfiReservedMemoryType so the OS can never reuse a page a parked AP is
  // still executing from.
  //
  LowPage = 0xFFFFF;
  Status  = gBS->AllocatePages (
                   AllocateMaxAddress,
                   EfiReservedMemoryType,
                   1,
                   &LowPage
                   );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: no free page below 1 MiB for APIC %u (%r) - "
            "cannot start it\n", ApicId, Status));
    return Status;
  }
  Slot = (UINT8 *)(UINTN)LowPage;
  if (((UINTN)Slot + SIZE_4KB) > 0x100000 ||
      ((UINTN)Slot & 0xFFF) != 0 ||
      ((UINTN)Slot >> 12) > 0xFF) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: unusable SIPI page 0x%lx for APIC %u\n",
            (UINT64)(UINTN)Slot, ApicId));
    return EFI_DEVICE_ERROR;
  }
  //
  // A SIPI starts the AP at the physical address vector << 12, before paging
  // exists, so the stub page must be identity-mapped: every write below goes
  // through the boot-services virtual address.
  //
  if (VmxHostVaToPa (Slot) != (UINT64)(UINTN)Slot) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: SIPI page 0x%lx is not identity-mapped "
            "(phys 0x%lx) - cannot start APIC %u\n",
            (UINT64)(UINTN)Slot, VmxHostVaToPa (Slot), ApicId));
    return EFI_DEVICE_ERROR;
  }

  //
  // Stack for the AP's native long-mode C run.  Allocated with boot services
  // (valid in the BSP's page tables, which the AP inherits) and reserved so it
  // survives until the OS re-INITs the AP.
  //
  StackBase = 0;
  Status    = gBS->AllocatePages (
                    AllocateAnyPages,
                    EfiReservedMemoryType,
                    AP_SELF_START_STACK_PAGES,
                    &StackBase
                    );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: AP stack allocation failed (%r)\n", Status));
    return Status;
  }

  Cr3 = AsmReadCr3 ();
  Cr0 = AsmReadCr0 ();
  if ((Cr3 > 0xFFFFFFFFULL) ||
      ((UINTN)gVmxHostBlock.Idt > 0xFFFFFFFFULL) ||
      (gVmxHostBlock.IdtLimit > 0xFFFF)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: BSP CR3/IDT not usable by the 16-bit stub "
            "(cr3=0x%lx idt=0x%lx)\n", Cr3, (UINT64)(UINTN)gVmxHostBlock.Idt));
    return EFI_UNSUPPORTED;
  }

  //
  // Build the stub page.  The template is position-independent; only these
  // data fields carry runtime addresses.
  //
  SetMem (Slot, SIZE_4KB, 0);
  CopyMem (Slot, S3ApStartStubTemplate,
           (UINTN)S3ApStartStubTemplateEnd - (UINTN)S3ApStartStubTemplate);
  Entry64Off = (UINTN)S3ApStartEntry64 - (UINTN)S3ApStartStubTemplate;
  *(UINT64 *)(Slot + AP_SELF_START_OFF_CR3)   = Cr3;
  *(UINT64 *)(Slot + AP_SELF_START_OFF_CR0)   = Cr0;
  *(UINT32 *)(Slot + AP_SELF_START_OFF_FARPTR + 0) =
    (UINT32)((UINTN)Slot + Entry64Off);
  *(UINT16 *)(Slot + AP_SELF_START_OFF_FARPTR + 4) = 0x0008;
  *(UINT64 *)(Slot + AP_SELF_START_OFF_STACK) =
    (UINT64)((UINTN)StackBase + AP_SELF_START_STACK_PAGES * SIZE_4KB - 0x10);
  *(UINT64 *)(Slot + AP_SELF_START_OFF_ENTRY) = (UINT64)EntryPoint;
  *(UINT64 *)(Slot + AP_SELF_START_OFF_CTX)   =
    (UINT64)(UINTN)(Slot + AP_SELF_START_OFF_CONTEXT);

  //
  // Own GDT (same layout as the VMX host block: 0x08 code, 0x10 data,
  // 0x18 busy TSS) and the private VMX-root IDT, so a fault in the AP's
  // native bring-up halts only that AP instead of triple-faulting the box.
  //
  CopyMem (Slot + AP_SELF_START_OFF_GDT, gVmxHostBlock.GuestGdt, 0x28);
  *(UINT16 *)(Slot + AP_SELF_START_OFF_GDTR + 0) = 0x27;
  *(UINT32 *)(Slot + AP_SELF_START_OFF_GDTR + 2) =
    (UINT32)((UINTN)Slot + AP_SELF_START_OFF_GDT);
  *(UINT16 *)(Slot + AP_SELF_START_OFF_IDTR + 0) = gVmxHostBlock.IdtLimit;
  *(UINT32 *)(Slot + AP_SELF_START_OFF_IDTR + 2) = (UINT32)(UINTN)gVmxHostBlock.Idt;

  Context = (AP_SELF_START_CONTEXT *)(Slot + AP_SELF_START_OFF_CONTEXT);
  Context->Flag     = 0;
  Context->CpuIndex = (UINT32)CpuIndex;

  //
  // INIT-SIPI-SIPI through the real xAPIC.  The host LAPIC is always xAPIC
  // here (Apic.c keeps the guest's x2APIC virtual), including after the OS
  // handoff, so the MMIO window is the right interface at every point.
  //
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);
  if (ApicBase == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: no local APIC - cannot start APIC %u\n",
            ApicId));
    return EFI_DEVICE_ERROR;
  }
  MmioOr32 (ApicBase + LAPIC_SVR_OFF, 0x100);

  if (!LapicSendIpi (ApicBase, ApicId, IPI_INIT)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: INIT to APIC %u stuck - AP not started\n",
            ApicId));
    return EFI_TIMEOUT;
  }
  //
  // Give the INIT time to reset the AP (architecturally 10 ms).  No
  // gBS->Stall: the caller holds TPL_HIGH_LEVEL across the whole root-mode
  // window, so this must be a pure busy wait.
  //
  for (Spin = 0; Spin < 2000000; Spin++) {
    CpuPause ();
  }
  if (!LapicSendIpi (ApicBase, ApicId, IPI_SIPI ((UINT32)((UINTN)Slot >> 12))) ||
      !LapicSendIpi (ApicBase, ApicId, IPI_SIPI ((UINT32)((UINTN)Slot >> 12)))) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] AP self-start: SIPI to APIC %u stuck - AP not started\n",
            ApicId));
    return EFI_TIMEOUT;
  }

  //
  // Bounded wait for the AP to report VMX non-root.  The AP prints its whole
  // VmxInitialize trace on COM2 first, which is the real cost here.
  //
  for (Spin = 0; Spin < 200000; Spin++) {
    if (Context->Flag != 0) {
      break;
    }
    for (i = 0; i < 1000; i++) {
      CpuPause ();
    }
  }

  if (Context->Flag == 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] AP self-start: CPU%lu (APIC %u) started from the BSP - "
            "SIPI page 0x%lx vector=0x%lx, INIT-SIPI-SIPI accepted, AP is in "
            "VMX non-root\n",
            (UINT64)CpuIndex, ApicId, (UINT64)(UINTN)Slot,
            (UINT64)((UINTN)Slot >> 12)));
    mApSelfStartPage[CpuIndex] = (UINTN)Slot;
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] AP self-start: CPU%lu (APIC %u) did not reach VMX non-root "
          "(flag=%u) - leaving it out of the MP map and the MADT\n",
          (UINT64)CpuIndex, ApicId, Context->Flag));
  return EFI_DEVICE_ERROR;
}

//
// ---------------------------------------------------------------------------
// S3ResumeInit: called from DxeMain AFTER AP bring-up (the per-CPU
// contexts exist and MP services can report APIC IDs) and BEFORE the
// BSP's VmxLaunchGuest (the BSP VMCS must still be in the CLEAR state
// so we can VMPTRLD the park VMCSes and VMPTRLD back).
// ---------------------------------------------------------------------------
//

EFI_STATUS
S3ResumeInit (
  IN EFI_MP_SERVICES_PROTOCOL  *MpServices,
  IN UINTN                      NumCpus
  )
{
  EFI_STATUS                Status;
  EFI_S3_SAVE_STATE_PROTOCOL  *S3SaveState;
  EFI_PHYSICAL_ADDRESS      LowPage;
  UINT8                    *Slot;
  UINTN                     i;
  UINTN                     ApCount;
  UINT32                    Err;

  if (NumCpus < 1 || NumCpus > SSE42HV_MAX_VCPU) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Build-time safety gate (PcdSse42HvS3Enable, default FALSE): S3
  // arming is only correct on firmware whose S3 RESUME actually
  // completes (the dispatch hook runs during that resume - if the
  // firmware dies in its own PEI resume path first, an armed S3 entry
  // sleeps the machine into a dead resume).  The emulated test platform's
  // OVMF S3 resume currently crashes before the wake vector (proven
  // bare, no hypervisor), so the safe default keeps S3 refused.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3ResumeInit: PcdSse42HvS3Enable runtime value = %d (expect 1 for armed)\n",
          (UINTN)FeaturePcdGet (PcdSse42HvS3Enable)));
  if (!FeaturePcdGet (PcdSse42HvS3Enable)) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume support present but DISABLED by "
            "PcdSse42HvS3Enable - S3 stays refused (v0.18.0 safe "
            "behaviour)\n"));
    return EFI_UNSUPPORTED;
  }

  //
  // The firmware's S3 stack: without the save-state protocol there is
  // no boot script to hook, so S3 stays refused (v0.18.0 behaviour).
  //
  // This is the CloverEFI case, and it is structural, not a driver defect:
  // the Clover build this driver is loaded by (CloverV2-5176) has the entire
  // PI S3 stack compiled out - Clover.fdf / Clover.dsc list S3SaveStateDxe,
  // SmmS3SaveState and S3Resume2Pei only as commented-out INF lines, and the
  // shipped CLOVERX64.efi does not contain gEfiS3SaveStateProtocolGuid at all.
  // There is no alternative arming route on that firmware: the only code that
  // runs between the S3-resume reset and the OS wake vector is the firmware's
  // own resume path (SeaBIOS jumps to the FACS waking vector), and Clover has
  // no PEI/boot-script executor to call a registered dispatch opcode from.  A
  // ReadyToBoot event or a self-installed protocol would only affect the
  // normal boot, never the resume.  So S3 stays refused and \_S3 is removed
  // from the ACPI tables: the guest never offers suspend, which is safe.
  //
  // DEBUG_INFO, not DEBUG_WARN: the driver's debug mask is ERROR|INFO, so a
  // WARN line never reaches the log - which is exactly how this reason stayed
  // invisible for three batches.  Report it once, at the level that survives.
  //
  Status = gBS->LocateProtocol (
                  &gEfiS3SaveStateProtocolGuid,
                  NULL,
                  (VOID **)&S3SaveState
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3: no EFI_S3_SAVE_STATE_PROTOCOL (%r) - this firmware "
            "has no PI S3 boot-script stack (CloverEFI omits S3SaveStateDxe/"
            "S3Resume2Pei), and no alternative hook runs before the OS wake "
            "vector; S3 stays REFUSED, cannot be armed here, and \\_S3 is "
            "removed so the guest never offers it\n", Status));
    return Status;
  }

  //
  // The park page: one page below 64KB (SIPI vectors can only reach
  // 0x00000-0xFF00), reserved so the OS can never reuse it.  256-byte
  // slot per AP, up to 15 APs.
  //
  ApCount = NumCpus - 1;
  if (ApCount > 15) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] S3: %lu APs exceed the 15 park slots - capping, "
            "S3 stays disarmed\n", (UINT64)ApCount));
    return EFI_UNSUPPORTED;
  }

  LowPage = 0xFFFF;                  // AllocateMaxAddress: highest page <= 64KB
  Status  = gBS->AllocatePages (
                   AllocateMaxAddress,
                   EfiReservedMemoryType,
                   1,
                   &LowPage
                   );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] S3: no free page below 64KB for the park stubs "
            "(%r) - S3 stays REFUSED\n", Status));
    return Status;
  }

  //
  // APIC IDs (initial xAPIC ID, the same key VmxInitApicIdMap uses).
  //
  for (i = 0; i < NumCpus; i++) {
    EFI_PROCESSOR_INFORMATION  Info;

    gVmxContext[i].Present = TRUE;
    gVmxContext[i].ApicId = (UINT32)i;    // fallback: index as APIC ID
    if (MpServices != NULL &&
        !EFI_ERROR (MpServices->GetProcessorInfo (MpServices, i, &Info))) {
      gVmxContext[i].ApicId = (UINT32)Info.ProcessorId;
    }
  }

  //
  // Build one park slot + one park VMCS per AP.  The park VMCS is a
  // full clone of the AP's VMCS (host state, controls, shared bitmaps)
  // with the 16-bit park guest state.  We VMPTRLD it on the BSP (it is
  // fresh from the arena, hence CLEAR), fill it, VMCLEAR it (back to
  // CLEAR for the stub's VMPTRLD+VMLAUNCH at resume), and VMPTRLD the
  // BSP's own VMCS back (still CLEAR: the BSP launch has not happened
  // yet - S3ResumeInit runs before VmxLaunchGuest).
  //
  //
  // Every step below issues VMX instructions (VMPTRLD/VMCLEAR), which are only
  // defined inside VMX operation.  With PcdSse42HvDeferVmxonToExitBootServices =
  // TRUE (the production configuration) VMXON has not run when this function
  // executes at driver entry, and VMPTRLD then raises #UD and kills the boot.
  // Skip the build in that case: the APs are not parked, which is acceptable
  // because the S3 transition resets every CPU, and far better than a crash.
  //
  if (!gVmxContext[0].VmxOn) {
    DEBUG ((DEBUG_WARN,
            "[Sse42Hv] S3: park VMCS build skipped - VMX not armed yet "
            "(deferred VMXON); APs will not be parked at S3 entry\n"));
  } else
  for (i = 1; i < NumCpus; i++) {
    VOID  *ParkVmcs;
    UINTN  ParkVmcsPhys;

    Slot = (UINT8 *)(UINTN)LowPage + (i - 1) * PARK_SLOT_SIZE;

    //
    // Slot content: stub template + patched pointers + park guest code.
    //
    SetMem (Slot, PARK_SLOT_SIZE, 0);
    CopyMem (Slot + PARK_SLOT_CODE_OFF, S3ParkStubTemplate,
             (UINTN)S3ParkStubTemplateEnd - (UINTN)S3ParkStubTemplate);
    *(UINT64 *)(Slot + PARK_SLOT_VMXON_OFF) = gVmxContext[i].VmxonRegionPhys;
    *(UINT64 *)(Slot + PARK_SLOT_VMCS_OFF) = 0;        // patched below
    CopyMem (Slot + PARK_SLOT_GUEST_OFF, mParkGuestCode, sizeof (mParkGuestCode));

    ParkVmcs = VmxHostAllocPages (1);
    if (ParkVmcs == NULL) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3: park VMCS arena exhausted (AP %lu)\n",
              (UINT64)i));
      return EFI_OUT_OF_RESOURCES;
    }

    //
    // VMPTRLD requires the VMCS revision identifier in the first dword of the
    // region, and the arena hands back zeroed pages.  Without this the park
    // build fails with "VMPTRLD park VMCS err=2" (VMfailValid).  Also use the
    // translated physical address: VMX instructions take physical addresses.
    //
    *(volatile UINT32 *)ParkVmcs =
      (UINT32)(AsmReadMsr64 (MSR_IA32_VMX_BASIC) & 0x7FFFFFFF);
    ParkVmcsPhys = VmxHostVaToPa (ParkVmcs);

    Err = AsmVmptrld ((UINT64)ParkVmcsPhys);
    if (Err != 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3: VMPTRLD park VMCS err=%u\n", Err));
      return EFI_DEVICE_ERROR;
    }

    Status = VmxSetupVmcsHost (&gVmxContext[i]);
    if (EFI_ERROR (Status)) {
      break;
    }
    Status = VmxSetupVmcsControls (&gVmxContext[i]);
    if (EFI_ERROR (Status)) {
      break;
    }
    Status = VmxSetupVmcsParkGuest (&gVmxContext[i], (UINTN)Slot);
    if (EFI_ERROR (Status)) {
      break;
    }

    Err = AsmVmclear ((UINT64)ParkVmcsPhys);
    if (Err != 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3: VMCLEAR park VMCS err=%u\n", Err));
      return EFI_DEVICE_ERROR;
    }

    //
    // Back to the BSP's own (still-CLEAR) VMCS and record the slot.
    //
    Err = AsmVmptrld (gVmxContext[0].VmcsPhys);
    if (Err != 0) {
      DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3: VMPTRLD BSP VMCS back err=%u\n", Err));
      return EFI_DEVICE_ERROR;
    }

    *(UINT64 *)(Slot + PARK_SLOT_VMCS_OFF) = (UINT64)ParkVmcsPhys;

    gVmxContext[i].ParkVmcsPhys  = (UINT64)ParkVmcsPhys;
    gVmxContext[i].ParkSlotAddr  = (UINT32)(UINTN)Slot;
    gVmxContext[i].ParkFlagAddr  = (UINT32)(UINTN)(Slot + PARK_SLOT_FLAG_OFF);
    //
    // NOTE: S3Armed is deliberately NOT set here - see below.  A
    // mid-loop failure would leave a half-armed state where the entry
    // path lets the machine sleep but no dispatch hook exists to
    // re-arm it (the OS would wake on bare metal).
    //
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3: park VMCS setup failed: %r\n", Status));
    return Status;
  }

  gVmxContext[0].S3NumCpus = (UINT32)NumCpus;

  //
  // Register the dispatch entry: the RELOCATED COPY's S3VmxReArm (the
  // original image lives in boot-services memory the OS may reclaim).
  //
  // v0.24.1 note: under Bochs+OVMF this Write returns EFI_OUT_OF_RESOURCES
  // because the PiDxeS3BootScriptLib constructor's metadata AllocatePages
  // failed silently (RELEASE ASSERT is a no-op), leaving
  // PcdS3BootScriptTablePrivateDataPtr=0 and mS3BootScriptTablePtr->TableBase=0.
  // Our Write then triggers the lib's lazy table-alloc, which also fails
  // (firmware-side bug; our own identical 2-page alloc succeeds).  The
  // driver correctly detects this and refuses S3.  See
  // Docs/CHANGES_v0.24.1.md -10 for the full diagnosis.  The temporary
  // diagnostic probe that confirmed this was removed after the diagnosis.
  //
  Status = S3SaveState->Write (
                          S3SaveState,
                          EFI_BOOT_SCRIPT_DISPATCH_OPCODE,
                          (EFI_PHYSICAL_ADDRESS)(UINTN)VmxHostCopyOf ((VOID *)S3VmxReArm)
                          );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3: dispatch registration failed: %r - S3 stays "
            "REFUSED\n", Status));
    return Status;
  }

  //
  // Everything is in place - NOW mark every CPU armed.  The S3-entry
  // path in HandleIoInstruction checks this flag to decide between the
  // real sleep (armed, re-armed at resume by the dispatch above) and
  // the v0.18.0 refusal.
  //
  for (i = 0; i < NumCpus; i++) {
    gVmxContext[i].S3Armed = TRUE;
  }

  //
  // Make sure the copy's gVmxContext sees the S3 fields before launch.
  //
  VmxHostSyncState ();

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 ARMED: dispatch hook registered at 0x%lx, park "
          "page 0x%lx, %lu AP slot(s), %lu CPU(s)\n",
          (UINT64)(UINTN)VmxHostCopyOf ((VOID *)S3VmxReArm),
          (UINT64)LowPage, (UINT64)ApCount, (UINT64)NumCpus));

  return EFI_SUCCESS;
}

//
// ---------------------------------------------------------------------------
// S3VmxReArm - the boot-script dispatch callback.  Runs from the
// RELOCATED IMAGE COPY during the S3 resume, in the standalone script
// executor's environment (64-bit long mode, dedicated stack, S3Nvs
// identity page tables, interrupts disabled).  MUST NOT touch UEFI
// boot services or the original image: everything it needs lives in
// the synced gVmxContext (the copy's own instance) and the host block.
// ---------------------------------------------------------------------------
//

VOID
S3VmxReArm (
  VOID
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINT64            FeatureCtl;
  UINTN             ApicBase;
  UINTN             i;
  UINTN             Parked;
  UINTN             Spin;
  UINT32            Err;
  EFI_STATUS        Status;

  Ctx = &gVmxContext[0];

  //
  // The S3 hardware reset cleared the UART (Bochs) or left it in an
  // unknown state; re-initialise before logging anything.
  //
  SerialPortInitialize ();
  DEBUG ((DEBUG_INFO,
          "\n[Sse42Hv] S3 RESUME: boot-script dispatch - re-arming the "
          "hypervisor\n"));

  //
  // IA32_FEATURE_CONTROL: an S3 CPU reset clears it on some machines
  // (Bochs/QEMU).  If unlocked, lock it with VMX-outside-SMX enabled;
  // if locked without VMX we cannot re-arm - log and let the resume
  // continue bare (the machine boots; the OS will #UD on the first
  // emulated instruction, but halting here would be no better).
  //
  FeatureCtl = AsmReadMsr64 (MSR_IA32_FEATURE_CONTROL);
  if ((FeatureCtl & 1) == 0) {
    AsmWriteMsr64 (MSR_IA32_FEATURE_CONTROL, FeatureCtl | 1 | 4);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: IA32_FEATURE_CONTROL re-locked with "
            "VMX-outside-SMX\n"));
  } else if ((FeatureCtl & 4) == 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 resume: FEATURE_CONTROL locked without VMX - "
            "CANNOT re-arm, resume continues BARE\n"));
    return;
  }

  //
  // BSP: VMXON with the preserved VMXON region (reserved memory, its
  // revision id survived self-refresh), then relaunch this very
  // context as a VMX guest.  The BSP VMCS is "launched" from before
  // the sleep (RAM-preserved) - VMCLEAR it first or VMLAUNCH would
  // VMfailValid.
  //
  AsmWriteCr4 (AsmReadCr4 () | CR4_VMXE);
  Err = AsmVmxon (Ctx->VmxonRegionPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 resume: VMXON err=%u - resume continues BARE\n",
            Err));
    return;
  }

  //
  // APs: INIT-SIPI-SIPI every AP to its park stub.  The local APIC
  // must be software-enabled; the resume script usually restored it,
  // but re-enable defensively (SVR bit 8).
  //
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);
  if (ApicBase != 0) {
    MmioOr32 (ApicBase + LAPIC_SVR_OFF, 0x100);
  }

  Parked = 0;
  for (i = 1; i < Ctx->S3NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    if (ApicBase == 0 || gVmxContext[i].ParkSlotAddr == 0) {
      continue;
    }

    //
    // Request the park and clear the flag before the INIT.  The INIT-exit
    // handler on the AP then parks it (sets the flag + HLT activity state)
    // without any SIPI.
    //
    gVmxContext[i].ParkRequested = TRUE;
    if (gVmxContext[i].ParkFlagAddr != 0) {
      *(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr = 0;
    }

    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId, IPI_INIT)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 resume: INIT IPI to APIC %u stuck\n",
              gVmxContext[i].ApicId));
      continue;
    }

    //
    // The INIT-exit handler parks the AP when ParkRequested was set: it writes
    // the flag and puts the guest into the HLT activity state.  Poll briefly
    // for the flag; if the INIT park succeeded, skip the SIPIs entirely (the
    // interpreter cannot run the park stub's 0F-prefixed VMXON).
    //
    for (Spin = 0; Spin < 1000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        break;
      }
    }
    if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
      Parked++;
      continue;
    }

    //
    // Fallback: the INIT park did not fire (e.g. the AP was in a state that did
    // not take the INIT exit).  Use the classic two-SIPI sequence.
    //
    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12)) ||
        !LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 resume: SIPI to APIC %u stuck\n",
              gVmxContext[i].ApicId));
      continue;
    }

    //
    // Wait for the park flag: the stub sets it from the park guest
    // right before its first HLT.
    //
    for (Spin = 0; Spin < 40000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        Parked++;
        break;
      }
    }

    if (Spin >= 40000000) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 resume: AP %lu (APIC %u) did not park\n",
              (UINT64)i, gVmxContext[i].ApicId));
    }
  }

  if (Ctx->S3NumCpus > 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: %lu/%lu AP(s) parked under the "
            "hypervisor\n", (UINT64)Parked, (UINT64)(Ctx->S3NumCpus - 1)));
  }

  //
  // Relaunch the BSP: VMCLEAR the launched VMCS, VMPTRLD it, then the
  // standard capture-and-launch trampoline (AsmVmxLaunchTrampoline(0)
  // captures this callback's RIP/RSP/RFLAGS, rewrites the VMCS guest
  // state from the CURRENT environment - the script executor's - and
  // VMLAUNCHes; control returns right after the trampoline call, now
  // in VMX non-root, and the boot script + wake-vector transfer
  // continue as guest code).
  //
  Err = AsmVmclear (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 resume: VMCLEAR BSP VMCS err=%u\n", Err));
    return;
  }

  Err = AsmVmptrld (Ctx->VmcsPhys);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 resume: VMPTRLD BSP VMCS err=%u\n", Err));
    return;
  }

  Status = AsmVmxLaunchTrampoline (0);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR,
            "[Sse42Hv] S3 resume: BSP re-launch failed (%r) - resume "
            "continues BARE\n", Status));
    return;
  }

  //
  // We are the guest now.  Everything from here to the OS wake vector
  // - the rest of the boot script, the FACS vector transfer, the OS
  // resume code - executes under the hypervisor.
  //
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 resume: BSP re-launched into VMX non-root - "
          "wake vector will run as a guest\n"));

  //
  // DIAGNOSTIC: we are the guest now.  Report where the boot-script executor
  // will resume when this callback returns, plus the bytes at that address, so
  // a post-resume stall can be attributed to a bad captured RSP/return address
  // instead of being invisible (the executor's own DEBUG goes to the firmware's
  // debug channel, which is not captured in this rig).
  //
  {
    UINT64  Rsp;
    UINT64  Ret;

    __asm__ __volatile__ ("movq %%rsp, %0" : "=r" (Rsp));
    Ret = (UINT64)(UINTN)__builtin_return_address (0);
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 resume: guest rsp=0x%lx caller=0x%lx\n", Rsp, Ret));
  }
}

//
// ---------------------------------------------------------------------------
// S3PerformArmedSleep - the entry-side teardown path.  Called from
// HandleIoInstruction when the guest writes a recognised S3-typed
// SLP_EN value to PM1a_CNT and S3 is ARMED (S3ResumeInit succeeded
// at driver entry, registering the boot-script dispatch hook that
// will re-arm the hypervisor on resume).
//
//   Pm1aPort   FADT PM1a_CNT I/O port
//   SlpValue   the exact 16-bit value the guest wrote (SLP_TYP | SLP_EN)
//
// Steps (run in VMX root on the BSP, the CPU that took the I/O exit):
//
//   1. Park every AP.  The S3 resume path uses the same park stubs that
//      S3ResumeInit pre-built below 64 KiB; here we re-purpose them on
//      the way DOWN - INIT-SIPI-SIPI every AP to its park slot, wait
//      for the park flag.  This guarantees no AP takes a VM-exit while
//      we are tearing down the BSP's VMXON region (the race the prior
//      review flagged as C5).
//
//   2. VMXOFF the BSP.  After this point the BSP is on bare metal.
//
//   3. Clear CR4.VMXE.
//
//   4. Issue the real PM1a_CNT write (the platform now suspends to RAM).
//      The function does not return - the machine is asleep.
//
// If we DO return (the platform did not suspend - a misconfigured FADT
// or a wrong SLP_TYP), halt so the OS does not run on bare metal where
// every emulated instruction would #UD.
//
// Note: this function executes from the relocated image copy (it is
// called from HandleIoInstruction, which the relocated VMCS HOST_RIP
// lands in after ExitBootServices).  It uses only raw port I/O, MMIO
// to the local APIC, and CR/MSR access - no UEFI boot services.
// ---------------------------------------------------------------------------
//
VOID
S3PerformArmedSleep (
  IN UINT16  Pm1aPort,
  IN UINT16  SlpValue
  )
{
  VMX_CPU_CONTEXT  *Ctx;
  UINTN             ApicBase;
  UINTN             i;
  UINTN             Parked;
  UINTN             Spin;

  Ctx = &gVmxContext[0];
  ApicBase = (UINTN)(AsmReadMsr64 (MSR_IA32_APIC_BASE) & ~(UINT64)0xFFF);

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 ENTRY: parking %lu AP(s) before BSP teardown\n",
          (UINT64)(Ctx->S3NumCpus > 0 ? Ctx->S3NumCpus - 1 : 0)));

  //
  // Park every AP.  Same INIT-SIPI-SIPI sequence the resume path uses.
  // The park stub (real-mode VMXON + VMLAUNCH into the flag-setter +
  // HLT) is identical to the resume path's, so an AP parked here is
  // already in the state the resume path will find it in: VMX non-root,
  // spinning in the park-guest HLT loop.
  //
  Parked = 0;
  for (i = 1; i < Ctx->S3NumCpus && i < SSE42HV_MAX_VCPU; i++) {
    if (ApicBase == 0 || gVmxContext[i].ParkSlotAddr == 0) {
      continue;
    }
    //
    // Request the park and clear the flag before the INIT (see the resume
    // path - the INIT-exit handler parks the AP without needing a SIPI).
    //
    gVmxContext[i].ParkRequested = TRUE;
    if (gVmxContext[i].ParkFlagAddr != 0) {
      *(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr = 0;
    }
    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId, IPI_INIT)) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: INIT IPI to AP %lu (APIC %u) stuck\n",
              (UINT64)i, gVmxContext[i].ApicId));
      continue;
    }

    //
    // Poll briefly for the INIT-exit park (sets the flag + HLT).  If it
    // succeeded, skip the SIPIs (the interpreter cannot run the 0F-prefixed
    // park stub).
    //
    for (Spin = 0; Spin < 1000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        break;
      }
    }
    if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
      Parked++;
      continue;
    }

    if (!LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12)) ||
        !LapicSendIpi (ApicBase, gVmxContext[i].ApicId,
                       IPI_SIPI (gVmxContext[i].ParkSlotAddr >> 12))) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: SIPI to AP %lu (APIC %u) stuck\n",
              (UINT64)i, gVmxContext[i].ApicId));
      continue;
    }
    for (Spin = 0; Spin < 40000000; Spin++) {
      if (*(volatile UINT8 *)(UINTN)gVmxContext[i].ParkFlagAddr != 0) {
        Parked++;
        break;
      }
    }
    if (Spin >= 40000000) {
      DEBUG ((DEBUG_ERROR,
              "[Sse42Hv] S3 entry: AP %lu (APIC %u) did not park\n",
              (UINT64)i, gVmxContext[i].ApicId));
    }
  }

  if (Ctx->S3NumCpus > 1) {
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 entry: %lu/%lu AP(s) parked\n",
            (UINT64)Parked, (UINT64)(Ctx->S3NumCpus - 1)));
  }

  //
  // BSP teardown.  After VMXOFF the CPU is on bare metal; CR4.VMXE
  // is cleared so the OS resume path (which runs the boot script
  // re-arm hook BEFORE the wake vector) can re-enable VMX cleanly.
  //
  AsmVmxoff ();
  {
    UINTN  Cr4 = AsmReadCr4 ();
    AsmWriteCr4 (Cr4 & ~CR4_VMXE);
  }

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 entry: BSP VMX off, issuing real sleep OUT "
          "0x%04x -> port 0x%x\n", SlpValue, Pm1aPort));

  //
  // The real sleep write.  The platform suspends to RAM.  This call
  // does not return on a working platform; if it does, halt.
  //
  IoWrite16 (Pm1aPort, SlpValue);

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3 entry: platform did not suspend after OUT - "
          "halting to avoid bare-metal execution of emulated code\n"));
  //
  // CpuDeadLoop is declared in <Library/CpuLib.h> (already pulled in
  // by the INF) and is the canonical "halt forever" idiom in UEFI.
  //
  CpuDeadLoop ();
}
// ---------------------------------------------------------------------------
// S3TestTriggerS3 - TEST ONLY (PcdSse42HvTestTriggerS3).
//
// Exercises the whole suspend/resume path on the rig, where no OS exists to ask
// for suspend: locate the FADT through the RSDP/xSDT, read the FACS waking
// vector, report it to the emulator on ports 0x4FA..0x4FD (so its S3 wake starts
// the CPU there, like a real chipset), then write SLP_TYP | SLP_EN to PM1a_CNT.
// Nothing after that write runs.
// ---------------------------------------------------------------------------
STATIC
UINT8 *
S3FindFadt (
  VOID
  )
{
  UINTN  i;
  UINT8  *Rsdp = NULL;
  UINT8  *Sdt;
  UINTN  Count;
  UINTN  Size;

  if (gST == NULL || gST->ConfigurationTable == NULL) {
    return NULL;
  }
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid)) {
      Rsdp = (UINT8 *)gST->ConfigurationTable[i].VendorTable;
      break;
    }
  }
  if (Rsdp == NULL) {
    return NULL;
  }
  if (*(UINT8 *)(Rsdp + 15) >= 2 && *(UINT64 *)(Rsdp + 24) != 0) {
    Sdt  = (UINT8 *)(UINTN)*(UINT64 *)(Rsdp + 24);
    Size = 8;
  } else if (*(UINT32 *)(Rsdp + 16) != 0) {
    Sdt  = (UINT8 *)(UINTN)*(UINT32 *)(Rsdp + 16);
    Size = 4;
  } else {
    return NULL;
  }
  Count = (*(UINT32 *)(Sdt + 4) - 36) / Size;
  if (Count > 128) {
    Count = 128;
  }
  for (i = 0; i < Count; i++) {
    UINT8 *T = (Size == 8)
                 ? (UINT8 *)(UINTN)*(UINT64 *)(Sdt + 36 + i * 8)
                 : (UINT8 *)(UINTN)*(UINT32 *)(Sdt + 36 + i * 4);
    if ((T != NULL) && (*(UINT32 *)T == 0x50434146)) {   /* "FACP" */
      return T;
    }
  }
  return NULL;
}

VOID
S3TestTriggerS3 (
  VOID
  )
{
  UINT8   *Fadt;
  UINT64  Facs = 0;
  UINT32  Wake = 0;
  UINT16  Pm1a = 0;
  UINT16  SleepType;
  UINT16  SlpValue;
  UINTN   i;

  Fadt = S3FindFadt ();
  if (Fadt == NULL) {
    DEBUG ((DEBUG_ERROR, "[Sse42Hv] S3 test: no FADT - cannot trigger\n"));
    return;
  }

  Facs = *(UINT64 *)(UINTN)(Fadt + 0x84);          // X_FIRMWARE_CTRL
  if (Facs == 0) {
    Facs = *(UINT32 *)(UINTN)(Fadt + 0x24);        // FIRMWARE_CTRL
  }
  if (Facs != 0) {
    Wake = *(UINT32 *)(UINTN)(Facs + 12);          // firmware_waking_vector
    if (Wake == 0) {
      Wake = *(UINT32 *)(UINTN)(Facs + 24);        // x_firmware_waking_vector
    }
  }

  //
  // Write the port the hypervisor actually traps: 0 in the context means
  // "not learned yet" (deferred scan), so resolve it through the same PCD
  // fallback the launch arming used.  Only if that is 0 too (nothing was
  // armed) fall back to the FADT so the test still has a target.
  //
  Pm1a = Sse42HvAcpiResolveSleepPort (gVmxContext[0].Pm1aCntPort);
  if (Pm1a == 0) {
    Pm1a = (UINT16)*(UINT32 *)(UINTN)(Fadt + 0x40); // PM1a_CNT_BLK
  }

  SleepType = gVmxContext[0].S3SlpTypValid
                ? (UINT16)gVmxContext[0].S3SlpTyp
                : (UINT16)1;

  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 test: FADT=%p FACS=0x%lx waking=0x%x PM1a=0x%x SLP_TYP=%u\n",
          Fadt, Facs, (UINT64)Wake, (UINT64)Pm1a, (UINT64)SleepType));

  if (Wake == 0) {
    //
    // OVMF publishes no waking vector: its S3 resume is entered from the reset
    // vector and detects the resume via the preserved boot script.  Not an
    // error - continue and let the emulator restart at the reset vector.
    //
    DEBUG ((DEBUG_INFO,
            "[Sse42Hv] S3 test: no FACS waking vector - relying on a reset-vector "
            "wake (OVMF detects S3 via the preserved boot script)\n"));
  } else {
    for (i = 0; i < 4; i++) {
      IoWrite8 ((UINT16)(0x4FA + i), (UINT8)(Wake >> (i * 8)));
    }
  }

  SlpValue = (UINT16)(((SleepType & 7) << 10) | 0x2000);   // SLP_TYP | SLP_EN
  DEBUG ((DEBUG_INFO,
          "[Sse42Hv] S3 test: writing 0x%x to PM1a_CNT (0x%x) - suspending now\n",
          (UINT64)SlpValue, (UINT64)Pm1a));

  IoWrite16 (Pm1a, SlpValue);

  DEBUG ((DEBUG_ERROR,
          "[Sse42Hv] S3 test: PM1a_CNT write returned without suspending\n"));
}